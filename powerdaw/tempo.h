/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: tempo, time signature
 * and metronome. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <String.h>

#include <vector>

#include "ardour/types.h"
#include "temporal/beats.h"

namespace ARDOUR { class Session; }

class BWindow;

/* "120 BPM 4/4": what is in force there. The calling thread needs its tempo map. */
BString TempoText (ARDOUR::samplepos_t);

/* Transport ▸ Tempo…: for the part of the session that this position is in */
void ShowTempoWindow (BWindow* parent, ARDOUR::Session*, ARDOUR::samplepos_t);

/* A place where the tempo, the time signature or both change; the first is the start. */
struct TempoChange {
	Temporal::Beats at;
	BString         text; // "90 BPM", "3/4" or "90 BPM 3/4"
};
/* all of them, in order. The calling thread needs its tempo map. */
std::vector<TempoChange> TempoChanges ();

/* for the change at a place, or a new one there: has to be on a beat */
void ShowTempoChangeWindow (BWindow* parent, ARDOUR::Session*, Temporal::Beats at);

/* On the app thread, undoable: what is in force from a place up to the next change.
 * A new time signature is only possible at the start of a bar. */
void SetTempoChange (ARDOUR::Session*, Temporal::Beats at, double bpm, int beats, int note);
void RemoveTempoChange (ARDOUR::Session*, Temporal::Beats at);

/* On the app thread: an undoable change of the tempo (in quarter notes per minute) and
 * the time signature in force at a position, up to the next change if there is one. */
void SetTempo (ARDOUR::Session*, ARDOUR::samplepos_t, double bpm, int beats, int note);
