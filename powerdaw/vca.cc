/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: VCA faders.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "vca.h"
#include "app.h"
#include "automation.h"
#include "routing.h"
#include "undo.h"
#include "windows.h"

#include <Alert.h>
#include <Button.h>
#include <GroupView.h>
#include <Invoker.h>
#include <LayoutBuilder.h>
#include <MessageRunner.h>
#include <PopUpMenu.h>
#include <StringView.h>

#include <algorithm>
#include <cmath>
#include <set>

#include "ardour/automation_list.h"
#include "ardour/gain_control.h"
#include "ardour/mute_control.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/solo_control.h"
#include "ardour/utils.h"
#include "ardour/vca.h"
#include "ardour/vca_manager.h"

using namespace ARDOUR;

typedef std::shared_ptr<Route> RoutePtr;
typedef std::shared_ptr<VCA>   VcaPtr;

enum {
	kMsgVcaPulse = 'Vpls',
	kMsgVcaGain  = 'Vgai',
	kMsgVcaMute  = 'Vmut',
	kMsgVcaSolo  = 'Vsol',
	kMsgRemove   = 'Vrem',
};

/* Removed ones. A window can hold one until its next pulse, and must not be the one that
 * deletes it. Only used on the app thread. */
static std::vector<VcaPtr> removed;

void
LetGoOfVcas ()
{
	removed.clear ();
}

static std::vector<VcaPtr>
VcasOf (RoutePtr route)
{
	std::vector<VcaPtr> out;
	for (VcaPtr const& v : route->masters (&route->session ().vca_manager ())) {
		if (v) { // not one that is just being removed
			out.push_back (v);
		}
	}
	return out;
}

/* ---- assigning ------------------------------------------------------------- */

namespace {
/* Which faders a track follows. With its own level, which the engine changes when it stops
 * following one, for the track to stay as loud as it was. */
struct Assignment {
	std::vector<std::weak_ptr<VCA> > vcas;
	std::shared_ptr<XMLNode>         gain; // with what each fader was when it was assigned
	std::shared_ptr<XMLNode>         automation;
};
}

static Assignment
Assigned (RoutePtr route)
{
	Assignment out;
	for (VcaPtr const& v : VcasOf (route)) {
		out.vcas.push_back (v);
	}
	out.gain.reset (&route->gain_control ()->get_state ());
	out.automation.reset (&route->gain_control ()->alist ()->get_state ());
	return out;
}

/* Without the automation, that is left empty: the engine would scale it and make an undo
 * step of that by itself, also in the middle of an undo. */
static void
Unassign (RoutePtr route, VcaPtr vca)
{
	std::shared_ptr<AutomationList> list = route->gain_control ()->alist ();
	if (!list->empty ()) {
		list->clear ();
	}
	route->unassign (vca);
}

static void
Assign (RoutePtr route, Assignment const& to)
{
	std::shared_ptr<GainControl> gain = route->gain_control ();
	for (VcaPtr const& v : VcasOf (route)) {
		Unassign (route, v);
	}
	gain->set_state (*to.gain, PBD::Stateful::current_state_version);
	gain->alist ()->set_state (*to.automation, PBD::Stateful::current_state_version);
	for (auto const& w : to.vcas) {
		if (VcaPtr v = w.lock ()) {
			route->assign (v);
		}
	}
	gain->use_saved_master_ratios ();
}

/* The track stays as loud as it is, with its automation. */
static void
Leave (RoutePtr route, VcaPtr vca)
{
	std::shared_ptr<GainControl>   gain       = route->gain_control ();
	const std::shared_ptr<XMLNode> automation (&gain->alist ()->get_state ());
	const double                   was        = gain->get_masters_value ();
	Unassign (route, vca);
	const double is = gain->get_masters_value ();
	gain->alist ()->set_state (*automation, PBD::Stateful::current_state_version);
	if (is > 0 && was != is && !gain->alist ()->empty ()) {
		const double most = gain->upper ();
		gain->alist ()->y_transform ([=] (double v) { return std::min (most, v * was / is); });
	}
}

