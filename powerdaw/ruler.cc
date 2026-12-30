/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the bars and beats, the tempo
 * changes and the markers above the timeline. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "ruler.h"
#include "look.h"
#include "app.h"
#include "routing.h"
#include "snap.h"
#include "tempo.h"

#include <LayoutBuilder.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <Region.h>
#include <View.h>
#include <Window.h>

#include <algorithm>
#include <cmath>

#include "ardour/session.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using namespace Temporal;

static const float kBarsTop    = kTimeRulerHeight;
static const float kMarkersTop = kTimeRulerHeight + kBarsHeight;

static float
XOf (TimeScale const& scale, Beats b)
{
	return floorf (scale.X (TempoMap::use ()->sample_at (b)));
}

bool
SongRuler::Changed ()
{
	uint32              generation;
	std::vector<Marker> markers = Markers (&generation);
	if (_map == TempoMap::use () && generation == _generation) {
		return false;
	}
	_map        = TempoMap::use ();
	_generation = generation;
	_markers.swap (markers);
	return true;
}

/* the markers, or the tempo changes, that are in view: each ends where the next begins */
std::vector<SongRuler::Tag>
SongRuler::Tags (BView* view, TimeScale const& scale, bool markers) const
{
	std::vector<Tag> tags;
	BRect            b = view->Bounds ();
	if (markers) {
		for (size_t i = 0; i < _markers.size (); ++i) {
			samplepos_t at = _moved && _markers[i].id == _dragged ? _at : _markers[i].at.samples ();
			float       x  = floorf (scale.X (at));
			tags.push_back ({ BRect (x, kMarkersTop + 1, x, kMarkersTop + kMarkersHeight - 3), _markers[i].name.c_str (), (int)i, Beats () });
		}
		std::stable_sort (tags.begin (), tags.end (), [] (Tag const& a, Tag const& b) { return a.frame.left < b.frame.left; });
	} else {
		for (TempoChange const& c : TempoChanges ()) {
			Bar     bar = BarAt (c.at);
			BString text;
			if (bar.from == c.at) {
				text << bar.number << ":  ";
			}
			float x = XOf (scale, c.at);
			tags.push_back ({ BRect (x, kBarsTop + 2, x, kBarsTop + kBarsHeight - 5), text << c.text, -1, c.at });
		}
	}
	for (size_t i = 0; i < tags.size (); ++i) {
		tags[i].frame.right += ceilf (view->StringWidth (tags[i].text)) + 9;
		if (i + 1 < tags.size ()) {
			tags[i].frame.right = std::max (tags[i].frame.left + 5, std::min (tags[i].frame.right, tags[i + 1].frame.left - 2));
		}
	}
	tags.erase (std::remove_if (tags.begin (), tags.end (), [b] (Tag const& t) { return t.frame.right < b.left || t.frame.left > b.right; }), tags.end ());
	return tags;
}

/* All of the view, also when only a part is updated: which bars have a number must not
 * depend on that. */
void
SongRuler::DrawBars (BView* view, TimeScale const& scale) const
{
	std::vector<Tag>         tags    = Tags (view, scale, false);
	std::vector<TempoChange> changes = TempoChanges ();
	TempoMap::SharedPtr      map     = TempoMap::use ();
	const float              right   = view->Bounds ().right;
	const float              bottom  = kBarsTop + kBarsHeight - 1;
	size_t                   change  = 0;

	const bool modern = look::Modern ();
	view->SetHighColor (look::RulerText ());
	for (Beats at = timepos_t (scale.Sample (0)).beats ();;) {
		Bar   bar   = BarAt (at);
		float x     = XOf (scale, bar.from);
		float width = scale.pixels_per_sample * (map->sample_at (bar.next) - map->sample_at (bar.from));
		if (x > right) {
			break;
		}
		int ticks = 1, numbers = 1; // every how many bars
		while (ticks * width < 4 && ticks < 1 << 20) {
			ticks *= 2;
		}
		while (numbers * width < 40 && numbers < 1 << 20) {
			numbers *= 2;
		}
		if ((bar.number - 1) % ticks == 0) {
			bool major = (bar.number - 1) % numbers == 0;
			if (modern) {
				view->SetHighColor (major ? look::kAccentLine : look::Mix (look::kAccentDim, look::kAccentLine, 0.6));
			}
			view->StrokeLine (BPoint (x, (modern && major) ? kBarsTop : bottom - (major ? 9 : 5)), BPoint (x, bottom));
			view->SetHighColor (look::RulerText ());
			if (major) {
				BString label;
				label << bar.number;
				BRect frame (x + 3, kBarsTop + 2, x + 6 + view->StringWidth (label), bottom - 4);
				bool  free = std::none_of (tags.begin (), tags.end (), [frame] (Tag const& t) { return t.frame.Intersects (frame); });
				if (free) {
					view->DrawString (label, BPoint (x + 3, bottom - 7));
				}
			}
		}
		Beats beat = BeatAt (bar.from);
		if (scale.pixels_per_sample * (map->sample_at (bar.from + beat) - map->sample_at (bar.from)) >= 6) {
			for (Beats b = bar.from + beat; b < bar.next; b += beat) {
				float bx = XOf (scale, b);
				view->StrokeLine (BPoint (bx, bottom - 2), BPoint (bx, bottom));
			}
		}
		/* on to the next bar with a tick, but never past a change */
		at = bar.next;
		if (ticks > 1) {
			int   skip = ticks - 1 - (bar.number - 1) % ticks;
			Beats to   = bar.next + Beats::ticks (skip * (bar.next - bar.from).to_ticks ());
			while (change < changes.size () && changes[change].at <= bar.from) {
				++change;
			}
			at = std::max (bar.next, change < changes.size () ? std::min (to, changes[change].at) : to);
		}
	}
	for (Tag const& t : tags) {
		DrawTag (view, t, false);
	}
}

