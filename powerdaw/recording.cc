/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: punch recording, count-in,
 * input monitoring and level meters. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "recording.h"
#include "app.h"
#include "snap.h"
#include "takes.h"
#include "undo.h"

#include <Beep.h>
#include <Button.h>
#include <ControlLook.h>
#include <GroupLayout.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <String.h>
#include <SpaceLayoutItem.h>
#include <ToolTip.h>
#include <Window.h>

#include <algorithm>
#include <cmath>

#include "ardour/location.h"
#include "ardour/meter.h"
#include "ardour/monitor_control.h"
#include "ardour/rc_configuration.h"
#include "ardour/region.h"
#include "ardour/session.h"
#include "ardour/track.h"
#include "pbd/memento_command.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using namespace Temporal;

enum {
	kMsgPunch         = 'Rpun',
	kMsgPunchStart    = 'Rpst',
	kMsgPunchEnd      = 'Rpen',
	kMsgPunchSelection = 'Rprg',
	kMsgPunchLoop     = 'Rplp',
	kMsgLoopStart     = 'Rlst',
	kMsgLoopEnd       = 'Rlen',
	kMsgLoopSelection = 'Rlrg',
	kMsgCountIn       = 'Rcnt', // "bars": 0 for none
	kMsgMonitorArmed  = 'Rmon',
	kMsgMonitorChoice = 'Rmch', // "choice": MonitorChoice
};

static const char* const kMonitorArmed = "monitor_armed"; // in the app's settings

bool
IsRolling (Session* session)
{
	return session->transport_speed (true) != 0;
}

/* ---- punch ------------------------------------------------------------------ */

static Location*
PunchRange (Session* session)
{
	return session->locations ()->auto_punch_location ();
}

static bool
PunchIsOn (Session* session)
{
	return session->config.get_punch_in () && session->config.get_punch_out ();
}

void
SetPunch (Session* session, bool on)
{
	/* the engine loops or punches, and doesn't change over while it's rolling */
	if (on && !session->punch_is_possible ()) {
		beep ();
		return;
	}
	if (on && session->get_play_loop ()) {
		session->request_play_loop (false, true);
	}
	session->config.set_punch_in (on);
	session->config.set_punch_out (on);
}

static void
SetRange (Session* session, Location* range, const char* undo_name, const char* name, Location::Flags kind, samplepos_t start, samplepos_t end)
{
	if (start < 0 || end <= start) {
		beep ();
		return;
	}
	session->begin_reversible_command (undo_name);
	if (range) {
		XMLNode& before = range->get_state ();
		range->set (timepos_t (start), timepos_t (end));
		session->add_command (new MementoCommand<Location> (*range, &before, &range->get_state ()));
	} else {
		XMLNode& before = session->locations ()->get_state ();
		range           = new Location (*session, timepos_t (start), timepos_t (end), name, kind);
		session->locations ()->add (range, true); // the session takes it from there
		session->add_command (new MementoCommand<Locations> (*session->locations (), &before, &session->locations ()->get_state ()));
	}
	session->commit_reversible_command ();
}

void
SetPunchRange (Session* session, samplepos_t start, samplepos_t end)
{
	SetRange (session, PunchRange (session), "punch range", "Punch", Location::IsAutoPunch, start, end);
}

void
SetLoopRange (Session* session, samplepos_t start, samplepos_t end)
{
	if (session->get_play_loop () && session->capture_pending ()) {
		Warn ("Stop before you change the loop: what you record in it would be cut in the wrong place.");
		return;
	}
	SetRange (session, session->locations ()->auto_loop_location (), "loop range", "Loop", Location::IsAutoLoop, start, end);
}

/* for whoever turns punch on without a range: the selected region, the loop, or the four
 * bars from the start of the playhead's */
static void
MakePunchRange (Session* session, std::shared_ptr<Region> const& selected)
{
	Location* loop = session->locations ()->auto_loop_location ();
	if (selected) {
		SetPunchRange (session, selected->position_sample (), selected->position_sample () + selected->length_samples ());
	} else if (loop) {
		SetPunchRange (session, loop->start_sample (), loop->end_sample ());
	} else {
		TempoMap::fetch ();
		Temporal::Beats from, to;
		FourBars (timepos_t (session->audible_sample ()).beats (), from, to);
		SetPunchRange (session, SampleAt (from), SampleAt (to));
	}
}

