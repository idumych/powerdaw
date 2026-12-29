/*
 * Copyright (C) 2026 Ardour for Renku OS contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>

#include <Buffer.h>
#include <BufferGroup.h>
#include <MediaDefs.h>
#include <scheduler.h>
#include <TimeSource.h>

#include "zita-resampler/resampler.h"

#include "mediakit_node.h"

using namespace ARDOUR;

static const int32 n_group_buffers = 4;
static const bigtime_t max_behind = 500000; // how late the engine may be before it skips what it missed
static const double max_jitter = 0.005; // seconds a stream's time stamps may wander before it counts as a new one

/* the resampler for a source at that rate; NULL if there is none for the ratio */
static std::shared_ptr<ArdourZita::Resampler>
make_resampler (float in_rate, float out_rate, int channels)
{
	std::shared_ptr<ArdourZita::Resampler> r (new ArdourZita::Resampler);
	if (r->setup ((unsigned) in_rate, (unsigned) out_rate, channels, 32) != 0) {
		r.reset ();
	}
	return r;
}

MediaKitNode::MediaKitNode (const char* name, int n_in, int n_out, float rate, size_t period, Cycle cycle)
	: BMediaNode (name)
	, BBufferConsumer (B_MEDIA_RAW_AUDIO)
	, BBufferProducer (B_MEDIA_RAW_AUDIO)
	, BMediaEventLooper ()
	, _rate (rate)
	, _period (period)
	, _cycle (cycle)
	, _n_in (n_in)
	, _n_out (n_out)
	, _read (0)
	, _capture_latency (period)
	, _inbuf (n_in, std::vector<float> (period, 0.f))
	, _outbuf (n_out, std::vector<float> (period, 0.f))
	, _running (false)
	, _start_time (0)
	, _cycle_time (0)
	, _frames (0)
	, _freewheel (false)
	, _catching_up (false)
	, _late (0)
	, _sent (0)
	, _send_failed (0)
	, _peak (0)
{
	size_t ring = 1; // 2 s or more, a power of two
	while (ring < 2 * rate) {
		ring *= 2;
	}
	_ring.assign (n_in, std::vector<float> (ring, 0.f));
	for (int i = 0; i < n_in; ++i) {
		_in_ptr.push_back (&_inbuf[i][0]);
		In in;
		in.in.node = Node ();
		in.in.destination.port = ControlPort ();
		in.in.destination.id = i;
		in.in.source = media_source::null;
		in.in.format = output_format (0); // any channel count
		snprintf (in.in.name, sizeof (in.in.name), "in %d", i + 1);
		in.anchored = false;
		in.anchor = in.received = in.written = 0;
		in.skew = 0;
		in.late = 0;
		_ins.push_back (in);
	}
	/* after the mono outputs: the stereo pair, then all channels if there are more */
	for (int i = 0; i <= n_out + (n_out > 2 ? 1 : 0); ++i) {
		if (i < n_out) {
			_out_ptr.push_back (&_outbuf[i][0]);
		}
		Out o;
		o.out.node = Node ();
		o.out.source.port = ControlPort ();
		o.out.source.id = i;
		o.out.destination = media_destination::null;
		o.out.format = output_format (i < n_out ? 1 : i == n_out ? 2 : n_out);
		if (i < n_out) {
			snprintf (o.out.name, sizeof (o.out.name), "out %d", i + 1);
		} else if (i == n_out) {
			snprintf (o.out.name, sizeof (o.out.name), "out 1+2");
		} else {
			snprintf (o.out.name, sizeof (o.out.name), "out 1-%d", n_out);
		}
		o.enabled = true;
		o.group = NULL;
		o.own_group = false;
		o.downstream_latency = 0;
		_outs.push_back (o);
	}
}

MediaKitNode::~MediaKitNode ()
{
	Quit ();
	for (std::vector<Out>::iterator o = _outs.begin (); o != _outs.end (); ++o) {
		if (o->own_group) {
			delete o->group;
		}
	}
}

media_format
MediaKitNode::output_format (int channels) const
{
	media_format f;
	f.type = B_MEDIA_RAW_AUDIO;
	f.u.raw_audio = media_raw_audio_format::wildcard;
	f.u.raw_audio.frame_rate = _rate;
	f.u.raw_audio.format = media_raw_audio_format::B_AUDIO_FLOAT;
	f.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;
	f.u.raw_audio.channel_count = channels; // 0: wildcard (inputs)
	f.u.raw_audio.buffer_size = channels > 0 ? _period * channels * sizeof (float) : 0;
	if (channels == 2) {
		f.u.raw_audio.channel_mask = B_CHANNEL_LEFT | B_CHANNEL_RIGHT;
	}
	return f;
}

