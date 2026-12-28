/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the piano roll, one
 * window per MIDI region. GPL-2.0-or-later, like the rest of Ardour.
 *
 * The window's thread draws and edits a copy of the notes; changes go to the app
 * thread as MidiModel note diff commands, and come back through the pulse.
 */
#include "app.h"
#include "midi.h"
#include "windows.h"

#include <Clipboard.h>
#include <Cursor.h>
#include <LayoutBuilder.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <PopUpMenu.h>
#include <Region.h>
#include <ScrollBar.h>
#include <Slider.h>
#include <SpaceLayoutItem.h>
#include <SplitView.h>
#include <Window.h>

#include <algorithm>
#include <cmath>
#include <list>
#include <map>
#include <set>

#include "ardour/automation_control.h"
#include "ardour/automation_list.h"
#include "ardour/midi_automation_list_binder.h"
#include "ardour/midi_region.h"
#include "ardour/midi_track.h"
#include "ardour/parameter_descriptor.h"
#include "ardour/playlist.h"
#include "ardour/session.h"
#include "pbd/memento_command.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using Temporal::BBT_Argument;
using Temporal::Beats;
using Temporal::TempoMap;
using Temporal::timecnt_t;
using Temporal::timepos_t;

static const float  kKeysWidth   = 58;
static const float  kRulerHeight = 20;
static const float  kRowHeight   = 12;
static const int32  kBar         = -1;   // snap to bars
static const int64  kShortest    = 120;  // ticks: a 1/64 note, the least a drag leaves
static const char*  kNotesType   = "application/x-vnd.powerdaw-notes"; // on the clipboard

enum {
	kMsgPulse     = 'puls',
	kMsgGrid      = 'Pgrd', // "ticks": the snap unit, 0 for none, kBar for bars
	kMsgVelocity  = 'Pvel',
	kMsgVelMoving = 'Pvmv',
	kMsgUndo      = 'Eund',
	kMsgRedo      = 'Ered',
	kMsgDelete    = 'Edel',
	kMsgSelectAll = 'Esal',
	kMsgDuplicate = 'Edup',
	kMsgFollow    = 'Vfol',
	kMsgLane      = 'Plan', // "index" in kControllers
	kMsgZoomIn    = 'Vzin',
	kMsgZoomOut   = 'Vzou',
};

static bool
IsBlackKey (int pitch)
{
	int k = pitch % 12;
	return k == 1 || k == 3 || k == 6 || k == 8 || k == 10;
}

/* ---- the notes ------------------------------------------------------------- */

class RollView : public BView
{
public:
	RollView (Session* session, std::shared_ptr<Track> track, std::shared_ptr<MidiRegion> region)
		: BView ("roll", B_WILL_DRAW | B_FRAME_EVENTS | B_FULL_UPDATE_ON_RESIZE | B_NAVIGABLE)
		, _session (session)
		, _track (track)
		, _region (region)
	{
		SetViewColor (B_TRANSPARENT_COLOR);
		SetExplicitMinSize (BSize (320, 160));
	}

	~RollView ()
	{
		PlayKey (-1);
	}

	/* the view under this one that shares its time axis, selection and drags */
	void SetLane (BView* lane) { _lane = lane; }
	void Redraw ()
	{
		Invalidate ();
		if (_lane) {
			_lane->Invalidate ();
		}
	}

