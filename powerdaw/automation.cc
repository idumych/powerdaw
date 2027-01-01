/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: automation lanes, and
 * controls that record it. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "look.h"
#include "automation.h"
#include "app.h"
#include "routing.h"
#include "undo.h"

#include <Button.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <Region.h>
#include <StringView.h>
#include <Window.h>

#include <cmath>
#include <functional>

#include "ardour/automation_control.h"
#include "ardour/automation_list.h"
#include "ardour/plugin_insert.h"
#include "ardour/rc_configuration.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/value_as_string.h"

using namespace ARDOUR;
using Temporal::timepos_t;

typedef std::shared_ptr<AutomationControl> ControlPtr;
typedef std::weak_ptr<AutomationControl>   WeakControl;

enum {
	kMsgReleased  = 'Lrel',
	kMsgParameter = 'Lpar', // "index" in Parameters ()
	kMsgMode      = 'Lmod', // "state"
};

static const struct {
	AutoState   state;
	const char* name;
} kModes[] = { { Off, "Manual" }, { Play, "Play" }, { Write, "Write" }, { Touch, "Touch" } };

/* ---- touching ------------------------------------------------------------- */

/* The engine makes undo steps for what it records while rolling, but not for a control
 * touched while stopped, which writes a point at the playhead: that one is ours, and so
 * is the change of a control that isn't automated.
 * Only used on the app thread. One at a time: a plugin's own window can let go late, then
 * the next touch ends that one. */
static WeakControl                  held;
static XMLNode*                     before_touch = NULL;
static std::unique_ptr<ControlStep> step;
static WeakControl                  stepped; // the last touch was of this one, and made a step

void
StartTouch (WeakControl w)
{
	ControlPtr c = w.lock ();
	if (!c || !App::Get ()->Session ()) {
		return;
	}
	StopTouch (held);
	stepped.reset ();
	held = c;
	step.reset (new ControlStep (c));
	if (c->alist () && (c->alist ()->touch_enabled () || c->automation_state () == Write) && !c->session ().transport_rolling ()) {
		before_touch = &c->alist ()->get_state ();
	}
	c->start_touch (timepos_t (c->session ().transport_sample ()));
}

/* the track or bus that this is the pan of, if it's one */
static std::shared_ptr<Route>
PannedBy (ControlPtr c)
{
	if (c->desc ().type == PanAzimuthAutomation) {
		auto routes = c->session ().get_routes ();
		for (auto const& r : *routes) {
			if (r->pan_azimuth_control () == c) {
				return r;
			}
		}
	}
	return NULL;
}

/* The panner plays the width along with the position. */
static ControlPtr
WidthOf (ControlPtr c)
{
	std::shared_ptr<Route> r = PannedBy (c);
	return r ? r->pan_width_control () : ControlPtr ();
}

/* What was recorded until a control was let go, or got another mode, while rolling. The engine makes the undo step
 * for that when the transport stops: behind those made since, which have it in them already.
 * touched: from before the touch, if that began before the transport rolled.
 * shortcut: not for faders of control surfaces, and in Write a pass does last until then */
static void
EndPass (ControlPtr c, XMLNode*& touched)
{
	Session* session = App::Get ()->Session ();
	if (!session || !c || !session->transport_rolling ()) {
		return;
	}
	const timepos_t now (session->transport_sample ());
	bool            begun = false;
	for (ControlPtr const& p : { c, WidthOf (c) }) {
		std::shared_ptr<AutomationList> list = p ? p->alist () : NULL;
		if (!list || list->in_write_pass () || list->in_new_write_pass ()) {
			continue;
		}
		XMLNode* before = list->before ();
		if (p == c && before && touched) {
			std::swap (before, touched);
			delete touched;
			touched = NULL;
		}
		list->write_pass_finished (now, Config->get_automation_thinning_factor ());
		if (before) {
			if (!begun) {
				session->begin_reversible_command ("record " + c->name () + " automation");
				begun = true;
			}
			session->add_command (list->memento_command (before, &list->get_state ()));
		}
		list->start_write_pass (now);
	}
	if (begun) {
		session->commit_reversible_command ();
	}
}

