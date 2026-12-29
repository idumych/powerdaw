/*
 * Copyright (C) 2026 Ardour for Renku OS contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef __libbackend_mediakit_backend_h__
#define __libbackend_mediakit_backend_h__

#include <atomic>
#include <string>
#include <vector>

#include <pthread.h>

#include <OS.h>
#include <MediaNode.h>

#include "ardour/audio_backend.h"
#include "ardour/dsp_load_calculator.h"
#include "ardour/port_engine_shared.h"
#include "ardour/types.h"

namespace ARDOUR {

class MediaKitBackend;
class MediaKitMidi;
class MediaKitNode;

class MediaKitAudioPort : public BackendPort
{
public:
	MediaKitAudioPort (MediaKitBackend& b, const std::string&, PortFlags);
	~MediaKitAudioPort ();

	DataType type () const { return DataType::AUDIO; }
	Sample* buffer () { return _buffer; }
	const Sample* const_buffer () const { return _buffer; }
	void* get_buffer (pframes_t nframes);

private:
	Sample _buffer[8192];
};

/* the engine's own MIDI ports, and those that MediaKitMidi connects to the Midi Kit */
struct MediaKitMidiEvent : public BackendMIDIEvent {
	MediaKitMidiEvent (pframes_t t, const uint8_t* d, size_t n) : _timestamp (t), _data (d, d + n) {}
	size_t size () const { return _data.size (); }
	pframes_t timestamp () const { return _timestamp; }
	const uint8_t* data () const { return &_data[0]; }
	pframes_t _timestamp;
	std::vector<uint8_t> _data;
};
typedef std::vector<MediaKitMidiEvent> MediaKitMidiBuffer;

class MediaKitMidiPort : public BackendPort
{
public:
	MediaKitMidiPort (MediaKitBackend& b, const std::string&, PortFlags);
	DataType type () const { return DataType::MIDI; }
	const MediaKitMidiBuffer* const_buffer () const { return &_buffer; }
	void* get_buffer (pframes_t nframes);

private:
	MediaKitMidiBuffer _buffer;
};

class MediaKitBackend : public AudioBackend, public PortEngineSharedImpl
{
public:
	MediaKitBackend (AudioEngine& e, AudioBackendInfo& info);
	~MediaKitBackend ();

	bool is_running () const { return _running; }

	/* AUDIOBACKEND API */
	std::string name () const;
	bool is_realtime () const { return true; }

	std::vector<DeviceStatus> enumerate_devices () const;
	std::vector<float> available_sample_rates (const std::string& device) const;
	std::vector<uint32_t> available_buffer_sizes (const std::string& device) const;
	bool can_change_sample_rate_when_running () const { return false; }
	bool can_change_buffer_size_when_running () const { return false; }
	bool can_measure_systemic_latency () const { return false; }

	int set_device_name (const std::string&);
	int set_sample_rate (float);
	int set_buffer_size (uint32_t);
	int set_interleaved (bool yn) { return yn ? -1 : 0; }
	int set_systemic_input_latency (uint32_t l) { _systemic_input_latency = l; return 0; }
	int set_systemic_output_latency (uint32_t l) { _systemic_output_latency = l; return 0; }
	int set_systemic_midi_input_latency (std::string const, uint32_t) { return 0; }
	int set_systemic_midi_output_latency (std::string const, uint32_t) { return 0; }
	int reset_device () { return 0; }

	std::string device_name () const { return _device; }
	float       sample_rate () const;
	uint32_t    buffer_size () const { return _samples_per_period; }
	bool        interleaved () const { return false; }
	uint32_t    systemic_input_latency () const { return _systemic_input_latency; }
	uint32_t    systemic_output_latency () const { return _systemic_output_latency; }
	uint32_t    systemic_midi_input_latency (std::string const) const { return 0; }
	uint32_t    systemic_midi_output_latency (std::string const) const { return 0; }

	std::string control_app_name () const { return "Cortex"; }
	void launch_control_app ();