	/* read the region again */
	void Refresh ()
	{
		uint64 sig = NotesSignature (_region);
		Beats  start = _region->position ().beats (), end = _region->end_position ().beats ();
		if (_loaded && sig == _signature && start == _start && end == _end) {
			return;
		}
		_loaded    = true;
		_signature = sig;
		_start     = start;
		_end       = end;
		_notes     = RegionNotes (_region);
		TempoMap::SharedPtr map = TempoMap::use ();
		_origin = BarStart (map->bbt_at (_start).bars);

		/* forget selected notes that are gone */
		std::set<NotePtr> still;
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				still.insert (n.note);
			}
		}
		_selection.swap (still);
		if (_drag != None && _drag != Band && _drag != Draw_ && _selection.empty ()) {
			_drag = None;
		}
		Redraw ();
	}

	float ContentWidth () const { return (_end - _origin).to_ticks () * _ppt + 80; }
	float ContentHeight () const { return 128 * kRowHeight; }
	float VisibleWidth () const { return Bounds ().Width () - kKeysWidth; }
	float VisibleHeight () const { return Bounds ().Height () - kRulerHeight; }
	float ScrollX () const { return _sx; }
	float ScrollY () const { return _sy; }
	void  SetScroll (float x, float y)
	{
		if (x != _sx || y != _sy) {
			_sx = x;
			_sy = y;
			Redraw ();
		}
	}
	/* the scroll offset that puts the notes (or middle C) in the middle */
	float CentreY () const
	{
		int low = 127, high = 0;
		for (auto const& n : _notes) {
			low  = std::min (low, n.pitch);
			high = std::max (high, n.pitch);
		}
		float middle = _notes.empty () ? 60 : (low + high) / 2.f;
		return (127 - middle) * kRowHeight - VisibleHeight () / 2;
	}

	void Zoom (float factor)
	{
		_ppt = std::min (0.4f, std::max (0.002f, _ppt * factor));
		Redraw ();
	}
	float PixelsPerBeat () const { return _ppt * Beats::PPQN; }

	void SetGrid (int32 ticks) { _grid = ticks; Redraw (); }

	/* velocity for the notes to come, and for the selected ones */
	void SetVelocity (int velocity, bool apply)
	{
		_velocity = velocity;
		if (apply) {
			Edit ("change velocity", [velocity] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) {
				if (n->velocity () != velocity) {
					cmd->change (n, MidiModel::NoteDiffCommand::Velocity, (uint8_t)velocity);
				}
			});
		}
	}
	/* the selected notes' velocity (the first one's), else the one for new notes */
	int Velocity () const
	{
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				return n.velocity;
			}
		}
		return _velocity;
	}

	void SelectAll ()
	{
		for (auto const& n : _notes) {
			_selection.insert (n.note);
		}
		Redraw ();
	}

	void DeleteSelected ()
	{
		Edit ("delete notes", [] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) { cmd->remove (n); });
	}

	bool HasSelection () const { return !_selection.empty (); }

	void Copy ()
	{
		std::vector<NoteItem> notes = Selected ();
		if (notes.empty () || !be_clipboard->Lock ()) {
			return;
		}
		BMessage clip;
		for (auto const& n : notes) {
			clip.AddInt64 ("time", (n.time - notes.front ().time).to_ticks ());
			clip.AddInt64 ("length", n.length.to_ticks ());
			clip.AddInt32 ("pitch", n.pitch);
			clip.AddInt32 ("velocity", n.velocity);
			clip.AddInt32 ("channel", n.channel);
		}
		be_clipboard->Clear ();
		be_clipboard->Data ()->AddMessage (kNotesType, &clip);
		be_clipboard->Commit ();
		be_clipboard->Unlock ();
	}

	/* at the playhead's grid line, or at the region's start if the playhead isn't in the region */
	void Paste ()
	{
		BMessage clip;
		if (!be_clipboard->Lock ()) {
			return;
		}
		status_t found = be_clipboard->Data ()->FindMessage (kNotesType, &clip);
		be_clipboard->Unlock ();
		if (found != B_OK) {
			return;
		}
		TempoMap::fetch ();
		Beats at = PlayheadBeats ();
		at       = at >= _start && at < _end ? std::max (_start, Snap (at, false)) : _start;

		std::vector<NoteItem> notes;
		int64                 time, length;
		int32                 pitch, velocity, channel;
		for (int32 i = 0; clip.FindInt64 ("time", i, &time) == B_OK && clip.FindInt64 ("length", i, &length) == B_OK
		                  && clip.FindInt32 ("pitch", i, &pitch) == B_OK && clip.FindInt32 ("velocity", i, &velocity) == B_OK
		                  && clip.FindInt32 ("channel", i, &channel) == B_OK; ++i) {
			notes.push_back (NoteItem { NotePtr (), at + Beats::ticks (time), Beats::ticks (length), pitch, velocity, channel });
		}
		AddNotes ("paste notes", notes);
	}

	/* the selected notes again, right after themselves in steps of the grid */
	void Duplicate ()
	{
		std::vector<NoteItem> notes = Selected ();
		if (notes.empty ()) {
			return;
		}
		TempoMap::fetch ();
		Beats from = notes.front ().time, to = from;
		for (auto const& n : notes) {
			to = std::max (to, n.time + n.length);
		}
		int64 step = Unit (from).to_ticks ();
		Beats by   = Beats::ticks (((to - from).to_ticks () + step - 1) / step * step);
		for (auto& n : notes) {
			n.time += by;
		}
		AddNotes ("duplicate notes", notes);
	}

	void SetVelocities (std::map<NotePtr, int> const& velocities)
	{
		std::set<NotePtr> notes;
		for (auto const& v : velocities) {
			notes.insert (v.first);
		}
		Edit ("change velocity", notes, [velocities] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) {
			int velocity = velocities.at (n);
			if (n->velocity () != velocity) {
				cmd->change (n, MidiModel::NoteDiffCommand::Velocity, (uint8_t)velocity);
			}
		});
	}

	/* What the lane needs to draw and edit on the same time axis */
	std::vector<NoteItem> const& Notes () const { return _notes; }
	bool  IsSelected (NoteItem const& n) const { return _selection.count (n.note) > 0; }
	int   Channel () const { return _notes.empty () ? 0 : _notes.front ().channel; }
	bool  Dragging () const { return _drag != None; }
	Beats Start () const { return _start; }
	Beats End () const { return _end; }
	float X (Beats const& b) const { return kKeysWidth + (b - _origin).to_ticks () * _ppt - _sx; }
	Beats BeatsAt (float x) const { return _origin + Beats::ticks (llrint ((x - kKeysWidth + _sx) / _ppt)); }

	/* the grid's cell that b is in (1/64 notes when the grid is off), and the one after */
	Beats Cell (Beats b) const
	{
		return _grid ? Snap (b, false) : Beats::ticks (b.to_ticks () / kShortest * kShortest);
	}
	Beats NextCell (Beats cell) const
	{
		return _grid ? Snap (cell + Unit (cell), false) : cell + Beats::ticks (kShortest);
	}

	/* the note as the current drag would leave it */
	NoteItem Dragged (NoteItem n) const
	{
		if ((_drag == Move || _drag == Resize) && _selection.count (n.note)) {
			if (_drag == Move) {
				n.time += _dt;
				n.pitch += _dp;
			} else {
				n.length = Resized (n.length, _dt);
			}
		}
		return n;
	}

	/* bar, beat and grid lines over the area, or the ruler's ticks and bar numbers */
	void DrawGrid (BView* view, bool lines) const;

	Beats PlayheadBeats () const { return TempoMap::use ()->quarters_at_sample (_session->audible_sample ()); }
	void  MovePlayhead ()
	{
		float x = floorf (X (PlayheadBeats ()));
		if (x != _playhead) {
			Invalidate (BRect (_playhead - 1, 0, _playhead + 1, Bounds ().bottom));
			Invalidate (BRect (x - 1, 0, x + 1, Bounds ().bottom));
			_lane->Invalidate (BRect (_playhead - 1, 0, _playhead + 1, _lane->Bounds ().bottom));
			_lane->Invalidate (BRect (x - 1, 0, x + 1, _lane->Bounds ().bottom));
		}
	}

	void Draw (BRect update) override
	{
		TempoMap::fetch ();
		BRect     b     = Bounds ();
		rgb_color base  = ui_color (B_DOCUMENT_BACKGROUND_COLOR);
		rgb_color panel = ui_color (B_PANEL_BACKGROUND_COLOR);

		PushState ();
		BRegion inside (BRect (kKeysWidth, kRulerHeight, b.right, b.bottom));
		ConstrainClippingRegion (&inside);
		for (int p = 0; p < 128; ++p) {
			BRect row (b.left, Y (p), b.right, Y (p) + kRowHeight - 1);
			if (!row.Intersects (update)) {
				continue;
			}
			SetHighColor (IsBlackKey (p) ? tint_color (base, 1.07) : base);
			FillRect (row & update);
			if (p % 12 == 0 || p % 12 == 5) { // under C and F
				SetHighColor (tint_color (base, 1.15));
				StrokeLine (row.LeftBottom (), row.RightBottom ());
			}
		}
		/* outside the region */
		SetHighColor (0, 0, 0, 40);
		SetDrawingMode (B_OP_ALPHA);
		FillRect (BRect (b.left, b.top, X (_start) - 1, b.bottom));
		FillRect (BRect (X (_end), b.top, b.right, b.bottom));
		SetDrawingMode (B_OP_COPY);
		DrawGrid (this, true);

		for (auto const& n : _notes) {
			DrawNote (Dragged (n), _selection.count (n.note) > 0, update);
		}
		if (_drag == Draw_) {
			DrawNote (_new, true, update);
		}
		if (_drag == Band) {
			SetHighUIColor (B_KEYBOARD_NAVIGATION_COLOR);
			StrokeRect (BandRect ());
		}
		PopState ();

		DrawKeys (update);

		/* ruler */
		SetHighColor (panel);
		FillRect (BRect (b.left, 0, b.right, kRulerHeight - 1) & update);
		PushState ();
		BRegion ruler (BRect (kKeysWidth, 0, b.right, kRulerHeight - 1));
		ConstrainClippingRegion (&ruler);
		DrawGrid (this, false);
		PopState ();
		SetHighColor (tint_color (panel, B_DARKEN_2_TINT));
		StrokeLine (BPoint (b.left, kRulerHeight - 1), BPoint (b.right, kRulerHeight - 1));

		_playhead = floorf (X (PlayheadBeats ()));
		if (_playhead >= kKeysWidth) {
			SetHighColor (230, 60, 40);
			StrokeLine (BPoint (_playhead, 0), BPoint (_playhead, b.bottom));
		}
		if (IsFocus () && Window ()->IsActive ()) {
			SetHighUIColor (B_KEYBOARD_NAVIGATION_COLOR);
			StrokeRect (b);
		}
	}

	void MakeFocus (bool focus) override
	{
		BView::MakeFocus (focus);
		Invalidate ();
	}
	void WindowActivated (bool) override { Invalidate (); }

	void MouseDown (BPoint where) override
	{
		int32 clicks = 1, mods = modifiers (), buttons = 0;
		BMessage* msg = Window ()->CurrentMessage ();
		msg->FindInt32 ("clicks", &clicks);
		msg->FindInt32 ("buttons", &buttons);
		MakeFocus (true);
		if (_drag != None || !(buttons & B_PRIMARY_MOUSE_BUTTON)) {
			return;
		}
		TempoMap::fetch ();
		SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
		if (where.x < kKeysWidth) {
			if (where.y >= kRulerHeight) {
				_drag = Keys;
				PlayKey (PitchAt (where.y));
			}
			return;
		}
		if (where.y < kRulerHeight) {
			samplepos_t      s       = TempoMap::use ()->sample_at (std::max (Beats (), BeatsAt (where.x)));
			ARDOUR::Session* session = _session;
			RunInApp ([session, s] { session->request_locate (s); });
			return;
		}

		_from  = where;
		_to    = where;
		_dt    = Beats ();
		_dp    = 0;
		NoteItem const* hit = NoteAt (where);
		if (hit) {
			if (mods & B_SHIFT_KEY) {
				if (!_selection.erase (hit->note)) {
					_selection.insert (hit->note);
				}
			} else {
				if (!_selection.count (hit->note)) {
					_selection.clear ();
					_selection.insert (hit->note);
				}
				_grabbed = *hit;
				_drag    = AtEnd (*hit, where.x) ? Resize : Move;
			}
		} else if (clicks == 2) {
			/* a new note, as long as the grid's unit; dragging on makes it longer */
			Beats t = Snap (BeatsAt (where.x), false);
			if (BeatsAt (where.x) < _start || BeatsAt (where.x) >= _end) {
				return; // outside the region
			}
			t    = std::max (t, _start);
			_new = NoteItem { NotePtr (), t, std::min (Unit (t), _end - t), PitchAt (where.y), _velocity,
			                  _notes.empty () ? 0 : _notes.front ().channel };
			_min_length = _new.length;
			_selection.clear ();
			_drag = Draw_;
		} else {
			if (!(mods & B_SHIFT_KEY)) {
				_selection.clear ();
			}
			_drag = Band;
		}
		Redraw ();
	}

	void MouseMoved (BPoint where, uint32, const BMessage*) override
	{
		switch (_drag) {
			case None: {
				NoteItem const* hit = where.x >= kKeysWidth && where.y >= kRulerHeight ? NoteAt (where) : NULL;
				bool            end = hit && AtEnd (*hit, where.x);
				if (end != _end_cursor) {
					_end_cursor = end;
					BCursor cursor (end ? B_CURSOR_ID_RESIZE_EAST_WEST : B_CURSOR_ID_SYSTEM_DEFAULT);
					SetViewCursor (&cursor);
				}
				return;
			}
			case Keys:
				PlayKey (PitchAt (where.y));
				return;
			case Band:
				break;
			case Draw_:
				_new.length = std::min (_end, std::max (_new.time + _min_length, Snap (BeatsAt (where.x), true))) - _new.time;
				break;
			case Move: {
				bool moved = fabsf (where.x - _from.x) >= 3;
				Beats by   = BeatsAt (where.x) - BeatsAt (_from.x);
				_dt = moved ? ClampMove (Snap (_grabbed.time + by, true) - _grabbed.time) : Beats ();
				_dp = ClampPitch (PitchAt (where.y) - PitchAt (_from.y));
				break;
			}
			case Resize:
				_dt = fabsf (where.x - _from.x) >= 3
				          ? Snap (_grabbed.time + _grabbed.length + BeatsAt (where.x) - BeatsAt (_from.x), true) - _grabbed.time - _grabbed.length
				          : Beats ();
				break;
		}
		_to = where;
		Redraw ();
	}

	void MouseUp (BPoint where) override
	{
		if (_drag == None) {
			return;
		}
		TempoMap::fetch ();
		MouseMoved (where, B_INSIDE_VIEW, NULL);
		Kind drag = _drag;
		_drag     = None;
		if (drag == Keys) {
			PlayKey (-1);
			return;
		}
		if (drag == Band) {
			BRect band = BandRect ();
			for (auto const& n : _notes) {
				if (band.Intersects (NoteRect (n))) {
					_selection.insert (n.note);
				}
			}
			Redraw ();
		} else if (drag == Draw_) {
			AddNotes ("add note", std::vector<NoteItem> (1, _new));
		} else if (drag == Move) {
			if (!_dt && !_dp) { // a plain click on one of several selected notes
				_selection.clear ();
				_selection.insert (_grabbed.note);
				Redraw ();
			}
			MoveSelected (_dt, _dp);
		} else if (_dt) {
			Beats by = _dt;
			Edit ("resize notes", [by] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) {
				Beats length = Resized (n->length (), by);
				if (length != n->length ()) {
					cmd->change (n, MidiModel::NoteDiffCommand::Length, length);
				}
			});
		}
		/* no Invalidate () for the edits: what the drag shows stays until the pulse
		 * brings the changed notes, so they don't jump back in between */
	}

	void KeyDown (const char* bytes, int32 count) override
	{
		bool  shift = modifiers () & B_SHIFT_KEY;
		Beats unit  = Unit (_notes.empty () ? _start : FirstSelected ().time);
		TempoMap::fetch ();
		switch (bytes[0]) {
			case B_DELETE:
			case B_BACKSPACE:
				DeleteSelected ();
				break;
			case B_UP_ARROW:
				MoveSelected (Beats (), ClampPitch (shift ? 12 : 1));
				break;
			case B_DOWN_ARROW:
				MoveSelected (Beats (), ClampPitch (shift ? -12 : -1));
				break;
			case B_LEFT_ARROW:
				MoveSelected (ClampMove (-unit), 0);
				break;
			case B_RIGHT_ARROW:
				MoveSelected (ClampMove (unit), 0);
				break;
			default:
				BView::KeyDown (bytes, count);
		}
	}

	void MessageReceived (BMessage* msg) override
	{
		float dy = 0;
		if (msg->what == B_MOUSE_WHEEL_CHANGED && msg->FindFloat ("be:wheel_delta_y", &dy) == B_OK && dy != 0) {
			if (modifiers () & B_COMMAND_KEY) {
				Window ()->PostMessage (dy < 0 ? kMsgZoomIn : kMsgZoomOut);
			} else {
				BScrollBar* bar = dynamic_cast<BScrollBar*> (Window ()->FindView (modifiers () & B_SHIFT_KEY ? "hscroll" : "vscroll"));
				bar->SetValue (bar->Value () + dy * 3 * kRowHeight);
			}
			return;
		}
		BView::MessageReceived (msg);
	}

