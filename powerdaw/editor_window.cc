/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the editor window
 * (transport bar, track headers, timeline). GPL-2.0-or-later, like Ardour.
 */
#include "app.h"
#include "automation.h"
#include "clipboard.h"
#include "fades.h"
#include "import.h"
#include "look.h"
#include "midi_files.h"
#include "routing.h"
#include "markers.h"
#include "midi.h"
#include "ruler.h"
#include "snap.h"
#include "surfaces.h"
#include "video.h"
#include "recording.h"
#include "takes.h"
#include "undo.h"
#include "plugins.h"
#include "session_save.h"
#include "region_fx.h"
#include "selection.h"
#include "tempo.h"
#include "windows.h"

#include <Beep.h>
#include <Button.h>
#include <ControlLook.h>
#include <Cursor.h>
#include <LayoutBuilder.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Region.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <Slider.h>
#include <SpaceLayoutItem.h>
#include <StringView.h>
#include <TextView.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>

#include "ardour/audioengine.h"
#include "ardour/audioregion.h"
#include "ardour/audiosource.h"
#include "ardour/file_source.h"

#include <glibmm/fileutils.h>
#include <mutex>
#include "ardour/location.h"
#include "ardour/playlist.h"
#include "ardour/rc_configuration.h"
#include "ardour/region.h"
#include "ardour/region_factory.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/track.h"
#include "ardour/utils.h"
#include "pbd/stateful_diff_command.h"
#include "temporal/tempo.h"
#include "temporal/time.h"

using namespace ARDOUR;

static float       kRowHeight    = 56; // taller in the modern look: EditorWindow ()
static const float kHeaderWidth  = 250;
static const float kDefaultPixelsPerSec = 40;
static const float kLeastPixelsPerSec   = 0.1; // three hours in a small window

enum {
	kMsgPulse      = 'puls',
	kMsgStart      = 'Tsta',
	kMsgPlay       = 'Tply',
	kMsgStop       = 'Tstp',
	kMsgRecord     = 'Trec',
	kMsgLoop       = 'Tlop',
	kMsgAddAudio   = 'Aaud',
	kMsgAddMidi    = 'Amid',
	kMsgAddRegion  = 'Areg',
	kMsgPianoRoll  = 'Eprl',
	kMsgExportMidiRegion = 'Emrg',
	kMsgExportMidiTrack  = 'Emtr',
	kMsgTrackRec   = 'Krec',
	kMsgTrackMute  = 'Kmut',
	kMsgTrackSolo  = 'Ksol',
	kMsgTrackGain  = 'Kgai',
	kMsgTrackLane  = 'Klan',
	kMsgAddLane    = 'Klad', // "index"
	kMsgRemoveLane = 'Klrm', // "index", "lane"
	kMsgUndo       = 'Eund',
	kMsgRedo       = 'Ered',
	kMsgSplit      = 'Espl',
	kMsgDelete     = 'Edel',
	kMsgCut        = 'Ecut',
	kMsgCopy       = 'Ecop',
	kMsgPaste      = 'Epst',
	kMsgDuplicate  = 'Edup',
	kMsgMetronome  = 'Tmet',
	kMsgTempo      = 'Ttmp',
	kMsgTempoChange = 'Ttmc',
	kMsgAddMarker  = 'Tmkr',
	kMsgLastMarker = 'Tmkp',
	kMsgNextMarker = 'Tmkn',
	kMsgZoomIn     = 'Vzin',
	kMsgZoomOut    = 'Vzou',
	kMsgFit        = 'Vfit',
	kMsgVWheel     = 'Vwhl',
	kMsgSelect     = 'Esel', // "id": region that replaced the selected one; one for each of several
	kMsgSelectAll  = 'Esal',
};

RouteVector
SortedRoutes (ARDOUR::Session* session, bool with_master)
{
	/* with the order as it is now: the app thread can change it while this sorts */
	std::vector<std::pair<PresentationInfo::order_t, std::shared_ptr<Route> > > sorted;
	std::shared_ptr<Route>           master;
	std::shared_ptr<RouteList const> routes = session->get_routes ();
	for (auto const& r : *routes) {
		if (r->is_auditioner () || r->is_monitor () || r->is_surround_master ()) {
			continue;
		}
		if (r->is_master ()) {
			master = r;
			continue;
		}
		sorted.push_back (std::make_pair (r->presentation_info ().order (), r));
	}
	std::sort (sorted.begin (), sorted.end ());
	RouteVector out;
	for (auto const& r : sorted) {
		out.push_back (r.second);
	}
	if (with_master && master) {
		out.push_back (master);
	}
	return out;
}

/* a track's regions as the engine stacks them: the last one is on top */
static RegionList
RegionsByLayer (std::shared_ptr<Playlist> const& pl)
{
	RegionList out (*pl->region_list ());
	out.sort ([] (std::shared_ptr<Region> const& a, std::shared_ptr<Region> const& b) {
		return a->layer () < b->layer (); // stable: by position within a layer
	});
	return out;
}

/* Send a control change to the app thread (which owns the session event pool). */
static void
SetControl (std::shared_ptr<PBD::Controllable> c, double value)
{
	if (c) {
		RunInApp ([c, value] { c->set_value (value, PBD::Controllable::UseGroup); });
	}
}

/* ---- track header --------------------------------------------------------- */

class TrackHeader : public BView
{
public:
	/* drag: called with the pointer's height on the screen while the header is dragged, and when it's dropped */
	TrackHeader (std::shared_ptr<Route> route, int32 index, bool lane, BHandler* target, std::function<void (float, bool)> drag)
		: BView ("track_header", B_WILL_DRAW)
		, _route (route)
		, _track (std::dynamic_pointer_cast<Track> (route))
		, _drag (drag)
		, _last_user (0)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		SetExplicitSize (BSize (kHeaderWidth - 1, kRowHeight - 1));

		_name = NewRouteName (route);
		_name->SetFont (be_bold_font);
		_name->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, B_SIZE_UNSET));

		_rec  = Toggle (NewRecordButton ("rec", NULL), kMsgTrackRec, index);
		_mute = Toggle (new look::Button ("mute", "Mute", NULL, look::Button::Mute), kMsgTrackMute, index);
		_solo = Toggle (new look::Button ("solo", "Solo", NULL), kMsgTrackSolo, index);
		_lane = Toggle (new look::Button ("lane", "Automation", NULL), kMsgTrackLane, index);
		_rec->SetEnabled (_track != NULL);
		_solo->SetEnabled (!route->is_master ());
		Set (_lane, lane);

		BMessage* gain = new BMessage (kMsgTrackGain);
		gain->AddInt32 ("index", index);
		_gain = new TouchSlider ("gain", NULL, gain, 0, 1000, B_HORIZONTAL, B_TRIANGLE_THUMB);
		_gain->SetControl (route->gain_control ());
		_gain->SetModificationMessage (new BMessage (*gain));
		_gain->SetExplicitMinSize (BSize (110, B_SIZE_UNSET));
		_gain->SetToolTip ("Gain");
		_gain->SetBarThickness (4);

		_level = new TrackMeter (route);

		BLayoutBuilder::Group<> (this, B_HORIZONTAL, 2)
			.SetInsets (6, 3, 3, 3)
			.AddGroup (B_VERTICAL, 2)
				.AddGroup (B_HORIZONTAL, 3)
					.Add (_name)
					.Add (_gain)
				.End ()
				.AddGroup (B_HORIZONTAL, 3)
					.Add (_rec)
					.Add (_mute)
					.Add (_solo)
					.Add (_lane)
				.End ()
			.End ()
			.Add (_level);

		_targets.push_back (_rec);
		_targets.push_back (_mute);
		_targets.push_back (_solo);
		_targets.push_back (_lane);
		_targets.push_back (_gain);
		_target = target;
		Sync ();
	}

	void AttachedToWindow () override
	{
		BView::AttachedToWindow ();
		for (BControl* c : _targets) {
			c->SetTarget (_target);
		}
	}

	void Draw (BRect) override
	{
		if (look::Modern ()) {
			look::FillRound (this, BRect (0, 4, 2, Bounds ().bottom - 4), 1, look::RouteColor (*_route));
		}
		SetHighColor (look::Line ());
		StrokeLine (Bounds ().LeftBottom (), Bounds ().RightBottom ());
		StrokeLine (Bounds ().RightTop (), Bounds ().RightBottom ());
		if (_mark != MarkNone) {
			SetHighColor (look::Selected ());
			float y = _mark == MarkTop ? 0 : Bounds ().bottom - 2;
			FillRect (BRect (0, y, Bounds ().right, y + 2));
		}
	}

	/* the secondary button has the menu; dragging with the primary one moves the track */
	void MouseDown (BPoint where) override
	{
		if (Window ()->CurrentMessage ()->GetInt32 ("buttons", 0) & B_SECONDARY_MOUSE_BUTTON) {
			RouteMenu (this, where, _route);
		} else if (!_route->is_singleton ()) {
			_pressed = true;
			_from    = where.y;
			SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
		}
	}
	void MouseMoved (BPoint where, uint32, const BMessage*) override
	{
		if (_pressed && (_dragged || fabsf (where.y - _from) >= 4)) {
			_dragged = true;
			_drag (ConvertToScreen (where).y, false);
		}
	}
	void MouseUp (BPoint where) override
	{
		const bool dragged = _dragged;
		_pressed = _dragged = false;
		if (dragged) {
			_drag (ConvertToScreen (where).y, true);
		}
	}

	/* where a dragged track would go */
	enum Mark { MarkNone, MarkTop, MarkBottom };
	void SetMark (Mark mark)
	{
		if (mark != _mark) {
			_mark = mark;
			Invalidate ();
		}
	}

	void UserChanged () { _last_user = system_time (); }

	void Sync ()
	{
		_level->Sync ();
		if (system_time () - _last_user < 500000) {
			return; // let the engine apply the user's change first
		}
		if (_track) {
			Set (_rec, _track->rec_enable_control ()->get_value () > 0);
		}
		Set (_mute, _route->mute_control ()->get_value () > 0);
		Set (_solo, _route->solo_control ()->get_value () > 0);
		{
			int32 pos = lrint (1000 * gain_to_slider_position_with_max (_route->gain_control ()->get_value (), 2.0));
			if (pos != _gain->Value ()) {
				_gain->SetValue (pos);
			}
		}
		if (_route->name () != _name->Text ()) {
			_name->SetText (_route->name ().c_str ());
		}
	}

	std::shared_ptr<Route> route () const { return _route; }
	std::shared_ptr<Track> track () const { return _track; }
	BSlider*               gain () const { return _gain; }

private:
	BButton* Toggle (BButton* b, uint32 what, int32 index)
	{
		BMessage* m = new BMessage (what);
		m->AddInt32 ("index", index);
		b->SetMessage (m);
		b->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
		b->SetFont (be_plain_font);
		/* four in a row: narrower than a button wants to be */
		b->SetExplicitSize (BSize (ceilf (be_plain_font->StringWidth (b->Label ())) + 12, B_SIZE_UNSET));
		return b;
	}

	static void Set (BButton* b, bool on)
	{
		if ((b->Value () == B_CONTROL_ON) != on) {
			b->SetValue (on ? B_CONTROL_ON : B_CONTROL_OFF);
		}
	}

	std::shared_ptr<Route> _route;
	std::shared_ptr<Track> _track;
	BStringView*           _name;
	BButton*               _rec;
	BButton*               _mute;
	BButton*               _solo;
	BButton*               _lane;
	TouchSlider*           _gain;
	TrackMeter*            _level;
	std::vector<BControl*> _targets;
	BHandler*              _target;
	std::function<void (float, bool)> _drag;
	bool                   _pressed = false;
	bool                   _dragged = false;
	float                  _from    = 0;
	Mark                   _mark    = MarkNone;
	bigtime_t              _last_user;
};

