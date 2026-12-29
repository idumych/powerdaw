/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: tempo, time signature
 * and metronome. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <String.h>

#include "ardour/types.h"

namespace ARDOUR { class Session; }

class BWindow;

/* "120 BPM 4/4": what is in force there. The calling thread needs its tempo map. */
BString TempoText (ARDOUR::samplepos_t);

/* Transport ▸ Tempo…: for the part of the session that this position is in */
void ShowTempoWindow (BWindow* parent, ARDOUR::Session*, ARDOUR::samplepos_t);

/* On the app thread: an undoable change of the tempo (in quarter notes per minute) and
 * the time signature in force at a position, up to the next change if there is one. */
void SetTempo (ARDOUR::Session*, ARDOUR::samplepos_t, double bpm, int beats, int note);