private:
	enum Kind { None, Move, Resize, Band, Draw_, Keys };

	float Y (int pitch) const { return kRulerHeight + (127 - pitch) * kRowHeight - _sy; }
	int   PitchAt (float y) const
	{
		return std::min (127, std::max (0, 127 - (int)floorf ((y - kRulerHeight + _sy) / kRowHeight)));
	}

	static Beats BarStart (int bar) { return TempoMap::use ()->quarters_at (BBT_Argument (bar, 1, 0)); }

	/* the grid line before b, or the nearest one; lines are counted from each bar's start */
	Beats Snap (Beats b, bool nearest) const
	{
		if (_grid == 0 || b < Beats ()) {
			return std::max (b, Beats ());
		}
		int   bar  = TempoMap::use ()->bbt_at (b).bars;
		Beats from = BarStart (bar), next = BarStart (bar + 1);
		int64 step = _grid == kBar ? (next - from).to_ticks () : _grid;
		Beats low  = from + Beats::ticks ((b - from).to_ticks () / step * step);
		Beats high = std::min (low + Beats::ticks (step), next);
		return nearest && b - low >= high - b ? high : low;
	}

	/* the grid's step at t; a quarter note when it's off */
	Beats Unit (Beats t) const
	{
		if (_grid == kBar) {
			int bar = TempoMap::use ()->bbt_at (t).bars;
			return BarStart (bar + 1) - BarStart (bar);
		}
		return Beats::ticks (_grid ? _grid : Beats::PPQN);
	}

	static Beats Resized (Beats length, Beats by)
	{
		return std::max (length + by, std::min (length, Beats::ticks (kShortest)));
	}

	std::vector<NoteItem> Selected () const
	{
		std::vector<NoteItem> out;
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				out.push_back (n);
			}
		}
		return out;
	}
	NoteItem const& FirstSelected () const
	{
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				return n;
			}
		}
		return _notes.front ();
	}

	/* keep the selected notes' starts in the region, and their pitches in 0 to 127 */
	Beats ClampMove (Beats by) const
	{
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				by = std::max (_start - n.time, std::min (by, _end - Beats::one_tick () - n.time));
			}
		}
		return by;
	}
	int ClampPitch (int by) const
	{
		for (auto const& n : _notes) {
			if (_selection.count (n.note)) {
				by = std::max (-n.pitch, std::min (by, 127 - n.pitch));
			}
		}
		return by;
	}

	BRect NoteRect (NoteItem const& n) const
	{
		float left = floorf (X (n.time));
		return BRect (left, Y (n.pitch), std::max (left + 2, floorf (X (n.time + n.length)) - 1), Y (n.pitch) + kRowHeight - 1);
	}
	BRect BandRect () const
	{
		return BRect (std::min (_from.x, _to.x), std::min (_from.y, _to.y), std::max (_from.x, _to.x), std::max (_from.y, _to.y));
	}
	NoteItem const* NoteAt (BPoint where) const
	{
		for (auto it = _notes.rbegin (); it != _notes.rend (); ++it) { // the last drawn is on top
			if (NoteRect (*it).Contains (where)) {
				return &*it;
			}
		}
		return NULL;
	}
	/* on the note's right edge, if there's room left to grab the rest */
	bool AtEnd (NoteItem const& n, float x) const
	{
		BRect r = NoteRect (n);
		return r.Width () >= 8 && x > r.right - std::min (6.f, r.Width () / 3);
	}

	void DrawNote (NoteItem const& n, bool selected, BRect update)
	{
		BRect r = NoteRect (n);
		if (!r.Intersects (update)) {
			return;
		}
		/* the louder, the darker */
		float     v = n.velocity / 127.f;
		rgb_color fill = { (uint8)(190 - 130 * v), (uint8)(215 - 115 * v), (uint8)(240 - 75 * v), 255 };
		SetHighColor (fill);
		FillRect (r);
		if (selected) {
			SetHighColor (220, 120, 20);
			StrokeRect (r);
			StrokeRect (r.InsetByCopy (1, 1));
		} else {
			SetHighColor (tint_color (fill, B_DARKEN_3_TINT));
			StrokeRect (r);
		}
	}

	void DrawKeys (BRect update)
	{
		BRect keys (0, kRulerHeight, kKeysWidth - 1, Bounds ().bottom);
		if (!keys.Intersects (update)) {
			return;
		}
		PushState ();
		BRegion clip (keys);
		ConstrainClippingRegion (&clip);
		SetFont (be_plain_font);
		SetFontSize (9);
		for (int p = 0; p < 128; ++p) {
			BRect row (0, Y (p), kKeysWidth - 1, Y (p) + kRowHeight - 1);
			if (!row.Intersects (keys)) {
				continue;
			}
			SetHighColor (255, 255, 255);
			if (p == _playing) {
				SetHighColor (255, 200, 120);
			}
			FillRect (row);
			if (IsBlackKey (p)) {
				if (p != _playing) {
					SetHighColor (50, 50, 50);
				}
				FillRect (BRect (0, row.top, kKeysWidth * 0.6, row.bottom));
				SetHighColor (190, 190, 190); // the crack between its white neighbours
				StrokeLine (BPoint (kKeysWidth * 0.6 + 1, row.top + kRowHeight / 2), BPoint (row.right, row.top + kRowHeight / 2));
			} else if (p % 12 == 0 || p % 12 == 5) {
				SetHighColor (190, 190, 190);
				StrokeLine (row.LeftBottom (), row.RightBottom ());
			}
			if (p % 12 == 0) {
				SetHighColor (60, 60, 60);
				SetLowColor (255, 255, 255);
				SetDrawingMode (B_OP_OVER);
				DrawString (ParameterDescriptor::midi_note_name (p).c_str (), BPoint (kKeysWidth - 24, row.bottom - 2));
				SetDrawingMode (B_OP_COPY);
			}
		}
		SetHighColor (120, 120, 120);
		StrokeLine (keys.RightTop (), keys.RightBottom ());
		PopState ();
	}

	/* sound a key through the track (its instrument or MIDI output); -1 lets it go */
	void PlayKey (int pitch)
	{
		if (pitch == _playing) {
			return;
		}
		int                        was   = _playing, velocity = _velocity;
		int                        chan  = _notes.empty () ? 0 : _notes.front ().channel;
		std::shared_ptr<MidiTrack> track = std::dynamic_pointer_cast<MidiTrack> (_track);
		_playing = pitch;
		RunInApp ([track, was, pitch, velocity, chan] {
			if (was >= 0) {
				uint8_t off[3] = { (uint8_t)(0x80 | chan), (uint8_t)was, 64 };
				track->write_immediate_event (Evoral::LIVE_MIDI_EVENT, 3, off);
			}
			if (pitch >= 0) {
				uint8_t on[3] = { (uint8_t)(0x90 | chan), (uint8_t)pitch, (uint8_t)velocity };
				track->write_immediate_event (Evoral::LIVE_MIDI_EVENT, 3, on);
			}
		});
		if (Window ()) {
			Invalidate (BRect (0, kRulerHeight, kKeysWidth - 1, Bounds ().bottom));
		}
	}

	/* one undoable step; the new notes become the selection. A region that is too
	 * short for them grows, as in Ardour. */
	void AddNotes (const char* name, std::vector<NoteItem> const& items)
	{
		std::shared_ptr<MidiRegion> region = _region;
		ARDOUR::Session*            session = _session;
		std::vector<NotePtr>        notes;
		Beats                       offset = SourceOffset (_region), end = _end;
		_selection.clear ();
		for (auto const& n : items) {
			notes.push_back (NotePtr (new Evoral::Note<Beats> (n.channel, n.time - offset, n.length, n.pitch, n.velocity)));
			_selection.insert (notes.back ());
			end = std::max (end, n.time + n.length);
		}
		if (notes.empty ()) {
			return;
		}
		bool grow = end > _end;
		RunInApp ([session, region, notes, name, end, grow] {
			std::shared_ptr<MidiModel>  model = region->model ();
			MidiModel::NoteDiffCommand* cmd   = model->new_note_diff_command (name);
			for (auto const& n : notes) {
				cmd->add (n);
			}
			session->begin_reversible_command (name);
			if (grow) {
				region->clear_changes ();
				region->set_length (region->position ().distance (timepos_t (end)));
				session->add_stateful_diff_command (region);
			}
			model->apply_diff_command_as_subcommand (*session, cmd);
			session->commit_reversible_command ();
		});
	}

	void MoveSelected (Beats by, int pitches)
	{
		if (!by && !pitches) {
			return;
		}
		Edit ("move notes", [by, pitches] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) {
			if (by) {
				cmd->change (n, MidiModel::NoteDiffCommand::StartTime, n->time () + by);
			}
			if (pitches) {
				cmd->change (n, MidiModel::NoteDiffCommand::NoteNumber, (uint8_t)std::min (127, std::max (0, n->note () + pitches)));
			}
		});
	}

	/* one undoable change to the selected notes, which change () adds to the command */
	void Edit (const char* name, std::function<void (MidiModel::NoteDiffCommand*, NotePtr const&)> change)
	{
		Edit (name, _selection, change);
	}
	void Edit (const char* name, std::set<NotePtr> const& notes, std::function<void (MidiModel::NoteDiffCommand*, NotePtr const&)> change)
	{
		if (notes.empty ()) {
			return;
		}
		std::shared_ptr<MidiModel> model   = _region->model ();
		ARDOUR::Session*           session = _session;
		RunInApp ([session, model, notes, name, change] {
			std::vector<NotePtr> present; // an undo may have removed some since
			{
				MidiModel::ReadLock lock (model->read_lock ());
				for (auto const& n : model->notes ()) {
					if (notes.count (n)) {
						present.push_back (n);
					}
				}
			}
			MidiModel::NoteDiffCommand* cmd = model->new_note_diff_command (name);
			for (auto const& n : present) {
				change (cmd, n);
			}
			if (cmd->changes ().empty () && !cmd->adds_or_removes ()) {
				delete cmd;
				return;
			}
			model->apply_diff_command_as_commit (session, cmd);
		});
	}

	ARDOUR::Session*            _session;
	std::shared_ptr<Track>      _track;
	std::shared_ptr<MidiRegion> _region;
	BView*                      _lane = NULL;

	std::vector<NoteItem> _notes;
	std::set<NotePtr>     _selection;
	bool                  _loaded    = false;
	uint64                _signature = 0;
	Beats                 _origin; // the bar the region starts in, at the left edge
	Beats                 _start;
	Beats                 _end;

	float  _ppt      = 48.f / Beats::PPQN; // pixels per tick
	float  _sx       = 0;
	float  _sy       = 0;
	float  _playhead = -10;
	int32  _grid     = Beats::PPQN / 4;
	int    _velocity = 100;
	int    _playing  = -1;

	Kind     _drag = None;
	BPoint   _from;
	BPoint   _to;
	NoteItem _grabbed;
	NoteItem _new;
	Beats    _min_length;
	Beats    _dt;
	int      _dp         = 0;
	bool     _end_cursor = false;
};