typedef AutomationLane::Vector LaneVector;

/* ---- timeline ----------------------------------------------------------------- */

class TimelineView : public BView
{
public:
	TimelineView (ARDOUR::Session* session)
		: BView ("timeline", B_WILL_DRAW | B_FRAME_EVENTS | B_FULL_UPDATE_ON_RESIZE)
		, _session (session)
		, _ruler (session)
		, _scroll (0)
		, _playhead (0)
	{
		SetViewColor (B_TRANSPARENT_COLOR);
		SetExplicitMinSize (BSize (300, kRulerHeight + kRowHeight));
	}

	/* lanes: for each route, its automation lanes */
	void SetRoutes (RouteVector const& routes, std::vector<LaneVector> const& lanes)
	{
		_routes = routes;
		_lanes  = lanes;
		_lane   = NULL;
		_drag   = DragNone; // its row may be gone
		if (std::find (_routes.begin (), _routes.end (), _selected_track) == _routes.end ()) {
			_selected.reset ();
			_selected_track.reset ();
		}
		_selection.erase (std::remove_if (_selection.begin (), _selection.end (), [this] (RegionOnTrack const& r) { return RowOf (r.track) < 0; }),
		                  _selection.end ());
		_band = _area_drag = false;
		_area.tracks.erase (std::remove_if (_area.tracks.begin (), _area.tracks.end (), [this] (std::shared_ptr<Track> const& t) { return RowOf (t) < 0; }),
		                    _area.tracks.end ());
		_drop_line = -1;
		Invalidate ();
	}

	/* the area selected with Command and a drag; empty without one */
	Area const& SelectedArea () const { return _area; }

	/* from the start to the end of the selected area or regions; empty without any */
	void SelectedRange (samplepos_t& from, samplepos_t& to) const
	{
		from = to = 0;
		if (!_area.IsEmpty ()) {
			from = _area.start;
			to   = _area.end;
			return;
		}
		RegionSelection regions = Selection ();
		if (!regions.empty ()) {
			from = FirstPosition (regions);
			for (auto const& r : regions) {
				to = std::max (to, r.region->position_sample () + r.region->length_samples ());
			}
		}
	}

	/* a line above row i, where a dragged track would go; -1: none */
	void SetDropLine (int i)
	{
		if (i != _drop_line) {
			_drop_line = i;
			Invalidate ();
		}
	}

