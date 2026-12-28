/*
 * Copyright (C) 2026 Ardour for Renku OS contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <string>

#include <MidiConsumer.h>
#include <MidiProducer.h>
#include <MidiRoster.h>

#include "mediakit_backend.h"
#include "mediakit_midi.h"

#include "pbd/ringbuffer.h"

using namespace ARDOUR;

namespace {

struct Event {
	bigtime_t            time;
	std::vector<uint8_t> data;
};

bool
earlier (Event const& a, Event const& b)
{
	return a.time < b.time;
}

/* events between the Midi Kit's threads and the process thread: one writer, one reader */
class EventQueue
{
public:
	EventQueue () : _ring (65536) {}

	bool write (bigtime_t time, const uint8_t* data, uint32_t size)
	{
		if (_ring.write_space () < sizeof (time) + sizeof (size) + size) {
			return false;
		}
		/* in one go: the reader must not see half an event */
		std::vector<uint8_t> e (sizeof (time) + sizeof (size) + size);
		memcpy (&e[0], &time, sizeof (time));
		memcpy (&e[sizeof (time)], &size, sizeof (size));
		memcpy (&e[sizeof (time) + sizeof (size)], data, size);
		_ring.write (&e[0], e.size ());
		return true;
	}

	bool read (Event& e)
	{
		uint32_t size;
		if (_ring.read_space () < sizeof (e.time) + sizeof (size)) {
			return false;
		}
		_ring.read ((uint8_t*) &e.time, sizeof (e.time));
		_ring.read ((uint8_t*) &size, sizeof (size));
		e.data.resize (size);
		_ring.read (&e.data[0], size);
		return true;
	}

private:
	PBD::RingBuffer<uint8_t> _ring;
};

/* our end of a connection from a published producer; its thread calls Data () */
class Receiver : public BMidiLocalConsumer
{
public:
	Receiver (const char* name) : BMidiLocalConsumer (name) {}

	void Data (uchar* data, size_t length, bool atomic, bigtime_t time)
	{
		/* shortcut: whole messages only, which is all that midi_server and the Spray
		 * functions but SprayData () send; parse the bytes if a producer sends raw ones.
		 * 0xff with data is the Midi Kit's tempo change, not a MIDI message. */
		if (!atomic || length == 0 || data[0] < 0x80 || (data[0] == 0xff && length > 1)) {
			return;
		}
		events.write (time > 0 ? time : system_time (), data, length);
	}

	EventQueue events;
};

} // namespace

struct MediaKitMidi::Input {
	int32              id; // of the published producer
	Receiver*          receiver;
	BackendPortPtr     port;
	std::vector<Event> pending; // for the process thread: due after the current cycle

	Input (BMidiProducer* producer)
		: id (producer->ID ())
		, receiver (new Receiver (producer->Name ()))
	{
		producer->Connect (receiver);
	}

	/* the roster disconnects what is released */
	~Input () { receiver->Release (); }
};

struct MediaKitMidi::Output {
	int32               id; // of the published consumer
	BMidiLocalProducer* sender;
	BackendPortPtr      port;
	EventQueue          events;
	sem_id              wake;
	thread_id           thread;

	Output (BMidiConsumer* consumer)
		: id (consumer->ID ())
		, sender (new BMidiLocalProducer (consumer->Name ()))
		, wake (create_sem (0, "MIDI output"))
	{
		sender->Connect (consumer);
		thread = spawn_thread (send_loop, "MIDI output", B_REAL_TIME_PRIORITY, this);
		resume_thread (thread);
	}

	~Output ()
	{
		delete_sem (wake);
		status_t rv;
		wait_for_thread (thread, &rv);
		sender->Release ();
	}

	/* A thread per output, because sending waits while the consumer's port is full:
	 * consumers hold events until their time. They get them ahead of time, with it. */
	static int32 send_loop (void* arg)
	{
		Output* self = static_cast<Output*> (arg);
		Event   e;
		while (acquire_sem (self->wake) == B_OK) {
			while (self->events.read (e)) {
				self->sender->SprayData (&e.data[0], e.data.size (), true, e.time);
			}
		}
		return 0;
	}
};

