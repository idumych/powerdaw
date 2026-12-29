/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the mixer window.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "automation.h"
#include "recording.h"
#include "groups.h"
#include "routing.h"
#include "plugins.h"
#include "vca.h"
#include "windows.h"

#include <Button.h>
#include <LayoutBuilder.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <SeparatorView.h>
#include <SpaceLayoutItem.h>
#include <Slider.h>
#include <StringView.h>

#include <cmath>

#include "ardour/automation_control.h"
#include "ardour/meter.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/utils.h"

using namespace ARDOUR;

enum {
	kMsgMixPulse = 'mpls',
	kMsgMixGain  = 'Mgai',
	kMsgMixPan   = 'Mpan',
	kMsgMixMute  = 'Mmut',
	kMsgMixSolo  = 'Msol',
	kMsgNarrow   = 'Mnar',
};

/* Peak meter, one bar per output channel, -60…+6 dBFS. */
class MeterView : public BView
{
public:
	MeterView () : BView ("meter", B_WILL_DRAW), _n (0)
	{
		SetViewColor (B_TRANSPARENT_COLOR);
		SetExplicitSize (BSize (17, B_SIZE_UNSET));
		SetExplicitMinSize (BSize (17, 160));
		for (float& l : _level) {
			l = -INFINITY;
		}
	}

	void Set (uint32 n, const float* db)
	{
		bool changed = n != _n;
		for (uint32 i = 0; i < n && i < 2; ++i) {
			changed |= fabsf (db[i] - _level[i]) > 0.25f || (std::isinf (db[i]) != std::isinf (_level[i]));
			_level[i] = db[i];
		}
		_n = n;
		if (changed) {
			Invalidate ();
		}
	}

	void Draw (BRect) override
	{
		BRect b = Bounds ();
		SetHighColor (30, 30, 30);
		FillRect (b);
		uint32 n = _n ? std::min<uint32> (_n, 2) : 1;
		float  w = (b.Width () - 1) / n;
		for (uint32 i = 0; i < _n && i < 2; ++i) {
			float frac = std::isinf (_level[i]) ? 0 : std::max (0.f, std::min (1.f, (_level[i] + 60.f) / 66.f));
			BRect bar (b.left + 1 + i * w, b.bottom - frac * (b.Height () - 2), b.left + (i + 1) * w - 1, b.bottom - 1);
			rgb_color c = _level[i] > 0 ? (rgb_color) { 230, 50, 40, 255 }
			            : _level[i] > -6 ? (rgb_color) { 230, 190, 40, 255 }
			                             : (rgb_color) { 70, 190, 80, 255 };
			SetHighColor (c);
			FillRect (bar);
		}
		/* 0 dB mark */
		float y = b.bottom - (60.f / 66.f) * (b.Height () - 2);
		SetHighColor (200, 200, 200);
		StrokeLine (BPoint (b.left, y), BPoint (b.right, y));
	}

private:
	uint32 _n;
	float  _level[2];
};

static const float kNarrow = 56; // what is in a narrow strip

class MixerStrip : public BView
{
public:
	/* narrow: without routing, monitoring, groups and plugins */
	MixerStrip (std::shared_ptr<Route> route, int32 index, BHandler* target, bool narrow)
		: BView ("strip", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
		, _route (route)
		, _target (target)
		, _last_user (0)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);

		_name = NewRouteName (route);
		_name->SetFont (be_bold_font);
		_name->SetAlignment (B_ALIGN_CENTER);
		_name->SetExplicitMaxSize (BSize (narrow ? kNarrow : 110, B_SIZE_UNSET));
		if (narrow) {
			_name->SetExplicitMinSize (BSize (kNarrow, B_SIZE_UNSET));
			_name->SetToolTip (route->name ().c_str ());
		}

		_processors = narrow ? NULL : new ProcessorBox (route);