	/* the region last clicked, one of Selection () */
	std::shared_ptr<Region> Selected () const { return _selected; }
	std::shared_ptr<Track>  SelectedTrack () const { return _selected_track; }
	RegionSelection         Selection () const { return StillThere (_selection); }
	void SetSelection (RegionSelection const& selection)
	{
		_selection = selection;
		_drag      = DragNone;
		if (_selection.empty ()) {
			_selected.reset ();
			_selected_track.reset ();
		} else if (!IsIn (_selection, _selected)) {
			_selected       = _selection.back ().region;
			_selected_track = _selection.back ().track;
		}
		Invalidate ();
	}
	/* and no marker or automation point, which Delete would take first */
	void SelectRegions (RegionSelection const& selection)
	{
		ClearSelection ();
		SetSelection (selection);
	}
	/* all regions that touch a rectangle in view coordinates */
	RegionSelection RegionsIn (BRect r) const
	{
		RegionSelection out;
		for (size_t i = 0; i < _routes.size (); ++i) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_routes[i]);
			if (t && t->playlist ()) {
				std::shared_ptr<RegionList> regions = t->playlist ()->region_list ();
				for (auto const& reg : *regions) {
					if (RegionFrame (reg, RowTop (i)).Intersects (r)) {
						out.push_back ({ t, reg });
					}
				}
			}
		}
		return out;
	}
	RegionSelection AllRegions () const { return RegionsIn (BRect (-INFINITY, -INFINITY, INFINITY, INFINITY)); }
	int RowOf (std::shared_ptr<Track> const& t) const
	{
		auto it = std::find (_routes.begin (), _routes.end (), t);
		return it == _routes.end () ? -1 : it - _routes.begin ();
	}
	/* the MIDI track last clicked, else the first one */
	std::shared_ptr<Track> MidiTrackToEdit () const
	{
		std::shared_ptr<Track> first;
		for (size_t i = 0; i < _routes.size (); ++i) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_routes[i]);
			if (t && t->data_type () == DataType::MIDI && (!first || t == _clicked.lock ())) {
				first = t;
			}
		}
		return first;
	}
	/* the track last clicked, or NULL */
	std::shared_ptr<Track> ClickedTrack () const
	{
		std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_clicked.lock ());
		return t && RowOf (t) >= 0 ? t : NULL;
	}
	void ClearSelection ()
	{
		SetSelection (RegionSelection ()); // and stops a drag
		_area = Area ();
		_ruler.ClearSelection ();
		for (LaneVector const& lanes : _lanes) {
			for (auto const& l : lanes) {
				l->ClearSelection ();
			}
		}
		Invalidate ();
	}

	/* a row is the track with its automation lanes, if any are shown */
	float RowHeight (size_t i) const { return kRowHeight + _lanes[i].size () * kLaneHeight; }
	/* in view coordinates; the end of the last one for i = number of rows */
	float RowTop (size_t i) const
	{
		float y = kRulerHeight - _vscroll;
		for (size_t n = 0; n < i; ++n) {
			y += RowHeight (n);
		}
		return y;
	}
	/* the row at y, or -1 */
	int RowAt (float y) const
	{
		for (size_t i = 0; i < _routes.size (); ++i) {
			if (y >= RowTop (i) && y < RowTop (i + 1)) {
				return i;
			}
		}
		return -1;
	}
	/* the lane at y, or NULL */
	std::shared_ptr<AutomationLane> LaneAt (float y, BRect& frame) const
	{
		int i = y < kRulerHeight ? -1 : RowAt (y);
		int n = i < 0 ? -1 : floorf ((y - RowTop (i) - kRowHeight) / kLaneHeight);
		if (n < 0 || n >= (int)_lanes[i].size ()) {
			return NULL;
		}
		frame = LaneFrame (i, n);
		return _lanes[i][n];
	}
	/* the nth lane of row i */
	BRect LaneFrame (size_t i, size_t n) const
	{
		float y = RowTop (i) + kRowHeight + n * kLaneHeight;
		return BRect (Bounds ().left, y, Bounds ().right, y + kLaneHeight - 1);
	}
	TimeScale Scale () const { return { _pps / (double)_session->nominal_sample_rate (), _scroll }; }

	/* deletes the selected marker or automation point; false if there is none */
	bool DeletePoint ()
	{
		if (_ruler.DeleteSelected ()) {
			return true;
		}
		for (LaneVector const& lanes : _lanes) {
			for (auto const& l : lanes) {
				if (l->DeletePoint ()) {
					return true;
				}
			}
		}
		return false;
	}

	/* select the regions with these "id"s, wherever they are now */
	void Select (BMessage const* msg)
	{
		std::set<std::string> ids;
		const char*           id;
		for (int32 i = 0; msg->FindString ("id", i, &id) == B_OK; ++i) {
			ids.insert (id);
		}
		RegionSelection found;
		for (auto const& r : _routes) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
			if (!t || !t->playlist ()) {
				continue;
			}
			std::shared_ptr<RegionList> regions = t->playlist ()->region_list ();
			for (auto const& reg : *regions) {
				if (ids.count (reg->id ().to_s ())) {
					found.push_back ({ t, reg });
				}
			}
		}
		if (!found.empty ()) {
			SelectRegions (found);
		}
	}

	/* the topmost region under a point, and its track */
	bool RegionAt (BPoint where, std::shared_ptr<Region>& reg, std::shared_ptr<Track>& track) const
	{
		int i = RowAt (where.y);
		if (where.y < kRulerHeight || i < 0 || where.y >= RowTop (i) + kRowHeight) {
			return false;
		}
		track = std::dynamic_pointer_cast<Track> (_routes[i]);
		if (!track || !track->playlist ()) {
			return false;
		}
		samplepos_t s = Sample (where.x);
		RegionList  regions = RegionsByLayer (track->playlist ());
		for (auto it = regions.rbegin (); it != regions.rend (); ++it) {
			if (s >= (*it)->position_sample () && s < (*it)->position_sample () + (*it)->length_samples ()) {
				reg = *it;
				return true;
			}
		}
		return false;
	}
	void SetScroll (float x) { _scroll = x; Invalidate (); }
	float Scroll () const { return _scroll; }

	float PixelsPerSec () const { return _pps; }
	void  SetPixelsPerSec (float pps) { _pps = std::min (4000.f, std::max (kLeastPixelsPerSec, pps)); }
	void  SetVScroll (float y) { _vscroll = y; Invalidate (); }
	float VScroll () const { return _vscroll; }
	float ContentHeight () const { return RowTop (_routes.size ()) - RowTop (0); }

	/* zoom by factor, keeping the time under anchor_x (view coordinates) in place;
	 * returns the new scroll offset */
	float Zoom (float factor, float anchor_x)
	{
		double t = (anchor_x + _scroll) / _pps;
		SetPixelsPerSec (_pps * factor);
		_scroll  = std::max (0., t * _pps - anchor_x);
		Invalidate ();
		return _scroll;
	}

	/* the whole session in the view */
	void Fit ()
	{
		const double seconds = End () / (double)_session->nominal_sample_rate ();
		if (seconds > 0) {
			SetPixelsPerSec ((Bounds ().Width () - 8) / seconds);
		}
		SetScroll (0);
	}

	float X (samplepos_t s) const { return s * _pps / _session->nominal_sample_rate () - _scroll; }
	samplepos_t Sample (float x) const
	{
		double s = (x + _scroll) * _session->nominal_sample_rate () / _pps;
		return s < 0 ? 0 : (samplepos_t)s;
	}

	/* of the last region */
	samplepos_t End () const
	{
		samplepos_t end = 0;
		for (auto const& r : _routes) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
			if (t && t->playlist ()) {
				std::shared_ptr<RegionList> regions = t->playlist ()->region_list ();
				for (auto const& reg : *regions) {
					end = std::max (end, reg->position_sample () + reg->length_samples ());
				}
			}
		}
		return end;
	}

	/* the session's length in pixels, with room after the last region */
	float ContentWidth () const
	{
		samplepos_t end = std::max (End (), _session->audible_sample ());
		return std::max (60.f * _pps, (end / (float)_session->nominal_sample_rate () + 10.f) * _pps);
	}

	/* changes when regions are added, moved, resized or removed */
	uint64 RegionSignature () const
	{
		uint64 sig = _routes.size ();
		for (LaneVector const& lanes : _lanes) {
			sig = sig * 31 + lanes.size ();
			for (auto const& l : lanes) {
				sig = sig * 31 + l->Signature ();
			}
		}
		for (auto const& r : _routes) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
			if (t && t->playlist ()) {
				std::shared_ptr<RegionList> regions = t->playlist ()->region_list ();
				for (auto const& reg : *regions) {
					sig = sig * 31 + (addr_t)reg.get () + reg->position_sample () * 7 + reg->length_samples () + reg->muted () + reg->layer () * 13 + NotesSignature (reg) + FadeSignature (reg) + GainSignature (reg);
				}
			}
		}
		if (Location* loop = _session->locations ()->auto_loop_location ()) {
			sig = (sig * 31 + loop->start_sample ()) * 31 + loop->end_sample ();
		}
		return sig * 31 + PunchSignature (_session);
	}

	/* redraw only the old and new playhead columns while rolling */
	void MovePlayhead ()
	{
		if (_ruler.Changed ()) {
			Invalidate ();
		}
		float old = floorf (X (_playhead));
		_playhead = _session->audible_sample ();
		float x   = floorf (X (_playhead));
		if (x != old) {
			Invalidate (BRect (old - 1, 0, old + 1, Bounds ().bottom));
			Invalidate (BRect (x - 1, 0, x + 1, Bounds ().bottom));
		}
	}

	void Draw (BRect update) override
	{
		Temporal::TempoMap::fetch (); // the first draw can come before the first pulse
		BRect     b    = Bounds ();
		const bool modern = look::Modern ();
		rgb_color  base   = look::Document ();
		rgb_color  line   = look::Line ();
		std::shared_ptr<Route> clicked = _clicked.lock ();

		/* rows and regions */
		PushState ();
		BRegion below (BRect (b.left, kRulerHeight, b.right, b.bottom));
		ConstrainClippingRegion (&below);
		float y = kRulerHeight - _vscroll;
		for (size_t i = 0; i < _routes.size (); y += RowHeight (i++)) {
			BRect row (b.left, y, b.right, y + kRowHeight - 1);
			if (modern) {
				SetHighColor (_routes[i] == clicked ? make_color (17, 26, 47) : base); // the mockup's selected row
			} else {
				SetHighColor (i % 2 ? tint_color (base, 1.04) : base);
			}
			FillRect (row & update);
			SetHighColor (line);
			StrokeLine (row.LeftBottom (), row.RightBottom ());
			for (size_t n = 0; n < _lanes[i].size (); ++n) {
				_lanes[i][n]->Draw (this, LaneFrame (i, n), update, Scale ());
			}

			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_routes[i]);
			if (!t || !t->playlist ()) {
				continue;
			}
			for (auto const& reg : RegionsByLayer (t->playlist ())) {
				if (_drag == DragNone || !IsIn (_selection, reg)) {
					DrawRegion (reg, y, update, *t);
				}
			}
		}
		if (y <= b.bottom) {
			SetHighColor (modern ? base : tint_color (base, B_DARKEN_1_TINT));
			FillRect (BRect (b.left, y, b.right, b.bottom) & update);
		}
		if (_drag != DragNone && _selected) { // above every row they're dragged over
			int down = _drag_row - RowOf (_selected_track);
			for (auto const& r : _selection) {
				DrawRegion (r.region, RowTop (RowOf (r.track) + down), update, *r.track);
			}
		}
		if (_band) {
			SetDrawingMode (B_OP_ALPHA);
			SetBlendingMode (B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
			rgb_color color = modern ? look::kAccent : ui_color (B_NAVIGATION_BASE_COLOR);
			color.alpha     = 60;
			SetHighColor (color);
			FillRect (BandFrame ());
			color.alpha = 200;
			SetHighColor (color);
			StrokeRect (BandFrame ());
			SetDrawingMode (B_OP_COPY);
		}
		if (!_area.IsEmpty ()) {
			SetDrawingMode (B_OP_ALPHA);
			SetBlendingMode (B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
			rgb_color color = look::Selected ();
			for (auto const& t : _area.tracks) {
				float top = RowTop (RowOf (t));
				BRect frame (X (_area.start), top, X (_area.end), top + kRowHeight - 2);
				color.alpha = 70;
				SetHighColor (color);
				FillRect (frame & update);
				color.alpha = 220;
				SetHighColor (color);
				StrokeRect (frame);
			}
			SetDrawingMode (B_OP_COPY);
		}
		if (_drop_line >= 0) {
			SetHighColor (look::Selected ());
			float top = RowTop (_drop_line);
			FillRect (BRect (b.left, top - 1, b.right, top + 1));
		}
		PopState ();

		/* ruler */
		BRect ruler (b.left, 0, b.right, kTimeRulerHeight - 1);
		SetHighColor (look::Ruler ());
		FillRect (ruler & update);
		SetHighColor (look::RulerText ());
		SetFont (be_plain_font);
		SetFontSize (be_plain_font->Size () * 0.85);
		/* minor ticks at least 14 px apart, a label every 5 (room for "0:00.00") */
		static const double steps[] = { 0.01, 0.02, 0.1, 0.2, 1, 2, 6, 12, 60, 120, 600 };
		double step = steps[sizeof (steps) / sizeof (steps[0]) - 1];
		for (double st : steps) {
			if (st * _pps >= 14) {
				step = st;
				break;
			}
		}
		for (long n = std::max (0L, (long)(_scroll / _pps / step)); ; ++n) {
			float x = n * step * _pps - _scroll;
			if (x > b.right) {
				break;
			}
			bool major = n % 5 == 0;
			if (modern) {
				SetHighColor (major ? look::kAccentLine : look::Mix (look::kAccentDim, look::kAccentLine, 0.6));
			}
			StrokeLine (BPoint (x, (modern && major) ? 0 : kTimeRulerHeight - (major ? 9 : 4)), BPoint (x, kTimeRulerHeight - 1));
			if (major) {
				SetHighColor (look::RulerText ());
				double  t = n * step;
				int     m = (int)(t / 60);
				BString label;
				if (step < 0.2) {
					label.SetToFormat ("%d:%05.2f", m, t - m * 60);
				} else {
					label.SetToFormat ("%d:%02d", m, (int)(t - m * 60 + 0.5));
				}
				DrawString (label, BPoint (x + 3, kTimeRulerHeight - 8));
			}
		}
		SetHighColor (line);
		StrokeLine (BPoint (b.left, kTimeRulerHeight - 1), BPoint (b.right, kTimeRulerHeight - 1));

		_ruler.Draw (this, update, Scale ());

		/* loop range on the ruler */
		samplepos_t loop_start, loop_end;
		if (LoopRange (loop_start, loop_end)) {
			float l = X (loop_start), r = X (loop_end);
			SetHighColor (modern ? make_color (61, 220, 151) : make_color (90, 170, 90));
			FillRect (BRect (l, 1, r, 4) & update);
		}
		DrawPunch (this, _session, Scale (), update);

		/* playhead */
		/* where MovePlayhead () put it, not where it is by now: a line drawn (or
		 * clipped away) anywhere else would never be erased */
		float playhead = floorf (X (_playhead));
		if (modern) { // 2 px, as wide as Pulse () erases
			SetHighColor (_session->actively_recording () ? look::kRecord : look::kText);
			FillRect (BRect (playhead, 0, playhead + 1, b.bottom));
			return;
		}
		SetHighColor (_session->actively_recording () ? (rgb_color) { 220, 40, 40, 255 } : (rgb_color) { 230, 60, 40, 255 });
		StrokeLine (BPoint (playhead, 0), BPoint (playhead, b.bottom));
	}

	/* a region's box in the row starting at y */
	BRect RegionFrame (std::shared_ptr<Region> const& reg, float y) const
	{
		const float left = X (reg->position_sample ());
		return BRect (left, y + 3, // a short one too, or it is neither seen nor selected
		              std::max (left, X (reg->position_sample () + reg->length_samples ()) - 1), y + kRowHeight - 5);
	}

	/* the fade handle under a point of a region */
	FadeEnd FadeHandle (BPoint where, std::shared_ptr<Region> const& reg) const
	{
		return FadeHandleAt (reg, RegionFrame (reg, RowTop (RowAt (where.y))), Scale ().pixels_per_sample, where);
	}

	/* one region in the row starting at y, shown as the current drag would leave it */
	void DrawRegion (std::shared_ptr<Region> const& reg, float y, BRect update, Track const& track)
	{
		bool  sel = IsIn (_selection, reg);
		BRect r    = RegionFrame (reg, y);
		BRect wave = r; // the untrimmed region: trimming doesn't move the audio
		if (sel && _drag == DragMove) {
			r.OffsetBy (_drag_dx, 0);
			wave = r;
		} else if (sel && _drag == DragStart) {
			r.left += _drag_dx;
		} else if (sel && _drag == DragEnd) {
			r.right += _drag_dx;
		}
		if (!r.Intersects (update)) {
			return;
		}
		const bool  modern = look::Modern ();
		const float round  = modern ? 6 : 3;
		rgb_color   ink    = { 225, 235, 250, 255 }; // of the waveform and the notes
		rgb_color   fill   = { 96, 140, 190, 255 };
		rgb_color   edge;
		if (modern) {
			/* a dark card in the track's colour */
			rgb_color color = reg->muted () ? look::kMuted : look::RouteColor (track);
			fill = look::Mix (look::kCard, color, 0.14);
			edge = look::Mix (look::kBorder, color, 0.5);
			ink  = look::Mix (color, look::kText, 0.2);
		} else {
			if (reg->muted ()) {
				fill = (rgb_color) { 160, 160, 160, 255 };
			}
			edge = tint_color (fill, B_DARKEN_3_TINT);
		}
		SetHighColor (fill);
		FillRoundRect (r, round, round);
		SetHighColor (edge);
		StrokeRoundRect (r, round, round);
		DrawWaveform (reg, wave, r & update, ink);
		DrawRegionNotes (this, reg, wave, r & update, _pps / _session->nominal_sample_rate (), ink);
		DrawFades (this, reg, r, update, Scale ().pixels_per_sample, sel && _drag == DragFade ? _fade : FadeNone, _fade_length);
		if (sel) {
			SetHighColor (look::Selected ());
			SetPenSize (2);
			StrokeRoundRect (r.InsetByCopy (1, 1), round, round);
			SetPenSize (1);
		}
		SetHighColor (modern ? look::kText : make_color (255, 255, 255));
		PushState ();
		BRegion clip (r.InsetByCopy (2, 0));
		ConstrainClippingRegion (&clip);
		if (modern) {
			SetDrawingMode (B_OP_OVER);
		}
		DrawString (RegionLabel (reg).c_str (), BPoint (r.left + (HasFadeHandles (reg, r) ? 18 : 4), r.top + 13));
		PopState ();
	}

	/* peaks of the first channel, one column per pixel, from the peak files
	 * libardour keeps next to the sources */
	void DrawWaveform (std::shared_ptr<Region> const& reg, BRect r, BRect update, rgb_color ink)
	{
		std::shared_ptr<AudioRegion> ar = std::dynamic_pointer_cast<AudioRegion> (reg);
		BRect visible = r & update;
		if (!ar || !visible.IsValid () || visible.Width () < 1) {
			return;
		}
		/* Columns count from the region's start, so redrawing a few gives the same as
		 * redrawing all. The first and last ones read can be made from too few samples,
		 * or empty (max -1, min 1): read two more on both sides. */
		double      spp   = _session->nominal_sample_rate () / _pps;
		int         first = std::max (0, (int)floorf (visible.left - r.left));
		int         last  = (int)ceilf (visible.right - r.left);
		int         from  = std::max (0, first - 2);
		int         n     = last - from + 3;
		std::vector<PeakData> peaks (n);
		samplecnt_t got   = ar->read_peaks (&peaks[0], n, ar->start_sample () + (samplecnt_t)(from * spp), (samplecnt_t)(n * spp), 0, spp);
		float mid  = (r.top + 16 + r.bottom) / 2;
		float half = (r.bottom - r.top - 18) / 2;
		SetHighColor (ink);
		for (samplecnt_t i = first - from; i < got && i <= last - from; ++i) {
			if (peaks[i].max < peaks[i].min) {
				continue;
			}
			float x  = r.left + from + i;
			float hi = std::min (1.f, std::max (-1.f, peaks[i].max));
			float lo = std::min (1.f, std::max (-1.f, peaks[i].min));
			StrokeLine (BPoint (x, mid - hi * half), BPoint (x, mid - lo * half));
		}
	}

	void MouseDown (BPoint where) override
	{
		MakeFocus (true);
		SetSelection (Selection ()); // without what an edit has removed
		std::shared_ptr<Region> reg;
		std::shared_ptr<Track>  track;
		int32                   clicks = 1;
		Window ()->CurrentMessage ()->FindInt32 ("clicks", &clicks);
		if (_ruler.MouseDown (this, where, Scale (), clicks)) {
			return; // the selected region stays, to split it there
		}
		if (RowAt (where.y) >= 0 && where.y >= kRulerHeight) {
			_clicked = _routes[RowAt (where.y)];
		}
		if (where.y >= kRulerHeight && RowAt (where.y) >= 0 && (modifiers () & B_COMMAND_KEY)) {
			ClearSelection ();
			_area_drag = true;
			_area_row  = RowAt (where.y);
			_area_from = Snapped (Sample (where.x));
			_drag_from = where.x;
			SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
			return;
		}
		BRect                           frame;
		std::shared_ptr<AutomationLane> lane = LaneAt (where.y, frame);
		if (lane) {
			ClearSelection ();
			if (lane->MouseDown (where, frame, Scale (), clicks)) {
				_lane       = lane;
				_lane_frame = frame;
				SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
				return;
			}
		}
		const bool shift = Window ()->CurrentMessage ()->GetInt32 ("modifiers", 0) & B_SHIFT_KEY;
		if (RegionAt (where, reg, track)) {
			if (shift) { // adds it to the others, or takes it out
				RegionSelection now = _selection;
				if (IsIn (now, reg)) {
					now.erase (std::remove_if (now.begin (), now.end (), [&reg] (RegionOnTrack const& r) { return r.region == reg; }), now.end ());
				} else {
					now.push_back ({ track, reg });
				}
				SelectRegions (now);
				return;
			}
			/* on one of several: they all move, or stay selected for the menu; else, only this one */
			_was_selected = _selection.size () > 1 && IsIn (_selection, reg) && DragAt (where, reg) == DragMove
			                && FadeHandle (where, reg) == FadeNone && clicks == 1;
			if (!_was_selected) {
				SelectRegions ({ { track, reg } });
			}
			if (clicks == 2 && reg->data_type () == DataType::MIDI) {
				ARDOUR::Session* session = _session;
				RunInApp ([session, track, reg] { OpenPianoRoll (session, track, reg); });
				return;
			}
			/* click selects a region; dragging an edge trims it, a handle at the top
			 * sets a fade, dragging the rest moves it along its track or to another one */
			_selected       = reg;
			_selected_track = track;
			_fade           = FadeHandle (where, reg);
			if ((Window ()->CurrentMessage ()->GetInt32 ("buttons", 0) & B_SECONDARY_MOUSE_BUTTON)) {
				Invalidate ();
				FadeMenu (this, where, _session, reg, _fade);
				return;
			}
			_drag           = _fade != FadeNone ? DragFade : DragAt (where, reg);
			_fade_length    = FadeLength (reg, _fade);
			_drag_from      = where.x;
			_drag_dx        = 0;
			_drag_row       = RowAt (where.y);
			SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
			Invalidate ();
			return;
		}
		if (!shift && where.y >= kRulerHeight) { // the ruler only moves the playhead, to split the selection there
			ClearSelection ();
		}
		if (clicks == 2 && !shift && !lane && where.y >= kRulerHeight && RowAt (where.y) >= 0) {
			std::shared_ptr<Track> to      = ClickedTrack ();
			samplepos_t            at      = Sample (where.x);
			ARDOUR::Session*       session = _session;
			if (to && to->data_type () == DataType::MIDI) {
				RunInApp ([session, to, at] { CreateMidiRegion (session, to, at); });
			}
			return;
		}
		if (where.y >= kRulerHeight) {
			/* dragging draws a rectangle that selects; a click moves the playhead, in MouseUp () */
			_banding     = true;
			_band_shift  = shift;
			_band_start  = Sample (where.x);
			_band_y      = where.y + _vscroll;
			_band_from   = _band_to = where;
			_band_others = _selection;
			SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
			return;
		}
		if (where.y < kTimeRulerHeight) {
			/* a click moves the playhead, in MouseUp (); a drag makes the loop range, or
			 * from one of its ends moves that */
			samplepos_t start = 0, end = 0;
			int         on    = LoopEndAt (where);
			LoopRange (start, end);
			_loop_drag = LoopPressed;
			_loop_from = on < 0 ? end : on > 0 ? start : Snapped (Sample (where.x));
			_drag_from = where.x;
			SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
			return;
		}
		Locate (where);
	}

	void Locate (BPoint where)
	{
		samplepos_t      s       = Snapped (Sample (where.x));
		ARDOUR::Session* session = _session;
		RunInApp ([session, s] { session->request_locate (s); });
	}

	void MessageReceived (BMessage* msg) override
	{
		float dy = 0;
		if (msg->what == B_MOUSE_WHEEL_CHANGED && (modifiers () & B_COMMAND_KEY) && msg->FindFloat ("be:wheel_delta_y", &dy) == B_OK && dy != 0) {
			BPoint   where;
			uint32   buttons;
			GetMouse (&where, &buttons, false);
			BMessage zoom (dy < 0 ? kMsgZoomIn : kMsgZoomOut);
			zoom.AddFloat ("anchor", where.x);
			Window ()->PostMessage (&zoom);
			return;
		}
		if (msg->what == B_MOUSE_WHEEL_CHANGED && msg->FindFloat ("be:wheel_delta_y", &dy) == B_OK && dy != 0) {
			BMessage wheel (kMsgVWheel);
			wheel.AddFloat ("dy", dy);
			Window ()->PostMessage (&wheel);
			return;
		}
		if (msg->WasDropped () && msg->HasRef ("refs")) { // files from Tracker: onto a track, or a new one below
			BPoint                 where = ConvertFromScreen (msg->DropPoint ());
			int                    row   = where.y < kRulerHeight ? -1 : RowAt (where.y);
			std::shared_ptr<Track> to    = row < 0 ? NULL : std::dynamic_pointer_cast<Track> (_routes[row]);
			samplepos_t      at      = Snapped (Sample (where.x));
			ARDOUR::Session* session = _session;
			BMessage         refs (*msg);
			RunInApp ([session, refs, to, at] { ImportRefs (session, &refs, to, at); });
			return;
		}
		BView::MessageReceived (msg);
	}

	void MouseMoved (BPoint where, uint32, const BMessage*) override
	{
		if (_ruler.MouseMoved (this, where, Scale ())) {
			return;
		}
		if (_lane) {
			_lane->MouseMoved (where, _lane_frame, Scale ());
			Invalidate ();
			return;
		}
		if (_loop_drag != LoopNone) {
			if (_loop_drag == LoopDragged || fabsf (where.x - _drag_from) >= 3) {
				_loop_drag = LoopDragged;
				_loop_to   = Snapped (Sample (where.x));
				Invalidate (BRect (Bounds ().left, 0, Bounds ().right, kTimeRulerHeight));
			}
			return;
		}
		if (_area_drag) {
			DragArea (where);
			return;
		}
		if (_drag == DragNone) {
			if (_banding) {
				DragBand (where);
				return;
			}
			std::shared_ptr<Region> reg;
			std::shared_ptr<Track>  track;
			bool edge = LoopEndAt (where) != 0
			            || (RegionAt (where, reg, track) && (DragAt (where, reg) != DragMove || FadeHandle (where, reg) != FadeNone));
			if (edge != _edge_cursor) {
				_edge_cursor = edge;
				BCursor cursor (edge ? B_CURSOR_ID_RESIZE_EAST_WEST : B_CURSOR_ID_SYSTEM_DEFAULT);
				SetViewCursor (&cursor);
			}
			return;
		}
		if (_drag == DragFade) {
			samplecnt_t length = FadeLength (_selected, _fade);
			if (fabsf (where.x - _drag_from) >= 2) {
				samplepos_t by = llrint ((where.x - _drag_from) / Scale ().pixels_per_sample);
				length         = FadeLimit (_selected, _fade, length + (_fade == FadeIn ? by : -by));
			}
			if (length != _fade_length) {
				_fade_length = length;
				Invalidate ();
			}
			return;
		}
		float dx  = X (_selected->position_sample () + DragSamples (where.x)) - X (_selected->position_sample ());
		int   row = _drag_row;
		if (_drag == DragMove && RowAt (where.y) >= 0 && FitBelow (RowAt (where.y) - RowOf (_selected_track))) {
			row = RowAt (where.y);
		}
		if (dx != _drag_dx || row != _drag_row) {
			_drag_dx  = dx;
			_drag_row = row;
			Invalidate ();
		}
	}

	void MouseUp (BPoint where) override
	{
		if (_ruler.MouseUp (this, where, Scale ())) {
			return;
		}
		if (_lane) {
			MouseMoved (where, B_INSIDE_VIEW, NULL);
			_lane->MouseUp ();
			_lane = NULL;
			return;
		}
		if (_loop_drag != LoopNone) {
			MouseMoved (where, B_INSIDE_VIEW, NULL);
			const bool dragged = _loop_drag == LoopDragged;
			_loop_drag = LoopNone;
			Invalidate ();
			if (!dragged) {
				Locate (where);
			} else if (_loop_from != _loop_to) {
				samplepos_t      start = std::min (_loop_from, _loop_to), end = std::max (_loop_from, _loop_to);
				ARDOUR::Session* session = _session;
				RunInApp ([session, start, end] { SetLoopRange (session, start, end); });
			}
			return;
		}
		if (_area_drag) {
			_area_drag = false;
			return;
		}
		if (_banding) {
			_banding = false;
			if (_band) {
				_band = false;
				Invalidate ();
			} else if (!_band_shift) {
				Locate (_band_from);
			}
			return;
		}
		if (_drag == DragNone) {
			return;
		}
		MouseMoved (where, B_INSIDE_VIEW, NULL);
		DragKind    drag = _drag;
		samplepos_t by   = fabsf (where.x - _drag_from) < 2 ? 0 : DragSamples (where.x);
		_drag    = DragNone;
		_drag_dx = 0;
		Invalidate ();

		std::shared_ptr<Region> reg     = _selected;
		std::shared_ptr<Track>  from    = _selected_track;
		ARDOUR::Session*        session = _session;
		if (drag == DragFade) {
			FadeEnd     end    = _fade;
			samplecnt_t length = _fade_length;
			if (length != FadeLength (reg, end)) {
				RunInApp ([session, reg, end, length] { SetFadeLength (session, reg, end, length); });
			}
			return;
		}
		if (drag == DragMove) {
			int down = _drag_row - RowOf (from);
			if (by == 0 && down == 0) {
				if (_was_selected) { // a click on one of several
					SetSelection ({ { from, reg } });
				}
				return;
			}
			RegionSelection                      moved = _selection;
			std::vector<std::shared_ptr<Track> > tracks;
			for (auto const& r : moved) {
				tracks.push_back (std::dynamic_pointer_cast<Track> (_routes[RowOf (r.track) + down]));
			}
			BMessenger me (this);
			RunInApp ([session, moved, tracks, reg, by, me] { MoveRegions (session, moved, tracks, reg, by, me, kMsgSelect); });
			return;
		}
		if (by == 0) {
			return; // a click only selects
		}
		RunInApp ([session, reg, from, drag, by] {
			EditPlaylists (session, "trim region", { from->playlist () }, [session, reg, drag, by] {
				samplepos_t start = reg->position_sample ();
				if (drag == DragStart) {
					reg->trim_front (timepos_t (start + by));
					FixNegativeStart (session, reg);
				} else {
					reg->trim_end (timepos_t (start + reg->length_samples () + by));
				}
			});
		});
	}

private:
	enum DragKind { DragNone, DragMove, DragStart, DragEnd, DragFade };

	/* whether every selected region has a track of its type so many rows below its own */
	bool FitBelow (int down) const
	{
		for (auto const& r : _selection) {
			int                    row = RowOf (r.track) + down;
			std::shared_ptr<Track> t   = row >= 0 && row < (int)_routes.size () ? std::dynamic_pointer_cast<Track> (_routes[row]) : NULL;
			if (!t || !t->playlist () || t->data_type () != r.region->data_type ()) {
				return false;
			}
		}
		return true;
	}

	/* the loop range, as a drag would leave it; false without one */
	bool LoopRange (samplepos_t& start, samplepos_t& end) const
	{
		if (_loop_drag == LoopDragged) {
			start = std::min (_loop_from, _loop_to);
			end   = std::max (_loop_from, _loop_to);
			return true;
		}
		Location* loop = _session->locations ()->auto_loop_location ();
		if (loop) {
			start = loop->start_sample ();
			end   = loop->end_sample ();
		}
		return loop != NULL;
	}
	/* on the start (-1) or the end (1) of the loop's bar in the ruler, or not (0) */
	int LoopEndAt (BPoint where) const
	{
		samplepos_t start, end;
		if (where.y < 0 || where.y > 9 || !LoopRange (start, end)) {
			return 0;
		}
		return fabsf (where.x - X (end)) <= 5 ? 1 : fabsf (where.x - X (start)) <= 5 ? -1 : 0;
	}

	void DragArea (BPoint to)
	{
		if (_area.IsEmpty () && fabsf (to.x - _drag_from) < 3) {
			return;
		}
		samplepos_t at  = Snapped (Sample (to.x));
		int         row = to.y < RowTop (0) ? 0 : RowAt (to.y) < 0 ? (int)_routes.size () - 1 : RowAt (to.y);
		_area.start = std::min (at, _area_from);
		_area.end   = std::max (at, _area_from);
		_area.tracks.clear ();
		for (int i = std::min (row, _area_row); i <= std::max (row, _area_row); ++i) {
			std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_routes[i]);
			if (t && t->playlist ()) {
				_area.tracks.push_back (t);
			}
		}
		Invalidate ();
	}

	/* shortcut: the view doesn't scroll when the pointer leaves it; add that when long
	 * selections turn out to be common (zooming out does it now) */
	void DragBand (BPoint to)
	{
		if (!_band && fabsf (to.x - _band_from.x) < 3 && fabsf (to.y - _band_from.y) < 3) {
			return;
		}
		_band_to = to;
		RegionSelection now = _band_others;
		_band = true;
		for (auto const& r : RegionsIn (BandFrame ())) {
			if (!IsIn (now, r.region)) {
				now.push_back (r);
			}
		}
		SelectRegions (now);
	}
	BRect BandFrame () const // from its start in the session, wherever that has scrolled to
	{
		float x = floorf (X (_band_start)), y = _band_y - _vscroll;
		return BRect (std::min (x, _band_to.x), std::min (y, _band_to.y), std::max (x, _band_to.x), std::max (y, _band_to.y));
	}

	/* what dragging from here does: the outer 6 pixels trim, if there's room to grab the middle */
	DragKind DragAt (BPoint where, std::shared_ptr<Region> const& reg) const
	{
		float left = X (reg->position_sample ()), right = X (reg->position_sample () + reg->length_samples ());
		if (right - left < 18) {
			return DragMove;
		}
		return where.x < left + 6 ? DragStart : where.x > right - 6 ? DragEnd : DragMove;
	}

	/* how far the drag to x moves the region or its edge, kept within the
	 * session, the region's audio and at least 10 ms of length */
	samplepos_t DragSamples (float x) const
	{
		samplepos_t by     = llrint ((x - _drag_from) * _session->nominal_sample_rate () / _pps);
		samplepos_t pos    = _selected->position_sample ();
		samplecnt_t length = _selected->length_samples ();
		if (fabsf (x - _drag_from) >= 2) { // else it's a click
			samplepos_t edge = _drag == DragEnd ? pos + length : pos;
			by               = Snapped (std::max<samplepos_t> (0, edge + by)) - edge;
		}
		samplecnt_t least  = std::min<samplecnt_t> (length, _session->nominal_sample_rate () / 100);
		bool        audio  = _selected->data_type () == DataType::AUDIO;
		if (_drag == DragMove || !audio) {
			by = std::max (by, _drag == DragEnd ? least - length : _drag == DragMove ? -FirstPosition (_selection) : -pos);
		} else if (_drag == DragStart) {
			by = std::max (by, -std::min (pos, _selected->start_sample ()));
		} else {
			samplecnt_t tail = _selected->source_length (0).samples () - _selected->start_sample () - length;
			by = std::max (least - length, std::min (by, std::max<samplecnt_t> (0, tail)));
		}
		return _drag == DragStart ? std::min (by, length - least) : by;
	}

	ARDOUR::Session*        _session;
	RouteVector             _routes;
	std::vector<LaneVector> _lanes;
	BRect                   _lane_frame; // of _lane
	SongRuler               _ruler;
	std::shared_ptr<AutomationLane> _lane; // a point in it is being dragged
	float                   _scroll;
	samplepos_t             _playhead; // as drawn
	std::shared_ptr<Region> _selected;
	std::shared_ptr<Track>  _selected_track;
	RegionSelection         _selection; // with _selected
	bool                    _was_selected = false; // the clicked region, with others
	bool                    _banding   = false; // the button went down on empty space
	bool                    _band      = false; // and a selection rectangle is being drawn
	bool                    _band_shift = false;
	samplepos_t             _band_start = 0;
	float                   _band_y    = 0; // with _vscroll
	BPoint                  _band_from, _band_to;
	RegionSelection         _band_others; // selected before, with Shift
	Area                    _area;
	bool                    _area_drag = false;
	samplepos_t             _area_from = 0;
	int                     _area_row  = 0;
	enum { LoopNone, LoopPressed, LoopDragged } _loop_drag = LoopNone;
	samplepos_t             _loop_from = 0; // the end that stays
	samplepos_t             _loop_to   = 0;
	int                     _drop_line = -1;
	DragKind                _drag      = DragNone;
	int                     _drag_row  = 0;
	FadeEnd                 _fade      = FadeNone; // the one being dragged
	samplecnt_t             _fade_length = 0;
	std::weak_ptr<Route>    _clicked; // the track or bus last clicked
	bool                    _edge_cursor = false;
	float                   _drag_from = 0;
	float                   _drag_dx   = 0;
	float                   _pps       = kDefaultPixelsPerSec;
	float                   _vscroll   = 0;
};