void
SongRuler::DrawTag (BView* view, Tag const& t, bool selected) const
{
	/* the text is dark on both, whatever the system's colours are; light on the modern tempo's */
	const bool modern = look::Modern ();
	rgb_color  fill   = t.marker < 0 ? (rgb_color) { 200, 214, 235, 255 } : (rgb_color) { 245, 205, 100, 255 };
	rgb_color  ink    = { 0, 0, 0, 255 };
	if (modern) {
		fill = t.marker < 0 ? look::kAccentLine : look::kWarn;
		ink  = t.marker < 0 ? look::kText : look::kGround;
	}
	view->SetHighColor (fill);
	view->FillRect (t.frame);
	view->SetHighColor (modern ? (selected ? look::kText : look::Mix (fill, look::kGround, 0.4)) : tint_color (fill, selected ? B_DARKEN_MAX_TINT : B_DARKEN_3_TINT));
	view->StrokeRect (t.frame);
	view->StrokeLine (t.frame.LeftTop (), BPoint (t.frame.left, t.marker < 0 ? kBarsTop + kBarsHeight - 1 : kRulerHeight - 2));
	if (selected) {
		view->StrokeRect (t.frame.InsetByCopy (1, 1));
	}
	float room = t.frame.Width () - 6;
	if (room >= 6) {
		BString text (t.text);
		view->TruncateString (&text, B_TRUNCATE_END, room);
		rgb_color low = view->LowColor ();
		view->SetHighColor (ink);
		view->SetLowColor (fill);
		view->DrawString (text, BPoint (t.frame.left + 5, t.frame.bottom - 3));
		view->SetLowColor (low);
	}
}

void
SongRuler::Draw (BView* view, BRect update, TimeScale const& scale)
{
	BRect strips (view->Bounds ().left, kBarsTop, view->Bounds ().right, kRulerHeight - 1);
	if (!strips.Intersects (update)) {
		return;
	}
	view->PushState ();
	BRegion clip (strips & update);
	view->ConstrainClippingRegion (&clip);
	view->SetHighColor (look::Ruler ());
	view->SetLowColor (look::Ruler ());
	view->FillRect (strips);
	DrawBars (view, scale);
	view->SetHighColor (look::Modern () ? look::kAccentLine : look::Line ());
	for (float y : { kMarkersTop - 1, kRulerHeight - 1 }) {
		view->StrokeLine (BPoint (strips.left, y), BPoint (strips.right, y));
	}
	for (Tag const& t : Tags (view, scale, true)) {
		DrawTag (view, t, _markers[t.marker].id == _selected);
	}
	view->PopState ();
}

/* ---- the mouse ------------------------------------------------------------------ */

void
SongRuler::EditTempo (BView* view, Beats at)
{
	ShowTempoChangeWindow (view->Window (), _session, at);
}

void
SongRuler::Menu (BView* view, BPoint where, Tag const& t)
{
	BPopUpMenu* menu    = new BPopUpMenu ("ruler", false, false);
	Session*    session = _session;
	if (t.marker >= 0) {
		Marker marker = _markers[t.marker];
		menu->AddItem (new CallItem ("Rename…", [marker] { ShowRenameMarker (marker); }));
		menu->AddItem (new CallItem ("Delete", [session, marker] { RunInApp ([session, marker] { DeleteMarker (session, marker.id); }); }));
	} else {
		Beats    at     = t.change;
		BWindow* window = view->Window ();
		menu->AddItem (new CallItem ("Edit…", [window, session, at] {
			if (window->Lock ()) { // this is the menu's thread
				TempoMap::fetch ();
				ShowTempoChangeWindow (window, session, at);
				window->Unlock ();
			}
		}));
		BMenuItem* remove = new CallItem ("Remove", [session, at] { RunInApp ([session, at] { RemoveTempoChange (session, at); }); });
		remove->SetEnabled (at > Beats ());
		menu->AddItem (remove);
	}
	menu->SetAsyncAutoDestruct (true);
	menu->Go (view->ConvertToScreen (where), true, true, true);
}

