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
#include <cstdlib>
#include <cstring>

#include <syslog.h>

#include <Application.h>
#include <Entry.h>
#include <MediaRoster.h>
#include <Roster.h>
#include <TimeSource.h>

#include "mediakit_backend.h"
#include "mediakit_midi.h"
#include "mediakit_node.h"

#include "pbd/compose.h"
#include "pbd/error.h"
#include "pbd/event_loop.h"
#include "pbd/pthread_utils.h"

#include "ardour/port_manager.h"
#include "ardour/session_event.h"

#include "temporal/tempo.h"

#include "pbd/i18n.h"

using namespace ARDOUR;

static std::string s_instance_name;
static const char* const s_device = "System mixer";
static const int max_channels = 64;
static const int max_connections = 128; // of the card's nodes

/* The Media Kit talks to the media server through BApplication messaging: headless
 * tools (ardour9-lua) have none, so make one, without running it. */
static const char* kHeadlessSignature = "application/x-vnd.Ardour-MediaKit";

static BMediaRoster*
roster ()
{
	if (!be_app) {
		new BApplication (kHeadlessSignature);
	}
	return BMediaRoster::Roster ();
}

MediaKitBackend::MediaKitBackend (AudioEngine& e, AudioBackendInfo& info)
	: AudioBackend (e, info)
	, PortEngineSharedImpl (e, s_instance_name)
	, _device (s_device)
	, _samplerate (0)
	, _samples_per_period (1024)
	, _n_in (2)
	, _n_out (2)
	, _systemic_input_latency (0)
	, _systemic_output_latency (0)
	, _running (false)
	, _freewheel (false)
	, _freewheeling (false)
	, _mute (0)
	, _cycle_started (false)
	, _dsp_load (0)
	, _cycle_start_us (0)
	, _processed_samples (0)
	, _reported_late (0)
	, _midi (NULL)
	, _node (NULL)
	, _node_thread (-1)
	, _notify (-1)
	, _latency_due (false)
	, _playback_latency_due (false)
{
	_instance_name = s_instance_name;
}

MediaKitBackend::~MediaKitBackend ()
{
	stop ();
	if (_notify >= 0) {
		delete_sem (_notify);
		pthread_join (_notify_thread, NULL);
	}
}

std::string
MediaKitBackend::name () const
{
	return X_("Media Kit");
}

float
MediaKitBackend::system_rate () const
{
	float rate = 48000;
	BMediaRoster* r = roster ();
	media_node mixer;
	if (r && r->GetAudioMixer (&mixer) == B_OK) {
		media_output out;
		int32 n = 0;
		if (r->GetConnectedOutputsFor (mixer, &out, 1, &n) == B_OK && n == 1 && out.format.u.raw_audio.frame_rate > 0) {
			rate = out.format.u.raw_audio.frame_rate;
		}
		r->ReleaseNode (mixer);
	}
	return rate;
}

float
MediaKitBackend::sample_rate () const
{
	return _samplerate > 0 ? _samplerate : system_rate ();
}

static int
channels_of (media_format const& f)
{
	return f.u.raw_audio.channel_count > 0 ? f.u.raw_audio.channel_count : 1; // a wildcard: we answer with mono
}

static bool in_use (media_input const& i) { return i.source != media_source::null; }
static bool in_use (media_output const& o) { return o.destination != media_destination::null; }

/* A sound card's connections that carry its channels, each channel once, in their order.
 * Renku's multi_audio node first lists its buses ("output 0", "input 0", mostly stereo),
 * then every channel of a bus again by itself ("playback 1", "capture 1"), and a bus in
 * use a second time, free. */
template <typename T> static std::vector<T>
card_buses (T const* all, int32 n)
{
	std::vector<T> buses;
	for (int32 i = 0; i < n; ++i) {
		if (strncmp (all[i].name, "playback ", 9) == 0 || strncmp (all[i].name, "capture ", 8) == 0) {
			continue;
		}
		typename std::vector<T>::iterator b = buses.begin ();
		while (b != buses.end () && strcmp (b->name, all[i].name) != 0) {
			++b;
		}
		if (b == buses.end ()) {
			buses.push_back (all[i]);
		} else if (!in_use (all[i])) {
			*b = all[i];
		}
	}
	std::stable_sort (buses.begin (), buses.end (), [] (T const& a, T const& b) {
		const size_t l = strlen (a.name), m = strlen (b.name); // "input 2" before "input 10"
		return l != m ? l < m : strcmp (a.name, b.name) < 0;
	});
	return buses;
}