void
AssignVcaStep (RoutePtr route, VcaPtr vca, bool on)
{
	std::vector<VcaPtr> now = VcasOf (route);
	if ((std::find (now.begin (), now.end (), vca) != now.end ()) == on) {
		return;
	}
	const Assignment before = Assigned (route);
	if (on) {
		route->assign (vca);
	} else {
		Leave (route, vca);
	}
	const Assignment     after = Assigned (route);
	std::weak_ptr<Route> w     = route;
	auto                 set   = [w] (Assignment const& a) {
		if (RoutePtr route = w.lock ()) {
			Assign (route, a);
		}
	};
	AddStep ({ route, vca }, (on ? "assign to " : "unassign from ") + vca->name (), [set, before] { set (before); }, [set, after] { set (after); });
}

/* ---- adding and removing ------------------------------------------------------ */

void
AddVca ()
{
	RunInApp ([] {
		if (Session* session = App::Get ()->Session ()) {
			session->vca_manager ().create_vca (1, VCA::default_name_template ());
			be_app->PostMessage (kMsgShowMixer);
		}
	});
}

void
RemoveVca (VcaPtr vca)
{
	/* the tracks keep their level; its undo steps go */
	for (RoutePtr const& r : SortedRoutes (&vca->session (), true)) {
		const std::vector<VcaPtr> of = VcasOf (r);
		if (std::find (of.begin (), of.end (), vca) != of.end ()) {
			Leave (r, vca);
		}
	}
	removed.push_back (vca);
	vca->session ().vca_manager ().remove_vca (vca);
}

class RemoveVcaAlert : public BAlert, public SessionWindow
{
public:
	RemoveVcaAlert (VcaPtr v)
		: BAlert ("Remove", ("Remove the VCA fader \"" + v->name () + "\"? Its tracks keep the level they have now. This can't be undone.").c_str (),
		          "Cancel", "Remove", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT)
		, _invoker (v)
	{
		SetShortcut (0, B_ESCAPE);
		SetDefaultButton (ButtonAt (0));
	}

	void Ask () { Go (&_invoker); }

private:
	/* called on the alert's thread */
	class Invoker : public BInvoker
	{
	public:
		Invoker (VcaPtr v) : BInvoker (new BMessage (kMsgRemove), NULL), _vca (v) {}
		status_t Invoke (BMessage*) override
		{
			if (Message ()->GetInt32 ("which", 0) == 1) {
				std::weak_ptr<VCA> weak = _vca;
				RunInApp ([weak] {
					VcaPtr v = weak.lock ();
					if (v && std::find (removed.begin (), removed.end (), v) == removed.end ()) {
						RemoveVca (v);
					}
				});
			}
			return B_OK;
		}

	private:
		std::weak_ptr<VCA> _vca;
	};

	Invoker _invoker;
};

/* ---- the track strip's menu ---------------------------------------------------- */

void
FillVcaMenu (BMenu* menu, std::weak_ptr<Route> weak)
{
	RoutePtr route = weak.lock ();
	if (!route) {
		return;
	}
	const std::vector<VcaPtr> now  = VcasOf (route);
	BMenuItem*                none = new CallItem ("None", [weak] {
		RunInApp ([weak] {
			if (RoutePtr route = weak.lock ()) {
				for (VcaPtr const& v : VcasOf (route)) {
					AssignVcaStep (route, v, false);
				}
			}
		});
	});
	none->SetMarked (now.empty ());
	menu->AddItem (none);
	menu->AddSeparatorItem ();
	for (VcaPtr const& v : route->session ().vca_manager ().vcas ()) {
		const bool         on   = std::find (now.begin (), now.end (), v) != now.end ();
		std::weak_ptr<VCA> wv   = v;
		BMenuItem*         item = new CallItem (v->name ().c_str (), [weak, wv, on] {
			RunInApp ([weak, wv, on] {
				RoutePtr route = weak.lock ();
				VcaPtr   v     = wv.lock ();
				if (route && v) {
					AssignVcaStep (route, v, !on);
				}
			});
		});
		item->SetMarked (on);
		menu->AddItem (item);
	}
	if (menu->CountItems () > 2) {
		menu->AddSeparatorItem ();
	}
	menu->AddItem (new CallItem ("Add VCA fader", AddVca));
}

