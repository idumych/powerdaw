/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: cut, copy, paste and
 * duplicate for regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Messenger.h>

#include "selection.h"

/* All on the app thread (use RunInApp). A copy of a MIDI region has notes of its own.
 * Several regions keep their distances and their tracks. */

void CutRegions (ARDOUR::Session*, RegionSelection const&);
void CopyRegions (RegionSelection const&);

/* Pastes with the first region at a position. Regions that were all on one track go onto
 * `to`, if that is of their type; else each goes to the track it came from.
 * These two tell `done` with a message `what` that has the new regions' "id"s. */
void PasteRegions (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track> to, ARDOUR::samplepos_t at, BMessenger done, uint32 what);
/* right after the end of the last one */
void DuplicateRegions (ARDOUR::Session*, RegionSelection const&, BMessenger done, uint32 what);

/* A stretch of time on some tracks, which can begin and end inside regions. */
struct Area {
	ARDOUR::samplepos_t                            start = 0;
	ARDOUR::samplepos_t                            end   = 0; // not after start: no area
	std::vector<std::shared_ptr<ARDOUR::Track> > tracks;

	bool IsEmpty () const { return end <= start || tracks.empty (); }
};

/* The same for an area; pasting puts its start, not its first region, at the position. */
void CopyArea (Area const&);
void DeleteArea (ARDOUR::Session*, Area const&, const char* name);
void CutArea (ARDOUR::Session*, Area const&);
void DuplicateArea (ARDOUR::Session*, Area const&, BMessenger done, uint32 what);

/* a copy that can go onto a playlist; one of a MIDI region gets notes of its own if own_notes */
std::shared_ptr<ARDOUR::Region> CopyOf (std::shared_ptr<ARDOUR::Region> const&, bool own_notes = true);

/* before the session goes */
void ClearClipboard ();