/* As many channels as the system's audio input and output have, but always a stereo pair.
 * shortcut: counted when the engine starts; restart it after changing the devices */
void
MediaKitBackend::count_channels ()
{
	_n_in = _n_out = 0;
	BMediaRoster* r = BMediaRoster::Roster ();
	media_node card;
	int32 n = 0;
	if (r->GetAudioInput (&card) == B_OK) {
		media_output outs[max_connections];
		if (r->GetAllOutputsFor (card, outs, max_connections, &n) == B_OK) {
			for (auto const& bus : card_buses (outs, n)) {
				_n_in += channels_of (bus.format);
			}
		}
		r->ReleaseNode (card);
	}
	n = 0;
	if (r->GetAudioOutput (&card) == B_OK) {
		media_input ins[max_connections];
		if (r->GetAllInputsFor (card, ins, max_connections, &n) == B_OK) {
			for (auto const& bus : card_buses (ins, n)) {
				_n_out += channels_of (bus.format);
			}
		}
		r->ReleaseNode (card);
	}
	_n_in = std::min (std::max (_n_in, 2), max_channels);
	_n_out = std::min (std::max (_n_out, 2), max_channels);
}

std::vector<AudioBackend::DeviceStatus>
MediaKitBackend::enumerate_devices () const
{
	std::vector<DeviceStatus> d;
	d.push_back (DeviceStatus (s_device, true));
	return d;
}

std::vector<float>
MediaKitBackend::available_sample_rates (const std::string&) const
{
	/* the system mixer resamples what we send; its own rate comes first */
	std::vector<float> r;
	r.push_back (system_rate ());
	const float common[] = { 44100, 48000, 88200, 96000 };
	for (size_t i = 0; i < sizeof (common) / sizeof (float); ++i) {
		if (common[i] != r[0]) {
			r.push_back (common[i]);
		}
	}
	return r;
}

std::vector<uint32_t>
MediaKitBackend::available_buffer_sizes (const std::string&) const
{
	std::vector<uint32_t> b;
	for (uint32_t s = 128; s <= 4096; s *= 2) {
		b.push_back (s);
	}
	return b;
}

int
MediaKitBackend::set_device_name (const std::string& d)
{
	return d == s_device ? 0 : -1;
}

int
MediaKitBackend::set_sample_rate (float sr)
{
	if (sr <= 0) {
		return -1;
	}
	_samplerate = sr;
	engine.sample_rate_change (sr);
	return 0;
}

int
MediaKitBackend::set_buffer_size (uint32_t bs)
{
	if (bs == 0 || bs > 4096) {
		return -1;
	}
	_samples_per_period = bs;
	engine.buffer_size_change (bs);
	return 0;
}

void
MediaKitBackend::launch_control_app ()
{
	entry_ref ref;
	if (get_ref_for_path ("/boot/system/demos/Cortex", &ref) == B_OK) {
		be_roster->Launch (&ref);
	}
}

/* ---- state ---- */