std::string
VcaLabel (RoutePtr route)
{
	std::vector<VcaPtr> now = VcasOf (route);
	return now.empty () ? "None" : now.size () == 1 ? now[0]->name () : "Several";
}

/* ---- strips --------------------------------------------------------------------- */

class VcaStrip : public BView
{
public:
	VcaStrip (VcaPtr v)
		: BView ("vca_strip", B_WILL_DRAW)
		, _vca (v)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		_name = new BStringView ("name", "");
		_name->SetFont (be_bold_font);
		_name->SetAlignment (B_ALIGN_CENTER);
		_name->SetTruncation (B_TRUNCATE_END);
		_name->SetExplicitMaxSize (BSize (110, B_SIZE_UNSET));
		_tracks = new BStringView ("tracks", "");
		_tracks->SetAlignment (B_ALIGN_CENTER);

		_gain = new TouchSlider ("fader", NULL, new BMessage (kMsgVcaGain), 0, 1000, B_VERTICAL, B_TRIANGLE_THUMB);
		_gain->SetModificationMessage (new BMessage (kMsgVcaGain));
		_gain->SetControl (v->gain_control ());
		_gain->SetLimitLabels ("-inf", "+6 dB");
		_gain->SetExplicitMinSize (BSize (B_SIZE_UNSET, 160));
		_db = new BStringView ("db", "0.0 dB");
		_db->SetAlignment (B_ALIGN_CENTER);
		_mute = new BButton ("mute", "Mute", new BMessage (kMsgVcaMute));
		_solo = new BButton ("solo", "Solo", new BMessage (kMsgVcaSolo));
		_mute->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
		_solo->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);

		BLayoutBuilder::Group<> (this, B_VERTICAL, B_USE_SMALL_SPACING)
			.SetInsets (B_USE_SMALL_SPACING)
			.Add (_name)
			.Add (_tracks)
			.AddGlue ()
			.Add (_gain)
			.Add (_db)
			.AddGroup (B_HORIZONTAL, 2)
				.Add (_mute)
				.Add (_solo)
			.End ();
		SetExplicitMaxSize (BSize (130, B_SIZE_UNLIMITED));
		Sync ();
	}

	void AttachedToWindow () override
	{
		BView::AttachedToWindow ();
		_gain->SetTarget (this);
		_mute->SetTarget (this);
		_solo->SetTarget (this);
	}

	void Draw (BRect) override
	{
		SetHighUIColor (B_PANEL_BACKGROUND_COLOR, B_DARKEN_2_TINT);
		StrokeLine (Bounds ().RightTop (), Bounds ().RightBottom ());
	}

	void MouseDown (BPoint where) override
	{
		if (!(Window ()->CurrentMessage ()->GetInt32 ("buttons", 0) & B_SECONDARY_MOUSE_BUTTON)) {
			return;
		}
		std::weak_ptr<VCA> weak = _vca;
		BPopUpMenu*        menu = new BPopUpMenu ("vca", false, false);
		menu->AddItem (new CallItem ("Rename…", [weak] {
			if (VcaPtr v = weak.lock ()) {
				AskForName (v, "Rename VCA fader");
			}
		}));
		menu->AddItem (new CallItem ("Remove", [weak] {
			if (VcaPtr v = weak.lock ()) {
				(new RemoveVcaAlert (v))->Ask ();
			}
		}));
		menu->SetAsyncAutoDestruct (true);
		menu->Go (ConvertToScreen (where), true, true, true);
	}

	void MessageReceived (BMessage* msg) override
	{
		std::weak_ptr<VCA> weak = _vca;
		const bool         on   = msg->GetInt32 ("be:value", 0) == B_CONTROL_ON; // at click time
		switch (msg->what) {
			case kMsgVcaGain: {
				const double gain = slider_position_to_gain_with_max (_gain->Value () / 1000.0, 2.0);
				_changed = system_time ();
				ShowGain (gain);
				RunInApp ([weak, gain] {
					if (VcaPtr v = weak.lock ()) {
						v->gain_control ()->set_value (gain, PBD::Controllable::NoGroup);
					}
				});
				break;
			}
			case kMsgVcaMute:
			case kMsgVcaSolo: {
				const bool mute = msg->what == kMsgVcaMute;
				_changed        = system_time ();
				RunInApp ([weak, mute, on] {
					if (VcaPtr v = weak.lock ()) {
						SetAutomated (mute ? std::shared_ptr<AutomationControl> (v->mute_control ()) : v->solo_control (), on);
					}
				});
				break;
			}
			default:
				BView::MessageReceived (msg);
		}
	}

	void Sync ()
	{
		if (_vca->name () != _name->Text ()) {
			_name->SetText (_vca->name ().c_str ());
		}
		int         count = 0;
		std::string names;
		for (RoutePtr const& r : SortedRoutes (&_vca->session (), true)) {
			std::vector<VcaPtr> of = VcasOf (r);
			if (std::find (of.begin (), of.end (), _vca) != of.end ()) {
				++count;
				names += (names.empty () ? "" : "\n") + r->name ();
			}
		}
		BString text ("VCA, no tracks");
		if (count > 0) {
			text.SetToFormat (count == 1 ? "VCA, %d track" : "VCA, %d tracks", count);
		}
		if (text != _tracks->Text () || names != _names) {
			_names = names;
			_tracks->SetText (text);
			_tracks->SetToolTip (names.empty () ? "Choose it in the VCA menu of a track or bus" : names.c_str ());
		}
		if (system_time () - _changed < 500000) {
			return; // let the engine apply the user's change first
		}
		const double gain = _vca->gain_control ()->get_value ();
		const int32  pos  = lrint (1000 * gain_to_slider_position_with_max (gain, 2.0));
		if (pos != _gain->Value ()) {
			_gain->SetValue (pos);
		}
		ShowGain (gain);
		Set (_mute, _vca->mute_control ()->get_value () > 0);
		Set (_solo, _vca->solo_control ()->get_value () > 0);
	}

	VcaPtr vca () const { return _vca; }