	/* MIDI: every published endpoint, always (see MediaKitMidi) */
	std::vector<std::string> enumerate_midi_options () const { return std::vector<std::string> (1, "Midi Kit"); }
	int set_midi_option (const std::string&) { return 0; }
	std::string midi_option () const { return "Midi Kit"; }
	std::vector<DeviceStatus> enumerate_midi_devices () const { return std::vector<DeviceStatus> (); }
	int set_midi_device_enabled (std::string const, bool) { return 0; }
	bool midi_device_enabled (std::string const) const { return false; }
	bool can_set_systemic_midi_latencies () const { return false; }

protected:
	int _start (bool for_latency_measurement);

public:
	int stop ();
	int freewheel (bool);
	float dsp_load () const { return 100.f * _dsp_load; }
	size_t raw_buffer_size (DataType t);

	samplepos_t sample_time ();
	samplepos_t sample_time_at_cycle_start ();
	pframes_t samples_since_cycle_start ();

	int create_process_thread (std::function<void()> func);
	int join_process_threads ();
	bool in_process_thread ();
	uint32_t process_thread_count () { return _threads.size (); }

	void update_latencies () { port_connect_add_remove_callback (); }

	/* PORTENGINE API */
	void* private_handle () const { return NULL; }
	const std::string& my_name () const { return _instance_name; }

	bool        port_is_physical (PortEngine::PortHandle ph) const { return PortEngineSharedImpl::port_is_physical (ph); }
	void        get_physical_outputs (DataType type, std::vector<std::string>& results) { PortEngineSharedImpl::get_physical_outputs (type, results); }
	void        get_physical_inputs (DataType type, std::vector<std::string>& results) { PortEngineSharedImpl::get_physical_inputs (type, results); }
	ChanCount   n_physical_outputs () const { return PortEngineSharedImpl::n_physical_outputs (); }
	ChanCount   n_physical_inputs () const { return PortEngineSharedImpl::n_physical_inputs (); }
	uint32_t    port_name_size () const { return PortEngineSharedImpl::port_name_size (); }
	int         set_port_name (PortEngine::PortHandle ph, const std::string& name) { return PortEngineSharedImpl::set_port_name (ph, name); }
	std::string get_port_name (PortEngine::PortHandle ph) const { return PortEngineSharedImpl::get_port_name (ph); }
	PortFlags   get_port_flags (PortEngine::PortHandle ph) const { return PortEngineSharedImpl::get_port_flags (ph); }
	PortEngine::PortPtr get_port_by_name (std::string const& name) const { return PortEngineSharedImpl::get_port_by_name (name); }
	int         get_port_property (PortEngine::PortHandle ph, const std::string& key, std::string& value, std::string& type) const { return PortEngineSharedImpl::get_port_property (ph, key, value, type); }
	int         set_port_property (PortEngine::PortHandle ph, const std::string& key, const std::string& value, const std::string& type) { return PortEngineSharedImpl::set_port_property (ph, key, value, type); }
	int         get_ports (const std::string& port_name_pattern, DataType type, PortFlags flags, std::vector<std::string>& results) const { return PortEngineSharedImpl::get_ports (port_name_pattern, type, flags, results); }
	DataType    port_data_type (PortEngine::PortHandle ph) const { return PortEngineSharedImpl::port_data_type (ph); }
	PortEngine::PortPtr register_port (const std::string& shortname, ARDOUR::DataType type, ARDOUR::PortFlags flags) { return PortEngineSharedImpl::register_port (shortname, type, flags); }
	void        unregister_port (PortHandle ph) { if (!_running) return; PortEngineSharedImpl::unregister_port (ph); }
	int         connect (const std::string& src, const std::string& dst) { return PortEngineSharedImpl::connect (src, dst); }
	int         disconnect (const std::string& src, const std::string& dst) { return PortEngineSharedImpl::disconnect (src, dst); }
	int         connect (PortEngine::PortHandle ph, const std::string& other) { return PortEngineSharedImpl::connect (ph, other); }
	int         disconnect (PortEngine::PortHandle ph, const std::string& other) { return PortEngineSharedImpl::disconnect (ph, other); }
	int         disconnect_all (PortEngine::PortHandle ph) { return PortEngineSharedImpl::disconnect_all (ph); }
	bool        connected (PortEngine::PortHandle ph, bool process_callback_safe) { return PortEngineSharedImpl::connected (ph, process_callback_safe); }
	bool        connected_to (PortEngine::PortHandle ph, const std::string& other, bool process_callback_safe) { return PortEngineSharedImpl::connected_to (ph, other, process_callback_safe); }
	bool        physically_connected (PortEngine::PortHandle ph, bool process_callback_safe) { return PortEngineSharedImpl::physically_connected (ph, process_callback_safe); }
	int         get_connections (PortEngine::PortHandle ph, std::vector<std::string>& results, bool process_callback_safe) { return PortEngineSharedImpl::get_connections (ph, results, process_callback_safe); }

