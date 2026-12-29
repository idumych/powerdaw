/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the bars and beats, the tempo
 * changes and the markers above the timeline. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Point.h>
#include <Rect.h>
#include <String.h>

#include <memory>
#include <string>
#include <vector>

#include "automation.h" // TimeScale
#include "markers.h"

namespace Temporal { class TempoMap; }

class BView;

/* above the rows: the time ruler, the bars, the markers */
const float kTimeRulerHeight = 22;
const float kBarsHeight      = 22;
const float kMarkersHeight   = 18;
const float kRulerHeight     = kTimeRulerHeight + kBarsHeight + kMarkersHeight;

/* The two lower strips. Only used on the editor window's thread, which needs its tempo map.
 * Markers: a click goes there, a drag moves, a double-click renames, Delete deletes.
 * Tempo changes: a double-click edits. Both have a menu on the second button. */
class SongRuler
{
public:
	SongRuler (ARDOUR::Session* session) : _session (session) {}

	/* true if what it shows is different from the last time */
	bool Changed ();
	void Draw (BView*, BRect update, TimeScale const&);

	/* false: it wasn't for the ruler */
	bool MouseDown (BView*, BPoint where, TimeScale const&, int32 clicks);
	bool MouseMoved (BView*, BPoint where, TimeScale const&);
	bool MouseUp (BView*, BPoint where, TimeScale const&);

	void ClearSelection () { _selected.clear (); }
	/* deletes the selected marker; false if there is none */
	bool DeleteSelected ();

private:
	struct Tag {
		BRect           frame;
		BString         text;
		int             marker; // index in _markers, or -1
		Temporal::Beats change; // of a tempo change
	};
	std::vector<Tag> Tags (BView*, TimeScale const&, bool markers) const;
	void             DrawBars (BView*, TimeScale const&) const;
	void             DrawTag (BView*, Tag const&, bool selected) const;
	void             Menu (BView*, BPoint where, Tag const&);
	void             EditTempo (BView*, Temporal::Beats);

	ARDOUR::Session*                          _session;
	std::shared_ptr<Temporal::TempoMap const> _map; // as drawn
	std::vector<Marker>                       _markers;
	uint32                                    _generation = 0;
	std::string                               _selected; // a marker's id
	std::string                               _dragged;
	float                                     _from  = 0;
	bool                                      _moved = false;
	ARDOUR::samplepos_t                       _at    = 0; // where the drag has it
};

/* what is left of the strips: their names, and the timeline's snap menu */
BView* NewRulerCorner ();