std::string
MediaKitNode::stats () const
{
	char s[200];
	snprintf (s, sizeof (s), "%u cycles, %u buffers sent, %u failed, %u late, peak %.3f, event latency %lld us, capture latency %lld samples",
	          (unsigned) (_frames / _period), _sent, _send_failed, _late, _peak, (long long) EventLatency (), (long long) capture_latency ());
	return s;
}

bigtime_t
MediaKitNode::processing_latency () const
{
	return (bigtime_t) (1e6 * _period / _rate);
}

void
MediaKitNode::update_event_latency ()
{
	bigtime_t downstream = 0;
	for (std::vector<Out>::const_iterator o = _outs.begin (); o != _outs.end (); ++o) {
		if (o->out.destination != media_destination::null) {
			downstream = std::max (downstream, o->downstream_latency);
		}
	}
	SetEventLatency (downstream + processing_latency ());
}

int64_t
MediaKitNode::playback_latency () const
{
	return llrint (EventLatency () * _rate / 1e6);
}

/* A sample arrives when its buffer is full, and the cycle that wants it needs a whole
 * period: so the largest input buffer, a period, and some time to get it here. */
void
MediaKitNode::update_capture_latency ()
{
	double buffer = 0;
	for (std::vector<In>::const_iterator i = _ins.begin (); i != _ins.end (); ++i) {
		if (i->in.source != media_source::null) {
			const media_raw_audio_format& a = i->in.format.u.raw_audio;
			buffer = std::max (buffer, a.buffer_size / ((a.format & 0xf) * std::max ((int) a.channel_count, 1)) * (double) _rate / a.frame_rate);
		}
	}
	_capture_latency = buffer > 0 ? (int64_t) (buffer + _period + max_jitter * _rate) : (int64_t) _period;
	for (std::vector<In>::iterator i = _ins.begin (); i != _ins.end (); ++i) {
		i->late = 0;
	}
}

/* forget what was received: positions start anew */
void
MediaKitNode::reset_inputs ()
{
	for (int i = 0; i < _n_in; ++i) {
		std::fill (_ring[i].begin (), _ring[i].end (), 0.f);
		_ins[i].anchored = false;
		_ins[i].skew = 0;
		_ins[i].late = 0;
	}
	_read = _frames - playback_latency () - _capture_latency;
}

MediaKitNode::Out*
MediaKitNode::find_output (const media_source& s)
{
	if (s.port != ControlPort () || s.id < 0 || s.id >= (int32) _outs.size ()) {
		return NULL;
	}
	return &_outs[s.id];
}

/* ---- BMediaEventLooper ---- */

void
MediaKitNode::NodeRegistered ()
{
	SetPriority (suggest_thread_priority (B_AUDIO_PLAYBACK));
	SetEventLatency (processing_latency ());
	Run ();
}

void
MediaKitNode::set_freewheel (bool yn)
{
	if (_freewheel && !yn) {
		/* The time lost in each batch left small gaps between our buffers. The system mixer
		 * takes gaps below a tenth of a buffer for jitter and closes them, so by now it plays
		 * us too early, up to where its output breaks up. A gap this long makes it look at
		 * the time stamps again. */
		_start_time += processing_latency ();
	}
	_freewheel = yn;
	SetPriority (yn ? B_NORMAL_PRIORITY : suggest_thread_priority (B_AUDIO_PLAYBACK));
	reset_inputs ();
}

status_t
MediaKitNode::HandleMessage (int32 message, const void* data, size_t size)
{
	if (BBufferConsumer::HandleMessage (message, data, size) == B_OK
	    || BBufferProducer::HandleMessage (message, data, size) == B_OK
	    || BMediaNode::HandleMessage (message, data, size) == B_OK) {
		return B_OK;
	}
	HandleBadMessage (message, data, size);
	return B_ERROR;
}

