/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: standard MIDI files.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "ardour/types.h"

namespace ARDOUR { class Region; class Session; class Track; }

class BMessage;

/* All on the app thread. */

/* the names of the parts the engine's import makes from a file: one for a file of type
 * 0, one for each track with events of type 1. Empty if it can't be read, or has none. */
std::vector<std::string> MidiFileParts (std::string const& path);

/* takes over the file's tempos and time signatures, if the session has no regions and
 * still the 120 BPM 4/4 it was made with. `at` is where the file will go. */
void AdoptTempo (ARDOUR::Session*, std::string const& path, ARDOUR::samplepos_t at);

/* the save panel for a MIDI region, or without one for all of a MIDI track; it sends the
 * app kMsgSaveMidi */
void ShowExportMidi (std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>);

void ExportMidi (BMessage const*);

/* Writes what the region, or without one all of the track, plays, with the tempos and time
 * signatures. Returns what went wrong, or an empty string. */
std::string WriteMidiFile (std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Region>, std::string const& path);