int
MediaKitBackend::_start (bool)
{
	if (_running) {
		PBD::error << _("MediaKitBackend: already active.") << endmsg;
		return BackendReinitializationError;
	}
	BMediaRoster* r = roster ();
	if (!r) {
		PBD::error << _("MediaKitBackend: the media server is not running.") << endmsg;
		return AudioDeviceOpenError;
	}
	if (_samplerate <= 0) {
		_samplerate = system_rate ();
	}

	clear_ports ();
	count_channels ();
	if (register_system_ports ()) {
		PBD::error << _("MediaKitBackend: failed to register system ports.") << endmsg;
		return PortRegistrationError;
	}
	close_midi (); // of a start that failed
	_midi = new MediaKitMidi (*this);

	engine.sample_rate_change (_samplerate);
	engine.buffer_size_change (_samples_per_period);

	if (engine.reestablish_ports ()) {
		PBD::error << _("MediaKitBackend: Could not re-establish ports.") << endmsg;
		stop ();
		return PortReconnectError;
	}
	engine.reconnect_ports ();
	_port_change_flag.store (0);

	/* name the node after the app that runs the engine (PowerDAW), else the program */
	std::string node_name = _instance_name.empty () ? std::string (PROGRAM_NAME) : string_compose ("%1 (%2)", PROGRAM_NAME, _instance_name);
	app_info ai;
	if (be_app && be_app->GetAppInfo (&ai) == B_OK && strcmp (ai.signature, kHeadlessSignature) != 0) {
		node_name = ai.ref.name; // the instance name is always "ardour" here: leave it out
	}
	_node = new MediaKitNode (node_name.c_str (), _n_in, _n_out, _samplerate, _samples_per_period,
	                          std::bind (&MediaKitBackend::cycle, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3));
	if (r->RegisterNode (_node) != B_OK) {
		PBD::error << _("MediaKitBackend: cannot register the media node.") << endmsg;
		_node->Release ();
		_node = NULL;
		return AudioDeviceOpenError;
	}
	_media_node = _node->Node ();

	media_node ts;
	if (r->GetTimeSource (&ts) == B_OK) {
		r->SetTimeSourceFor (_media_node.node, ts.node);
		r->ReleaseNode (ts);
	}

	connect_to_system ();
	/* to the system log, for powerdaw-diagnose: started from Tracker, stderr goes nowhere */
	syslog (LOG_INFO, "PowerDAW audio: started node %d at %.0f Hz, %zu frames, %d in, %d out, %zu links to the system", (int) _media_node.node, _samplerate, _samples_per_period, _n_in, _n_out, _links.size ());

	if (_notify < 0) {
		_notify = create_sem (0, "mediakit notify");
		if (pthread_create (&_notify_thread, NULL, [] (void* self) -> void* { static_cast<MediaKitBackend*> (self)->notify_loop (); return NULL; }, this) != 0) {
			delete_sem (_notify);
			_notify = -1;
			stop ();
			return ProcessThreadStartError;
		}
	}

	_cycle_started = false;
	_processed_samples = 0;
	_reported_late = 0;
	_reported_latency[0] = _reported_latency[1] = 0;
	_running = true;

	BTimeSource* clock = r->MakeTimeSourceFor (_media_node);
	bigtime_t latency = 0;
	r->GetLatencyFor (_media_node, &latency);
	status_t err = clock ? r->StartNode (_media_node, clock->Now () + latency) : B_ERROR;
	if (clock) {
		clock->Release ();
	}
	if (err != B_OK) {
		PBD::error << _("MediaKitBackend: cannot start the media node.") << endmsg;
		stop ();
		return ProcessThreadStartError;
	}

	/* the clock is the sound card's: it runs once the mixer has started the card */
	for (int timeout = 5000; !_cycle_started && timeout > 0; --timeout) {
		snooze (1000);
	}
	if (!_cycle_started) {
		PBD::error << _("MediaKitBackend: the media node's clock did not start.") << endmsg;
		stop ();
		return ProcessThreadStartError;
	}
	return NoError;
}

int
MediaKitBackend::connect_to_system ()
{
	BMediaRoster* r = BMediaRoster::Roster ();
	media_output out_res;
	media_input  in_res;

	media_node mixer;
	if (r->GetAudioMixer (&mixer) == B_OK) {
		media_input in;
		int32 n = 0;
		media_output o = _node->output (_node->stereo_output ());
		media_format f = o.format;
		if (r->GetFreeInputsFor (mixer, &in, 1, &n, B_MEDIA_RAW_AUDIO) == B_OK && n == 1
		    && r->Connect (o.source, in.destination, &f, &out_res, &in_res) == B_OK) {
			Link l = { _media_node.node, out_res.source, mixer.node, in_res.destination };
			_links.push_back (l);
		} else {
			PBD::warning << _("MediaKitBackend: cannot connect to the system mixer.") << endmsg;
		}
		r->ReleaseNode (mixer);
	}

	media_node card;
	if (r->GetAudioInput (&card) == B_OK) {
		/* each bus of the card goes to the ports after those of the one before it */
		media_output outs[max_connections];
		int32 n = 0;
		int   next = 0;
		r->GetAllOutputsFor (card, outs, max_connections, &n);
		for (auto const& bus : card_buses (outs, n)) {
			const int port = next;
			next += channels_of (bus.format);
			if (in_use (bus) || port >= _n_in) {
				continue; // another program has it
			}
			media_input in = _node->input (port);
			media_format f = bus.format;
			if (r->Connect (bus.source, in.destination, &f, &out_res, &in_res) == B_OK) {
				Link l = { card.node, out_res.source, _media_node.node, in_res.destination };
				_links.push_back (l);
			} else {
				PBD::warning << string_compose (_("MediaKitBackend: cannot connect the audio input (%1 Hz) at %2 Hz."),
				                                f.u.raw_audio.frame_rate, _samplerate) << endmsg;
			}
		}
		r->ReleaseNode (card);
	}
	return 0;
}