void
MediaKitNode::HandleEvent (const media_timed_event* event, bigtime_t lateness, bool)
{
	switch (event->type) {
	case BTimedEventQueue::B_START:
		if (!_running) {
			_running = true;
			_frames = 0;
			_start_time = event->event_time;
			reset_inputs ();
			media_timed_event cycle (_start_time, BTimedEventQueue::B_HANDLE_BUFFER);
			EventQueue ()->AddEvent (cycle);
		}
		break;
	case BTimedEventQueue::B_STOP:
		_running = false;
		EventQueue ()->FlushEvents (0, BTimedEventQueue::B_ALWAYS, true, BTimedEventQueue::B_HANDLE_BUFFER);
		break;
	case BTimedEventQueue::B_HANDLE_BUFFER:
		if (!_running) {
			break;
		}
		/* woke up more than one period late: the engine reports an xrun. One for all the
		 * cycles it takes to catch up. */
		if (lateness > processing_latency () && !_catching_up) {
			++_late;
		}
		_catching_up = lateness > processing_latency ();
		run_cycle (event->event_time);
		if (_running) {
			_frames += _period;
			/* What comes late isn't heard, and an engine that's busy can take long to catch
			 * up, or never do: go on from now then. Not at once: catching up loses nothing of
			 * a recording, and this does. */
			const bigtime_t behind = TimeSource ()->Now () + EventLatency () - (_start_time + (bigtime_t) (1e6 * _frames / _rate));
			if (behind > (_freewheel ? 0 : max_behind)) {
				_start_time += behind;
			}
			media_timed_event next (_start_time + (bigtime_t) (1e6 * _frames / _rate), BTimedEventQueue::B_HANDLE_BUFFER);
			EventQueue ()->AddEvent (next);
		}
		break;
	default:
		break;
	}
}

void
MediaKitNode::run_cycle (bigtime_t when)
{
	_cycle_time = TimeSource ()->RealTimeFor (when, EventLatency ());
	/* The input that belongs to this cycle, by the time it was captured at: the engine
	 * moves recordings back by both latencies, onto what was heard at that time. */
	const int64_t from = _frames - playback_latency () - _capture_latency;
	const size_t  mask = _n_in > 0 ? _ring[0].size () - 1 : 0;
	for (int i = 0; i < _n_in; ++i) {
		std::vector<float>& q = _ring[i];
		for (int64_t p = std::max (_read, from - (int64_t) mask); p < from; ++p) {
			q[p & mask] = 0.f; // skipped, when a latency got smaller
		}
		for (size_t s = 0; s < _period; ++s) {
			_inbuf[i][s] = q[(from + s) & mask];
			q[(from + s) & mask] = 0.f;
		}
	}
	_read = from + _period;
	if (!_cycle (&_in_ptr[0], &_out_ptr[0], _period)) {
		_running = false;
		return;
	}
	for (std::vector<Out>::iterator o = _outs.begin (); o != _outs.end (); ++o) {
		if (o->enabled && o->out.destination != media_destination::null && o->group) {
			send (*o, when);
		}
	}
}

void
MediaKitNode::send (Out& o, bigtime_t when)
{
	const int ch = o.out.format.u.raw_audio.channel_count;
	const size_t size = _period * ch * sizeof (float);
	BBuffer* b = o.group->RequestBuffer (size, processing_latency ());
	if (!b) {
		++_late;
		return;
	}
	float* d = (float*) b->Data ();
	if (ch == 1) {
		memcpy (d, &_outbuf[o.out.source.id][0], size);
	} else {
		for (size_t s = 0; s < _period; ++s) {
			for (int c = 0; c < ch; ++c) {
				d[s * ch + c] = c < _n_out ? _outbuf[c][s] : 0.f;
			}
		}
	}
	for (size_t s = 0; s < _period * ch; ++s) {
		_peak = std::max (_peak, std::fabs (d[s]));
	}
	media_header* h = b->Header ();
	h->type = B_MEDIA_RAW_AUDIO;
	h->size_used = size;
	h->time_source = TimeSource ()->ID ();
	h->start_time = when;
	const status_t err = SendBuffer (b, o.out.source, o.out.destination);
	if (err != B_OK) {
		b->Recycle ();
		++_send_failed;
		if (err == B_BAD_PORT_ID) { // its program is gone without a word: free the output
			Disconnect (o.out.source, o.out.destination);
		}
	} else {
		++_sent;
	}
}

/* ---- BBufferProducer ---- */

status_t
MediaKitNode::FormatSuggestionRequested (media_type type, int32, media_format* format)
{
	if (type != B_MEDIA_RAW_AUDIO && type != B_MEDIA_UNKNOWN_TYPE) {
		return B_MEDIA_BAD_FORMAT;
	}
	*format = output_format (1);
	return B_OK;
}