/* moves one end to the playhead; the other end keeps its distance if that would pass it */
static void
MovePunchEnd (Session* session, bool to_start)
{
	const samplepos_t at    = session->audible_sample ();
	Location*         range = PunchRange (session);
	if (!range) {
		MakePunchRange (session, NULL);
		range = PunchRange (session);
	}
	if (!range) {
		return;
	}
	const samplepos_t start = range->start_sample (), end = range->end_sample ();
	if (to_start) {
		SetPunchRange (session, at, at < end ? end : at + end - start);
	} else {
		SetPunchRange (session, at > start ? start : std::max<samplepos_t> (0, at - (end - start)), at);
	}
}

/* the same for the loop; without a range yet it gets four bars */
static void
MoveLoopEnd (Session* session, bool to_start)
{
	const samplepos_t at    = session->audible_sample ();
	Location*         range = session->locations ()->auto_loop_location ();
	samplepos_t       start = 0, end = 0;
	if (range) {
		start = range->start_sample ();
		end   = range->end_sample ();
	} else {
		TempoMap::fetch ();
		Temporal::Beats first, last;
		FourBars (timepos_t (at).beats (), first, last);
		start = SampleAt (first);
		end   = SampleAt (last);
	}
	if (to_start) {
		SetLoopRange (session, at, at < end ? end : at + end - start);
	} else {
		SetLoopRange (session, at > start ? start : std::max<samplepos_t> (0, at - (end - start)), at);
	}
}

static const rgb_color kPunchOn = { 210, 60, 50, 255 }, kPunchOff = { 150, 150, 150, 255 };

void
DrawPunch (BView* view, Session* session, TimeScale const& scale, BRect update)
{
	Location* range = PunchRange (session);
	if (!range) {
		return;
	}
	const float l = floorf (scale.X (range->start_sample ())), r = floorf (scale.X (range->end_sample ()));
	const bool  on = PunchIsOn (session);
	view->PushState ();
	view->SetHighColor (on ? kPunchOn : kPunchOff);
	view->FillRect (BRect (l, 5, r, 8) & update); // under the loop's
	if (on) {
		view->StrokeLine (BPoint (l, 5), BPoint (l, view->Bounds ().bottom));
		view->StrokeLine (BPoint (r, 5), BPoint (r, view->Bounds ().bottom));
	}
	view->PopState ();
}

uint64
PunchSignature (Session* session)
{
	Location* range = PunchRange (session);
	return range ? (range->start_sample () * 31 + range->end_sample ()) * 2 + PunchIsOn (session) : 0;
}

/* ---- the session window's items ------------------------------------------- */

static BMenuItem*
Item (const char* label, uint32 what, char shortcut = 0, uint32 modifiers = 0)
{
	return new BMenuItem (label, new BMessage (what), shortcut, modifiers);
}

static void
SetMonitorArmed (bool on)
{
	Config->set_monitoring_model (on ? SoftwareMonitoring : ExternalMonitoring);
}

void
AddLoopItems (BMenu* transport)
{
	BMenu* range = new BMenu ("Loop range"); // or drag along the time ruler
	range->AddItem (Item ("Start at playhead", kMsgLoopStart));
	range->AddItem (Item ("End at playhead", kMsgLoopEnd));
	range->AddItem (Item ("Selection", kMsgLoopSelection));
	transport->AddItem (range);
}

void
AddRecordingItems (BMenu* transport)
{
	SetMonitorArmed (App::Get ()->Settings ().GetBool (kMonitorArmed, false));
	transport->AddSeparatorItem ();
	transport->AddItem (Item ("Punch in and out", kMsgPunch, 'U', B_SHIFT_KEY));
	BMenu* range = new BMenu ("Punch range");
	range->AddItem (Item ("Start at playhead", kMsgPunchStart));
	range->AddItem (Item ("End at playhead", kMsgPunchEnd));
	range->AddItem (Item ("Selection", kMsgPunchSelection));
	range->AddItem (Item ("Loop range", kMsgPunchLoop));
	transport->AddItem (range);
	BMenu* count = new BMenu ("Count-in");
	for (int32 bars : { 0, 1, 2, 4 }) {
		BString label ("Off");
		if (bars > 0) {
			label.SetToFormat (bars == 1 ? "%d bar" : "%d bars", (int)bars);
		}
		BMenuItem* item = Item (label, kMsgCountIn);
		item->Message ()->AddInt32 ("bars", bars);
		count->AddItem (item);
	}
	transport->AddItem (count);
	transport->AddItem (Item ("Hear armed tracks", kMsgMonitorArmed));
}