bool
SongRuler::MouseDown (BView* view, BPoint where, TimeScale const& scale, int32 clicks)
{
	ClearSelection ();
	if (where.y < kBarsTop || where.y >= kRulerHeight) {
		return false;
	}
	/* as they are drawn: the last one is on top */
	std::vector<Tag> tags = Tags (view, scale, where.y >= kMarkersTop);
	auto             hit  = std::find_if (tags.rbegin (), tags.rend (), [where] (Tag const& t) { return where.x >= t.frame.left && where.x <= t.frame.right; });
	if (hit == tags.rend ()) {
		return false;
	}
	view->Invalidate ();
	if (hit->marker >= 0) {
		_selected = _markers[hit->marker].id;
	}
	if (view->Window ()->CurrentMessage ()->GetInt32 ("buttons", 0) & B_SECONDARY_MOUSE_BUTTON) {
		Menu (view, where, *hit);
	} else if (hit->marker < 0) {
		if (clicks == 2) {
			EditTempo (view, hit->change);
		}
	} else if (clicks == 2) {
		ShowRenameMarker (_markers[hit->marker]);
	} else {
		_dragged = _selected;
		_from    = where.x;
		_moved   = false;
		_at      = _markers[hit->marker].at.samples ();
		view->SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
	}
	return true;
}

bool
SongRuler::MouseMoved (BView* view, BPoint where, TimeScale const& scale)
{
	if (_dragged.empty ()) {
		return false;
	}
	for (Marker const& m : _markers) {
		if (m.id == _dragged && (_moved || fabsf (where.x - _from) >= 2)) {
			_moved          = true;
			samplepos_t raw = m.at.samples () + llrint ((where.x - _from) / scale.pixels_per_sample);
			_at             = Snapped (std::max<samplepos_t> (0, raw), false);
			view->Invalidate (BRect (view->Bounds ().left, kMarkersTop, view->Bounds ().right, kRulerHeight));
		}
	}
	return true;
}

bool
SongRuler::MouseUp (BView* view, BPoint where, TimeScale const& scale)
{
	if (!MouseMoved (view, where, scale)) {
		return false;
	}
	Session*    session = _session;
	std::string id      = _dragged;
	samplepos_t at      = _at;
	if (_moved) {
		RunInApp ([session, id, at] { MoveMarker (session, id, at); });
	} else {
		RunInApp ([session, at] { session->request_locate (at); });
	}
	_dragged.clear ();
	_moved = false;
	view->Invalidate ();
	return true;
}

bool
SongRuler::DeleteSelected ()
{
	if (_selected.empty ()) {
		return false;
	}
	Session*    session = _session;
	std::string id      = _selected;
	_selected.clear ();
	RunInApp ([session, id] { DeleteMarker (session, id); });
	return true;
}

/* ---- the corner -------------------------------------------------------------------- */

class RulerCorner : public BView
{
public:
	RulerCorner () : BView ("ruler_corner", B_WILL_DRAW)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		SetLowUIColor (B_PANEL_BACKGROUND_COLOR);
		BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
			.SetInsets (6, 0, 60, 0)
			.AddGlue ()
			.Add (NewSnapField ())
			.AddGlue ();
		SetExplicitMinSize (BSize (0, kRulerHeight - 1));
		SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, kRulerHeight - 1));
	}

	/* after the snap field has taken the system's colours: see look::Dress () */
	void AllAttached () override
	{
		BView::AllAttached ();
		look::Dress (this);
	}

	void Draw (BRect) override
	{
		static const struct { const char* name; float bottom; } strips[] = {
			{ "Time", kBarsTop }, { "Bars", kMarkersTop }, { "Markers", kRulerHeight },
		};
		SetFontSize (be_plain_font->Size () * 0.85);
		SetHighColor (look::Modern () ? look::kMuted : ui_color (B_PANEL_TEXT_COLOR));
		for (auto const& s : strips) {
			DrawString (s.name, BPoint (Bounds ().right - StringWidth (s.name) - 8, s.bottom - 6));
		}
	}
};

BView*
NewRulerCorner ()
{
	return new RulerCorner ();
}
