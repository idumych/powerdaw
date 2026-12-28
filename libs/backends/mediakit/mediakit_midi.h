/*
 * Copyright (C) 2026 Ardour for Renku OS contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef __libbackend_mediakit_midi_h__
#define __libbackend_mediakit_midi_h__

#include <memory>
#include <vector>

#include <Looper.h>

#include "pbd/rcu.h"

#include "ardour/types.h"

namespace ARDOUR {

class MediaKitBackend;

/* MIDI through the Midi Kit: a physical MIDI port in the engine for every
 * producer (an input: keyboards, other programs) and consumer (an output:
 * synths) that is published, also while running. Events carry the Midi Kit's
 * performance times, so they don't depend on when a cycle happens to run.
 * shortcut: a device that comes back gets its port back, not the connections it had
 * (as with ALSA); remember them by name if replugging keyboards proves common.
 * It is a looper to hear from the MIDI roster about endpoints that come and go. */
class MediaKitMidi : public BLooper
{
public:
	/* adds the ports of what is published now */
	MediaKitMidi (MediaKitBackend&);

	/* disconnects from the endpoints, and deletes this; the ports are left to the backend */
	void close ();

	/* Around the engine's process callback, in the process thread. The input ports
	 * get the events of the period before `now`; what the output ports hold is
	 * sent for `output_latency` after the cycle's start. Freewheeling is silent. */
	void read_inputs (bigtime_t now, float rate, pframes_t n, bool freewheeling);
	void write_outputs (bigtime_t output_latency, float rate, pframes_t n, bool freewheeling);

	void MessageReceived (BMessage*);

private:
	struct Input;
	struct Output;
	struct Endpoints {
		std::vector<std::shared_ptr<Input> >  inputs;
		std::vector<std::shared_ptr<Output> > outputs;
	};

	void rescan ();

	MediaKitBackend&                _backend;
	SerializedRCUManager<Endpoints> _endpoints;
	double                          _cycle_start; // the current cycle's, smoothed; 0: not yet
};

} // namespace ARDOUR

#endif