int
MediaKitBackend::stop ()
{
	if (!_node) {
		_running = false;
		close_midi ();
		return 0;
	}
	_running = false;
	BMediaRoster* r = BMediaRoster::Roster ();
	r->StopNode (_media_node, 0, true);
	syslog (LOG_INFO, "PowerDAW audio: stopped after %s", _node->stats ().c_str ());
	snooze (2 * 1e6 * _samples_per_period / _samplerate); // let a cycle in progress finish

	for (std::vector<Link>::const_iterator l = _links.begin (); l != _links.end (); ++l) {
		r->Disconnect (l->src_node, l->src, l->dst_node, l->dst);
	}
	_links.clear ();
	/* what others connected: such a source would lose the buffers on their way to us */
	for (int i = 0; i < _n_in; ++i) {
		const media_input in = _node->input (i);
		if (in_use (in)) {
			r->Disconnect (r->NodeIDFor (in.source.port), in.source, _media_node.node, in.destination);
		}
	}

	/* drop our reference here, not through the roster: that release reaches the node in its own thread, and the node then waits for itself to quit */
	_node->Release ();
	_node = NULL;
	_node_thread = -1;
	close_midi ();
	unregister_ports ();
	return 0;
}

void
MediaKitBackend::close_midi ()
{
	if (_midi) {
		_midi->close ();
		_midi = NULL;
	}
}

int
MediaKitBackend::freewheel (bool onoff)
{
	_freewheeling = onoff; // cycle () picks it up, in the node's thread
	return 0;
}

size_t
MediaKitBackend::raw_buffer_size (DataType t)
{
	switch (t) {
	case DataType::AUDIO:
		return _samples_per_period * sizeof (Sample);
	case DataType::MIDI:
		return 8192;
	}
	return 0;
}

samplepos_t
MediaKitBackend::sample_time ()
{
	return _processed_samples + samples_since_cycle_start ();
}

samplepos_t
MediaKitBackend::sample_time_at_cycle_start ()
{
	return _processed_samples;
}

pframes_t
MediaKitBackend::samples_since_cycle_start ()
{
	if (!_running || _cycle_start_us == 0) {
		return 0;
	}
	const int64_t dt = system_time () - _cycle_start_us;
	return std::min ((int64_t) _samples_per_period, std::max ((int64_t) 0, (int64_t) (dt * _samplerate / 1e6)));
}

/* ---- process threads ---- */

void*
MediaKitBackend::process_thread (void* arg)
{
	ThreadData* td = reinterpret_cast<ThreadData*> (arg);
	std::function<void ()> f = td->f;
	delete td;
	f ();
	return 0;
}

int
MediaKitBackend::create_process_thread (std::function<void()> func)
{
	pthread_t   thread_id;
	ThreadData* td = new ThreadData (this, func);

	if (pbd_realtime_pthread_create ("MediaKit Proc", PBD_SCHED_FIFO, PBD_RT_PRI_PROC, PBD_RT_STACKSIZE_PROC, &thread_id, process_thread, td)
	    && pbd_pthread_create (PBD_RT_STACKSIZE_PROC, &thread_id, process_thread, td)) {
		PBD::error << _("AudioEngine: cannot create process thread.") << endmsg;
		delete td;
		return -1;
	}
	_threads.push_back (thread_id);
	return 0;
}

int
MediaKitBackend::join_process_threads ()
{
	int rv = 0;
	for (std::vector<pthread_t>::const_iterator i = _threads.begin (); i != _threads.end (); ++i) {
		void* status;
		if (pthread_join (*i, &status)) {
			PBD::error << _("AudioEngine: cannot terminate process thread.") << endmsg;
			rv -= 1;
		}
	}
	_threads.clear ();
	return rv;
}

bool
MediaKitBackend::in_process_thread ()
{
	if (find_thread (NULL) == _node_thread) {
		return true;
	}
	for (std::vector<pthread_t>::const_iterator i = _threads.begin (); i != _threads.end (); ++i) {
		if (pthread_equal (*i, pthread_self ()) != 0) {
			return true;
		}
	}
	return false;
}