void
RollView::DrawGrid (BView* view, bool lines) const
{
	TempoMap::SharedPtr map    = TempoMap::use ();
	BRect               b      = view->Bounds ();
	rgb_color           base   = ui_color (B_DOCUMENT_BACKGROUND_COLOR);
	float               labels = -1000;
	if (!lines) {
		view->SetHighUIColor (B_PANEL_TEXT_COLOR);
		view->SetFont (be_plain_font);
		view->SetFontSize (be_plain_font->Size () * 0.85);
	}
	int bar = map->bbt_at (std::max (Beats (), BeatsAt (kKeysWidth))).bars;
	for (Beats from = BarStart (bar); X (from) <= b.right; ++bar) {
		Beats next = BarStart (bar + 1);
		if (lines) {
			if (_grid > 0 && _grid * _ppt >= 5) {
				view->SetHighColor (tint_color (base, 1.12));
				for (Beats t = from; t < next; t += Beats::ticks (_grid)) {
					view->StrokeLine (BPoint (floorf (X (t)), b.top), BPoint (floorf (X (t)), b.bottom));
				}
			}
			Beats second = map->quarters_at (BBT_Argument (bar, 2, 0));
			if ((second - from).to_ticks () * _ppt >= 5) {
				view->SetHighColor (tint_color (base, 1.3));
				int beats = map->metric_at (from).meter ().divisions_per_bar ();
				for (int beat = 2; beat <= beats; ++beat) {
					float x = floorf (X (map->quarters_at (BBT_Argument (bar, beat, 0))));
					view->StrokeLine (BPoint (x, b.top), BPoint (x, b.bottom));
				}
			}
			view->SetHighColor (tint_color (base, 1.7));
			view->StrokeLine (BPoint (floorf (X (from)), b.top), BPoint (floorf (X (from)), b.bottom));
		} else if (X (from) - labels >= 34) {
			labels = floorf (X (from));
			BString text;
			text << bar;
			view->StrokeLine (BPoint (labels, kRulerHeight - 9), BPoint (labels, kRulerHeight - 1));
			view->DrawString (text, BPoint (labels + 4, kRulerHeight - 6));
		}
		from = next;
	}
}