/* ---- editor window ------------------------------------------------------- */

static BMenuItem*
Item (const char* label, uint32 what, char shortcut = 0, uint32 modifiers = 0, BHandler* target = NULL)
{
	BMenuItem* item = new BMenuItem (label, new BMessage (what), shortcut, modifiers);
	if (target) {
		item->SetTarget (target);
	}
	return item;
}

/* the modern look's toolbar: a line under it */
class Toolbar : public BGroupView
{
public:
	Toolbar () : BGroupView (B_HORIZONTAL, 8) { SetFlags (Flags () | B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE); }
	void Draw (BRect) override
	{
		SetHighColor (look::kLine);
		StrokeLine (Bounds ().LeftBottom (), Bounds ().RightBottom ());
	}
};

/* around the view switch's segments, which take its view colour for their own */
class SegmentBox : public BGroupView
{
public:
	SegmentBox () : BGroupView (B_HORIZONTAL, 0)
	{
		SetFlags (Flags () | B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE);
		GroupLayout ()->SetInsets (3, 3, 3, 3);
	}
	void Draw (BRect) override
	{
		SetHighColor (look::kPanel);
		FillRect (Bounds ());
		SetDrawingMode (B_OP_ALPHA);
		look::FillRound (this, Bounds (), 10, look::kRaised);
		look::StrokeRound (this, Bounds (), 10, look::kBorder);
		SetDrawingMode (B_OP_COPY);
	}
};