void
EndPass (ControlPtr c)
{
	XMLNode* none = NULL;
	EndPass (c, none);
}

void
StopTouch (WeakControl w, double const* value)
{
	ControlPtr c       = w.lock ();
	ControlPtr now     = held.lock ();
	Session*   session = App::Get ()->Session ();
	if (c.get () != now.get ()) { // let go late: its step is made already
		if (c && session) {
			c->stop_touch (timepos_t (session->transport_sample ()));
			EndPass (c);
		}
		return;
	}
	held.reset ();
	std::unique_ptr<ControlStep> done (step.release ());
	if (!c || !session) {
		delete before_touch;
		before_touch = NULL;
		return;
	}
	c->stop_touch (timepos_t (session->transport_sample ()));
	EndPass (c, before_touch);
	XMLNode* before = before_touch; // unless that was it
	before_touch    = NULL;
	if (done && done->Done (value)) {
		stepped = c;
	}
	if (!before) {
		return;
	}
	XMLNode* after = &c->alist ()->get_state ();
	if (*before == *after) {
		delete before;
		delete after;
		return;
	}
	session->begin_reversible_command ("change " + c->name () + " automation");
	session->add_command (c->alist ()->memento_command (before, after));
	session->commit_reversible_command ();
}

void
SetAutomated (ControlPtr c, double value)
{
	StartTouch (c);
	c->set_value (value, PBD::Controllable::UseGroup);
	StopTouch (c, &value);
}

void
ToggleOwn (ControlPtr c)
{
	SetAutomated (c, c->get_save_value () > 0 ? 0 : 1);
}

/* on the app thread: to 0 dB, the centre, or a plugin's default */
static void
Reset (ControlPtr c)
{
	const double value   = c->normal ();
	Session*     session = App::Get ()->Session ();
	if (session && stepped.lock () == c && session->next_undo () == "change " + c->name ()) {
		session->undo (1); // the first click moved it: that's no step of its own
	}
	StartTouch (c);
	if (std::shared_ptr<Route> r = PannedBy (c)) {
		PanRoute (r, value); // its width too
	} else {
		c->set_value (value, PBD::Controllable::UseGroup);
	}
	StopTouch (c, &value);
}

TouchSlider::~TouchSlider ()
{
	Release ();
}

void
TouchSlider::Touch ()
{
	if (!_touching && IsEnabled ()) {
		_touching     = true;
		WeakControl c = _control;
		RunInApp ([c] { StartTouch (c); });
	}
}

void
TouchSlider::Release ()
{
	if (_touching) {
		_touching     = false;
		WeakControl c = _control;
		RunInApp ([c] { StopTouch (c); });
	}
}

void
TouchSlider::MouseDown (BPoint where)
{
	ControlPtr c = _control.lock ();
	if (c && IsEnabled () && Window ()->CurrentMessage ()->GetInt32 ("clicks", 1) > 1) {
		RunInApp ([c] { Reset (c); });
		return;
	}
	Touch ();
	BSlider::MouseDown (where);
}

void
TouchSlider::MouseUp (BPoint where)
{
	BSlider::MouseUp (where);
	/* behind the last value, which is on its way through the window's queue */
	Looper ()->PostMessage (kMsgReleased, this);
}

void
TouchSlider::KeyDown (const char* bytes, int32 count)
{
	if (bytes[0] != B_TAB) { // that moves the focus, and the key-up goes elsewhere
		Touch ();
	}
	BSlider::KeyDown (bytes, count);
}

void
TouchSlider::KeyUp (const char* bytes, int32 count)
{
	BSlider::KeyUp (bytes, count);
	Looper ()->PostMessage (kMsgReleased, this);
}

void
TouchSlider::MessageReceived (BMessage* msg)
{
	if (msg->what == kMsgReleased) {
		Release ();
		return;
	}
	BSlider::MessageReceived (msg);
}

void
TouchSlider::DrawBar ()
{
	look::Modern () ? look::DrawBar (this, _fill) : BSlider::DrawBar ();
}