class RecordButton : public BButton
{
public:
	RecordButton (const char* name, BMessage* msg) : BButton (name, "Record", msg) { SetBehavior (B_TOGGLE_BEHAVIOR); }

	void Draw (BRect update) override
	{
		if (Value () != B_CONTROL_ON) {
			BButton::Draw (update);
			return;
		}
		static const rgb_color red   = { 215, 0, 0, 255 };
		BRect                  rect  = Bounds ();
		const uint32           flags = be_control_look->Flags (this);
		be_control_look->DrawButtonFrame (this, rect, update, LowColor (), ViewColor (), flags);
		be_control_look->DrawButtonBackground (this, rect, update, LowColor (), flags);
		be_control_look->DrawLabel (this, Label (), rect, update, LowColor (), flags, BAlignment (B_ALIGN_CENTER, B_ALIGN_MIDDLE), &red);
	}
};

BButton*
NewRecordButton (const char* name, BMessage* msg)
{
	return new RecordButton (name, msg);
}

BButton*
NewPunchButton ()
{
	BButton* b = new BButton ("punch", "Punch", new BMessage (kMsgPunch));
	b->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
	b->SetToolTip ("Record only inside the punch range");
	return b;
}

void
SyncRecording (BWindow* window, Session* session, bool region_selected, bool any_selected)
{
	const bool punch = PunchIsOn (session);
	if ((session->config.get_punch_in () || session->config.get_punch_out ()) && !PunchRange (session)) {
		RunInApp ([session] { SetPunch (session, false); }); // undo took the range away
	}
	BMenuBar* bar  = window->KeyMenuBar ();
	auto      mark = [bar] (uint32 what, bool on) {
		BMenuItem* item = bar->FindItem (what);
		if (item && item->IsMarked () != on) {
			item->SetMarked (on);
		}
	};
	auto enable = [bar] (uint32 what, bool on) {
		BMenuItem* item = bar->FindItem (what);
		if (item && item->IsEnabled () != on) {
			item->SetEnabled (on);
		}
	};
	mark (kMsgPunch, punch);
	const int32 bars = session->config.get_count_in () ? std::max<int32> (1, session->config.get_count_in_bars ()) : 0;
	if (BMenuItem* count = bar->FindItem ("Count-in")) {
		for (int32 i = 0; BMenuItem* item = count->Submenu ()->ItemAt (i); ++i) {
			const bool on = item->Message ()->GetInt32 ("bars", 0) == bars;
			if (item->IsMarked () != on) {
				item->SetMarked (on);
			}
		}
	}
	mark (kMsgMonitorArmed, Config->get_monitoring_model () == SoftwareMonitoring);
	enable (kMsgPunchSelection, any_selected);
	enable (kMsgLoopSelection, any_selected);
	enable (kMsgPunchLoop, session->locations ()->auto_loop_location () != NULL);
	SyncLayerItems (bar, region_selected);
	BButton* button = dynamic_cast<BButton*> (window->FindView ("punch"));
	if (button && (button->Value () == B_CONTROL_ON) != punch) {
		button->SetValue (punch);
	}
}

bool
RecordingMessage (Session* session, BMessage* msg, std::shared_ptr<Region> const& selected, samplepos_t from, samplepos_t to)
{
	switch (msg->what) {
		case kMsgPunch:
			RunInApp ([session, selected] {
				const bool on = !PunchIsOn (session);
				if (on && !PunchRange (session)) {
					MakePunchRange (session, selected);
				}
				SetPunch (session, on);
			});
			return true;

		case kMsgPunchStart:
		case kMsgPunchEnd: {
			const bool start = msg->what == kMsgPunchStart;
			RunInApp ([session, start] { MovePunchEnd (session, start); });
			return true;
		}

		case kMsgPunchSelection:
			if (from < to) {
				RunInApp ([session, from, to] { SetPunchRange (session, from, to); });
			}
			return true;

		case kMsgLoopStart:
		case kMsgLoopEnd: {
			const bool start = msg->what == kMsgLoopStart;
			RunInApp ([session, start] { MoveLoopEnd (session, start); });
			return true;
		}

		case kMsgLoopSelection:
			if (from < to) {
				RunInApp ([session, from, to] { SetLoopRange (session, from, to); });
			}
			return true;

		case kMsgPunchLoop:
			RunInApp ([session] {
				Location* loop = session->locations ()->auto_loop_location ();
				if (loop) {
					SetPunchRange (session, loop->start_sample (), loop->end_sample ());
				}
			});
			return true;

		case kMsgCountIn: {
			const int32 bars = msg->GetInt32 ("bars", 0);
			RunInApp ([session, bars] {
				if (bars > 0) {
					session->config.set_count_in_bars (bars);
				}
				session->config.set_count_in (bars > 0);
			});
			return true;
		}

		case kMsgMonitorArmed:
			RunInApp ([] {
				const bool on = Config->get_monitoring_model () != SoftwareMonitoring;
				SetMonitorArmed (on);
				App::Get ()->Settings ().SetBool (kMonitorArmed, on);
			});
			return true;
	}
	return LayerMessage (session, msg, selected);
}

