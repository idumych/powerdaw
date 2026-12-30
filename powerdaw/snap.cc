/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the grid that times snap to.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "snap.h"
#include "look.h"
#include "app.h"
#include "markers.h"

#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <View.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>

#include "temporal/tempo.h"

using namespace ARDOUR;
using namespace Temporal;

static const char* const  kSetting = "timeline_snap";
static std::atomic<int32> sUnit (kSnapOff);

Bar
BarAt (Beats b)
{
	TempoMap::SharedPtr map  = TempoMap::use ();
	BBT_Argument        here = map->bbt_at (b);
	Bar                 bar;
	bar.number = here.bars;
	bar.from   = map->quarters_at (BBT_Argument (here.reference (), here.bars, 1, 0));
	bar.next   = map->quarters_at (BBT_Argument (here.reference (), here.bars + 1, 1, 0));
	for (auto const& m : map->bartimes ()) { // where Ardour starts counting bars anew
		if (m.beats () > b) {
			bar.next = std::min (bar.next, m.beats ());
			break;
		}
	}
	return bar;
}

void
FourBars (Beats b, Beats& from, Beats& to)
{
	Bar bar = BarAt (b);
	from    = bar.from;
	for (int i = 1; i < 4; ++i) {
		bar = BarAt (bar.next + Beats::ticks (1));
	}
	to = bar.next;
}

Beats
BeatAt (Beats b)
{
	return Beats::ticks (Beats::PPQN * 4 / TempoMap::use ()->metric_at (b).meter ().note_value ());
}

Beats
SnapToGrid (Beats b, int32 unit, bool nearest)
{
	if (unit == kSnapOff || b < Beats ()) {
		return std::max (b, Beats ());
	}
	Bar   bar  = BarAt (b);
	int64 step = unit;
	if (unit == kSnapBar) {
		step = (bar.next - bar.from).to_ticks ();
	} else if (unit == kSnapBeat) {
		step = BeatAt (b).to_ticks ();
	}
	Beats low  = bar.from + Beats::ticks ((b - bar.from).to_ticks () / step * step);
	Beats high = std::min (low + Beats::ticks (step), bar.next);
	return nearest && b - low >= high - b ? high : low;
}

samplepos_t
SampleAt (Beats b)
{
	samplepos_t s = TempoMap::use ()->sample_at (b);
	return timepos_t (s).beats () < b ? s + 1 : s;
}

BMenuField*
NewSnapField ()
{
	static const struct { const char* label; int32 unit; } units[] = {
		{ "Off", kSnapOff }, { "Bar", kSnapBar }, { "Beat", kSnapBeat }, { "1/8", 960 }, { "1/8 triplet", 640 },
		{ "1/16", 480 }, { "1/16 triplet", 320 }, { "1/32", 240 }, { "Marker", kSnapMarker },
	};
	sUnit            = App::Get ()->Settings ().GetInt32 (kSetting, kSnapOff);
	BPopUpMenu* menu = new BPopUpMenu ("grid");
	for (auto const& u : units) {
		BMessage* m = new BMessage (kMsgSnap);
		m->AddInt32 ("unit", u.unit);
		BMenuItem* item = new BMenuItem (u.label, m);
		item->SetMarked (u.unit == sUnit);
		menu->AddItem (item);
	}
	BMenuField* field = new look::MenuField ("snap", "Snap to:", menu);
	field->SetExplicitMaxSize (BSize (190, B_SIZE_UNSET));
	field->SetToolTip ("Hold Control to place something freely");
	return field;
}

void
SetTimelineSnap (int32 unit)
{
	sUnit = unit;
	RunInApp ([unit] {
		BMessage& settings = App::Get ()->Settings ();
		settings.RemoveName (kSetting);
		settings.AddInt32 (kSetting, unit);
	});
}

samplepos_t
Snapped (samplepos_t at, bool markers)
{
	const int32 unit = sUnit;
	if (unit == kSnapOff || (unit == kSnapMarker && !markers) || (modifiers () & B_CONTROL_KEY)) {
		return at;
	}
	if (unit != kSnapMarker) {
		return SampleAt (SnapToGrid (timepos_t (at).beats (), unit, true));
	}
	samplepos_t best = -1;
	for (Marker const& m : Markers ()) {
		samplepos_t s = m.at.samples ();
		if (best < 0 || std::llabs (s - at) < std::llabs (best - at)) {
			best = s;
		}
	}
	return best < 0 ? at : best;
}