static bool
specialize (media_format* f, media_format const& ours)
{
	if (f->type != B_MEDIA_RAW_AUDIO && f->type != B_MEDIA_UNKNOWN_TYPE) {
		return false;
	}
	media_raw_audio_format& a = f->u.raw_audio;
	media_raw_audio_format const& o = ours.u.raw_audio;
	const media_raw_audio_format& w = media_raw_audio_format::wildcard;
	bool ok = (a.frame_rate == w.frame_rate || a.frame_rate == o.frame_rate)
	       && (a.channel_count == w.channel_count || a.channel_count == o.channel_count)
	       && (a.format == w.format || a.format == o.format)
	       && (a.buffer_size == w.buffer_size || a.buffer_size == o.buffer_size);
	*f = ours;
	return ok;
}

status_t
MediaKitNode::FormatProposal (const media_source& output, media_format* format)
{
	Out* o = find_output (output);
	if (!o) {
		return B_MEDIA_BAD_SOURCE;
	}
	return specialize (format, o->out.format) ? B_OK : B_MEDIA_BAD_FORMAT;
}

status_t
MediaKitNode::FormatChangeRequested (const media_source&, const media_destination&, media_format*, int32*)
{
	return B_ERROR;
}

status_t
MediaKitNode::GetNextOutput (int32* cookie, media_output* output)
{
	if (*cookie < 0 || *cookie >= (int32) _outs.size ()) {
		return B_BAD_INDEX;
	}
	*output = _outs[*cookie].out;
	++*cookie;
	return B_OK;
}

status_t
MediaKitNode::SetBufferGroup (const media_source& source, BBufferGroup* group)
{
	Out* o = find_output (source);
	if (!o) {
		return B_MEDIA_BAD_SOURCE;
	}
	if (o->own_group) {
		delete o->group;
	}
	o->own_group = (group == NULL);
	o->group = group ? group : new BBufferGroup (o->out.format.u.raw_audio.buffer_size, n_group_buffers);
	return B_OK;
}

status_t
MediaKitNode::GetLatency (bigtime_t* latency)
{
	*latency = EventLatency () + SchedulingLatency ();
	return B_OK;
}

status_t
MediaKitNode::PrepareToConnect (const media_source& what, const media_destination& where,
                                media_format* format, media_source* source, char* name)
{
	Out* o = find_output (what);
	if (!o) {
		return B_MEDIA_BAD_SOURCE;
	}
	if (o->out.destination != media_destination::null) {
		return B_MEDIA_ALREADY_CONNECTED;
	}
	if (!specialize (format, o->out.format)) {
		return B_MEDIA_BAD_FORMAT;
	}
	o->out.destination = where;
	*source = o->out.source;
	strlcpy (name, o->out.name, B_MEDIA_NAME_LENGTH);
	return B_OK;
}

void
MediaKitNode::Connect (status_t error, const media_source& source, const media_destination& destination,
                       const media_format& format, char* name)
{
	Out* o = find_output (source);
	if (!o) {
		return;
	}
	if (error != B_OK) {
		o->out.destination = media_destination::null;
		return;
	}
	o->out.destination = destination;
	strlcpy (name, o->out.name, B_MEDIA_NAME_LENGTH);
	if (!o->group) {
		SetBufferGroup (source, NULL);
	}
	media_node_id ts;
	if (FindLatencyFor (destination, &o->downstream_latency, &ts) != B_OK) {
		o->downstream_latency = 0;
	}
	update_event_latency ();
}

void
MediaKitNode::Disconnect (const media_source& what, const media_destination& where)
{
	Out* o = find_output (what);
	if (!o || o->out.destination != where) {
		return;
	}
	o->out.destination = media_destination::null;
	if (o->own_group) {
		delete o->group;
	}
	o->group = NULL;
	o->own_group = false;
	update_event_latency ();
}

void
MediaKitNode::LateNoticeReceived (const media_source&, bigtime_t, bigtime_t)
{
	if (!_catching_up) {
		++_late;
	}
}

void
MediaKitNode::EnableOutput (const media_source& what, bool enabled, int32*)
{
	Out* o = find_output (what);
	if (o) {
		o->enabled = enabled;
	}
}