/* ---- monitoring --------------------------------------------------------------- */

void
SetMonitoring (std::shared_ptr<Track> track, MonitorChoice choice)
{
	ControlStep  step (track->monitoring_control ());
	const double value = choice;
	track->monitoring_control ()->set_value (value, PBD::Controllable::NoGroup);
	step.Done (&value); // the engine sets it in its next cycle
	track->session ().set_dirty ();
}

class MonitorMenu : public BMenuField
{
public:
	MonitorMenu (std::shared_ptr<Track> track, BPopUpMenu* menu) : BMenuField ("monitor", "Monitor:", menu), _track (track)
	{
		SetFlags (Flags () | B_PULSE_NEEDED);
		static const struct { MonitorChoice choice; const char* label; } choices[] = {
			{ MonitorAuto, "Auto" },
			{ MonitorInput, "Input" },
			{ MonitorDisk, "Disk" },
		};
		for (auto const& c : choices) {
			BMessage* msg = new BMessage (kMsgMonitorChoice);
			msg->AddInt32 ("choice", c.choice);
			menu->AddItem (new BMenuItem (c.label, msg));
		}
		SetToolTip ("What the track plays. Input: what comes in, always. Disk: its regions, always.\n"
		            "Auto: its regions, and the input too while the track is armed if\n"
		            "Transport ▸ Hear armed tracks is on.");
		SetEnabled (track != NULL);
		Pulse ();
	}

	void AttachedToWindow () override
	{
		BMenuField::AttachedToWindow ();
		Menu ()->SetTargetForItems (this);
	}

	void MessageReceived (BMessage* msg) override
	{
		int32 choice;
		if (msg->what != kMsgMonitorChoice || msg->FindInt32 ("choice", &choice) != B_OK) {
			BMenuField::MessageReceived (msg);
			return;
		}
		std::weak_ptr<Track> weak = _track;
		RunInApp ([weak, choice] {
			if (std::shared_ptr<Track> track = weak.lock ()) {
				SetMonitoring (track, MonitorChoice (choice));
			}
		});
	}

	void Pulse () override
	{
		const int32 now = _track ? _track->monitoring_control ()->monitoring_choice () : MonitorAuto;
		if (Menu ()->ItemAt (now) && !Menu ()->ItemAt (now)->IsMarked ()) { // they are 0, 1 and 2
			Menu ()->ItemAt (now)->SetMarked (true);
		}
	}

private:
	std::shared_ptr<Track> _track;
};

BView*
NewMonitorMenu (std::shared_ptr<Route> route)
{
	return new MonitorMenu (std::dynamic_pointer_cast<Track> (route), new BPopUpMenu ("monitor"));
}

/* ---- levels --------------------------------------------------------------------- */

static const float kClipLevel  = -0.1; // dB: a sound card that clips stops just below 0
static const float kLampHeight = 6;

static float
HighestLevel (std::shared_ptr<Route> const& route, MeterType type)
{
	float           db = -INFINITY;
	ChanCount const n  = route->peak_meter ()->output_streams ();
	for (uint32_t i = 0; i < n.n_audio (); ++i) {
		db = std::max (db, route->peak_meter ()->meter_level (n.n_midi () + i, type)); // MIDI comes first
	}
	return db;
}

static bool
HasClipped (std::shared_ptr<Route> const& route)
{
	return HighestLevel (route, MeterMaxPeak) >= kClipLevel;
}

