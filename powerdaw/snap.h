/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the grid that times snap to.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <SupportDefs.h>

#include "ardour/types.h"
#include "temporal/beats.h"

class BMenuField;

/* a grid's unit in ticks, or one of these */
enum {
	kSnapOff    = 0,
	kSnapBar    = -1,
	kSnapBeat   = -2, // of the time signature: an eighth in 6/8
	kSnapMarker = -3,
};

/* the bar that a time is in; the calling thread needs its tempo map */
struct Bar {
	int             number;
	Temporal::Beats from, next; // its start and the next one's
};
Bar BarAt (Temporal::Beats);
/* that bar with the three after it */
void FourBars (Temporal::Beats, Temporal::Beats& from, Temporal::Beats& to);
/* and how long one beat of its time signature is */
Temporal::Beats BeatAt (Temporal::Beats);

/* the grid line before b, or the nearest one; lines are counted from each bar's start.
 * Not for kSnapMarker. */
Temporal::Beats SnapToGrid (Temporal::Beats b, int32 unit, bool nearest);

/* the first sample that is not before b: a time made from it is in the right bar */
ARDOUR::samplepos_t SampleAt (Temporal::Beats b);

/* ---- the timeline's grid ---- */

enum { kMsgSnap = 'Vsnp' }; // "unit"

/* its menu, which sends the window kMsgSnap, and what that sets (kept in the settings) */
BMenuField* NewSnapField ();
void SetTimelineSnap (int32 unit);

/* the nearest line of that grid; the time itself when it's off or Control is held.
 * markers: also when it is set to snap to markers. */
ARDOUR::samplepos_t Snapped (ARDOUR::samplepos_t, bool markers = true);
