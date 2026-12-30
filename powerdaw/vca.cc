/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: VCA faders.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "vca.h"
#include "look.h"
#include "app.h"
#include "automation.h"
#include "routing.h"
#include "undo.h"
#include "windows.h"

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
};

/* Removed ones. A window can hold one until its next pulse, and must not be the one that
 * deletes it. Only used on the app thread. */
static std::vector<VcaPtr> removed;

void
LetGoOfVcas ()
{
	removed.clear ();
}

/* These take a track or bus, or a VCA that follows another one (in sessions made in Ardour) */
template <typename StripPtr> static std::vector<VcaPtr>
VcasOf (StripPtr route)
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
	std::vector<std::shared_ptr<XMLNode> > automation; // of Lists ()
};
}

/* the automation that the engine changes with the VCA's values */
template <typename StripPtr> static std::vector<std::shared_ptr<AutomationList> >
Lists (StripPtr route)
{
	return { route->gain_control ()->alist (), route->mute_control ()->alist (), route->solo_control ()->alist () };
}

static std::vector<std::shared_ptr<XMLNode> >
StatesOf (std::vector<std::shared_ptr<AutomationList> > const& lists)
{
	std::vector<std::shared_ptr<XMLNode> > out;
	for (auto const& l : lists) {
		out.emplace_back (l ? &l->get_state () : NULL);
	}
	return out;
}

static void
Restore (std::vector<std::shared_ptr<AutomationList> > const& lists, std::vector<std::shared_ptr<XMLNode> > const& states)
{
	for (size_t i = 0; i < lists.size (); ++i) {
		if (lists[i] && states[i]) {
			const AutoState mode = lists[i]->automation_state (); // Write isn't in the state
			lists[i]->set_state (*states[i], PBD::Stateful::current_state_version);
			if (mode == Write || !lists[i]->empty ()) { // played without points, it would jump to its default
				lists[i]->set_automation_state (mode);
			}
		}
	}
}

template <typename StripPtr> static Assignment
Assigned (StripPtr route)
{
	Assignment out;
	for (VcaPtr const& v : VcasOf (route)) {
		out.vcas.push_back (v);
	}
	out.gain.reset (&route->gain_control ()->get_state ());
	out.automation = StatesOf (Lists (route));
	return out;
}

/* Without the automation, that is left empty: the engine would scale it and make an undo
 * step of that by itself, also in the middle of an undo. */
template <typename StripPtr> static void
Unassign (StripPtr route, VcaPtr vca)
{
	for (auto const& list : Lists (route)) {
		if (list && !list->empty ()) {
			list->clear ();
		}
	}
	route->unassign (vca);
}

template <typename StripPtr> static void
Assign (StripPtr route, Assignment const& to)
{
	std::shared_ptr<GainControl> gain = route->gain_control ();
	for (VcaPtr const& v : VcasOf (route)) {
		Unassign (route, v);
	}
	gain->set_state (*to.gain, PBD::Stateful::current_state_version);
	Restore (Lists (route), to.automation);
	for (auto const& w : to.vcas) {
		if (VcaPtr v = w.lock ()) {
			route->assign (v);
		}
	}
	gain->use_saved_master_ratios ();
}

/* The track stays as loud as it is, with its automation.
 * shortcut: at the VCA's level now; automation of the VCA's level isn't copied to the track. */
template <typename StripPtr> static void
Leave (StripPtr route, VcaPtr vca)
{
	std::shared_ptr<GainControl> gain       = route->gain_control ();
	const auto                   automation = StatesOf (Lists (route));
	const double                 was        = gain->get_masters_value ();
	Unassign (route, vca);
	const double is = gain->get_masters_value ();
	Restore (Lists (route), automation);
	if (is > 0 && was != is && !gain->alist ()->empty ()) {
		const double most = gain->upper ();
		gain->alist ()->y_transform ([=] (double v) { return std::min (most, v * was / is); });
	}
}

