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

#include "mediakit_node.h"

using namespace ARDOUR;

static const int32 n_group_buffers = 4;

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
	, _fifo (n_in)
	, _inbuf (n_in, std::vector<float> (period, 0.f))
	, _outbuf (n_out, std::vector<float> (period, 0.f))
	, _running (false)
	, _start_time (0)
	, _frames (0)
	, _skip_lost_time (false)
	, _late (0)
	, _sent (0)
	, _send_failed (0)
	, _peak (0)
{
	for (int i = 0; i < n_in; ++i) {
		_in_ptr.push_back (&_inbuf[i][0]);
		In in;
		in.in.node = Node ();
		in.in.destination.port = ControlPort ();
		in.in.destination.id = i;
		in.in.source = media_source::null;
		in.in.format = output_format (0); // any channel count
		snprintf (in.in.name, sizeof (in.in.name), "in %d", i + 1);
		_ins.push_back (in);
	}
	for (int i = 0; i <= n_out; ++i) { // the last one is the stereo pair
		if (i < n_out) {
			_out_ptr.push_back (&_outbuf[i][0]);
		}
		Out o;
		o.out.node = Node ();
		o.out.source.port = ControlPort ();
		o.out.source.id = i;
		o.out.destination = media_destination::null;
		o.out.format = output_format (i < n_out ? 1 : 2);
		if (i < n_out) {
			snprintf (o.out.name, sizeof (o.out.name), "out %d", i + 1);
		} else {
			snprintf (o.out.name, sizeof (o.out.name), "out 1+2");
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
	char s[160];
	snprintf (s, sizeof (s), "%u cycles, %u buffers sent, %u failed, %u late, peak %.3f, event latency %lld us",
	          (unsigned) (_frames / _period), _sent, _send_failed, _late, _peak, (long long) EventLatency ());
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
	set_real_time (true);
	SetEventLatency (processing_latency ());
	Run ();
}

void
MediaKitNode::set_real_time (bool yn)
{
	SetPriority (yn ? suggest_thread_priority (B_AUDIO_PLAYBACK) : B_NORMAL_PRIORITY);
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
		if (lateness > processing_latency ()) {
			++_late; // woke up more than one period late: the engine reports an xrun
		}
		run_cycle (event->event_time);
		if (_running) {
			_frames += _period;
			if (_skip_lost_time) {
				_skip_lost_time = false;
				const bigtime_t behind = TimeSource ()->Now () + EventLatency () - (_start_time + (bigtime_t) (1e6 * _frames / _rate));
				_start_time += std::max ((bigtime_t) 0, behind);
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
	for (int i = 0; i < _n_in; ++i) {
		std::vector<float>& q = _fifo[i];
		size_t n = std::min (q.size (), _period);
		std::copy (q.begin (), q.begin () + n, _inbuf[i].begin ());
		std::fill (_inbuf[i].begin () + n, _inbuf[i].end (), 0.f);
		q.erase (q.begin (), q.begin () + n);
	}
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
	if (SendBuffer (b, o.out.source, o.out.destination) != B_OK) {
		b->Recycle ();
		++_send_failed;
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
	++_late;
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
	/* shortcut: no resampling and float/int16/int32 only; add a resampler when a source can't run at the mixer's rate */
	if (a.frame_rate == w.frame_rate) {
		a.frame_rate = _rate;
	} else if (a.frame_rate != _rate) {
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
	/* shortcut: input is taken as it arrives, not aligned to its timestamps; align when recording latency must be exact */
	const media_raw_audio_format& a = _ins[id].in.format.u.raw_audio;
	const int ch = std::max ((int) a.channel_count, 1);
	const size_t bytes = a.format & 0xf; // B_AUDIO_FLOAT/INT = 4, SHORT = 2
	const size_t frames = buffer->SizeUsed () / (bytes * ch);
	const size_t cap = 4 * _period;
	for (int c = 0; c < ch && id + c < _n_in; ++c) {
		std::vector<float>& q = _fifo[id + c]; // a multichannel source fills the ports from this one up
		for (size_t s = 0; s < frames; ++s) {
			const size_t k = s * ch + c;
			float v;
			switch (a.format) {
			case media_raw_audio_format::B_AUDIO_SHORT: v = ((const int16*) buffer->Data ())[k] / 32768.f; break;
			case media_raw_audio_format::B_AUDIO_INT:   v = ((const int32*) buffer->Data ())[k] / 2147483648.f; break;
			default:                                    v = ((const float*) buffer->Data ())[k]; break;
			}
			q.push_back (v);
		}
		if (q.size () > cap) {
			q.erase (q.begin (), q.begin () + (q.size () - cap));
		}
	}
	buffer->Recycle ();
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
	in.in.source = producer;
	in.in.format = format;
	*input = in.in;
	return B_OK;
}

void
MediaKitNode::Disconnected (const media_source& producer, const media_destination& where)
{
	if (where.port == ControlPort () && where.id >= 0 && where.id < _n_in && _ins[where.id].in.source == producer) {
		_ins[where.id].in.source = media_source::null;
		_ins[where.id].in.format = output_format (0);
	}
}

status_t
MediaKitNode::FormatChanged (const media_source& producer, const media_destination& where, int32, const media_format& format)
{
	if (where.port != ControlPort () || where.id < 0 || where.id >= _n_in) {
		return B_MEDIA_BAD_DESTINATION;
	}
	_ins[where.id].in.format = format;
	return B_OK;
}