/* ---- the lane under the notes: velocity or one controller -------------------- */

static const struct {
	const char*    label;
	AutomationType type; // NullAutomation: the notes' velocities
	int            id;
	int            max;
	int            centre; // -1: none
} kControllers[] = {
	{ "Velocity", NullAutomation, 0, 127, -1 },
	{ "Modulation (CC 1)", MidiCCAutomation, 1, 127, -1 },
	{ "Volume (CC 7)", MidiCCAutomation, 7, 127, -1 },
	{ "Pan (CC 10)", MidiCCAutomation, 10, 127, 64 },
	{ "Expression (CC 11)", MidiCCAutomation, 11, 127, -1 },
	{ "Sustain pedal (CC 64)", MidiCCAutomation, 64, 127, -1 },
	{ "Pitch bend", MidiPitchBenderAutomation, 0, 16383, 8192 },
};

/* Dragging draws: a value in every grid cell passed, or on every note's bar. The
 * second button wipes a controller's values. Each drag is one undoable step.
 * shortcut: controllers are those of the first note's channel; add a channel choice
 * when regions with several channels matter. */
class LaneView : public BView
{
public:
	LaneView (Session* session, std::shared_ptr<MidiRegion> region, RollView* roll)
		: BView ("lane view", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
		, _session (session)
		, _region (region)
		, _roll (roll)
	{
		SetViewColor (B_TRANSPARENT_COLOR);
		SetExplicitMinSize (BSize (320, 50));
	}

	void SetController (int32 index)
	{
		_controller = index;
		_drag       = None;
		_hold       = 0;
		_velocities.clear ();
		_points     = Read ();
		SetToolTip (IsVelocity () ? (const char*)NULL : "Drag to draw values.\nDrag with the second button to remove them.");
		Invalidate ();
	}

	bool Dragging () const { return _drag != None; }

	/* show what the engine has now */
	void Refresh ()
	{
		if (_drag != None || system_time () < _hold) {
			return;
		}
		Points now = Read ();
		if (now != _points || !_velocities.empty ()) {
			_points.swap (now);
			_velocities.clear ();
			Invalidate ();
		}
	}

	void Draw (BRect update) override
	{
		TempoMap::fetch ();
		BRect     b     = Bounds ();
		rgb_color base  = ui_color (B_DOCUMENT_BACKGROUND_COLOR);
		rgb_color panel = ui_color (B_PANEL_BACKGROUND_COLOR);

		PushState ();
		BRegion inside (BRect (kKeysWidth, 0, b.right, b.bottom));
		ConstrainClippingRegion (&inside);
		SetHighColor (base);
		FillRect (b & update);
		SetHighColor (0, 0, 0, 40);
		SetDrawingMode (B_OP_ALPHA);
		FillRect (BRect (b.left, b.top, _roll->X (_roll->Start ()) - 1, b.bottom));
		FillRect (BRect (_roll->X (_roll->End ()), b.top, b.right, b.bottom));
		SetDrawingMode (B_OP_COPY);
		_roll->DrawGrid (this, true);
		if (Centre () >= 0) {
			SetHighColor (tint_color (base, 1.5));
			StrokeLine (BPoint (b.left, Y (Centre ())), BPoint (b.right, Y (Centre ())));
		}
		if (IsVelocity ()) {
			DrawVelocities ();
		} else {
			DrawPoints ();
		}
		float x = floorf (_roll->X (_roll->PlayheadBeats ()));
		SetHighColor (230, 60, 40);
		StrokeLine (BPoint (x, b.top), BPoint (x, b.bottom));
		PopState ();

		/* the scale, or the value under the pointer while drawing */
		BRect scale (0, 0, kKeysWidth - 1, b.bottom);
		if (scale.Intersects (update)) {
			SetHighColor (panel);
			SetLowColor (panel);
			FillRect (scale);
			SetHighUIColor (B_PANEL_TEXT_COLOR);
			SetFont (be_plain_font);
			if (_drag == Paint) {
				DrawLabel (_value, b.Height () / 2 + 5);
			} else {
				SetFontSize (be_plain_font->Size () * 0.85);
				DrawLabel (Max (), 13);
				if (Centre () >= 0) {
					DrawLabel (Centre (), Y (Centre ()) + 4);
				}
				DrawLabel (IsVelocity () ? 1 : 0, b.bottom - 4);
			}
			SetHighColor (120, 120, 120);
			StrokeLine (scale.RightTop (), scale.RightBottom ());
		}
	}

	void MouseDown (BPoint where) override
	{
		int32 buttons = 0;
		Window ()->CurrentMessage ()->FindInt32 ("buttons", &buttons);
		bool erase = !(buttons & B_PRIMARY_MOUSE_BUTTON);
		if (_drag != None || where.x < kKeysWidth || (erase && IsVelocity ())) {
			return;
		}
		TempoMap::fetch ();
		SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);
		_drag = erase ? Erase : Paint;
		_from = _to = Beats ();
		_painted.clear ();
		_last = where;
		/* starting on a selected note's bar keeps to the selected notes */
		_selected_only = false;
		for (auto const& n : _roll->Notes ()) {
			_selected_only |= _roll->IsSelected (n) && OnBar (n, where.x, where.x);
		}
		MouseMoved (where, B_INSIDE_VIEW, NULL);
	}