enum { kMsgView = 'Vvew' }; // "view": 0 Stage, 1 Split, 2 Timeline, 3 Mixer
static const char* const kViewSetting = "editor_view";
static const char* const kViewNode    = "PowerDAW-timeline";

/* the window whose shortcuts work in the others too */
static std::mutex shortcuts_lock;
static BMessenger shortcuts_target;

EditorWindow::EditorWindow (ARDOUR::Session* session)
	: BWindow (BRect (60, 60, 1100, 640), "PowerDAW", B_DOCUMENT_WINDOW, B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS)
	, _session (session)
	, _runner (NULL)
	, _region_signature (0)
{
	kRowHeight = look::Modern () ? 72 : 56; // closer to the mockup's 86, with room for 30 tracks
	{
		std::lock_guard<std::mutex> lm (shortcuts_lock);
		shortcuts_target = BMessenger (NULL, this);
	}
	BMenuBar* bar  = new look::MenuBar ("menu");
	BMenu*    file = new BMenu ("File");
	file->AddItem (Item ("New session…", kMsgNewSession, 'N', 0, be_app));
	file->AddItem (Item ("Open session…", kMsgOpenSession, 'O', 0, be_app));
	file->AddSeparatorItem ();
	file->AddItem (Item ("Close", kMsgCloseSession, 'W', 0, be_app));
	file->AddItem (Item ("Save", kMsgSave, 'S', 0, be_app));
	AddSaveItems (file, _session);
	file->AddSeparatorItem ();
	file->AddItem (Item ("Import…", kMsgShowImport, 'I', 0, be_app));
	file->AddItem (Item ("Export…", kMsgShowExport, 'E', 0, be_app));
	file->AddItem (Item ("Export MIDI region…", kMsgExportMidiRegion));
	file->AddItem (Item ("Export MIDI track…", kMsgExportMidiTrack));
	file->AddSeparatorItem ();
	file->AddItem (Item ("Settings…", kMsgShowSettings, ',', 0, be_app));
	file->AddSeparatorItem ();
	file->AddItem (Item ("Quit", B_QUIT_REQUESTED, 'Q', 0, be_app));
	bar->AddItem (file);

	BMenu* edit = new BMenu ("Edit");
	edit->AddItem (Item ("Undo", kMsgUndo, 'Z'));
	edit->AddItem (Item ("Redo", kMsgRedo, 'Z', B_SHIFT_KEY));
	edit->AddSeparatorItem ();
	edit->AddItem (Item ("Cut", kMsgCut, 'X'));
	edit->AddItem (Item ("Copy", kMsgCopy, 'C'));
	edit->AddItem (Item ("Paste", kMsgPaste, 'V')); // at the playhead
	edit->AddItem (Item ("Duplicate", kMsgDuplicate, 'D'));
	edit->AddItem (Item ("Select all", kMsgSelectAll, 'A')); // Escape selects nothing
	edit->AddSeparatorItem ();
	edit->AddItem (Item ("Split at playhead", kMsgSplit)); // bare S, as in Ardour (Alt+S is Save)
	edit->AddItem (Item ("Delete", kMsgDelete));        // Delete or Backspace
	edit->AddSeparatorItem ();
	AddLayerCommands (edit);
	edit->AddSeparatorItem ();
	edit->AddItem (Item ("Open piano roll", kMsgPianoRoll, 'P', B_SHIFT_KEY));
	bar->AddItem (edit);

	BMenu* view = new BMenu ("View");
	view->AddItem (Item ("Zoom in", kMsgZoomIn, '+'));
	view->AddItem (Item ("Zoom out", kMsgZoomOut, '-'));
	view->AddItem (Item ("Fit session", kMsgFit, '0'));
	view->AddSeparatorItem ();
	BMenuItem* modern = Item ("Modern look", kMsgModernLook, 0, 0, be_app);
	modern->SetMarked (look::Modern ());
	view->AddItem (modern);
	bar->AddItem (view);
	/* Alt++ arrives as Alt+= (or Alt+Shift+=) on most keymaps */
	AddShortcut ('=', B_COMMAND_KEY, new BMessage (kMsgZoomIn));
	AddShortcut ('+', B_COMMAND_KEY | B_SHIFT_KEY, new BMessage (kMsgZoomIn));

	BMenu* track = new BMenu ("Track");
	track->AddItem (Item ("Add audio track…", kMsgAddAudio, 'T', B_SHIFT_KEY));
	track->AddItem (Item ("Add MIDI track…", kMsgAddMidi));
	track->AddItem (Item ("Add MIDI region", kMsgAddRegion)); // at the playhead
	AddRoutingItems (track, _session);
	bar->AddItem (track);

	bar->AddItem (_region_menu = NewRegionMenu ());

	BMenu* transport = new BMenu ("Transport");
	transport->AddItem (Item ("Play", kMsgPlay));
	transport->AddItem (Item ("Stop", kMsgStop));
	transport->AddItem (Item ("Go to start", kMsgStart));
	transport->AddItem (Item ("Record", kMsgRecord, 'R', B_SHIFT_KEY));
	transport->AddItem (Item ("Loop", kMsgLoop, 'L', B_SHIFT_KEY));
	AddLoopItems (transport);
	transport->AddSeparatorItem ();
	transport->AddItem (Item ("Add marker", kMsgAddMarker, 'M')); // at the playhead
	transport->AddItem (Item ("Previous marker", kMsgLastMarker, B_LEFT_ARROW));
	transport->AddItem (Item ("Next marker", kMsgNextMarker, B_RIGHT_ARROW));
	transport->AddSeparatorItem ();
	transport->AddItem (_metronome_item = Item ("Metronome", kMsgMetronome, 'K'));
	transport->AddItem (Item ("Tempo…", kMsgTempo));
	transport->AddItem (Item ("Add tempo change…", kMsgTempoChange)); // at the playhead's bar
	AddRecordingItems (transport);
	bar->AddItem (transport);

	BMenu* window = new BMenu ("Window");
	window->AddItem (Item ("Mixer", kMsgShowMixer, 'M', B_SHIFT_KEY, be_app));
	window->AddItem (new CallItem ("Video", [session] { RunInApp ([session] { ShowVideo (session); }); }));
	window->AddItem (new CallItem ("Control surfaces", [session] { RunInApp ([session] { ShowSurfaces (session); }); }));
	bar->AddItem (window);

	BMenu* help = new BMenu ("Help");
	help->AddItem (Item ("About PowerDAW", B_ABOUT_REQUESTED, 0, 0, be_app));
	bar->AddItem (help);

	/* look::Button draws as a BButton in the classic look */
	const bool modern_look = look::Modern ();
	BButton* start = new look::Button ("start", "Go to start", new BMessage (kMsgStart), look::Button::Plain, modern_look ? look::Button::Start : look::Button::NoIcon);
	_play          = new look::Button ("play", "Play", new BMessage (kMsgPlay), look::Button::Primary, modern_look ? look::Button::Play : look::Button::NoIcon);
	BButton* stop  = new look::Button ("stop", "Stop", new BMessage (kMsgStop), look::Button::Plain, modern_look ? look::Button::Stop : look::Button::NoIcon);
	_record        = modern_look ? new look::Button ("record", "Record", new BMessage (kMsgRecord), look::Button::Record, look::Button::Dot)
	                        : NewRecordButton ("record", new BMessage (kMsgRecord));
	_loop          = new look::Button ("loop", "Loop", new BMessage (kMsgLoop));
	_metronome     = new look::Button ("metronome", "Metronome", new BMessage (kMsgMetronome));
	_tempo         = new look::Button ("tempo", "", new BMessage (kMsgTempo));
	_record->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
	_metronome->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
	_play->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
	_loop->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);

	_clock = new BStringView ("clock", "");
	BFont mono (be_fixed_font);
	mono.SetSize (be_plain_font->Size () * 1.4);
	_clock->SetFont (&mono);
	_clock->SetExplicitMinSize (BSize (mono.StringWidth ("0000|00|0000   00:00:00:00") + 8, B_SIZE_UNSET));

	_timeline = new TimelineView (session);
	float pps;
	if (XMLNode* view = session->instant_xml (kViewNode)) {
		if (view->get_property ("pixels-per-second", pps)) {
			_timeline->SetPixelsPerSec (pps);
		}
	}
	_hscroll  = new look::ScrollBar ("hscroll", NULL, 0, 1000, B_HORIZONTAL);

	BGroupView* headers = new BGroupView (B_VERTICAL, 0);
	_headers      = headers->GroupLayout ();
	_header_group = headers;
	_headers->AddItem (BSpaceLayoutItem::CreateGlue ());
	look::Dress (headers);
	/* the headers scroll with the timeline's rows: no bars of their own */
	BScrollView* header_scroll = new BScrollView ("headers", headers, 0, false, false, B_NO_BORDER);
	header_scroll->SetExplicitMaxSize (BSize (kHeaderWidth, B_SIZE_UNLIMITED));
	header_scroll->SetExplicitMinSize (BSize (kHeaderWidth, 0));
	_vscroll = new look::ScrollBar ("vscroll", NULL, 0, 0, B_VERTICAL);

	/* the track headers beside the timeline */
	BGroupView* tracks = new BGroupView (B_HORIZONTAL, 0);
	BLayoutBuilder::Group<> (tracks)
		.AddGroup (B_VERTICAL, 0)
			.Add (NewRulerCorner ())
			.Add (header_scroll)
			.AddStrut (B_H_SCROLL_BAR_HEIGHT)
		.End ()
		.AddGroup (B_VERTICAL, 0)
			.Add (_timeline)
			.Add (_hscroll)
		.End ()
		.AddGroup (B_VERTICAL, 0)
			.AddStrut (kRulerHeight)
			.Add (_vscroll)
			.AddStrut (B_H_SCROLL_BAR_HEIGHT)
		.End ();

	if (!modern_look) {
		BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
			.Add (bar)
			.AddGroup (B_HORIZONTAL)
				.SetInsets (B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING, B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING)
				.Add (start)
				.Add (_play)
				.Add (stop)
				.Add (_record)
				.Add (_loop)
				.Add (NewPunchButton ())
				.AddStrut (12)
				.Add (_clock)
				.AddStrut (12)
				.Add (_metronome)
				.Add (_tempo)
				.AddGlue ()
			.End ()
			.Add (tracks);
	} else {
		BuildModern (bar, start, stop, tracks);
	}
	BRect saved;
	if (App::Get ()->Settings ().FindRect (look::EditorFrameSetting (), &saved) == B_OK) {
		MoveTo (saved.LeftTop ());
		ResizeTo (saved.Width (), saved.Height ());
	}

	for (auto const& r : SortedRoutes (_session, true)) {
		_lanes[r] = AutomationLane::Automated (r);
	}
	RebuildTracks ();
	UpdateTitle ();
	BMessage pulse (kMsgPulse);
	_runner = new BMessageRunner (BMessenger (this), &pulse, 40000); // 25 Hz
}