/* ---- ports ---- */

int
MediaKitBackend::register_system_ports ()
{
	LatencyRange lr;
	lr.min = lr.max = _systemic_input_latency;
	for (int i = 1; i <= _n_in; ++i) {
		char tmp[64];
		snprintf (tmp, sizeof (tmp), "system:capture_%d", i);
		BackendPortPtr p = add_port (std::string (tmp), DataType::AUDIO, static_cast<PortFlags> (IsOutput | IsPhysical | IsTerminal));
		if (!p) return -1;
		set_latency_range (p, false, lr);
		_system_inputs.push_back (p);
	}

	lr.min = lr.max = _systemic_output_latency;
	for (int i = 1; i <= _n_out; ++i) {
		char tmp[64];
		snprintf (tmp, sizeof (tmp), "system:playback_%d", i);
		BackendPortPtr p = add_port (std::string (tmp), DataType::AUDIO, static_cast<PortFlags> (IsInput | IsPhysical | IsTerminal));
		if (!p) return -1;
		set_latency_range (p, true, lr);
		_system_outputs.push_back (p);
	}
	return 0;
}

BackendPort*
MediaKitBackend::port_factory (std::string const& name, ARDOUR::DataType type, ARDOUR::PortFlags flags)
{
	switch (type) {
	case DataType::AUDIO:
		return new MediaKitAudioPort (*this, name, flags);
	case DataType::MIDI:
		return new MediaKitMidiPort (*this, name, flags);
	default:
		PBD::error << string_compose (_("%1::register_port: Invalid Data Type."), _instance_name) << endmsg;
		return 0;
	}
}

void
MediaKitBackend::set_latency_range (PortEngine::PortHandle port_handle, bool for_playback, LatencyRange latency_range)
{
	BackendPortPtr port = std::dynamic_pointer_cast<BackendPort> (port_handle);
	if (!valid_port (port)) {
		return;
	}
	port->set_latency_range (latency_range, for_playback);
}

LatencyRange
MediaKitBackend::get_latency_range (PortEngine::PortHandle port_handle, bool for_playback)
{
	LatencyRange r;
	r.min = r.max = 0;
	BackendPortPtr port = std::dynamic_pointer_cast<BackendPort> (port_handle);
	if (!valid_port (port)) {
		return r;
	}
	r = port->latency_range (for_playback);
	if (port->is_physical () && port->is_terminal ()) {
		if (port->is_input () && for_playback) {
			const uint32_t l = _node ? _node->playback_latency () : _samples_per_period;
			r.min += l;
			r.max += l;
		}
		if (port->is_output () && !for_playback) {
			/* a cycle gets the MIDI events of the period before it, whatever the audio inputs do */
			const uint32_t l = _node && port->type () == DataType::AUDIO ? _node->capture_latency () : _samples_per_period;
			r.min += l;
			r.max += l;
		}
	}
	return r;
}

void*
MediaKitBackend::get_buffer (PortEngine::PortHandle port_handle, pframes_t nframes)
{
	BackendPortPtr port = std::dynamic_pointer_cast<BackendPort> (port_handle);
	/* not necessarily registered any more: silence_outputs () runs without the
	 * process lock while another thread removes a track. The handle keeps it alive */
	assert (port);
	return port->get_buffer (nframes);
}

/* ---- the process cycle, in the node's thread ---- */