MediaKitMidi::MediaKitMidi (MediaKitBackend& b)
	: BLooper ("MIDI roster watcher")
	, _backend (b)
	, _endpoints (new Endpoints)
	, _cycle_start (0)
	, _least_late (0)
	, _late_cycles (0)
{
	rescan ();
	Run ();
	BMessenger me (this);
	BMidiRoster::StartWatching (&me);
}

void
MediaKitMidi::close ()
{
	BMidiRoster::StopWatching ();
	if (Lock ()) {
		Quit ();
	}
}

void
MediaKitMidi::MessageReceived (BMessage* msg)
{
	int32 op;
	if (msg->what != B_MIDI_EVENT) {
		BLooper::MessageReceived (msg);
	} else if (msg->FindInt32 ("be:op", &op) == B_OK && (op == B_MIDI_REGISTERED || op == B_MIDI_UNREGISTERED)) {
		rescan ();
	}
}

/* Make the ports match what is published. First drop what is gone, and remember what
 * it was connected to, by name: a device that comes back is a new endpoint with the
 * same name, and gets the port and the connections of the old one. */
void
MediaKitMidi::rescan ()
{
	bool changed = remove_unpublished ();

	std::vector<std::string> added;
	{
		RCUWriter<Endpoints>       writer (_endpoints);
		std::shared_ptr<Endpoints> now = writer.get_copy ();
		int32                      id  = 0;

		/* a port name that is free, and the same every time for the same device */
		auto add_port = [this, &added] (const char* prefix, const char* device, PortFlags flags) {
			std::string name = device;
			std::replace (name.begin (), name.end (), ':', ' '); // separates the client from the port
			std::string full = std::string (prefix) + name;
			for (int i = 2; _backend.find_port (full); ++i) {
				full = std::string (prefix) + name + " " + std::to_string (i);
			}
			BackendPortPtr port = _backend.add_port (full, DataType::MIDI, static_cast<PortFlags> (flags | IsPhysical | IsTerminal));
			if (port) {
				port->set_hw_port_name (device);
				added.push_back (full);
			}
			return port;
		};

		while (BMidiEndpoint* e = BMidiRoster::NextEndpoint (&id)) {
			if (e->IsProducer ()) {
				auto known = std::find_if (now->inputs.begin (), now->inputs.end (), [id] (std::shared_ptr<Input> const& i) { return i->id == id; });
				if (known == now->inputs.end ()) {
					std::shared_ptr<Input> in (new Input (static_cast<BMidiProducer*> (e)));
					if ((in->port = add_port ("system:midi_capture ", e->Name (), IsOutput))) {
						now->inputs.push_back (in);
					}
				}
			} else {
				auto known = std::find_if (now->outputs.begin (), now->outputs.end (), [id] (std::shared_ptr<Output> const& o) { return o->id == id; });
				if (known == now->outputs.end ()) {
					std::shared_ptr<Output> out (new Output (static_cast<BMidiConsumer*> (e)));
					if ((out->port = add_port ("system:midi_playback ", e->Name (), IsInput))) {
						now->outputs.push_back (out);
					}
				}
			}
			e->Release ();
		}
	}
	_endpoints.flush ();

	for (auto const& name : added) {
		auto lost = _lost_connections.find (name);
		if (lost == _lost_connections.end ()) {
			continue;
		}
		BackendPortPtr port = _backend.find_port (name);
		for (auto const& other : lost->second) {
			if (_backend.find_port (other)) { // its track may be gone
				port->is_output () ? _backend.connect (name, other) : _backend.connect (other, name);
			}
		}
		_lost_connections.erase (lost);
	}
	if (changed || !added.empty ()) {
		_backend.update_latencies (); // the next cycle announces the ports
	}
}

