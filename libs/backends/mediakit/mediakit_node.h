/*
 * Copyright (C) 2026 Ardour for Renku OS contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef __libbackend_mediakit_node_h__
#define __libbackend_mediakit_node_h__

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <BufferConsumer.h>
#include <BufferProducer.h>
#include <MediaEventLooper.h>

class BBufferGroup;
namespace ArdourZita { class Resampler; }

namespace ARDOUR {

/* One Media Kit node inside Ardour's process: a mono input and a mono output per
 * system port, so Cortex can wire each channel, plus one stereo output carrying
 * ports 1+2 for the system mixer (it centres every mono input on a stereo card), and,
 * with more than two, one that carries all of them, as a multichannel card wants it.
 * The process cycle runs in the node's own thread, once per period, at the
 * performance time of the node's time source. */
class MediaKitNode : public BBufferConsumer, public BBufferProducer, public BMediaEventLooper
{
public:
	/* in[n_in], out[n_out], frames; return false to stop the cycle */
	typedef std::function<bool (float* const*, float* const*, size_t)> Cycle;

	MediaKitNode (const char* name, int n_in, int n_out, float rate, size_t period, Cycle cycle);

	int32_t  n_outputs () const { return _outs.size (); }
	int32_t  stereo_output () const { return _n_out; }
	media_output output (int32_t i) const { return _outs[i].out; }
	media_input  input (int32_t i) const { return _ins[i].in; }
	uint32_t late_count () const { return _late; }
	void set_late_count (uint32_t n) { _late = n; } // from the process callback
	/* from the cycle: export runs batches of cycles, as many as the CPU allows. That
	 * doesn't belong at a real-time priority, and lost time isn't caught up. */
	void set_freewheel (bool);
	std::string stats () const; // buffers sent / failed, peak level sent, for the log
	bigtime_t processing_latency () const;
	/* from the cycle: when it was due, in system_time (); it starts a little later */
	bigtime_t cycle_time () const { return _cycle_time; }
	/* in samples: a cycle's output is played this long after the cycle ran … */
	int64_t playback_latency () const;
	/* … and its input was captured this long before it */
	int64_t capture_latency () const { return _capture_latency; }

	/* BMediaNode */
	BMediaAddOn* AddOn (int32* internal_id) const { return NULL; }

protected:
	virtual ~MediaKitNode ();

	void NodeRegistered ();
	void HandleEvent (const media_timed_event* event, bigtime_t lateness, bool real_time_event = false);
	status_t HandleMessage (int32 message, const void* data, size_t size);

	/* BBufferProducer */
	status_t FormatSuggestionRequested (media_type type, int32 quality, media_format* format);
	status_t FormatProposal (const media_source& output, media_format* format);
	status_t FormatChangeRequested (const media_source&, const media_destination&, media_format*, int32*);
	status_t GetNextOutput (int32* cookie, media_output* output);
	status_t DisposeOutputCookie (int32 cookie) { return B_OK; }
	status_t SetBufferGroup (const media_source& source, BBufferGroup* group);
	status_t GetLatency (bigtime_t* latency);
	status_t PrepareToConnect (const media_source& what, const media_destination& where,
	                           media_format* format, media_source* source, char* name);
	void Connect (status_t error, const media_source& source, const media_destination& destination,
	              const media_format& format, char* name);
	void Disconnect (const media_source& what, const media_destination& where);
	void LateNoticeReceived (const media_source& what, bigtime_t how_much, bigtime_t performance_time);
	void EnableOutput (const media_source& what, bool enabled, int32*);
	void LatencyChanged (const media_source&, const media_destination&, bigtime_t, uint32);

	/* BBufferConsumer */
	status_t AcceptFormat (const media_destination& destination, media_format* format);
	status_t GetNextInput (int32* cookie, media_input* input);
	void DisposeInputCookie (int32 cookie) {}
	void BufferReceived (BBuffer* buffer);
	void ProducerDataStatus (const media_destination&, int32, bigtime_t) {}
	status_t GetLatencyFor (const media_destination&, bigtime_t* latency, media_node_id* timesource);
	status_t Connected (const media_source& producer, const media_destination& where,
	                    const media_format& format, media_input* input);
	void Disconnected (const media_source& producer, const media_destination& where);
	status_t FormatChanged (const media_source&, const media_destination&, int32, const media_format&);

private:
	struct Out {
		media_output  out;
		bool          enabled;
		BBufferGroup* group;
		bool          own_group;
		bigtime_t     downstream_latency;
	};
	struct In {
		media_input in;
		std::shared_ptr<ArdourZita::Resampler> resampler; // when the source has another rate
		bool    anchored; // is a stream running, from ...
		int64_t anchor;   // ... this position,
		int64_t received; // with this many samples received (at its rate)
		int64_t written;  // and written (at ours)
		double  skew;     // correction for a source whose time stamps make no sense
	};

	media_format output_format (int channels) const;
	Out* find_output (const media_source&);
	void update_event_latency ();
	void update_capture_latency ();
	void reset_inputs ();
	void store (int port, int64_t position, const float* data, int stride, size_t n);
	void run_cycle (bigtime_t performance_time);
	void send (Out&, bigtime_t performance_time);

	float  _rate;
	size_t _period;
	Cycle  _cycle;
	int    _n_in;
	int    _n_out;

	std::vector<Out> _outs;
	std::vector<In>  _ins;

	/* Positions are samples since _start_time, in performance time. */
	std::vector<std::vector<float> > _ring;   // per input port, received but not yet processed, by position
	int64_t _read;                            // position the next cycle's input starts at
	std::atomic<int64_t> _capture_latency;
	int     _late_inputs;                     // buffers in a row that came too late
	std::vector<float> _received;             // one buffer, as float
	std::vector<float> _resampled;
	std::vector<std::vector<float> > _inbuf;  // one period per input port
	std::vector<std::vector<float> > _outbuf; // one period per output port
	std::vector<float*> _in_ptr;
	std::vector<float*> _out_ptr;

	bool      _running;
	bigtime_t _start_time;
	bigtime_t _cycle_time;
	int64_t   _frames;
	bool      _freewheel;
	bool      _catching_up;
	uint32_t  _late;
	uint32_t  _sent;
	uint32_t  _send_failed;
	float     _peak;
};

} // namespace ARDOUR

#endif