void
EditorWindow::BuildModern (BView* bar, BButton* start, BButton* stop, BView* tracks)
{
	for (BButton* b : { start, stop, _record }) {
		b->SetExplicitSize (BSize (36, 36));
	}
	_play->SetExplicitSize (BSize (44, 44));
	for (BButton* b : { start, _play, stop, _record }) {
		b->SetToolTip (b->Label ()); // the icon replaces it
	}
	BButton* punch = NewPunchButton ();
	for (BButton* b : { _loop, punch, _metronome, _tempo }) {
		b->SetExplicitSize (BSize (B_SIZE_UNSET, 36));
	}
	BFont mono (be_fixed_font);
	_tempo->SetFont (&mono);
	mono.SetSize (be_plain_font->Size () * 17 / 13);
	_clock->SetFont (&mono);
	_clock->SetExplicitMinSize (BSize (mono.StringWidth ("00:00:00:00") + 8, B_SIZE_UNSET));
	_bars = new BStringView ("bars", "");
	mono.SetSize (be_plain_font->Size () * 12 / 13);
	_bars->SetFont (&mono);

	SegmentBox* box     = new SegmentBox ();
	const char* names[] = { "Stage", "Split", "Timeline", "Mixer" };
	for (int32 i = 0; i < 4; ++i) {
		BMessage* m = new BMessage (kMsgView);
		m->AddInt32 ("view", i);
		_views[i] = new look::Button (names[i], names[i], m, look::Button::Segment);
		_views[i]->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
		_views[i]->SetExplicitSize (BSize (ceilf (be_plain_font->StringWidth (names[i])) + 26, 30));
		box->AddChild (_views[i]);
	}

	Toolbar* toolbar = new Toolbar ();
	BLayoutBuilder::Group<> (toolbar)
		.SetInsets (16, 8, 16, 8)
		.Add (start)
		.Add (_play)
		.Add (stop)
		.Add (_record)
		.Add (_loop)
		.Add (punch)
		.AddStrut (2)
		.AddGroup (B_VERTICAL, 0)
			.Add (_clock)
			.Add (_bars)
		.End ()
		.Add (_tempo)
		.Add (_metronome)
		.AddGlue ()
		.Add (box)
		.AddGlue ();

	_stage       = new StageView (_session);
	_inspector   = new InspectorView (_session);
	_mixer_slot  = new BGroupView ("mixer-slot", B_VERTICAL, 0); // the mixer goes in here
	_tracks_area = tracks;
	BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
		.Add (bar)
		.Add (toolbar)
		.AddGroup (B_HORIZONTAL, 0)
			.AddGroup (B_VERTICAL, 0)
				.Add (_stage)
				.Add (tracks)
				.Add (_mixer_slot)
			.End ()
			.Add (_inspector)
		.End ();
	for (int32 i = 0; BView* v = ChildAt (i); ++i) {
		look::Dress (v);
	}
	box->SetViewColor (look::kRaised);
	_bars->SetHighColor (look::kMuted);
	SetView (App::Get ()->Settings ().GetInt32 (kViewSetting, 1));
}

static void
ShowIf (BView* v, bool show)
{
	if (v->IsHidden (v) == show) {
		show ? v->Show () : v->Hide ();
	}
}

void
EditorWindow::SetView (int32 view)
{
	view = std::max<int32> (0, std::min<int32> (3, view));
	/* made when first shown: its strips update 20 times a second */
	if (view == 3 && !_mixer_slot->ChildAt (0)) {
		static_cast<BGroupView*> (_mixer_slot)->GroupLayout ()->AddView (new MixerView (_session));
	}
	ShowIf (_stage, view <= 1);
	ShowIf (_tracks_area, view == 1 || view == 2);
	ShowIf (_mixer_slot, view == 3);
	ShowIf (_inspector, view != 3);
	/* in Split, the stage keeps the mockup's height over the timeline */
	_stage->SetExplicitMinSize (BSize (300, view == 1 ? 262 : 200));
	_stage->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, view == 1 ? 262 : B_SIZE_UNLIMITED));
	for (int32 i = 0; i < 4; ++i) {
		_views[i]->SetValue (i == view ? B_CONTROL_ON : B_CONTROL_OFF);
	}
}

void
EditorWindow::SelectRoute (std::shared_ptr<Route> r)
{
	_selected = r;
	_inspector->Select (r);
	_stage->Select (r);
}