void
TouchSlider::DrawThumb ()
{
	look::Modern () ? look::DrawThumb (this) : BSlider::DrawThumb ();
}

BRect
TouchSlider::ThumbFrame () const
{
	return look::Modern () ? look::ThumbFrame (const_cast<TouchSlider*> (this)) : BSlider::ThumbFrame ();
}

/* ---- parameters ------------------------------------------------------------ */

namespace {
struct Parameter {
	std::string plugin; // "" for the route's own
	std::string name;
	WeakControl control;
};
}

/* what can be automated on a track or bus, in the order of the menu */
static std::vector<Parameter>
Parameters (std::shared_ptr<Route> route)
{
	std::vector<Parameter> out;
	out.push_back ({ "", "Gain", route->gain_control () });
	if (route->pan_azimuth_control ()) {
		out.push_back ({ "", "Pan", route->pan_azimuth_control () });
	}
	out.push_back ({ "", "Mute", route->mute_control () });
	route->foreach_processor ([&out] (std::weak_ptr<Processor> w) {
		std::shared_ptr<PluginInsert> insert = std::dynamic_pointer_cast<PluginInsert> (w.lock ());
		if (!insert || !insert->display_to_user ()) {
			return;
		}
		for (auto const& p : insert->what_can_be_automated ()) {
			ControlPtr c = insert->automation_control (p);
			if (c && c->alist ()) {
				/* a plugin's control needs its plugin: who holds it holds both */
				out.push_back ({ insert->display_name (), insert->describe_parameter (p), ControlPtr (insert, c.get ()) });
			}
		}
	});
	return out;
}

static bool
IsAutomated (ControlPtr c)
{
	return c && c->alist () && c->automation_state () != Off && !c->alist ()->empty ();
}

static std::string
ValueText (AutomationControl const& c, double value)
{
	if (c.desc ().type == PanAzimuthAutomation) {
		BString text; // as the engine's panners write it
		text.SetToFormat ("L%ldR%ld", lrint (100 * (1 - value)), lrint (100 * value));
		return text.String ();
	}
	return value_as_string (c.desc (), value);
}

/* One undoable change of a control's automation; change returns false if there was none.
 * Without its last point a control in Play would jump to its default: it's manual then. */
static void
Edit (WeakControl w, const char* name, std::function<bool (ControlPtr, AutomationList&)> change)
{
	RunInApp ([=] {
		ControlPtr c       = w.lock ();
		Session*   session = App::Get ()->Session ();
		if (!c || !session || c->alist ()->in_write_pass ()) {
			return; // not while it's being recorded
		}
		ControlPtr                      width        = WidthOf (c);
		std::shared_ptr<AutomationList> list         = c->alist ();
		std::shared_ptr<AutomationList> widths       = width ? width->alist () : NULL;
		XMLNode*                        before       = &list->get_state ();
		XMLNode*                        width_before = widths ? &widths->get_state () : NULL;
		if (!change (c, *list)) {
			delete before;
			delete width_before;
			return;
		}
		if (list->empty ()) {
			if (c->automation_state () != Write) {
				c->set_automation_state (Off);
			}
			if (widths) {
				widths->clear ();
			}
		}
		session->begin_reversible_command (name);
		session->add_command (list->memento_command (before, &list->get_state ()));
		if (widths) {
			session->add_command (widths->memento_command (width_before, &widths->get_state ()));
		}
		session->commit_reversible_command ();
		session->set_dirty ();
	});
}

/* on the app thread. Played without a single point, a control would jump to its default:
 * give it one with the value it has. */
static void
SetState (ControlPtr c, AutoState state)
{
	if (state == Play) {
		for (ControlPtr const& p : { c, WidthOf (c) }) {
			if (p && p->alist () && p->alist ()->empty ()) {
				p->alist ()->editor_add (timepos_t (0), p->get_value (), false);
			}
		}
	}
	c->set_automation_state (state);
}

/* ---- the lane --------------------------------------------------------------- */

static std::string
FullName (Parameter const& p)
{
	return p.plugin.empty () ? p.name : p.plugin + ": " + p.name;
}