static BString
LevelText (std::shared_ptr<Route> const& route)
{
	const float db = HighestLevel (route, MeterMaxPeak);
	BString     text ("No sound so far");
	if (db > -90) {
		text.SetToFormat ("Highest level so far: %.1f dB%s\nClick to start again", db, db >= kClipLevel ? " (too loud)" : "");
	}
	return text;
}

class ClipLamp : public BView
{
public:
	ClipLamp (std::shared_ptr<Route> route) : BView ("clip", B_WILL_DRAW | B_PULSE_NEEDED), _route (route), _on (false)
	{
		SetExplicitSize (BSize (17, kLampHeight));
	}

	void Pulse () override
	{
		if (HasClipped (_route) != _on) {
			_on = !_on;
			Invalidate ();
		}
	}

	void Draw (BRect) override
	{
		SetHighColor (_on ? (rgb_color) { 240, 40, 30, 255 } : (rgb_color) { 80, 40, 40, 255 });
		FillRect (Bounds ());
	}

	void MouseDown (BPoint) override
	{
		_route->peak_meter ()->reset_max ();
		_on = false;
		Invalidate ();
	}

protected:
	bool GetToolTipAt (BPoint, BToolTip** tip) override
	{
		SetToolTip (LevelText (_route).String ());
		*tip = ToolTip ();
		return true;
	}

private:
	std::shared_ptr<Route> _route;
	bool                   _on;
};

BView*
NewClipLamp (std::shared_ptr<Route> route)
{
	return new ClipLamp (route);
}

TrackMeter::TrackMeter (std::shared_ptr<Route> route)
	: BView ("level", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
	, _route (route)
	, _level (0)
	, _db (-INFINITY)
	, _armed (false)
{
	SetViewColor (B_TRANSPARENT_COLOR);
	SetExplicitSize (BSize (9, B_SIZE_UNLIMITED));
	SetExplicitMinSize (BSize (9, 20));
	/* the lamp is at the top, where the layout puts it */
	BGroupLayout* column = new BGroupLayout (B_VERTICAL, 0);
	SetLayout (column);
	BView* lamp = NewClipLamp (route);
	lamp->SetExplicitMinSize (BSize (1, kLampHeight));
	lamp->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, kLampHeight));
	column->AddView (lamp);
	column->AddItem (BSpaceLayoutItem::CreateGlue ());
}

void
TrackMeter::Sync ()
{
	std::shared_ptr<Track> track = std::dynamic_pointer_cast<Track> (_route);
	const bool             armed = track && track->rec_enable_control ()->get_value () > 0;
	if (armed && !_armed) {
		_route->peak_meter ()->reset_max (); // from here on it's the input's
	}
	const float db    = HighestLevel (_route, MeterPeak);
	float       level = std::max (0.f, std::min (1.f, (db + 60) / 66)); // as in the mixer
	for (uint32_t i = 0; i < _route->peak_meter ()->output_streams ().n_midi (); ++i) {
		level = std::max (level, std::min (1.f, _route->peak_meter ()->meter_level (i, MeterPeak)));
	}
	if (fabsf (level - _level) > 0.004 || armed != _armed || (level == 0) != (_level == 0)) {
		_level = level;
		_db    = db;
		_armed = armed;
		Invalidate ();
	}
}

void
TrackMeter::Draw (BRect)
{
	BRect b = Bounds ();
	b.top += kLampHeight + 2;
	SetHighUIColor (B_PANEL_BACKGROUND_COLOR);
	FillRect (BRect (b.left, b.top - 1, b.right, b.top - 1));
	SetHighColor (_armed ? (rgb_color) { 70, 25, 25, 255 } : (rgb_color) { 30, 30, 30, 255 });
	FillRect (b);
	if (_level > 0) {
		SetHighColor (_db > 0 ? (rgb_color) { 230, 50, 40, 255 }
		              : _db > -6 ? (rgb_color) { 230, 190, 40, 255 }
		                         : (rgb_color) { 70, 190, 80, 255 });
		FillRect (BRect (b.left + 1, b.bottom - _level * (b.Height () - 1), b.right - 1, b.bottom - 1));
	}
}

void
TrackMeter::MouseDown (BPoint)
{
	_route->peak_meter ()->reset_max ();
}

bool
TrackMeter::GetToolTipAt (BPoint, BToolTip** tip)
{
	SetToolTip (LevelText (_route).String ());
	*tip = ToolTip ();
	return true;
}