	void MouseMoved (BPoint where, uint32, const BMessage*) override
	{
		if (_drag == None) {
			return;
		}
		TempoMap::fetch ();
		_value = ValueAt (where.y);
		if (IsVelocity ()) {
			for (auto const& n : _roll->Notes ()) {
				if (OnBar (n, _last.x, where.x) && (!_selected_only || _roll->IsSelected (n))) {
					_velocities[n.note] = std::max (1, ValueAt (YBetween (where, _roll->X (n.time))));
				}
			}
		} else {
			Beats a = std::max (_roll->Start (), _roll->BeatsAt (std::min (_last.x, where.x)));
			Beats b = std::min (_roll->End () - Beats::one_tick (), _roll->BeatsAt (std::max (_last.x, where.x)));
			for (Beats cell = a; cell <= b;) {
				Beats from = std::max (_roll->Start (), _roll->Cell (cell));
				Beats to   = std::min (_roll->End (), _roll->NextCell (_roll->Cell (cell)));
				if (_from == _to) {
					_from = from;
					_to   = to;
				}
				_from = std::min (_from, from);
				_to   = std::max (_to, to);
				if (_drag == Paint) {
					bool here      = _roll->BeatsAt (where.x) >= from && _roll->BeatsAt (where.x) < to;
					_painted[from] = here ? _value : ValueAt (YBetween (where, _roll->X (from)));
				}
				cell = to;
			}
		}
		_last = where;
		Invalidate ();
	}

	void MouseUp (BPoint where) override
	{
		if (_drag == None) {
			return;
		}
		MouseMoved (where, B_INSIDE_VIEW, NULL);
		if (IsVelocity ()) {
			_roll->SetVelocities (_velocities);
		} else if (_from < _to) {
			_points = Shown ();
			Commit ();
		}
		_drag = None;
		_hold = system_time () + 300000; // let the engine apply it before reading it back
		Invalidate ();
	}

private:
	enum Kind { None, Paint, Erase };
	typedef std::vector<std::pair<Beats, double> > Points; // times are on the session's timeline

	bool  IsVelocity () const { return kControllers[_controller].type == NullAutomation; }
	int   Max () const { return kControllers[_controller].max; }
	int   Centre () const { return kControllers[_controller].centre; }
	bool  IsSwitch () const { return kControllers[_controller].id == 64; }
	Evoral::Parameter Param () const
	{
		return Evoral::Parameter (kControllers[_controller].type, _roll->Channel (), kControllers[_controller].id);
	}

	float Y (double value) const { return floorf (4 + (1 - value / Max ()) * (Bounds ().Height () - 8)); }
	int   ValueAt (float y) const
	{
		int v = llrintf ((1 - (y - 4) / (Bounds ().Height () - 8)) * Max ());
		v     = std::min (Max (), std::max (0, v));
		if (Centre () >= 0 && fabsf (y - Y (Centre ())) < 3) {
			v = Centre ();
		}
		return IsSwitch () ? (v >= 64 ? 127 : 0) : v;
	}
	/* where the line from the last pointer position to this one crosses x */
	float YBetween (BPoint where, float x) const
	{
		if (fabsf (where.x - _last.x) < 1) {
			return where.y;
		}
		float t = std::min (1.f, std::max (0.f, (x - _last.x) / (where.x - _last.x)));
		return _last.y + t * (where.y - _last.y);
	}
	bool OnBar (NoteItem const& n, float x0, float x1) const
	{
		float x = _roll->X (n.time);
		return n.time < _roll->End () && x >= std::min (x0, x1) - 5 && x <= std::max (x0, x1) + 3;
	}

	Points Read () const
	{
		Points                     out;
		std::shared_ptr<MidiModel> model = _region->model ();
		if (IsVelocity () || !model) {
			return out;
		}
		std::shared_ptr<AutomationControl> control = model->automation_control (Param ());
		if (!control) {
			return out;
		}
		Beats                     offset = SourceOffset (_region);
		PBD::RWLock::ReaderLock   lock (control->alist ()->lock ());
		for (auto const& e : *control->alist ()) {
			out.push_back (std::make_pair (e->when.beats () + offset, e->value));
		}
		return out;
	}

	/* the values with the current drag's */
	Points Shown () const
	{
		if (_drag == None || _from == _to) {
			return _points;
		}
		Points out;
		for (auto const& p : _points) {
			if (p.first < _from || p.first >= _to) {
				out.push_back (p);
			}
		}
		out.insert (out.end (), _painted.begin (), _painted.end ());
		std::sort (out.begin (), out.end ());
		return out;
	}

	void Commit ()
	{
		ARDOUR::Session*            session = _session;
		std::shared_ptr<MidiSource> source  = _region->midi_source ();
		std::shared_ptr<MidiModel>  model   = _region->model ();
		Evoral::Parameter           param   = Param ();
		Beats                       offset  = SourceOffset (_region);
		timepos_t                   from (_from - offset), to (_to - offset - Beats::one_tick ());
		std::map<Beats, double>     painted = _painted;
		RunInApp ([session, source, model, param, offset, from, to, painted] {
			std::shared_ptr<AutomationList> list   = model->automation_control (param, true)->alist ();
			XMLNode&                        before = list->get_state ();
			size_t                          size   = list->size ();
			list->freeze ();
			list->erase_range (from, to);
			if (painted.empty () && list->size () == size) {
				list->thaw ();
				delete &before;
				return;
			}
			for (auto const& p : painted) {
				list->fast_simple_add (timepos_t (p.first - offset), p.second); // thaw () sorts them
			}
			list->thaw ();
			session->begin_reversible_command ("edit controller");
			session->add_command (new MementoCommand<AutomationList> (
				new MidiAutomationListBinder (*source, param), &before, &list->get_state ()));
			session->commit_reversible_command ();
		});
	}

	void DrawVelocities ()
	{
		float bottom = Bounds ().bottom;
		for (auto const& n : _roll->Notes ()) {
			auto  drawn = _velocities.find (n.note);
			float x     = floorf (_roll->X (_roll->Dragged (n).time));
			float y     = Y (drawn == _velocities.end () ? n.velocity : drawn->second);
			SetHighColor (_roll->IsSelected (n) ? make_color (220, 120, 20) : make_color (60, 100, 165));
			FillRect (BRect (x, y, x + 1, bottom));
			FillRect (BRect (x - 2, y - 2, x + 3, y + 2));
		}
	}