		_pan = new TouchSlider ("pan", NULL, Msg (kMsgMixPan, index), 0, 100, B_HORIZONTAL, B_TRIANGLE_THUMB);
		_pan->SetModificationMessage (Msg (kMsgMixPan, index));
		_pan->SetControl (route->pan_azimuth_control ());
		if (narrow) {
			_pan->SetExplicitMinSize (BSize (kNarrow, B_SIZE_UNSET));
			_pan->SetExplicitMaxSize (BSize (kNarrow, B_SIZE_UNSET));
			_pan->SetToolTip ("Pan");
		} else {
			_pan->SetLimitLabels ("L", "R");
		}
		_pan->SetEnabled (route->pan_azimuth_control () != NULL);

		_gain = new TouchSlider ("fader", NULL, Msg (kMsgMixGain, index), 0, 1000, B_VERTICAL, B_TRIANGLE_THUMB);
		_gain->SetModificationMessage (Msg (kMsgMixGain, index));
		_gain->SetControl (route->gain_control ());
		if (!narrow) {
			_gain->SetLimitLabels ("-inf", "+6 dB");
		}
		_gain->SetExplicitMinSize (BSize (B_SIZE_UNSET, 160));

		_meter = new MeterView ();
		_db    = new BStringView ("db", "0.0 dB");
		_db->SetAlignment (B_ALIGN_CENTER);

		_mute = Toggle ("mute", narrow ? "M" : "Mute", kMsgMixMute, index);
		_solo = Toggle ("solo", narrow ? "S" : "Solo", kMsgMixSolo, index);
		if (route->is_master ()) {
			_solo->SetEnabled (false);
		}

		if (narrow) {
			_mute->SetToolTip ("Mute");
			_solo->SetToolTip ("Solo");
			for (BButton* b : { _mute, _solo }) {
				b->SetExplicitSize (BSize (kNarrow / 2 - 1, B_SIZE_UNSET));
			}
		}

		BLayoutBuilder::Group<> layout (this, B_VERTICAL, B_USE_SMALL_SPACING);
		layout.SetInsets (narrow ? 4 : B_USE_SMALL_SPACING, B_USE_SMALL_SPACING).Add (_name);
		if (!narrow) {
			layout.Add (NewRoutingView (route))
				.Add (NewMonitorMenu (route))
				.Add (NewGroupsView (route))
				.Add (_processors);
		}
		layout.Add (_pan)
			.AddGroup (B_HORIZONTAL, B_USE_SMALL_SPACING)
				.Add (_gain)
				.AddGroup (B_VERTICAL, 1)
					.Add (NewClipLamp (route))
					.Add (_meter)
				.End ()
			.End ()
			.Add (_db)
			.AddGroup (B_HORIZONTAL, 2)
				.Add (_mute)
				.Add (_solo)
			.End ();
		SetExplicitMaxSize (BSize (narrow ? kNarrow + 9 : 130, B_SIZE_UNLIMITED));
		Sync ();
	}

	void AttachedToWindow () override
	{
		BView::AttachedToWindow ();
		_pan->SetTarget (_target);
		_gain->SetTarget (_target);
		_mute->SetTarget (_target);
		_solo->SetTarget (_target);
	}

	void Draw (BRect) override
	{
		SetHighUIColor (B_PANEL_BACKGROUND_COLOR, B_DARKEN_2_TINT);
		StrokeLine (Bounds ().RightTop (), Bounds ().RightBottom ());
	}

	void MouseDown (BPoint where) override { RouteMenu (this, where, _route); }

	void UserChanged () { _last_user = system_time (); }

	void Sync ()
	{
		float  db[2] = { -INFINITY, -INFINITY };
		uint32 n     = std::min<uint32> (2, _route->peak_meter ()->output_streams ().n_audio ());
		uint32 midi  = _route->peak_meter ()->output_streams ().n_midi (); // these come first
		for (uint32 i = 0; i < n; ++i) {
			db[i] = _route->peak_meter ()->meter_level (midi + i, MeterPeak);
		}
		_meter->Set (n, db);
		if (_processors) {
			_processors->Sync ();
		}

		double gain = _route->gain_control ()->get_value ();
		if (system_time () - _last_user > 500000) {
			int32 pos = lrint (1000 * gain_to_slider_position_with_max (gain, 2.0));
			if (pos != _gain->Value ()) {
				_gain->SetValue (pos);
			}
			std::shared_ptr<AutomationControl> pan = _route->pan_azimuth_control ();
			if (_pan->IsEnabled () != (pan != NULL)) {
				_pan->SetEnabled (pan != NULL); // the outputs changed
				_pan->SetControl (pan);
			}
			if (pan) {
				int32 p = lrint (pan->get_value () * 100);
				if (p != _pan->Value ()) {
					_pan->SetValue (p);
				}
			}
		}
		BString text;
		if (gain <= 0) {
			text = "-inf dB";
		} else {
			text.SetToFormat ("%.1f dB", 20 * log10 (gain));
		}
		if (text != _db->Text ()) {
			_db->SetText (text);
		}
		if (system_time () - _last_user > 500000) {
			Set (_mute, _route->mute_control ()->get_value () > 0);
			Set (_solo, _route->solo_control ()->get_value () > 0);
		}
	}

	std::shared_ptr<Route> route () const { return _route; }
	BSlider* gain () const { return _gain; }
	BSlider* pan () const { return _pan; }

