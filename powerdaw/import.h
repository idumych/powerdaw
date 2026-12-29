/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: File ▸ Import…
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <memory>

#include "ardour/types.h"

namespace ARDOUR { class Session; class Track; }

class BMessage;

/* All on the app thread. */

/* the file panel; it sends the app kMsgImportRefs */
void ShowImport ();

/* Copies the audio and MIDI files in "refs" into the session, converted to its sample rate, and
 * puts them at a position: one after the other on `to`, or each on a new track without
 * one, or if it has too few channels for a file or is of the other kind. Each track of a
 * MIDI file becomes a track. An empty session takes the file's tempo. */
void ImportRefs (ARDOUR::Session*, BMessage const* refs, std::shared_ptr<ARDOUR::Track> to, ARDOUR::samplepos_t at);

/* before the session closes: false while an import runs */
bool CloseImport ();

bool Importing ();