	void DrawPoints ()
	{
		Points pts = Shown ();
		if (pts.empty ()) {
			return;
		}
		/* as the engine plays them: held until the next value, or sliding to it from
		 * the region's start on */
		bool  slide  = EventTypeMap::instance ().interpolation_of (Param ()) == Evoral::ControlList::Linear;
		float zero   = Y (std::max (0, Centre ()));
		float right  = _roll->X (_roll->End ());
		bool  lead   = slide && pts.front ().first > _roll->Start ();
		if (lead) {
			pts.insert (pts.begin (), std::make_pair (_roll->Start (), pts.front ().second));
		}
		for (size_t i = 0; i < pts.size (); ++i) {
			float x    = floorf (_roll->X (pts[i].first)), y = Y (pts[i].second);
			bool  last = i + 1 == pts.size ();
			float next = last ? std::max (x, right) : floorf (_roll->X (pts[i + 1].first));
			float to   = !last && slide ? Y (pts[i + 1].second) : y;
			SetHighColor (60, 100, 165, 70);
			SetDrawingMode (B_OP_ALPHA);
			BPoint area[4] = { BPoint (x, zero), BPoint (x, y), BPoint (next, to), BPoint (next, zero) };
			FillPolygon (area, 4);
			SetDrawingMode (B_OP_COPY);
			SetHighColor (60, 100, 165);
			StrokeLine (BPoint (x, y), BPoint (next, to));
			if (!last && !slide) {
				StrokeLine (BPoint (next, y), BPoint (next, Y (pts[i + 1].second)));
			}
			if (i > 0 || !lead) {
				FillRect (BRect (x - 1, y - 1, x + 2, y + 2));
			}
		}
	}

	/* right-aligned in the scale; a bend counts from its centre */
	void DrawLabel (int value, float y)
	{
		BString text;
		text << (kControllers[_controller].type == MidiPitchBenderAutomation ? value - Centre () : value);
		DrawString (text, BPoint (kKeysWidth - 6 - StringWidth (text), y));
	}

	ARDOUR::Session*            _session;
	std::shared_ptr<MidiRegion> _region;
	RollView*                   _roll;

	int32                   _controller = 0;
	Points                  _points;
	bigtime_t               _hold = 0;
	Kind                    _drag = None;
	BPoint                  _last;
	Beats                   _from; // what the drag replaces: [_from, _to)
	Beats                   _to;
	std::map<Beats, double> _painted;
	std::map<NotePtr, int>  _velocities;
	bool                    _selected_only = false;
	int                     _value         = 0;
};

/* ---- the window ------------------------------------------------------------- */

class VelocitySlider : public BSlider
{
public:
	VelocitySlider ()
		: BSlider ("velocity", "Velocity:", new BMessage (kMsgVelocity), 1, 127, B_HORIZONTAL, B_TRIANGLE_THUMB)
	{
		SetModificationMessage (new BMessage (kMsgVelMoving));
		SetExplicitMinSize (BSize (180, B_SIZE_UNSET));
		SetExplicitMaxSize (BSize (260, B_SIZE_UNSET));
		SetBarThickness (4);
	}
	const char* UpdateText () const override
	{
		_text.SetToFormat ("%d", (int)Value ());
		return _text;
	}

private:
	mutable BString _text;
};

class PianoRollWindow : public BWindow
{
public:
	PianoRollWindow (Session* session, std::shared_ptr<Track> track, std::shared_ptr<MidiRegion> region)
		: BWindow (BRect (120, 120, 1020, 620), "PowerDAW", B_DOCUMENT_WINDOW, B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS)
		, _session (session)
		, _track (track)
		, _region (region)
	{
		BMenuBar* bar  = new BMenuBar ("menu");
		BMenu*    file = new BMenu ("File");
		file->AddItem (new BMenuItem ("Close", new BMessage (B_QUIT_REQUESTED), 'W'));
		BMenuItem* save = new BMenuItem ("Save", new BMessage (kMsgSave), 'S');
		save->SetTarget (be_app);
		file->AddItem (save);
		bar->AddItem (file);

		BMenu* edit = new BMenu ("Edit");
		edit->AddItem (new BMenuItem ("Undo", new BMessage (kMsgUndo), 'Z'));
		edit->AddItem (new BMenuItem ("Redo", new BMessage (kMsgRedo), 'Z', B_SHIFT_KEY));
		edit->AddSeparatorItem ();
		edit->AddItem (new BMenuItem ("Cut", new BMessage (B_CUT), 'X'));
		edit->AddItem (new BMenuItem ("Copy", new BMessage (B_COPY), 'C'));
		edit->AddItem (new BMenuItem ("Paste", new BMessage (B_PASTE), 'V'));
		edit->AddItem (new BMenuItem ("Duplicate", new BMessage (kMsgDuplicate), 'D'));
		edit->AddItem (new BMenuItem ("Delete", new BMessage (kMsgDelete)));
		edit->AddItem (new BMenuItem ("Select all", new BMessage (kMsgSelectAll), 'A'));
		bar->AddItem (edit);

		BMenu* view = new BMenu ("View");
		view->AddItem (new BMenuItem ("Zoom in", new BMessage (kMsgZoomIn), '+'));
		view->AddItem (new BMenuItem ("Zoom out", new BMessage (kMsgZoomOut), '-'));
		view->AddSeparatorItem ();
		_follow = new BMenuItem ("Follow playhead", new BMessage (kMsgFollow));
		_follow->SetMarked (true);
		view->AddItem (_follow);
		bar->AddItem (view);
		AddShortcut ('=', B_COMMAND_KEY, new BMessage (kMsgZoomIn));
		AddShortcut ('+', B_COMMAND_KEY | B_SHIFT_KEY, new BMessage (kMsgZoomIn));

		BPopUpMenu* grid = new BPopUpMenu ("grid");
		static const struct { const char* label; int32 ticks; } units[] = {
			{ "Off", 0 }, { "Bar", kBar }, { "1/4", 1920 }, { "1/8", 960 }, { "1/8 triplet", 640 },
			{ "1/16", 480 }, { "1/16 triplet", 320 }, { "1/32", 240 },
		};
		for (auto const& u : units) {
			BMessage* m = new BMessage (kMsgGrid);
			m->AddInt32 ("ticks", u.ticks);
			BMenuItem* item = new BMenuItem (u.label, m);
			item->SetMarked (u.ticks == 480); // RollView's default
			grid->AddItem (item);
		}
		BMenuField* snap = new BMenuField ("snap", "Snap to:", grid);
		snap->SetExplicitMaxSize (BSize (190, B_SIZE_UNSET));

		BPopUpMenu* lanes = new BPopUpMenu ("lane");
		for (int32 i = 0; i < (int32)B_COUNT_OF (kControllers); ++i) {
			BMessage* m = new BMessage (kMsgLane);
			m->AddInt32 ("index", i);
			lanes->AddItem (new BMenuItem (kControllers[i].label, m));
		}
		lanes->ItemAt (0)->SetMarked (true);
		BMenuField* lane = new BMenuField ("lane", "Lane:", lanes);
		lane->SetExplicitMaxSize (BSize (230, B_SIZE_UNSET));

		_velocity = new VelocitySlider ();
		_roll     = new RollView (session, track, region);
		_lane     = new LaneView (session, region, _roll);
		_roll->SetLane (_lane);
		_hscroll  = new BScrollBar ("hscroll", NULL, 0, 0, B_HORIZONTAL);
		_vscroll  = new BScrollBar ("vscroll", NULL, 0, 0, B_VERTICAL);

		BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
			.Add (bar)
			.AddGroup (B_HORIZONTAL)
				.SetInsets (B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING, B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING)
				.Add (snap)
				.AddStrut (12)
				.Add (lane)
				.AddStrut (12)
				.Add (_velocity)
				.AddGlue ()
			.End ()
			.AddSplit (B_VERTICAL, 5)
				.AddGroup (B_HORIZONTAL, 0, 5)
					.Add (_roll)
					.Add (_vscroll)
				.End ()
				.AddGroup (B_HORIZONTAL, 0, 1)
					.Add (_lane)
					.AddStrut (B_V_SCROLL_BAR_WIDTH)
				.End ()
			.End ()
			.AddGroup (B_HORIZONTAL, 0)
				.Add (_hscroll)
				.AddStrut (B_V_SCROLL_BAR_WIDTH)
			.End ();

		TempoMap::fetch ();
		_roll->Refresh ();
		_roll->MakeFocus (true);
		_velocity->SetValue (_roll->Velocity ());
		BMessage pulse (kMsgPulse);
		_runner = new BMessageRunner (BMessenger (this), &pulse, 40000); // 25 Hz
	}