bool
MediaKitBackend::cycle (float* const* in, float* const* out, size_t n)
{
	if (!_running) {
		return false;
	}
	if (!_cycle_started) {
		_node_thread = find_thread (NULL);
		AudioEngine::thread_init_callback (this);
		manager.registration_callback ();
		manager.graph_order_callback ();
		_cycle_started = true;
	}
	const int64_t t0 = system_time ();
	_cycle_start_us = t0;

	if (_freewheeling != _freewheel) {
		_freewheel = _freewheeling;
		engine.freewheel_callback (_freewheel);
		_node->set_freewheel (_freewheel);
		_mute = _samplerate / 10;
	}

	if (_freewheel) {
		return freewheel_cycles (out, n, t0);
	}

	for (size_t i = 0; i < _system_inputs.size (); ++i) {
		memcpy (std::dynamic_pointer_cast<MediaKitAudioPort> (_system_inputs[i])->buffer (), in[i], n * sizeof (float));
	}

	_midi->read_inputs (t0, _samplerate, n, _freewheel);
	if (engine.process_callback (n)) {
		return false;
	}
	_midi->write_outputs ((bigtime_t) (1e6 * _node->playback_latency () / _samplerate), _samplerate, n, _freewheel);
	_processed_samples += n;

	/* An export that was cancelled leaves the transport rolling until the session handles
	 * the stop, and its last samples in the ports' resamplers: don't play that piece. */
	const bool mute = _mute > 0;
	if (mute) {
		_mute -= n;
	}
	for (size_t i = 0; i < (size_t) _n_out; ++i) {
		if (!mute && i < _system_outputs.size ()) {
			memcpy (out[i], _system_outputs[i]->get_buffer (n), n * sizeof (float));
		} else {
			memset (out[i], 0, n * sizeof (float));
		}
	}

	const uint32_t late = _node->late_count ();
	if (late != _reported_late) {
		_reported_late = late;
		engine.Xrun ();
	}

	_dsp_load_calc.set_max_time (_samplerate, n);
	_dsp_load_calc.set_start_timestamp_us (t0);
	_dsp_load_calc.set_stop_timestamp_us (system_time ());
	_dsp_load = _dsp_load_calc.get_dsp_load_unbound ();

	port_changes ();
	return true;
}

/* Export: run engine cycles for one period of real time, then return to the node,
 * which sends silence and serves its messages before the next batch. */
bool
MediaKitBackend::freewheel_cycles (float* const* out, size_t n, int64_t t0)
{
	const int64_t until = t0 + (int64_t) (1e6 * n / _samplerate);
	for (size_t i = 0; i < _system_inputs.size (); ++i) {
		memset (std::dynamic_pointer_cast<MediaKitAudioPort> (_system_inputs[i])->buffer (), 0, n * sizeof (float));
	}
	do {
		_cycle_start_us = system_time ();
		_midi->read_inputs (_cycle_start_us, _samplerate, n, true); // clears the input ports
		if (engine.process_callback (n)) {
			return false;
		}
		_processed_samples += n;
		port_changes ();
	} while (_running && _freewheeling && system_time () < until);

	for (size_t i = 0; i < (size_t) _n_out; ++i) {
		memset (out[i], 0, n * sizeof (float));
	}
	/* a cycle can take longer than a period (it waits for the disk): that's no xrun here */
	_node->set_late_count (_reported_late);
	_dsp_load = 1.0f;
	return true;
}

void
MediaKitBackend::notify_loop ()
{
	pthread_set_name ("mediakit notify");
	SessionEvent::create_per_thread_pool ("mediakit notify", 512);
	PBD::notify_event_loops_about_thread_creation (pthread_self (), "mediakit notify", 4096);

	while (acquire_sem (_notify) == B_OK) {
		if (!_running) {
			continue;
		}
		Temporal::TempoMap::fetch ();
		int canderef (1);
		if (_port_change_flag.compare_exchange_strong (canderef, 0)) {
			manager.registration_callback ();
			_latency_due = true;
		}
		std::vector<PortConnectData*> queue;
		pthread_mutex_lock (&_port_callback_mutex);
		queue.swap (_port_connection_queue);
		pthread_mutex_unlock (&_port_callback_mutex);
		if (!queue.empty ()) {
			for (PortConnectData* c : queue) {
				manager.connect_callback (c->a, c->b, c->c);
				delete c;
			}
			manager.graph_order_callback ();
			_latency_due = true;
		}
	}
}

/* in the node's thread, after a cycle */
void
MediaKitBackend::port_changes ()
{
	bool changed = _port_change_flag.load ();
	if (!pthread_mutex_trylock (&_port_callback_mutex)) {
		changed = changed || !_port_connection_queue.empty ();
		pthread_mutex_unlock (&_port_callback_mutex);
	}
	int32 waiting = 0;
	if (changed && get_sem_count (_notify, &waiting) == B_OK && waiting <= 0) {
		release_sem_etc (_notify, 1, B_DO_NOT_RESCHEDULE);
	}
	/* the node's own latencies change when something is connected to it, in Cortex too */
	const int64_t latency[2] = { _node->playback_latency (), _node->capture_latency () };
	const bool latency_changed = latency[0] != _reported_latency[0] || latency[1] != _reported_latency[1];
	if (latency_changed) {
		_reported_latency[0] = latency[0];
		_reported_latency[1] = latency[1];
	}
	/* one direction in each cycle: with many tracks both can take too long for one */
	if (_latency_due.exchange (false) || latency_changed) {
		update_system_port_latencies ();
		_playback_latency_due = true;
		engine.latency_callback (false);
	} else if (_playback_latency_due) {
		_playback_latency_due = false;
		engine.latency_callback (true);
	}
}