AutomationLane::AutomationLane (std::shared_ptr<Route> route)
	: _route (route)
{
	Show (route->gain_control (), "Gain");
}

AutomationLane::Vector
AutomationLane::Automated (std::shared_ptr<Route> route)
{
	Vector out;
	for (Parameter const& p : Parameters (route)) {
		if (IsAutomated (p.control.lock ())) {
			out.push_back (std::make_shared<AutomationLane> (route));
			out.back ()->Show (p.control, FullName (p));
		}
	}
	return out;
}

std::shared_ptr<AutomationLane>
AutomationLane::Another (std::shared_ptr<Route> route, Vector const& shown)
{
	const std::vector<Parameter> all = Parameters (route);
	std::vector<bool>            seen (all.size ());
	size_t                       next = 0; // behind the last lane's
	for (auto const& lane : shown) {
		ControlPtr c = lane->control ();
		for (size_t i = 0; i < all.size (); ++i) {
			if (all[i].control.lock () == c) {
				seen[i] = true;
				next    = i + 1;
			}
		}
	}
	for (bool automated : { true, false }) {
		for (size_t n = 0; n < all.size (); ++n) {
			const size_t i = automated ? n : (next + n) % all.size ();
			if (!seen[i] && (!automated || IsAutomated (all[i].control.lock ()))) {
				std::shared_ptr<AutomationLane> lane = std::make_shared<AutomationLane> (route);
				lane->Show (all[i].control, FullName (all[i]));
				return lane;
			}
		}
	}
	return NULL;
}

void
AutomationLane::Show (WeakControl control, std::string const& name)
{
	_control  = control;
	_name     = name;
	_selected = _dragging = false;
	_plugins.reset ();
}

ControlPtr
AutomationLane::control ()
{
	std::shared_ptr<Route> r = route ();
	if (!r) {
		return _control.lock ();
	}
	auto here = [&r] (ControlPtr c) { return c && r->automation_control_recurse (c->id ()) == c; };
	ControlPtr chosen = _plugins.lock ();
	if (here (chosen)) {
		Show (chosen, std::string (_plugins_name)); // undo brought the plugin back
	} else if (!here (_control.lock ())) {
		WeakControl gone = _control;
		std::string name = _name;
		Show (r->gain_control (), "Gain"); // the plugin was removed
		_plugins      = gone;
		_plugins_name = name;
	}
	return _control.lock ();
}

std::vector<AutomationLane::Point>
AutomationLane::Points () const
{
	std::vector<Point> out;
	ControlPtr         c = _control.lock ();
	if (c) {
		std::shared_ptr<AutomationList> list = c->alist ();
		PBD::RWLock::ReaderLock         lm (list->lock ());
		for (Evoral::ControlEvent const* e : list->events ()) {
			out.push_back ({ e->when, e->when.samples (), e->value });
		}
	}
	return out;
}

uint64
AutomationLane::Signature () const
{
	ControlPtr c   = _control.lock ();
	uint64     sig = (uint64)(addr_t)c.get ();
	if (c) {
		sig += c->automation_state ();
		if (c->alist ()->empty ()) {
			sig = sig * 31 + lrint (c->internal_to_interface (c->get_value ()) * 1000);
		}
	}
	for (Point const& p : Points ()) {
		sig = sig * 31 + p.at * 7 + std::hash<double> () (p.value);
	}
	return sig;
}

float
AutomationLane::Y (BRect lane, double value) const
{
	ControlPtr c = _control.lock ();
	return lane.bottom - 6 - (c ? c->internal_to_interface (value) : 0) * (lane.Height () - 11);
}

double
AutomationLane::Value (BRect lane, float y) const
{
	ControlPtr c = _control.lock ();
	double     f = (lane.bottom - 6 - y) / (lane.Height () - 11);
	return c ? c->interface_to_internal (std::max (0., std::min (1., f))) : 0;
}

/* shortcut: straight lines between points on the parameter's own scale, which is how the
 * engine plays them unless Ardour was told to interpolate that lane differently */
