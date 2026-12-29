/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: cut, copy, paste and
 * duplicate for regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Messenger.h>

#include <memory>

#include "ardour/types.h"

namespace ARDOUR { class Region; class Session; class Track; }

/* All on the app thread (use RunInApp). A copy of a MIDI region has notes of its own. */

void CutRegion (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>);
void CopyRegion (std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>);

/* Pastes onto `to`, or onto the track it came from if `to` is of the other type or NULL.
 * These two tell `done` with a message `what` that has the new region's "id". */
void PasteRegion (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track> to, ARDOUR::samplepos_t at, BMessenger done, uint32 what);
void DuplicateRegion (ARDOUR::Session*, std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>, BMessenger done, uint32 what);

/* before the session goes */
void ClearClipboard ();