private:
	static BMessage* Msg (uint32 what, int32 index)
	{
		BMessage* m = new BMessage (what);
		m->AddInt32 ("index", index);
		return m;
	}

	BButton* Toggle (const char* name, const char* label, uint32 what, int32 index)
	{
		BButton* b = new BButton (name, label, Msg (what, index));
		b->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
		return b;
	}

	static void Set (BButton* b, bool on)
	{
		if ((b->Value () == B_CONTROL_ON) != on) {
			b->SetValue (on ? B_CONTROL_ON : B_CONTROL_OFF);
		}
	}

	std::shared_ptr<Route> _route;
	BHandler*    _target;
	bigtime_t    _last_user;
	BStringView* _name;
	ProcessorBox* _processors;
	TouchSlider* _pan;
	TouchSlider* _gain;
	MeterView*   _meter;
	BStringView* _db;
	BButton*     _mute;
	BButton*     _solo;
};

static const char* const kNarrowSetting = "narrow_strips";

MixerWindow::MixerWindow (ARDOUR::Session* session)
	: BWindow (BRect (120, 120, 700, 520), "Mixer", B_DOCUMENT_WINDOW, B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS)
	, _session (session)
	, _runner (NULL)
{
	BGroupView* strips = new BGroupView (B_HORIZONTAL, 0);
	_strips = strips->GroupLayout ();
	_strips->AddView (NewVcaStrips (session)); // behind the others
	_strips->AddItem (BSpaceLayoutItem::CreateGlue ());
	/* no wider than its content by itself: it scrolls when the window is narrower */
	BScrollView* scroll = new BScrollView ("strips", strips, 0, true, false, B_NO_BORDER);
	scroll->SetExplicitMinSize (BSize (170, B_SIZE_UNSET));
	_hscroll = scroll->ScrollBar (B_HORIZONTAL);
	BMenuBar* bar  = new BMenuBar ("menu");
	BMenu*    view = new BMenu ("View");
	view->AddItem (_narrow = new BMenuItem ("Narrow strips", new BMessage (kMsgNarrow)));
	_narrow->SetMarked (App::Get ()->Settings ().GetBool (kNarrowSetting, false));
	bar->AddItem (view);
	BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
		.Add (bar)
		.AddGroup (B_HORIZONTAL, 0)
			.Add (scroll)
			.Add (new BSeparatorView (B_VERTICAL))
			.AddGroup (B_VERTICAL, 0)
				.AddGroup (B_HORIZONTAL, 0)
					.GetLayout (&_master)
				.End ()
				.AddStrut (B_H_SCROLL_BAR_HEIGHT)
			.End ()
		.End ();

	BRect saved;
	if (App::Get ()->Settings ().FindRect ("mixer_frame", &saved) == B_OK) {
		MoveTo (saved.LeftTop ());
		ResizeTo (saved.Width (), saved.Height ());
	}
	Rebuild ();
	if (!saved.IsValid ()) { // the first time, wide enough for every strip
		ResizeTo (_strips->MinSize ().width + _master->MinSize ().width, Bounds ().Height ());
	}
	MoveOnScreen (); // and never wider than the screen
	BMessage pulse (kMsgMixPulse);
	_runner = new BMessageRunner (BMessenger (this), &pulse, 50000); // 20 Hz
}