	int midi_event_get (pframes_t& timestamp, size_t& size, uint8_t const** buf, void* port_buffer, uint32_t event_index);
	int midi_event_put (void* port_buffer, pframes_t timestamp, const uint8_t* buffer, size_t size);
	uint32_t get_midi_event_count (void* port_buffer) { return static_cast<MediaKitMidiBuffer*> (port_buffer)->size (); }
	void     midi_clear (void* port_buffer) { static_cast<MediaKitMidiBuffer*> (port_buffer)->clear (); }

	bool can_monitor_input () const { return false; }
	int  request_input_monitoring (PortHandle, bool) { return -1; }
	int  ensure_input_monitoring (PortHandle, bool) { return -1; }
	bool monitoring_input (PortHandle) { return false; }

	void         set_latency_range (PortHandle, bool for_playback, LatencyRange);
	LatencyRange get_latency_range (PortHandle, bool for_playback);

	void* get_buffer (PortHandle, pframes_t);

	/* called by the node, in its thread, once per period */
	bool cycle (float* const* in, float* const* out, size_t n);

private:
	bool freewheel_cycles (float* const* out, size_t n, int64_t t0);
	void port_changes ();
	void notify_loop ();
	void count_channels ();
	int  register_system_ports ();
	BackendPort* port_factory (std::string const& name, ARDOUR::DataType type, ARDOUR::PortFlags);
	int  connect_to_system ();
	void close_midi ();
	float system_rate () const;

	std::string _device;
	float    _samplerate;
	size_t   _samples_per_period;
	int      _n_in;  // audio channels, from the system's input and output
	int      _n_out;
	uint32_t _systemic_input_latency;
	uint32_t _systemic_output_latency;

	std::atomic<bool> _running;
	bool  _freewheel;                // what the engine was told, in the node's thread
	std::atomic<bool> _freewheeling; // what was asked for
	samplecnt_t _mute;               // samples left to silence after freewheeling
	bool  _cycle_started;
	float _dsp_load;
	DSPLoadCalculator _dsp_load_calc;
	int64_t _cycle_start_us;
	samplecnt_t _processed_samples;
	uint32_t _reported_late;
	int64_t  _reported_latency[2]; // playback, capture

	friend class MediaKitMidi; // adds and removes its ports
	MediaKitMidi* _midi;
	MediaKitNode* _node;
	media_node    _media_node;
	struct Link {
		media_node_id     src_node;
		media_source      src;
		media_node_id     dst_node;
		media_destination dst;
	};
	std::vector<Link> _links; // what connect_to_system () made, undone in stop ()

	thread_id _node_thread;
	std::vector<pthread_t> _threads;
	struct ThreadData {
		MediaKitBackend* engine;
		std::function<void ()> f;
		ThreadData (MediaKitBackend* e, std::function<void ()> fp) : engine (e), f (fp) {}
	};
	static void* process_thread (void*);

	/* tells the engine about new ports and connections: sorting the tracks anew can take
	 * longer than a period */
	pthread_t         _notify_thread;
	sem_id            _notify; // -1 before the first start; deleted, the thread ends
	std::atomic<bool> _latency_due;
	bool              _playback_latency_due; // in the node's thread
};

} // namespace ARDOUR

#endif
