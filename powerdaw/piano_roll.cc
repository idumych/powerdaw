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
#include <Window.h>

#include <algorithm>
#include <cmath>
#include <list>
#include <set>

#include "ardour/midi_region.h"
#include "ardour/midi_track.h"
#include "ardour/parameter_descriptor.h"
#include "ardour/playlist.h"
#include "ardour/session.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using Temporal::BBT_Argument;
using Temporal::Beats;
using Temporal::TempoMap;
using Temporal::timepos_t;

static const float  kKeysWidth   = 58;
static const float  kRulerHeight = 20;
static const float  kRowHeight   = 12;
static const int32  kBar         = -1;   // snap to bars
static const int64  kShortest    = 120;  // ticks: a 1/64 note, the least a drag leaves

enum {
	kMsgPulse     = 'puls',
	kMsgGrid      = 'Pgrd', // "ticks": the snap unit, 0 for none, kBar for bars
	kMsgVelocity  = 'Pvel',
	kMsgVelMoving = 'Pvmv',
	kMsgUndo      = 'Eund',
	kMsgRedo      = 'Ered',
	kMsgDelete    = 'Edel',
	kMsgSelectAll = 'Esal',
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

	/* read the region again; true if the content's extent changed */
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
		Invalidate ();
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
			Invalidate ();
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
		Invalidate ();
	}
	float PixelsPerBeat () const { return _ppt * Beats::PPQN; }

	void SetGrid (int32 ticks) { _grid = ticks; Invalidate (); }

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
		Invalidate ();
	}

	void DeleteSelected ()
	{
		Edit ("delete notes", [] (MidiModel::NoteDiffCommand* cmd, NotePtr const& n) { cmd->remove (n); });
	}

	void MovePlayhead ()
	{
		float x = floorf (X (PlayheadBeats ()));
		if (x != _playhead) {
			Invalidate (BRect (_playhead - 1, 0, _playhead + 1, Bounds ().bottom));
			Invalidate (BRect (x - 1, 0, x + 1, Bounds ().bottom));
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
		DrawGrid (true);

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
		DrawGrid (false);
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
		Invalidate ();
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
		Invalidate ();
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
			Invalidate ();
		} else if (drag == Draw_) {
			AddNote (_new);
		} else if (drag == Move) {
			if (!_dt && !_dp) { // a plain click on one of several selected notes
				_selection.clear ();
				_selection.insert (_grabbed.note);
				Invalidate ();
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

	float X (Beats const& b) const { return kKeysWidth + (b - _origin).to_ticks () * _ppt - _sx; }
	float Y (int pitch) const { return kRulerHeight + (127 - pitch) * kRowHeight - _sy; }
	Beats BeatsAt (float x) const { return _origin + Beats::ticks (llrint ((x - kKeysWidth + _sx) / _ppt)); }
	int   PitchAt (float y) const
	{
		return std::min (127, std::max (0, 127 - (int)floorf ((y - kRulerHeight + _sy) / kRowHeight)));
	}
	Beats PlayheadBeats () const { return TempoMap::use ()->quarters_at_sample (_session->audible_sample ()); }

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

	/* bar, beat and grid lines over the notes' area, or the ruler's ticks and bar numbers */
	void DrawGrid (bool lines)
	{
		TempoMap::SharedPtr map    = TempoMap::use ();
		BRect               b      = Bounds ();
		rgb_color           base   = ui_color (B_DOCUMENT_BACKGROUND_COLOR);
		float               labels = -1000;
		if (!lines) {
			SetHighUIColor (B_PANEL_TEXT_COLOR);
			SetFont (be_plain_font);
			SetFontSize (be_plain_font->Size () * 0.85);
		}
		int bar = map->bbt_at (std::max (Beats (), BeatsAt (kKeysWidth))).bars;
		for (Beats from = BarStart (bar); X (from) <= b.right; ++bar) {
			Beats next = BarStart (bar + 1);
			if (lines) {
				if (_grid > 0 && _grid * _ppt >= 5) {
					SetHighColor (tint_color (base, 1.12));
					for (Beats t = from; t < next; t += Beats::ticks (_grid)) {
						StrokeLine (BPoint (floorf (X (t)), b.top), BPoint (floorf (X (t)), b.bottom));
					}
				}
				Beats second = map->quarters_at (BBT_Argument (bar, 2, 0));
				if ((second - from).to_ticks () * _ppt >= 5) {
					SetHighColor (tint_color (base, 1.3));
					int beats = map->metric_at (from).meter ().divisions_per_bar ();
					for (int beat = 2; beat <= beats; ++beat) {
						float x = floorf (X (map->quarters_at (BBT_Argument (bar, beat, 0))));
						StrokeLine (BPoint (x, b.top), BPoint (x, b.bottom));
					}
				}
				SetHighColor (tint_color (base, 1.7));
				StrokeLine (BPoint (floorf (X (from)), b.top), BPoint (floorf (X (from)), b.bottom));
			} else if (X (from) - labels >= 34) {
				labels = floorf (X (from));
				BString text;
				text << bar;
				StrokeLine (BPoint (labels, kRulerHeight - 9), BPoint (labels, kRulerHeight - 1));
				DrawString (text, BPoint (labels + 4, kRulerHeight - 6));
			}
			from = next;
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

	void AddNote (NoteItem const& n)
	{
		std::shared_ptr<MidiModel> model = _region->model ();
		NotePtr note (new Evoral::Note<Beats> (n.channel, n.time - SourceOffset (_region), n.length, n.pitch, n.velocity));
		_selection.insert (note);
		ARDOUR::Session* session = _session;
		RunInApp ([session, model, note] {
			MidiModel::NoteDiffCommand* cmd = model->new_note_diff_command ("add note");
			cmd->add (note);
			model->apply_diff_command_as_commit (session, cmd);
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
		if (_selection.empty ()) {
			return;
		}
		std::shared_ptr<MidiModel> model   = _region->model ();
		std::set<NotePtr>          notes   = _selection;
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
		edit->AddItem (new BMenuItem ("Delete", new BMessage (kMsgDelete)));
		edit->AddItem (new BMenuItem ("Select all", new BMessage (kMsgSelectAll), 'A'));
		bar->AddItem (edit);

		BMenu* view = new BMenu ("View");
		view->AddItem (new BMenuItem ("Zoom in", new BMessage (kMsgZoomIn), '+'));
		view->AddItem (new BMenuItem ("Zoom out", new BMessage (kMsgZoomOut), '-'));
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
		_velocity = new VelocitySlider ();
		_roll     = new RollView (session, track, region);
		_hscroll  = new BScrollBar ("hscroll", NULL, 0, 0, B_HORIZONTAL);
		_vscroll  = new BScrollBar ("vscroll", NULL, 0, 0, B_VERTICAL);

		BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
			.Add (bar)
			.AddGroup (B_HORIZONTAL)
				.SetInsets (B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING, B_USE_WINDOW_SPACING, B_USE_SMALL_SPACING)
				.Add (snap)
				.AddStrut (12)
				.Add (_velocity)
				.AddGlue ()
			.End ()
			.AddGroup (B_HORIZONTAL, 0)
				.AddGroup (B_VERTICAL, 0)
					.Add (_roll)
					.Add (_hscroll)
				.End ()
				.AddGroup (B_VERTICAL, 0)
					.Add (_vscroll)
					.AddStrut (B_H_SCROLL_BAR_HEIGHT)
				.End ()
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
		_roll->MovePlayhead ();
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
