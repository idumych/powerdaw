/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the session's markers.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <SupportDefs.h>

#include <string>
#include <vector>

#include "pbd/id.h"
#include "pbd/xml++.h"

#include "ardour/types.h"
#include "temporal/timeline.h"

namespace ARDOUR { class Session; }

/* A plain marker: not a loop, punch, session or other range, nor one of the engine's
 * special marks (cues, dropouts, arrangement sections, the clock's origin). */
struct Marker {
	std::string         id;
	std::string         name;
	Temporal::timepos_t at;
};

/* On the app thread, when a session opens; with NULL before it goes. */
void WatchMarkers (ARDOUR::Session*);

/* From any thread, by position; generation changes when they do. */
std::vector<Marker> Markers (uint32* generation = NULL);

/* All on the app thread; the first four are undoable. */
void AddMarker (ARDOUR::Session*, ARDOUR::samplepos_t); // nothing if there is one
void RenameMarker (ARDOUR::Session*, std::string const& id, std::string const& name);
void MoveMarker (ARDOUR::Session*, std::string const& id, ARDOUR::samplepos_t);
void DeleteMarker (ARDOUR::Session*, std::string const& id);

/* a step for a location that was added (before is NULL), removed (after is) or changed; takes both */
void AddLocationStep (ARDOUR::Session*, const char* name, PBD::ID const&, XMLNode* before, XMLNode* after);

/* moves the playhead to the next marker, or to the one before it (or the start) */
void GoToMarker (ARDOUR::Session*, bool next);

/* asks for the new name */
void ShowRenameMarker (Marker const&);