void
MediaKitNode::LatencyChanged (const media_source& source, const media_destination& destination, bigtime_t latency, uint32)
{
	Out* o = find_output (source);
	if (o && o->out.destination == destination) {
		o->downstream_latency = latency;
		update_event_latency ();
	}
}

/* ---- BBufferConsumer ---- */

status_t
MediaKitNode::AcceptFormat (const media_destination& destination, media_format* format)
{
	if (destination.port != ControlPort () || destination.id < 0 || destination.id >= _n_in) {
		return B_MEDIA_BAD_DESTINATION;
	}
	if (format->type != B_MEDIA_RAW_AUDIO && format->type != B_MEDIA_UNKNOWN_TYPE) {
		return B_MEDIA_BAD_FORMAT;
	}
	format->type = B_MEDIA_RAW_AUDIO;
	media_raw_audio_format& a = format->u.raw_audio;
	const media_raw_audio_format& w = media_raw_audio_format::wildcard;
	/* shortcut: float/int16/int32 only; add the others when a source has nothing else */
	if (a.frame_rate == w.frame_rate) {
		a.frame_rate = _rate;
	} else if (a.frame_rate != _rate && !make_resampler (a.frame_rate, _rate, 1)) {
		return B_MEDIA_BAD_FORMAT;
	}
	if (a.format == w.format) {
		a.format = media_raw_audio_format::B_AUDIO_FLOAT;
	} else if (a.format != media_raw_audio_format::B_AUDIO_FLOAT
	           && a.format != media_raw_audio_format::B_AUDIO_SHORT
	           && a.format != media_raw_audio_format::B_AUDIO_INT) {
		return B_MEDIA_BAD_FORMAT;
	}
	if (a.byte_order == w.byte_order) {
		a.byte_order = B_MEDIA_HOST_ENDIAN;
	} else if (a.byte_order != B_MEDIA_HOST_ENDIAN) {
		return B_MEDIA_BAD_FORMAT;
	}
	if (a.channel_count == w.channel_count) {
		a.channel_count = 1;
	}
	return B_OK;
}

status_t
MediaKitNode::GetNextInput (int32* cookie, media_input* input)
{
	if (*cookie < 0 || *cookie >= _n_in) {
		return B_BAD_INDEX;
	}
	*input = _ins[*cookie].in;
	++*cookie;
	return B_OK;
}

void
MediaKitNode::BufferReceived (BBuffer* buffer)
{
	const int32 id = buffer->Header ()->destination;
	if (id < 0 || id >= _n_in || _ins[id].in.source == media_source::null) {
		buffer->Recycle ();
		return;
	}
	if (!_running || _freewheel) { // the engine doesn't record then
		buffer->Recycle ();
		return;
	}
	In& in = _ins[id];
	const media_raw_audio_format& a = in.in.format.u.raw_audio;
	const int ch = std::max ((int) a.channel_count, 1);
	const size_t bytes = a.format & 0xf; // B_AUDIO_FLOAT/INT = 4, SHORT = 2
	const size_t frames = buffer->SizeUsed () / (bytes * ch);
	const double ratio = _rate / a.frame_rate;
	const double half = _ring[id].size () / 2;

	/* Where the buffer belongs, from its time stamp. A stream is then taken as
	 * contiguous, so that rounding and jitter don't tear it.
	 * shortcut: a source with a clock of its own drifts, and jumps by max_jitter when it's
	 * that far off; follow it with a variable resampler if such a card is used */
	double stamp = (buffer->Header ()->start_time - _start_time) * (double) _rate / 1e6;
	if (std::fabs (stamp + in.skew - _read) > half) {
		in.skew = _read + (int64_t) _period - stamp; // no useful time stamp: take it as it arrives
	}
	stamp += in.skew;
	if (!in.anchored || std::fabs (stamp - (in.anchor + in.received * ratio)) > max_jitter * _rate) {
		in.anchored = true;
		in.anchor = llrint (stamp);
		in.received = in.written = 0;
		if (in.resampler) {
			/* half a filter of silence first, so that its delay is gone */
			in.resampler->reset ();
			in.resampler->inp_count = in.resampler->inpsize () / 2 - 1;
			in.resampler->inp_data = NULL;
			in.resampler->out_count = 1024;
			in.resampler->out_data = NULL;
			in.resampler->process ();
		}
	}

	_received.resize (frames * ch);
	const void* data = buffer->Data ();
	for (size_t k = 0; k < frames * ch; ++k) {
		switch (a.format) {
		case media_raw_audio_format::B_AUDIO_SHORT: _received[k] = ((const int16*) data)[k] / 32768.f; break;
		case media_raw_audio_format::B_AUDIO_INT:   _received[k] = ((const int32*) data)[k] / 2147483648.f; break;
		default:                                    _received[k] = ((const float*) data)[k]; break;
		}
	}
	buffer->Recycle ();
	in.received += frames;

	const float* out = _received.data ();
	size_t n = frames;
	if (in.resampler) {
		_resampled.resize (((size_t) (frames * ratio) + 2) * ch);
		in.resampler->inp_count = frames;
		in.resampler->inp_data = _received.data ();
		in.resampler->out_count = _resampled.size () / ch;
		in.resampler->out_data = _resampled.data ();
		in.resampler->process ();
		n = _resampled.size () / ch - in.resampler->out_count;
		out = _resampled.data ();
	}
	const int64_t position = in.anchor + in.written;
	in.written += n;

	/* Always late: the source needs longer than its buffers tell. Wait longer from now on.
	 * Counted for each input: Renku's multi_audio node can stamp one pair of a card's inputs
	 * whole buffers earlier than the next, and those on time would hide the late ones. */
	if (position >= _read) {
		in.late = 0;
	} else if (++in.late > 8) {
		_capture_latency += _read - position + _period;
		for (std::vector<In>::iterator i = _ins.begin (); i != _ins.end (); ++i) {
			i->late = 0; // the next cycle waits long enough for them too, or they count again
		}
	}
	for (int c = 0; c < ch && id + c < _n_in; ++c) {
		/* a multichannel source fills the ports from this one up that have none of their own */
		if (c == 0 || _ins[id + c].in.source == media_source::null) {
			store (id + c, position, out + c, ch, n);
		}
	}
}