MixerWindow::~MixerWindow ()
{
	delete _runner;
}

void
MixerWindow::Rebuild ()
{
	for (MixerStrip* s : _strip_views) {
		_old.Add (s);
	}
	_strip_views.clear ();
	_routes = SortedRoutes (_session, true);
	int32 index = 0;
	for (auto const& r : _routes) {
		MixerStrip* s = new MixerStrip (r, index, this, _narrow->IsMarked () && !r->is_master ());
		if (r->is_master ()) {
			_master->AddView (s);
		} else {
			_strips->AddView (index, s); // before the VCA faders and the glue
		}
		_strip_views.push_back (s);
		++index;
	}
}

void
MixerWindow::UpdateScrollBar ()
{
	float width   = _strips->MinSize ().width;
	float visible = _strips->Owner ()->Bounds ().Width ();
	_hscroll->SetRange (0, std::max (0.f, width - visible));
	_hscroll->SetProportion (width > 0 ? std::min (1.f, visible / width) : 1.f);
	_hscroll->SetSteps (40, visible * 0.9);
}

void
MixerWindow::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgMixPulse:
			_old.Delete ();
			if (SortedRoutes (_session, true) != _routes) {
				Rebuild ();
			}
			UpdateScrollBar ();
			for (MixerStrip* s : _strip_views) {
				s->Sync ();
			}
			break;

		case kMsgNarrow: {
			const bool narrow = !_narrow->IsMarked ();
			_narrow->SetMarked (narrow);
			RunInApp ([narrow] { App::Get ()->Settings ().SetBool (kNarrowSetting, narrow); });
			Rebuild ();
			break;
		}

		case kMsgMixGain:
		case kMsgMixPan:
		case kMsgMixMute:
		case kMsgMixSolo: {
			int32 index = -1;
			msg->FindInt32 ("index", &index);
			if (index < 0 || index >= (int32)_strip_views.size ()) {
				break;
			}
			MixerStrip*                        s = _strip_views[index];
			std::shared_ptr<AutomationControl> c;
			double                             value = 0;
			int32                              on    = 0;
			msg->FindInt32 ("be:value", &on); // the value at click time
			s->UserChanged ();
			switch (msg->what) {
				case kMsgMixGain:
					c     = s->route ()->gain_control ();
					value = slider_position_to_gain_with_max (s->gain ()->Value () / 1000.0, 2.0);
					break;
				case kMsgMixPan: {
					std::shared_ptr<Route> r = s->route ();
					value                    = s->pan ()->Value () / 100.0;
					RunInApp ([r, value] { PanRoute (r, value); });
					break;
				}
				case kMsgMixMute:
					c     = s->route ()->mute_control ();
					value = on == B_CONTROL_ON;
					RunInApp ([c, value] { SetAutomated (c, value); });
					c.reset ();
					break;
				case kMsgMixSolo:
					c     = s->route ()->solo_control ();
					value = on == B_CONTROL_ON;
					RunInApp ([c, value] { SetAutomated (c, value); });
					c.reset ();
					break;
			}
			if (c) {
				RunInApp ([c, value] { c->set_value (value, PBD::Controllable::UseGroup); });
			}
			break;
		}

		default:
			BWindow::MessageReceived (msg);
	}
}

void
MixerWindow::DispatchMessage (BMessage* msg, BHandler* handler)
{
	if (TransportKey (_session, msg) || EditorShortcut (msg)) {
		return;
	}
	BWindow::DispatchMessage (msg, handler);
}

bool
MixerWindow::QuitRequested ()
{
	BMessage closed (kMsgWindowClosed);
	closed.AddInt32 ("which", 'mixr');
	closed.AddRect ("frame", Frame ());
	be_app->PostMessage (&closed);
	return true;
}