	~PianoRollWindow () { delete _runner; }

	std::shared_ptr<MidiRegion> region () const { return _region; }

	void DispatchMessage (BMessage* msg, BHandler* handler) override
	{
		if (TransportKey (_session, msg)) {
			return;
		}
		BWindow::DispatchMessage (msg, handler);
	}

	void MessageReceived (BMessage* msg) override
	{
		ARDOUR::Session* session = _session;
		switch (msg->what) {
			case kMsgPulse:
				Pulse ();
				break;
			case kMsgGrid: {
				int32 ticks = 0;
				msg->FindInt32 ("ticks", &ticks);
				_roll->SetGrid (ticks);
				break;
			}
			case kMsgVelMoving:
			case kMsgVelocity:
				_velocity_moving = msg->what == kMsgVelMoving;
				_velocity_until  = system_time () + 300000; // let the engine apply it before showing it
				_roll->SetVelocity (_velocity->Value (), !_velocity_moving);
				break;
			case kMsgUndo:
				RunInApp ([session] { session->undo (1); });
				break;
			case kMsgRedo:
				RunInApp ([session] { session->redo (1); });
				break;
			case kMsgDelete:
				_roll->DeleteSelected ();
				break;
			case B_CUT:
				_roll->Copy ();
				_roll->DeleteSelected ();
				break;
			case B_COPY:
				_roll->Copy ();
				break;
			case B_PASTE:
				_roll->Paste ();
				break;
			case kMsgDuplicate:
				_roll->Duplicate ();
				break;
			case kMsgFollow:
				_follow->SetMarked (!_follow->IsMarked ());
				break;
			case kMsgLane:
				_lane->SetController (msg->GetInt32 ("index", 0));
				break;
			case kMsgSelectAll:
				_roll->SelectAll ();
				break;
			case kMsgZoomIn:
			case kMsgZoomOut: {
				/* the left edge stays in place */
				float before = _roll->PixelsPerBeat ();
				_roll->Zoom (msg->what == kMsgZoomIn ? 1.5f : 1 / 1.5f);
				float value = _hscroll->Value () * _roll->PixelsPerBeat () / before;
				SyncScroll ();
				_hscroll->SetValue (value);
				SyncScroll ();
				break;
			}
			default:
				BWindow::MessageReceived (msg);
		}
	}

	bool QuitRequested () override
	{
		/* the app thread keeps the list of these windows, and closes them */
		std::shared_ptr<MidiRegion> region = _region;
		RunInApp ([region] { Close (region); });
		return false;
	}

	static void Open (Session* session, std::shared_ptr<Track> track, std::shared_ptr<MidiRegion> region)
	{
		for (PianoRollWindow* w : windows) {
			if (w->_region == region) {
				if (w->Lock ()) {
					w->Activate ();
					w->Unlock ();
				}
				return;
			}
		}
		PianoRollWindow* w = new PianoRollWindow (session, track, region);
		w->MoveBy (24 * (windows.size () % 8), 24 * (windows.size () % 8));
		windows.push_back (w);
		w->Show ();
	}

	/* close the region's window, or all of them */
	static void Close (std::shared_ptr<MidiRegion> region)
	{
		for (auto it = windows.begin (); it != windows.end ();) {
			PianoRollWindow* w = *it;
			if (region && w->_region != region) {
				++it;
				continue;
			}
			it = windows.erase (it);
			if (w->Lock ()) {
				w->Quit ();
			}
		}
	}

private:
	void SyncScroll ()
	{
		float w = _roll->ContentWidth (), vw = _roll->VisibleWidth ();
		float h = _roll->ContentHeight (), vh = _roll->VisibleHeight ();
		_hscroll->SetRange (0, std::max (0.f, w - vw));
		_hscroll->SetProportion (std::min (1.f, vw / w));
		_hscroll->SetSteps (_roll->PixelsPerBeat (), vw * 0.9);
		_vscroll->SetRange (0, std::max (0.f, h - vh));
		_vscroll->SetProportion (std::min (1.f, vh / h));
		_vscroll->SetSteps (kRowHeight, vh * 0.9);
		_roll->SetScroll (_hscroll->Value (), _vscroll->Value ());
	}

	void Pulse ()
	{
		TempoMap::fetch ();

		/* the region may be gone: deleted, undone, or moved to another track (as a copy) */
		std::shared_ptr<RegionList> regions = _track->playlist ()->region_list ();
		if (std::find (regions->begin (), regions->end (), _region) == regions->end ()) {
			PostMessage (B_QUIT_REQUESTED);
			return;
		}

		BString title;
		title.SetToFormat ("%s (%s) - PowerDAW", _region->name ().c_str (), _track->name ().c_str ());
		if (title != Title ()) {
			SetTitle (title);
		}

		_roll->Refresh ();
		SyncScroll ();
		if (!_centred && _roll->VisibleHeight () > 0) {
			_centred = true;
			_vscroll->SetValue (_roll->CentreY ());
			SyncScroll ();
		}
		if (_follow->IsMarked () && _session->transport_rolling () && !_roll->Dragging () && !_lane->Dragging ()) {
			/* turn the page when the playhead leaves it, as long as it's in the region */
			Beats at = _roll->PlayheadBeats ();
			float x  = _roll->X (at) - kKeysWidth, vw = _roll->VisibleWidth ();
			if (at >= _roll->Start () && at < _roll->End () && (x < 0 || x > vw * 0.95)) {
				_hscroll->SetValue (_hscroll->Value () + x - vw * 0.05);
				SyncScroll ();
			}
		}
		_roll->MovePlayhead ();
		_lane->Refresh ();
		if (!_velocity_moving && system_time () > _velocity_until && _velocity->Value () != _roll->Velocity ()) {
			_velocity->SetValue (_roll->Velocity ());
		}
	}

	static std::list<PianoRollWindow*> windows; // for the app thread only

	ARDOUR::Session*            _session;
	std::shared_ptr<Track>      _track;
	std::shared_ptr<MidiRegion> _region;
	BMessageRunner*             _runner;
	RollView*                   _roll;
	LaneView*                   _lane;
	BMenuItem*                  _follow;
	BSlider*                    _velocity;
	BScrollBar*                 _hscroll;
	BScrollBar*                 _vscroll;
	bool                        _centred         = false;
	bool                        _velocity_moving = false;
	bigtime_t                   _velocity_until  = 0;
};

std::list<PianoRollWindow*> PianoRollWindow::windows;

void
OpenPianoRoll (Session* session, std::shared_ptr<Track> track, std::shared_ptr<Region> region)
{
	std::shared_ptr<MidiRegion> reg = std::dynamic_pointer_cast<MidiRegion> (region);
	if (reg && track) {
		PianoRollWindow::Open (session, track, reg);
	}
}

void
ClosePianoRolls ()
{
	PianoRollWindow::Close (std::shared_ptr<MidiRegion> ());
}