/* ---- port ---- */

MediaKitAudioPort::MediaKitAudioPort (MediaKitBackend& b, const std::string& name, PortFlags flags)
	: BackendPort (b, name, flags)
{
	memset (_buffer, 0, sizeof (_buffer));
}

MediaKitAudioPort::~MediaKitAudioPort () {}

void*
MediaKitAudioPort::get_buffer (pframes_t n_samples)
{
	if (is_input ()) {
		std::set<BackendPortPtr>::const_iterator it = get_connections ().begin ();
		if (it == get_connections ().end ()) {
			memset (_buffer, 0, n_samples * sizeof (Sample));
		} else {
			std::shared_ptr<const MediaKitAudioPort> source = std::dynamic_pointer_cast<const MediaKitAudioPort> (*it);
			memcpy (_buffer, source->const_buffer (), n_samples * sizeof (Sample));
			while (++it != get_connections ().end ()) {
				source = std::dynamic_pointer_cast<const MediaKitAudioPort> (*it);
				const Sample* src = source->const_buffer ();
				for (uint32_t s = 0; s < n_samples; ++s) {
					_buffer[s] += src[s];
				}
			}
		}
	}
	return _buffer;
}

int
MediaKitBackend::midi_event_get (pframes_t& timestamp, size_t& size, uint8_t const** buf, void* port_buffer, uint32_t event_index)
{
	MediaKitMidiBuffer const& b = *static_cast<MediaKitMidiBuffer*> (port_buffer);
	if (event_index >= b.size ()) {
		return -1;
	}
	timestamp = b[event_index].timestamp ();
	size = b[event_index].size ();
	*buf = b[event_index].data ();
	return 0;
}

int
MediaKitBackend::midi_event_put (void* port_buffer, pframes_t timestamp, const uint8_t* buffer, size_t size)
{
	static_cast<MediaKitMidiBuffer*> (port_buffer)->push_back (MediaKitMidiEvent (timestamp, buffer, size));
	return 0;
}

MediaKitMidiPort::MediaKitMidiPort (MediaKitBackend& b, const std::string& name, PortFlags flags)
	: BackendPort (b, name, flags)
{
	_buffer.reserve (256);
}

static bool
earlier (MediaKitMidiEvent const& a, MediaKitMidiEvent const& b)
{
	return a.timestamp () < b.timestamp ();
}

void*
MediaKitMidiPort::get_buffer (pframes_t)
{
	if (is_input ()) {
		_buffer.clear ();
		for (std::set<BackendPortPtr>::const_iterator i = get_connections ().begin (); i != get_connections ().end (); ++i) {
			MediaKitMidiBuffer const* src = std::dynamic_pointer_cast<MediaKitMidiPort> (*i)->const_buffer ();
			_buffer.insert (_buffer.end (), src->begin (), src->end ());
		}
		std::stable_sort (_buffer.begin (), _buffer.end (), earlier);
	}
	return &_buffer;
}

/* ---- descriptor ---- */

static std::shared_ptr<MediaKitBackend> _instance;

static std::shared_ptr<AudioBackend> backend_factory (AudioEngine& e);
static int  instantiate (const std::string& arg1, const std::string&) { s_instance_name = arg1; return 0; }
static int  deinstantiate () { _instance.reset (); return 0; }
static bool already_configured () { return false; }
static bool available () { return true; }

static ARDOUR::AudioBackendInfo _descriptor = {
	"Media Kit",
	instantiate,
	deinstantiate,
	backend_factory,
	already_configured,
	available
};

static std::shared_ptr<AudioBackend>
backend_factory (AudioEngine& e)
{
	if (!_instance) {
		_instance.reset (new MediaKitBackend (e, _descriptor));
	}
	return _instance;
}

extern "C" ARDOURBACKEND_API ARDOUR::AudioBackendInfo* descriptor ()
{
	return &_descriptor;
}