void
MediaKitNode::store (int port, int64_t position, const float* data, int stride, size_t n)
{
	std::vector<float>& q = _ring[port];
	for (size_t s = 0; s < n; ++s) {
		const int64_t p = position + s;
		if (p >= _read && p < _read + (int64_t) q.size ()) {
			q[p & (q.size () - 1)] = data[s * stride];
		}
	}
}

status_t
MediaKitNode::GetLatencyFor (const media_destination&, bigtime_t* latency, media_node_id* timesource)
{
	*latency = EventLatency () + SchedulingLatency ();
	*timesource = TimeSource ()->ID ();
	return B_OK;
}

status_t
MediaKitNode::Connected (const media_source& producer, const media_destination& where,
                         const media_format& format, media_input* input)
{
	if (where.port != ControlPort () || where.id < 0 || where.id >= _n_in) {
		return B_MEDIA_BAD_DESTINATION;
	}
	In& in = _ins[where.id];
	const media_raw_audio_format& a = format.u.raw_audio;
	in.resampler.reset ();
	if (a.frame_rate != _rate) {
		in.resampler = make_resampler (a.frame_rate, _rate, std::max ((int) a.channel_count, 1));
		if (!in.resampler) {
			return B_MEDIA_BAD_FORMAT;
		}
	}
	in.in.source = producer;
	in.in.format = format;
	in.anchored = false;
	in.skew = 0;
	*input = in.in;
	update_capture_latency ();
	return B_OK;
}

void
MediaKitNode::Disconnected (const media_source& producer, const media_destination& where)
{
	if (where.port == ControlPort () && where.id >= 0 && where.id < _n_in && _ins[where.id].in.source == producer) {
		_ins[where.id].in.source = media_source::null;
		_ins[where.id].in.format = output_format (0);
		update_capture_latency ();
	}
	/* The Media Kit now empties its cache of buffers from this source. That also takes
	 * them out of the source's own buffer group, which runs dry after some restarts of
	 * the engine, and their places in the system's list of 2,047 are lost until the media
	 * server restarts. producer is part of the message it's handling: with another port
	 * there, it finds nothing to remove. The cache goes with the node.
	 * shortcut: a source that's reconnected often leaves its old buffers mapped until
	 * the engine stops; drop this when the Media Kit leaves the source's buffers alone */
	const_cast<media_source&> (producer).port = -1;
}

status_t
MediaKitNode::FormatChanged (const media_source& producer, const media_destination& where, int32, const media_format& format)
{
	media_input in;
	return Connected (producer, where, format, &in);
}