void
KeepVcas (RoutePtr route, std::function<void ()> change)
{
	const std::vector<VcaPtr> of = VcasOf (route);
	const Assignment          as = Assigned (route);
	for (VcaPtr const& v : of) {
		Unassign (route, v);
	}
	change ();
	if (!of.empty ()) {
		Assign (route, as);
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

namespace {
/* A VCA that steps in the history may take out and put back. */
class KeptVca
{
public:
	KeptVca (VcaPtr vca) : _vca (vca) {}

	~KeptVca ()
	{
		/* removed, and no other step can bring it back */
		if (_out) {
			_vca->DropReferences ();
			if (!_vca->session ().deletion_in_progress ()) {
				removed.push_back (_vca);
			}
		}
	}

	/* the tracks keep their level */
	void Remove ()
	{
		Session& session = _vca->session ();
		_routes.clear ();
		_vcas.clear ();
		for (RoutePtr const& r : SortedRoutes (&session, true)) {
			const std::vector<VcaPtr> of = VcasOf (r);
			if (std::find (of.begin (), of.end (), _vca) != of.end ()) {
				_routes.push_back ({ r, Assigned (r) });
				Leave (r, _vca);
			}
		}
		for (VcaPtr const& v : session.vca_manager ().vcas ()) { // from a session made in Ardour
			if (v->slaved_to (_vca)) {
				_vcas.push_back ({ v, Assigned (v) });
				Leave (v, _vca);
			}
		}
		_own = Assigned (_vca);
		for (VcaPtr const& v : VcasOf (_vca)) { // or it would still hold on to one that is removed next
			Unassign (_vca, v);
		}
		session.vca_manager ().take_out (_vca);
		_out = true;
	}

	void PutBack ()
	{
		_vca->session ().vca_manager ().put_back (_vca);
		_out = false;
		Assign (_vca, _own);
		for (auto const& v : _vcas) {
			if (VcaPtr vca = v.first.lock ()) {
				Assign (vca, v.second);
			}
		}
		for (auto const& r : _routes) {
			if (RoutePtr route = r.first.lock ()) {
				Assign (route, r.second);
			}
		}
	}

private:
	VcaPtr                                                  _vca;
	bool                                                    _out = false;
	Assignment                                              _own;    // what it followed itself
	std::vector<std::pair<std::weak_ptr<Route>, Assignment> > _routes; // that followed it
	std::vector<std::pair<std::weak_ptr<VCA>, Assignment> >   _vcas;
};
}

void
AddVcaStep (Session* session)
{
	VcaPtr                   vca  = session->vca_manager ().create_vca (1, VCA::default_name_template ()).front ();
	std::shared_ptr<KeptVca> kept = std::make_shared<KeptVca> (vca);
	AddStep ({}, "add " + vca->name (), [kept] { kept->Remove (); }, [kept] { kept->PutBack (); });
}

void
AddVca ()
{
	RunInApp ([] {
		if (Session* session = App::Get ()->Session ()) {
			AddVcaStep (session);
			be_app->PostMessage (kMsgShowMixer);
		}
	});
}

void
RemoveVcaStep (VcaPtr vca)
{
	const VCAList there = vca->session ().vca_manager ().vcas ();
	if (std::find (there.begin (), there.end (), vca) == there.end ()) {
		return; // chosen twice
	}
	std::shared_ptr<KeptVca> kept = std::make_shared<KeptVca> (vca);
	kept->Remove ();
	AddStep ({}, "remove " + vca->name (), [kept] { kept->PutBack (); }, [kept] { kept->Remove (); });
}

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

/* its strip handles the clicks */
class StripLabel : public BStringView
{
public:
	StripLabel (const char* name) : BStringView (name, "") {}
	void MouseDown (BPoint where) override { Parent ()->MouseDown (ConvertToParent (where)); }
};

class VcaStrip : public BView
{
public:
	VcaStrip (VcaPtr v)
		: BView ("vca_strip", B_WILL_DRAW)
		, _vca (v)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		_name = new StripLabel ("name");
		_name->SetFont (be_bold_font);
		_name->SetAlignment (B_ALIGN_CENTER);
		_name->SetTruncation (B_TRUNCATE_END);
		_name->SetExplicitMaxSize (BSize (110, B_SIZE_UNSET));
		_tracks = new StripLabel ("tracks");
		_tracks->SetAlignment (B_ALIGN_CENTER);

		_gain = new TouchSlider ("fader", NULL, new BMessage (kMsgVcaGain), 0, 1000, B_VERTICAL, B_TRIANGLE_THUMB);
		_gain->SetModificationMessage (new BMessage (kMsgVcaGain));
		_gain->SetControl (v->gain_control ());
		_gain->SetExplicitMinSize (BSize (B_SIZE_UNSET, 160));
		_db = new BStringView ("db", "0.0 dB");
		_db->SetAlignment (B_ALIGN_CENTER);
		const bool modern = look::Modern ();
		_mute = new look::Button ("mute", modern ? "M" : "Mute", new BMessage (kMsgVcaMute), look::Button::Mute);
		_solo = new look::Button ("solo", modern ? "S" : "Solo", new BMessage (kMsgVcaSolo));
		if (modern) { // as the mixer's strips
			_db->SetFont (be_fixed_font);
			_mute->SetToolTip ("Mute");
			_solo->SetToolTip ("Solo");
			for (BButton* b : { _mute, _solo }) {
				b->SetExplicitMinSize (BSize (20, 28));
				b->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, 28));
			}
		} else {
			_gain->SetLimitLabels ("-inf", "+6 dB");
		}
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

	void AllAttached () override
	{
		BView::AllAttached ();
		look::Dress (this);
	}

	void Draw (BRect) override
	{
		if (look::Modern ()) {
			SetHighColor (look::kLine);
			StrokeLine (Bounds ().RightTop (), Bounds ().RightBottom ());
			return;
		}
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
			RunInApp ([weak] {
				if (VcaPtr v = weak.lock ()) {
					RemoveVcaStep (v);
				}
			});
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
		delete _runner;
		_runner = new BMessageRunner (BMessenger (this), &pulse, 100000);
	}

	void DetachedFromWindow () override
	{
		delete _runner;
		_runner = NULL;
		BGroupView::DetachedFromWindow ();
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