EditorWindow::~EditorWindow ()
{
	delete _runner;
}

void
EditorWindow::UpdateTitle ()
{
	BString title;
	title << (_session->dirty () ? "*" : "") << _session->name ().c_str ();
	if (_session->snap_name () != _session->name ()) {
		title << ": " << _session->snap_name ().c_str ();
	}
	title << " - PowerDAW";
	if (title != Title ()) {
		SetTitle (title);
	}
}

void
EditorWindow::RebuildTracks ()
{
	for (TrackHeader* h : _header_views) {
		h->RemoveSelf ();
		delete h;
	}
	_header_views.clear ();
	for (LaneHeader* h : _lane_views) {
		_old.Add (h);
	}
	_lane_views.clear ();
	_routes = SortedRoutes (_session, true);
	std::map<std::shared_ptr<Route>, LaneVector> shown;
	std::vector<LaneVector> lanes;
	int32 index = 0;
	int32 place = 0;
	for (auto const& r : _routes) {
		LaneVector const& mine = shown[r] = _lanes[r];
		TrackHeader* h = new TrackHeader (r, index, !mine.empty (), this, [this, index] (float y, bool drop) { DragTrack (index, y, drop); });
		/* after the ruler strut, before the glue */
		_headers->AddView (place++, h);
		look::Dress (h);
		_header_views.push_back (h);
		lanes.push_back (mine);
		for (size_t n = 0; n < mine.size (); ++n) {
			BMessage* add = new BMessage (kMsgAddLane);
			add->AddInt32 ("index", index);
			BMessage* remove = new BMessage (kMsgRemoveLane);
			remove->AddInt32 ("index", index);
			remove->AddInt32 ("lane", n);
			_lane_views.push_back (new LaneHeader (mine[n], kHeaderWidth, add, remove));
			_headers->AddView (place++, _lane_views.back ());
			look::Dress (_lane_views.back ());
		}
		++index;
	}
	_lanes.swap (shown); // without those of removed tracks
	_timeline->SetRoutes (_routes, lanes);
	if (_inspector && std::find (_routes.begin (), _routes.end (), _selected) == _routes.end ()) {
		SelectRoute (_routes.empty () ? NULL : _routes.front ());
	}
}

void
EditorWindow::DragTrack (int32 index, float screen_y, bool drop)
{
	const float y     = _timeline->ConvertFromScreen (BPoint (0, screen_y)).y;
	int32       count = 0; // the master stays last
	while (count < (int32)_routes.size () && !_routes[count]->is_master ()) {
		++count;
	}
	int32 to = 0;
	while (to < count && y > _timeline->RowTop (to) + _timeline->RowHeight (to) / 2) {
		++to;
	}
	const bool moves = to != index && to != index + 1;
	const int  line  = moves && !drop ? to : -1;
	_timeline->SetDropLine (line);
	for (int32 i = 0; i < (int32)_header_views.size (); ++i) {
		_header_views[i]->SetMark (line < 0 ? TrackHeader::MarkNone : i == line ? TrackHeader::MarkTop
		                           : i == line - 1 && line == (int)_header_views.size () ? TrackHeader::MarkBottom : TrackHeader::MarkNone);
	}
	if (moves && drop) {
		ARDOUR::Session*       session = _session;
		std::shared_ptr<Route> r = _routes[index], before = to < count ? _routes[to] : NULL;
		RunInApp ([session, r, before] { MoveRoute (session, r, before); });
	}
}

/* for the next time the session is opened; in instant.xml, so it doesn't count as a change */
void
EditorWindow::KeepZoom ()
{
	XMLNode view (kViewNode);
	view.set_property ("pixels-per-second", _timeline->PixelsPerSec ());
	_session->add_instant_xml (view, false);
}

/* the start of the session, wherever the playhead was */
void
EditorWindow::ShowStart ()
{
	_hscroll->SetValue (0);
	_timeline->SetScroll (0);
}

void
EditorWindow::Pulse ()
{
	Temporal::TempoMap::fetch ();
	_old.Delete ();

	if (SortedRoutes (_session, true) != _routes) {
		RebuildTracks ();
	}
	for (TrackHeader* h : _header_views) {
		h->Sync ();
	}
	for (LaneHeader* h : _lane_views) {
		h->Sync ();
	}

	samplepos_t     pos = _session->audible_sample ();
	Timecode::Time  tc;
	_session->sample_to_timecode (pos, tc, true, false);
	Temporal::BBT_Time bbt = Temporal::TempoMap::use ()->bbt_at (Temporal::timepos_t (pos));
	BString text;
	if (_bars) {
		/* the modern look: the time over the bars */
		BString bars;
		bars.SetToFormat ("%03d|%02d|%04d", bbt.bars, bbt.beats, bbt.ticks);
		if (bars != _bars->Text ()) {
			_bars->SetText (bars);
		}
		text.SetToFormat ("%s%02u:%02u:%02u:%02u", tc.negative ? "-" : "", tc.hours, tc.minutes, tc.seconds, tc.frames);
		const rgb_color ink = _session->actively_recording () ? make_color (255, 122, 107) : look::kText;
		if (ink != _clock->HighColor ()) {
			_clock->SetHighColor (ink);
			_clock->Invalidate ();
		}
	} else {
		text.SetToFormat ("%03d|%02d|%04d   %s%02u:%02u:%02u:%02u", bbt.bars, bbt.beats, bbt.ticks,
		                  tc.negative ? "-" : "", tc.hours, tc.minutes, tc.seconds, tc.frames);
	}
	if (text != _clock->Text ()) {
		_clock->SetText (text);
	}

	bool rolling = IsRolling (_session);
	if ((_play->Value () == B_CONTROL_ON) != rolling) {
		_play->SetValue (rolling);
	}
	samplepos_t from, to;
	_timeline->SelectedRange (from, to);
	SyncRecording (this, _session, _timeline->Selected () != NULL, from < to);
	bool rec = _session->record_status () != Disabled;
	if ((_record->Value () == B_CONTROL_ON) != rec) {
		_record->SetValue (rec);
	}
	bool click = Config->get_clicking ();
	if ((_metronome->Value () == B_CONTROL_ON) != click) {
		_metronome->SetValue (click);
	}
	if (_metronome_item->IsMarked () != click) {
		_metronome_item->SetMarked (click);
	}
	BString tempo (TempoText (pos));
	tempo << "…"; // it opens a window
	if (tempo != _tempo->Label ()) {
		_tempo->SetLabel (tempo);
	}
	bool loop = _session->get_play_loop ();
	if ((_loop->Value () == B_CONTROL_ON) != loop) {
		_loop->SetValue (loop);
	}

	/* horizontal scrolling over the session's length; follow the playhead */
	float width   = _timeline->ContentWidth ();
	float visible = _timeline->Bounds ().Width ();
	_hscroll->SetRange (0, std::max (0.f, width - visible));
	_hscroll->SetProportion (std::min (1.f, visible / width));
	_hscroll->SetSteps (_timeline->PixelsPerSec (), visible * 0.9);
	float x = _timeline->X (pos) + _hscroll->Value ();
	/* and when it jumps out of view: to a marker, or back to the start */
	if ((rolling && x > _hscroll->Value () + visible * 0.9)
	    || ((rolling || pos != _last_pos) && (x > _hscroll->Value () + visible || x < _hscroll->Value ()))) {
		_hscroll->SetValue (x - visible * 0.1);
	}
	_last_pos = pos;
	float vvisible = _timeline->Bounds ().Height () - kRulerHeight;
	float vrange   = std::max (0.f, _timeline->ContentHeight () - vvisible);
	_vscroll->SetRange (0, vrange);
	_vscroll->SetProportion (_timeline->ContentHeight () > 0 ? std::min (1.f, vvisible / _timeline->ContentHeight ()) : 1.f);
	_vscroll->SetSteps (kRowHeight / 2, std::max (kRowHeight, vvisible - kRowHeight));
	if (_vscroll->Value () != _timeline->VScroll ()) {
		_timeline->SetVScroll (_vscroll->Value ());
		_header_group->ScrollTo (0, _vscroll->Value ());
	}

	if (_hscroll->Value () != _timeline->Scroll ()) {
		_timeline->SetScroll (_hscroll->Value ());
	} else if (_session->actively_recording () || _timeline->RegionSignature () != _region_signature) {
		_region_signature = _timeline->RegionSignature ();
		_timeline->Invalidate (); // regions grow while recording, or changed
	}
	_timeline->MovePlayhead ();

	if (_inspector) {
		/* selecting a region selects its track */
		std::shared_ptr<Track> t = _timeline->SelectedTrack ();
		if (t != _region_track) {
			_region_track = t;
			if (t) {
				SelectRoute (t);
			}
		}
		_inspector->Sync ();
	}

	UpdateTitle ();
}

bool
TransportKey (ARDOUR::Session* session, BMessage* msg)
{
	if (msg->what != B_KEY_DOWN) {
		return false;
	}
	int32       mods  = 0;
	const char* bytes = NULL;
	msg->FindInt32 ("modifiers", &mods);
	msg->FindString ("bytes", &bytes);
	if (!bytes || (mods & (B_COMMAND_KEY | B_CONTROL_KEY | B_OPTION_KEY))) {
		return false;
	}
	if (bytes[0] == ' ') {
		RunInApp ([session] {
			if (IsRolling (session)) {
				session->request_stop ();
			} else {
				session->request_roll (TRS_UI);
			}
		});
		return true;
	}
	if (bytes[0] == B_HOME) {
		RunInApp ([session] { session->goto_start (); });
		return true;
	}
	return false;
}

bool
EditorShortcut (BMessage* msg)
{
	int32       mods  = 0;
	const char* bytes = NULL;
	if (msg->what != B_KEY_DOWN || msg->FindInt32 ("modifiers", &mods) != B_OK || !(mods & B_COMMAND_KEY)
	    || msg->FindString ("bytes", &bytes) != B_OK || !bytes || strchr ("wWqQ", bytes[0])) {
		return false; // every window has its own Close and Quit
	}
	/* not found through be_app: that waits for the app, which waits for this window
	 * if it is closing the session.
	 * To its preferred handler and without this window's views: a BWindow
	 * looks for shortcuts only in keys that went to its focus */
	BMessage key (*msg);
	key.RemoveName ("_token");
	std::lock_guard<std::mutex> lm (shortcuts_lock);
	return shortcuts_target.SendMessage (&key) == B_OK;
}

void
EditorWindow::DispatchMessage (BMessage* msg, BHandler* handler)
{
	/* each thread needs its tempo map before it converts a time; the first draw
	 * comes before the first pulse */
	Temporal::TempoMap::fetch ();

	/* keys typed into a text field stay there */
	if (dynamic_cast<BTextView*> (CurrentFocus ()) == NULL) {
		int32       mods  = 0;
		const char* bytes = NULL;
		if (TransportKey (_session, msg)) {
			if (msg->FindString ("bytes", &bytes) == B_OK && bytes[0] == B_HOME) {
				ShowStart ();
			}
			return;
		}
		if (msg->what == B_KEY_DOWN && msg->FindString ("bytes", &bytes) == B_OK && bytes
		    && (msg->FindInt32 ("modifiers", &mods), !(mods & (B_COMMAND_KEY | B_CONTROL_KEY | B_OPTION_KEY)))) {
			if (bytes[0] == 's' || bytes[0] == 'S') {
				PostMessage (kMsgSplit);
				return;
			}
			if (bytes[0] == B_DELETE || bytes[0] == B_BACKSPACE) {
				PostMessage (kMsgDelete);
				return;
			}
			if (bytes[0] == B_ESCAPE) {
				_timeline->ClearSelection ();
				return;
			}
		}
	}
	if (_inspector && msg->what == B_MOUSE_DOWN) {
		for (BView* v = dynamic_cast<BView*> (handler); v; v = v->Parent ()) {
			if (TrackHeader* h = dynamic_cast<TrackHeader*> (v)) {
				SelectRoute (h->route ());
				break;
			}
		}
	}
	BWindow::DispatchMessage (msg, handler);
}