void
AutomationLane::Draw (BView* view, BRect lane, BRect update, TimeScale const& scale)
{
	if (!lane.Intersects (update)) {
		return;
	}
	const bool modern = look::Modern ();
	rgb_color  back   = modern ? look::kPanel : tint_color (ui_color (B_DOCUMENT_BACKGROUND_COLOR), 1.08);
	view->SetHighColor (back);
	view->FillRect (lane & update);
	view->SetHighColor (look::Line ());
	view->StrokeLine (lane.LeftBottom (), lane.RightBottom ());

	ControlPtr c = control ();
	if (!c) {
		return;
	}
	const bool         stepped = c->alist ()->interpolation () == Evoral::ControlList::Discrete;
	const rgb_color    text    = look::DocumentText ();
	const rgb_color    off     = mix_color (text, back, 128);
	const rgb_color    line    = c->automation_state () == Off ? off : modern ? look::kWarn : make_color (200, 90, 20);
	std::vector<Point> points  = Points ();
	size_t             shown   = points.size (); // the selected one

	if (points.empty ()) {
		/* nothing recorded: the value it has now */
		float y = Y (lane, c->get_value ());
		view->SetHighColor (off);
		view->StrokeLine (BPoint (lane.left, y), BPoint (lane.right, y));
		return;
	}
	for (size_t i = 0; _selected && i < points.size (); ++i) {
		if (points[i].at == _point.at) {
			shown = i;
			if (_dragging) {
				points[i] = _moved;
			}
		}
	}

	view->PushState ();
	BRegion clip (lane & update);
	view->ConstrainClippingRegion (&clip);
	view->SetHighColor (line);
	if (modern) {
		view->SetPenSize (2);
	}
	BPoint last (lane.left, Y (lane, points[0].value));
	for (Point const& p : points) {
		BPoint to (scale.X (p.at), Y (lane, p.value));
		if (to.x >= update.left && last.x <= update.right) {
			if (stepped) {
				view->StrokeLine (last, BPoint (to.x, last.y));
				view->StrokeLine (BPoint (to.x, last.y), to);
			} else {
				view->StrokeLine (last, to);
			}
		}
		last = to;
	}
	if (last.x < lane.right) {
		view->StrokeLine (last, BPoint (lane.right, last.y));
	}
	for (size_t i = 0; i < points.size (); ++i) {
		BPoint at (scale.X (points[i].at), Y (lane, points[i].value));
		if (at.x < update.left - 5 || at.x > update.right + 5) {
			continue;
		}
		float r = i == shown ? 4 : modern ? 3 : 2;
		BRect box (at.x - r, at.y - r, at.x + r, at.y + r);
		view->SetHighColor (i == shown ? look::Selected () : line);
		if (modern) {
			view->FillEllipse (box);
		} else {
			view->FillRect (box);
		}
	}
	view->PopState ();

	if (shown < points.size ()) {
		/* its value, beside it */
		std::string label = ValueText (*c, points[shown].value);
		float       width = view->StringWidth (label.c_str ());
		BPoint      at (scale.X (points[shown].at) + 8, Y (lane, points[shown].value) - 4);
		if (at.x + width > lane.right) {
			at.x -= width + 16;
		}
		at.y = std::max (at.y, lane.top + 12);
		view->SetHighColor (text);
		view->SetLowColor (back);
		view->DrawString (label.c_str (), at);
	}
}

bool
AutomationLane::MouseDown (BPoint where, BRect lane, TimeScale const& scale, int32 clicks)
{
	ControlPtr c = control ();
	if (!c) {
		return false;
	}
	std::vector<Point> points = Points ();
	/* the last one drawn is on top */
	for (size_t i = points.size (); i-- > 0;) {
		Point const& p = points[i];
		if (fabsf (scale.X (p.at) - where.x) > 5 || fabsf (Y (lane, p.value) - where.y) > 5) {
			continue;
		}
		_selected = _dragging = true;
		_point = _moved = p;
		_from  = where;
		_least = i > 0 ? points[i - 1].at + 1 : 0;
		_most  = i + 1 < points.size () ? points[i + 1].at - 1 : INT64_MAX;
		return true;
	}
	if (clicks != 2) {
		return false;
	}
	samplepos_t at    = scale.Sample (where.x);
	double      value = Value (lane, where.y);
	Edit (_control, "add automation point", [at, value] (ControlPtr c, AutomationList& list) {
		if (list.empty () && at > 0) {
			list.editor_add (timepos_t (0), c->get_value (), false); // a ramp from the value it had
		}
		if (!list.editor_add (timepos_t (at), value, false)) {
			return false; // there is one already
		}
		if (c->automation_state () == Off) {
			SetState (c, Play); // or the point does nothing
		}
		return true;
	});
	return true;
}