bool
MediaKitMidi::remove_unpublished ()
{
	std::vector<BackendPortPtr> gone;
	{
		RCUWriter<Endpoints>       writer (_endpoints);
		std::shared_ptr<Endpoints> now = writer.get_copy ();
		std::set<int32>            published;
		int32                      id = 0;
		while (BMidiEndpoint* e = BMidiRoster::NextEndpoint (&id)) {
			published.insert (id);
			e->Release ();
		}
		for (auto i = now->inputs.begin (); i != now->inputs.end ();) {
			if (published.count ((*i)->id)) {
				++i;
			} else {
				gone.push_back ((*i)->port);
				i = now->inputs.erase (i);
			}
		}
		for (auto o = now->outputs.begin (); o != now->outputs.end ();) {
			if (published.count ((*o)->id)) {
				++o;
			} else {
				gone.push_back ((*o)->port);
				o = now->outputs.erase (o);
			}
		}
	}
	_endpoints.flush ();

	for (auto const& port : gone) {
		std::vector<std::string>& connections = _lost_connections[port->name ()];
		connections.clear ();
		for (auto const& other : port->get_connections ()) {
			connections.push_back (other->name ());
		}
		_backend.PortEngineSharedImpl::unregister_port (port);
	}
	return !gone.empty ();
}

void
MediaKitMidi::read_inputs (bigtime_t now, float rate, pframes_t n, bool freewheeling)
{
	/* The cycles' own times are a period apart, but they start later than that, now and
	 * then a lot, and never earlier. So go by the period, and by the least late cycle of
	 * a second or so, for the sound card's clock isn't quite the system's (0.03 % at most:
	 * more is a busy system). */
	const double period = 1e6 * n / rate;
	_cycle_start += period;
	const double late = now - _cycle_start;
	if (freewheeling || late < 0 || late > 1e6) {
		_cycle_start = now;
		_least_late  = 0;
		_late_cycles = 0;
	} else {
		_least_late = _late_cycles == 0 ? late : std::min (_least_late, late);
		if (++_late_cycles == 64) {
			_cycle_start += std::min (_least_late, 64 * period * 0.0003);
			_late_cycles = 0;
		}
	}

	std::shared_ptr<Endpoints const> endpoints = _endpoints.reader ();
	for (auto const& in : endpoints->inputs) {
		MediaKitMidiBuffer* buffer = static_cast<MediaKitMidiBuffer*> (in->port->get_buffer (n));
		buffer->clear ();

		Event e;
		while (in->receiver->events.read (e)) {
			/* producers may send ahead: keep the queue in the order of time */
			in->pending.insert (std::upper_bound (in->pending.begin (), in->pending.end (), e, earlier), e);
		}
		if (freewheeling) {
			in->pending.clear ();
			continue;
		}
		auto due = in->pending.begin ();
		for (; due != in->pending.end () && due->time < _cycle_start; ++due) {
			const double at = (due->time - (_cycle_start - period)) * rate / 1e6;
			buffer->push_back (MediaKitMidiEvent (std::min ((double) n - 1, std::max (0.0, at)), &due->data[0], due->data.size ()));
		}
		in->pending.erase (in->pending.begin (), due);
	}
}

void
MediaKitMidi::write_outputs (bigtime_t output_latency, float rate, pframes_t n, bool freewheeling)
{
	std::shared_ptr<Endpoints const> endpoints = _endpoints.reader ();
	for (auto const& out : endpoints->outputs) {
		MediaKitMidiBuffer const* buffer = static_cast<MediaKitMidiBuffer*> (out->port->get_buffer (n));
		if (freewheeling || buffer->empty ()) {
			continue;
		}
		for (auto const& e : *buffer) {
			out->events.write (_cycle_start + output_latency + e.timestamp () * 1e6 / rate, e.data (), e.size ());
		}
		release_sem_etc (out->wake, 1, B_DO_NOT_RESCHEDULE);
	}
}