void
EditorWindow::MenusBeginning ()
{
	SyncRegionMenu (_region_menu, _timeline->Selection ());
}

void
EditorWindow::MessageReceived (BMessage* msg)
{
	ARDOUR::Session* session = _session;
	switch (msg->what) {
		case kMsgPulse:
			Pulse ();
			break;

		case kMsgView: {
			const int32 view = msg->GetInt32 ("view", 2);
			SetView (view);
			RunInApp ([view] { App::Get ()->Settings ().SetInt32 (kViewSetting, view); });
			break;
		}

		case kMsgRouteSelected: {
			const char* id = msg->GetString ("route", NULL);
			if (id && _inspector) {
				SelectRoute (_session->route_by_id (PBD::ID (id)));
			}
			break;
		}

		case kMsgZoomIn:
		case kMsgZoomOut: {
			/* around the pointer for Command+wheel, else the playhead (or the left edge) */
			float anchor;
			if (msg->FindFloat ("anchor", &anchor) != B_OK) {
				anchor = _timeline->X (_session->audible_sample ());
				if (anchor < 0 || anchor > _timeline->Bounds ().Width ()) {
					anchor = 0;
				}
			}
			float scroll  = _timeline->Zoom (msg->what == kMsgZoomIn ? 1.5f : 1 / 1.5f, anchor);
			float width   = _timeline->ContentWidth ();
			float visible = _timeline->Bounds ().Width ();
			_hscroll->SetRange (0, std::max (0.f, width - visible));
			_hscroll->SetProportion (std::min (1.f, visible / width));
			_hscroll->SetValue (scroll);
			_timeline->SetScroll (_hscroll->Value ());
			break;
		}

		case kMsgFit:
			_timeline->Fit ();
			_hscroll->SetValue (0);
			break;

		case kMsgVWheel: {
			float dy = 0;
			msg->FindFloat ("dy", &dy);
			_vscroll->SetValue (_vscroll->Value () + dy * kRowHeight / 2);
			_timeline->SetVScroll (_vscroll->Value ());
			_header_group->ScrollTo (0, _vscroll->Value ());
			break;
		}

		case kMsgSelect:
			_timeline->Select (msg);
			break;

		case kMsgSelectAll:
			_timeline->SelectRegions (_timeline->AllRegions ());
			break;

		case kMsgUndo:
		case kMsgRedo:
			_timeline->ClearSelection (); // the selected region may not survive the undo
			RunInApp ([session, redo = msg->what == kMsgRedo] { UndoOrRedo (session, redo); });
			break;

		case kMsgDelete: {
			if (_timeline->DeletePoint ()) {
				break;
			}
			RegionSelection regions = _timeline->Selection ();
			Area            area    = _timeline->SelectedArea ();
			_timeline->ClearSelection ();
			if (!area.IsEmpty ()) {
				RunInApp ([session, area] { DeleteArea (session, area, "delete area"); });
				break;
			}
			RunInApp ([session, regions] { DeleteRegions (session, regions, regions.size () > 1 ? "delete regions" : "delete region"); });
			break;
		}

		case kMsgCut:
		case kMsgCopy:
		case kMsgDuplicate: {
			RegionSelection regions = _timeline->Selection ();
			Area            area    = _timeline->SelectedArea ();
			if (!area.IsEmpty ()) {
				BMessenger me (this);
				if (msg->what == kMsgCopy) {
					RunInApp ([area] { CopyArea (area); });
				} else if (msg->what == kMsgCut) {
					_timeline->ClearSelection ();
					RunInApp ([session, area] { CutArea (session, area); });
				} else {
					RunInApp ([session, area, me] { DuplicateArea (session, area, me, kMsgSelect); });
				}
				break;
			}
			if (msg->what == kMsgCopy) {
				RunInApp ([regions] { CopyRegions (regions); });
			} else if (msg->what == kMsgCut) {
				_timeline->ClearSelection ();
				RunInApp ([session, regions] { CutRegions (session, regions); });
			} else {
				BMessenger me (this);
				RunInApp ([session, regions, me] { DuplicateRegions (session, regions, me, kMsgSelect); });
			}
			break;
		}

		case kMsgPaste: {
			std::shared_ptr<Track> to = _timeline->ClickedTrack ();
			BMessenger             me (this);
			RunInApp ([session, to, me] { PasteRegions (session, to, session->audible_sample (), me, kMsgSelect); });
			break;
		}

		case kMsgMetronome:
			RunInApp ([] { Config->set_clicking (!Config->get_clicking ()); });
			break;

		case kMsgTempo:
			ShowTempoWindow (this, _session, _session->audible_sample ());
			break;

		case kMsgTempoChange:
			ShowTempoChangeWindow (this, _session, BarAt (timepos_t (_session->audible_sample () + 1).beats ()).from);
			break;

		case kMsgAddMarker:
			RunInApp ([session] { AddMarker (session, session->audible_sample ()); });
			break;

		case kMsgLastMarker:
		case kMsgNextMarker: {
			bool next = msg->what == kMsgNextMarker;
			RunInApp ([session, next] { GoToMarker (session, next); });
			break;
		}

		case kMsgSnap:
			SetTimelineSnap (msg->GetInt32 ("unit", kSnapOff));
			break;

		case kMsgSplit: {
			/* the selected regions, else every region under the playhead */
			RegionSelection regions = _timeline->Selection ();
			if (regions.empty ()) {
				regions = _timeline->AllRegions ();
			}
			RunInApp ([session, regions] { SplitRegions (session, regions, session->audible_sample ()); });
			break;
		}

		case kMsgAddRegion: {
			std::shared_ptr<Track> to = _timeline->MidiTrackToEdit ();
			if (to) {
				RunInApp ([session, to] { CreateMidiRegion (session, to, session->audible_sample ()); });
			}
			break;
		}

		case kMsgExportMidiRegion: {
			std::shared_ptr<Region> reg = _timeline->Selected ();
			if (!reg || reg->data_type () != DataType::MIDI) {
				Warn ("Select a MIDI region first.");
				break;
			}
			RunInApp ([reg] { ShowExportMidi (NULL, reg); });
			break;
		}

		case kMsgExportMidiTrack: { // the one last clicked, else the first
			std::shared_ptr<Track> from = _timeline->MidiTrackToEdit ();
			if (!from) {
				Warn ("The session has no MIDI track.");
				break;
			}
			RunInApp ([from] { ShowExportMidi (from, NULL); });
			break;
		}

		case kMsgPianoRoll: {
			std::shared_ptr<Region> reg   = _timeline->Selected ();
			std::shared_ptr<Track>  track = _timeline->SelectedTrack ();
			RunInApp ([session, track, reg] { OpenPianoRoll (session, track, reg); });
			break;
		}

		case kMsgStart:
			ShowStart ();
			RunInApp ([session] { session->goto_start (); });
			break;

		case kMsgPlay:
			if (IsRolling (session)) {
				/* the Play toggle was clicked again */
				RunInApp ([session] { session->request_stop (); });
			} else {
				RunInApp ([session] { session->request_roll (TRS_UI); });
			}
			break;

		case kMsgStop:
			RunInApp ([session] { session->request_stop (); });
			break;

		case kMsgRecord:
			RunInApp ([session] {
				if (session->record_status () != Disabled) {
					session->disable_record (false);
				} else {
					session->maybe_enable_record ();
				}
			});
			break;

		case kMsgLoop:
			RunInApp ([session] {
				if (session->get_play_loop ()) {
					session->request_play_loop (false, true);
					return;
				}
				if (!session->locations ()->auto_loop_location ()) {
					/* no loop range yet: loop the session so far (at least 4 s) */
					SetLoopRange (session, 0, std::max (session->current_end_sample (), (samplepos_t)(4 * session->nominal_sample_rate ())));
				}
				session->request_play_loop (true, true);
				if (!session->transport_rolling ()) {
					session->request_roll (TRS_UI);
				}
			});
			break;

		case kMsgTrackLane: {
			size_t index = msg->GetInt32 ("index", -1);
			if (index < _routes.size ()) {
				std::shared_ptr<Route> r     = _routes[index];
				LaneVector&            lanes = _lanes[r];
				if (!lanes.empty ()) {
					lanes.clear ();
				} else if ((lanes = AutomationLane::Automated (r)).empty ()) {
					lanes.push_back (std::make_shared<AutomationLane> (r));
				}
				RebuildTracks ();
			}
			break;
		}

		case kMsgAddLane:
		case kMsgRemoveLane: {
			size_t index = msg->GetInt32 ("index", -1);
			if (index >= _routes.size ()) {
				break;
			}
			LaneVector& lanes = _lanes[_routes[index]];
			size_t      n     = msg->GetInt32 ("lane", -1);
			if (msg->what == kMsgAddLane) {
				std::shared_ptr<AutomationLane> lane = AutomationLane::Another (_routes[index], lanes);
				if (!lane) {
					beep (); // all of them are shown
					break;
				}
				lanes.push_back (lane);
			} else if (n < lanes.size ()) {
				lanes.erase (lanes.begin () + n);
			}
			RebuildTracks ();
			break;
		}

		case kMsgAddAudio:
		case kMsgAddMidi:
			(new AddTrackWindow (this, _session, msg->what == kMsgAddMidi))->Show ();
			break;

		case kMsgTrackRec:
		case kMsgTrackMute:
		case kMsgTrackSolo:
		case kMsgTrackGain: {
			int32 index = -1;
			msg->FindInt32 ("index", &index);
			if (index < 0 || index >= (int32)_header_views.size ()) {
				break;
			}
			TrackHeader* h = _header_views[index];
			/* the value at click time: a sync pulse may have reset the button since */
			int32  value = 0;
			msg->FindInt32 ("be:value", &value);
			double on = value == B_CONTROL_ON ? 1 : 0;
			h->UserChanged ();
			if (msg->what == kMsgTrackRec && h->track ()) {
				SetControl (h->track ()->rec_enable_control (), on);
			} else if (msg->what == kMsgTrackMute) {
				std::shared_ptr<AutomationControl> mute = h->route ()->mute_control ();
				RunInApp ([mute] { ToggleOwn (mute); });
			} else if (msg->what == kMsgTrackSolo) {
				std::shared_ptr<AutomationControl> solo = h->route ()->solo_control ();
				RunInApp ([solo] { ToggleOwn (solo); });
			} else if (msg->what == kMsgTrackGain) {
				SetControl (h->route ()->gain_control (), slider_position_to_gain_with_max (h->gain ()->Value () / 1000.0, 2.0));
			}
			break;
		}

		default:
			samplepos_t from, to;
			_timeline->SelectedRange (from, to);
			if (!RecordingMessage (session, msg, _timeline->Selected (), from, to) && !RegionMenuMessage (this, _session, _timeline->Selection (), msg, kMsgSelect)) {
				BWindow::MessageReceived (msg);
			}
	}
}

bool
EditorWindow::QuitRequested ()
{
	/* closing the session window closes the session (the app asks to save) */
	BMessage closed (kMsgWindowClosed);
	closed.AddInt32 ("which", 'edit');
	closed.AddRect ("frame", Frame ());
	be_app->PostMessage (&closed);
	be_app->PostMessage (kMsgCloseSession);
	return false;
}