private:
	void ShowGain (double gain)
	{
		BString text ("-inf dB");
		if (gain > 0) {
			text.SetToFormat ("%.1f dB", 20 * log10 (gain));
		}
		if (text != _db->Text ()) {
			_db->SetText (text);
		}
	}

	static void Set (BButton* b, bool on)
	{
		if ((b->Value () == B_CONTROL_ON) != on) {
			b->SetValue (on ? B_CONTROL_ON : B_CONTROL_OFF);
		}
	}

	VcaPtr       _vca;
	std::string  _names;
	bigtime_t    _changed = 0;
	BStringView* _name;
	BStringView* _tracks;
	TouchSlider* _gain;
	BStringView* _db;
	BButton*     _mute;
	BButton*     _solo;
};

class VcaStrips : public BGroupView
{
public:
	VcaStrips (Session* session)
		: BGroupView (B_HORIZONTAL, 0)
		, _session (session)
	{
		Sync ();
	}

	~VcaStrips () { delete _runner; }

	void AttachedToWindow () override
	{
		BGroupView::AttachedToWindow ();
		BMessage pulse (kMsgVcaPulse);
		_runner = new BMessageRunner (BMessenger (this), &pulse, 100000);
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what == kMsgVcaPulse) {
			Sync ();
		} else {
			BGroupView::MessageReceived (msg);
		}
	}

private:
	void Sync ()
	{
		VCAList now  = _session->vca_manager ().vcas ();
		bool    same = now.size () == _strips.size ();
		auto    s    = _strips.begin ();
		for (auto v = now.begin (); same && v != now.end (); ++v, ++s) {
			same = *v == (*s)->vca ();
		}
		if (!same) {
			for (VcaStrip* strip : _strips) {
				strip->RemoveSelf ();
				delete strip;
			}
			_strips.clear ();
			for (VcaPtr const& v : now) {
				_strips.push_back (new VcaStrip (v));
				AddChild (_strips.back ());
			}
			return;
		}
		for (VcaStrip* strip : _strips) {
			strip->Sync ();
		}
	}

	Session*               _session;
	BMessageRunner*        _runner = NULL;
	std::vector<VcaStrip*> _strips;
};

BView*
NewVcaStrips (Session* session)
{
	return new VcaStrips (session);
}