void
AutomationLane::MouseMoved (BPoint where, BRect lane, TimeScale const& scale)
{
	if (!_dragging) {
		return;
	}
	if (fabsf (where.x - _from.x) >= 2) {
		double to = _point.at + (where.x - _from.x) / scale.pixels_per_sample;
		_moved.at = std::max (_least, std::min (_most, (samplepos_t)std::max (0., to)));
	} else {
		_moved.at = _point.at;
	}
	if (fabsf (where.y - _from.y) >= 2 || _moved.value != _point.value) {
		_moved.value = Value (lane, Y (lane, _point.value) + where.y - _from.y);
	}
}

void
AutomationLane::MouseUp ()
{
	if (!_dragging) {
		return;
	}
	_dragging = false;
	Point from = _point, to = _moved;
	if (from.at == to.at && from.value == to.value) {
		return; // a click only selects
	}
	_point = to;
	Edit (_control, "move automation point", [from, to] (ControlPtr, AutomationList& list) {
		for (auto i = list.begin (); i != list.end (); ++i) {
			if ((*i)->when == from.when) {
				list.modify (i, to.at == from.at ? from.when : timepos_t (to.at), to.value);
				return true;
			}
		}
		return false;
	});
}

bool
AutomationLane::DeletePoint ()
{
	if (!_selected) {
		return false;
	}
	_selected = _dragging = false;
	samplepos_t at = _point.at;
	Edit (_control, "delete automation point", [at] (ControlPtr, AutomationList& list) {
		for (auto i = list.begin (); i != list.end (); ++i) {
			if ((*i)->when.samples () == at) {
				list.erase (i);
				return true;
			}
		}
		return false;
	});
	return true;
}

/* ---- header ----------------------------------------------------------------- */

LaneHeader::LaneHeader (std::shared_ptr<AutomationLane> lane, float width, BMessage* add, BMessage* remove)
	: BView ("lane_header", B_WILL_DRAW)
	, _lane (lane)
{
	SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
	SetExplicitSize (BSize (width - 1, kLaneHeight - 1));

	/* plugins come and go: filled each time it opens */
	BMenu* parameters = new FilledMenu<BPopUpMenu> ("parameter", [this] (BMenu* menu) {
		std::shared_ptr<Route> route = _lane->route ();
		if (!route) {
			return;
		}
		std::vector<Parameter> all = Parameters (route);
		BMenu*                 sub = menu;
		for (size_t i = 0; i < all.size (); ++i) {
			ControlPtr c = all[i].control.lock ();
			if (i > 0 && all[i].plugin != all[i - 1].plugin) {
				sub = new BMenu (all[i].plugin.c_str ());
				menu->AddItem (sub);
			}
			BMessage* m = new BMessage (kMsgParameter);
			m->AddInt32 ("index", i);
			BMenuItem* item = new BMenuItem (all[i].name.c_str (), m);
			item->SetMarked (c == _lane->control ());
			item->SetTarget (this);
			sub->AddItem (item);
		}
	});
	_parameter = new look::MenuField ("parameter", NULL, parameters);

	BPopUpMenu* modes = new BPopUpMenu ("mode");
	for (auto const& mode : kModes) {
		BMessage* m = new BMessage (kMsgMode);
		m->AddInt32 ("state", mode.state);
		modes->AddItem (new BMenuItem (mode.name, m));
	}
	_mode = new look::MenuField ("mode", NULL, modes);
	_mode->SetToolTip ("Manual ignores the automation, Play follows it, Write records the control while playing, "
	                   "Touch follows it and records while the control is held");
	_mode->SetExplicitMaxSize (BSize (100, B_SIZE_UNSET));
	_value = new BStringView ("value", "");
	_value->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, B_SIZE_UNSET));
	_value->SetAlignment (B_ALIGN_RIGHT);

	_add    = new look::Button ("add", "+", add, look::Button::Plain, look::Button::Plus);
	_remove = new look::Button ("remove", "−", remove, look::Button::Plain, look::Button::Minus);
	_add->SetToolTip ("Shows one more lane, for another parameter");
	_remove->SetToolTip ("Hides this lane. Its automation stays");
	const float side = _parameter->PreferredSize ().height;
	for (BButton* b : { _add, _remove }) {
		b->SetExplicitSize (BSize (side, side));
	}
	_parameter->SetExplicitSize (BSize (width - 13 - 2 * (side + 3), B_SIZE_UNSET)); // whatever the name's length

	BLayoutBuilder::Group<> (this, B_VERTICAL, 2)
		.SetInsets (6, 3, 6, 3)
		.AddGroup (B_HORIZONTAL, 2)
			.Add (_parameter)
			.Add (_add)
			.Add (_remove)
		.End ()
		.AddGroup (B_HORIZONTAL, 6)
			.Add (_mode)
			.Add (_value)
		.End ();
	Sync ();
}

