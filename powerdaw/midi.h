/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: MIDI regions and the
 * piano roll. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <GraphicsDefs.h>
#include <Rect.h>
#include <SupportDefs.h>

#include <memory>
#include <vector>

#include "ardour/midi_model.h"
#include "ardour/types.h"

namespace ARDOUR { class MidiRegion; class Region; class Session; class Track; }

class BView;

typedef ARDOUR::MidiModel::NotePtr NotePtr;

/* a copy of one note, with its time on the session's timeline */
struct NoteItem {
	NotePtr         note;
	Temporal::Beats time;
	Temporal::Beats length;
	int             pitch;
	int             velocity;
	int             channel;
};

/* the notes that start inside the region, in time order */
std::vector<NoteItem> RegionNotes (std::shared_ptr<ARDOUR::MidiRegion> const&);

/* what to add to a note's own time (counted from the source's start) for its time on the timeline */
Temporal::Beats SourceOffset (std::shared_ptr<ARDOUR::MidiRegion> const&);

/* changes when the region's notes do; 0 if it isn't a MIDI region */
uint64 NotesSignature (std::shared_ptr<ARDOUR::Region> const&);

/* the region's notes in its timeline box: r is the untrimmed box, visible the part to draw */
void DrawRegionNotes (BView*, std::shared_ptr<ARDOUR::Region> const&, BRect r, BRect visible, double pixels_per_sample, rgb_color ink);

/* The rest is for the app thread (use RunInApp). */

/* an empty region of up to four bars, from the bar that `at` is in, in the free space there */
void CreateMidiRegion (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track>, ARDOUR::samplepos_t at);

/* after trimming a region to before its source's start: move the source's notes
 * along, so that none is before the start. Call it inside a reversible command. */
void FixNegativeStart (ARDOUR::Session*, std::shared_ptr<ARDOUR::Region> const&);

/* the region's piano roll window; does nothing for other regions */
void OpenPianoRoll (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>);
void ClosePianoRolls ();