void
LaneHeader::AttachedToWindow ()
{
	BView::AttachedToWindow ();
	_mode->Menu ()->SetTargetForItems (this);
	_add->SetTarget (Window ());
	_remove->SetTarget (Window ());
}

void
LaneHeader::Draw (BRect)
{
	SetHighColor (look::Line ());
	StrokeLine (Bounds ().LeftBottom (), Bounds ().RightBottom ());
	StrokeLine (Bounds ().RightTop (), Bounds ().RightBottom ());
}

void
LaneHeader::Sync ()
{
	ControlPtr c = _lane->control ();
	if (!c) {
		return;
	}
	BString name (_lane->name ().c_str ());
	TruncateString (&name, B_TRUNCATE_MIDDLE, _parameter->ExplicitMaxSize ().width - 45); // the menu's frame and arrow
	if (name != _parameter->Menu ()->Superitem ()->Label ()) {
		_parameter->Menu ()->Superitem ()->SetLabel (name);
		_parameter->SetToolTip (_lane->name ().c_str ()); // it can be cut off
	}
	const char* mode = "Latch"; // only Ardour sets it
	for (size_t i = 0; i < B_COUNT_OF (kModes); ++i) {
		bool on = kModes[i].state == c->automation_state ();
		if (on) {
			mode = kModes[i].name;
		}
		if (_mode->Menu ()->ItemAt (i)->IsMarked () != on) {
			_mode->Menu ()->ItemAt (i)->SetMarked (on);
		}
	}
	if (strcmp (mode, _mode->Menu ()->Superitem ()->Label ()) != 0) {
		_mode->Menu ()->Superitem ()->SetLabel (mode);
	}
	std::string value = ValueText (*c, c->get_value ());
	if (value != _value->Text ()) {
		_value->SetText (value.c_str ());
	}
}

void
LaneHeader::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgParameter: {
			std::shared_ptr<Route> route = _lane->route ();
			std::vector<Parameter> all;
			if (route) {
				all = Parameters (route);
			}
			size_t i = msg->GetInt32 ("index", 0);
			if (i < all.size ()) {
				_lane->Show (all[i].control, FullName (all[i]));
				Sync ();
			}
			break;
		}
		case kMsgMode: {
			WeakControl w     = _lane->control ();
			AutoState   state = (AutoState)msg->GetInt32 ("state", Off);
			RunInApp ([=] {
				ControlPtr c       = w.lock ();
				Session*   session = App::Get ()->Session ();
				if (c && session) {
					SetState (c, state);
					EndPass (c);
					session->set_dirty ();
				}
			});
			break;
		}
		default:
			BView::MessageReceived (msg);
	}
}
