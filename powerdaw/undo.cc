/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: undo for plugins, faders,
 * pan, mute and solo. GPL-2.0-or-later, like the rest of Ardour.
 *
 * A removed plugin isn't deleted, only taken off its track: the undo history keeps it.
 * So undo brings the same one back with everything it had, and the older steps that
 * refer to it (its automation, its parameters) still work.
 */
#include "undo.h"
#include "app.h"
#include "plugins.h"
#include "routing.h"

#include <algorithm>
#include <functional>

#include "pbd/command.h"

#include "ardour/audioengine.h"
#include "ardour/automation_control.h"
#include "ardour/automation_list.h"
#include "ardour/automation_watch.h"
#include "ardour/io.h"
#include "ardour/location.h"
#include "ardour/playlist.h"
#include "ardour/plugin.h"
#include "ardour/plugin_insert.h"
#include "ardour/port.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/session_playlists.h"
#include "ardour/track.h"

using namespace ARDOUR;

typedef std::shared_ptr<AutomationControl> ControlPtr;
typedef std::shared_ptr<PluginInsert>      InsertPtr;
typedef std::shared_ptr<Processor>         ProcessorPtr;
typedef std::shared_ptr<Route>             RoutePtr;
typedef std::vector<ProcessorPtr>          ProcessorVector;
typedef std::vector<std::weak_ptr<Processor> > Order;

/* ---- the command ------------------------------------------------------------ */

namespace {
class Step : public PBD::Command
{
public:
	Step (RoutePtr route, std::function<void()> undo, std::function<void()> redo)
		: _undo (undo), _redo (redo)
	{
		/* the step goes when the track is removed */
		route->DropReferences.connect_same_thread (*this, [this] {
			_undo = _redo = NULL; // what they hold on to
			drop_references ();
		});
	}

	void operator() () override { Run (_redo); }
	void undo () override { Run (_undo); }
	bool can_save () const override { return false; }

private:
	static void Run (std::function<void()> const& f)
	{
		if (f) {
			f ();
			App::Get ()->Session ()->set_dirty (); // the engine doesn't for all of these
		}
	}

	std::function<void()> _undo, _redo;
};
}

static void
AddStep (RoutePtr route, std::string const& name, std::function<void()> undo, std::function<void()> redo)
{
	Session& session = route->session ();
	session.begin_reversible_command (name);
	session.commit_reversible_command (new Step (route, undo, redo));
	session.set_dirty ();
}

/* the track or bus a control is on: none if its plugin was removed */
static RoutePtr
RouteOf (ControlPtr c)
{
	Session* session = App::Get ()->Session ();
	if (c && session) {
		for (auto const& r : *session->get_routes ()) {
			if (r->automation_control_recurse (c->id ()) == c) {
				return r;
			}
		}
	}
	return RoutePtr ();
}

/* ---- adding, removing, moving --------------------------------------------------- */

static ProcessorVector
Visible (RoutePtr route)
{
	ProcessorVector out;
	route->foreach_processor ([&out] (std::weak_ptr<Processor> w) {
		ProcessorPtr p = w.lock ();
		if (p && p->display_to_user ()) {
			out.push_back (p);
		}
	});
	return out;
}

/* what was behind p in order and is still there; NULL: p was the last */
static ProcessorPtr
Next (RoutePtr route, ProcessorPtr p, Order const& order)
{
	auto i = std::find_if (order.begin (), order.end (), [&] (std::weak_ptr<Processor> const& w) { return w.lock () == p; });
	while (i != order.end () && ++i != order.end ()) {
		ProcessorPtr next = i->lock ();
		if (next && route->processor_by_id (next->id ())) {
			return next;
		}
	}
	return ProcessorPtr ();
}

static bool
Reorder (RoutePtr route, ProcessorPtr p, ProcessorPtr before)
{
	ProcessorVector order = Visible (route);
	order.erase (std::remove (order.begin (), order.end (), p), order.end ());
	order.insert (std::find (order.begin (), order.end (), before), p);
	if (order == Visible (route)) {
		return true;
	}
	if (route->reorder_processors (Route::ProcessorList (order.begin (), order.end ())) != 0) {
		return false;
	}
	/* The engine does it in its next cycle. Wait for that: the next step has to find it
	 * done, and a plugin removed before it would come back with the queued order. */
	for (int i = 0; i < 500 && route->session ().engine ().running () && Visible (route) != order; ++i) {
		snooze (2000);
	}
	return true;
}

namespace {
/* A plugin that steps in the history may take off its track and put back. */
class KeptPlugin
{
public:
	KeptPlugin (RoutePtr route, InsertPtr insert) : _route (route), _insert (insert) {}

	~KeptPlugin ()
	{
		/* removed, and no other step can bring it back */
		if (_insert.use_count () == 1) {
			_insert->drop_references ();
		}
	}

	int Remove ()
	{
		RoutePtr route = _route.lock ();
		if (!route || !route->processor_by_id (_insert->id ())) {
			return 0;
		}
		Order                                                           order;
		std::vector<std::pair<uint32_t, std::vector<std::string> > > side_chain;
		for (ProcessorPtr const& p : Visible (route)) {
			order.push_back (p);
		}
		for (uint32_t n = 0; n < _insert->sidechain_input_ports ().n_total (); ++n) {
			std::vector<std::string> from;
			_insert->sidechain_input ()->nth (n)->get_connections (from);
			side_chain.push_back (std::make_pair (n, from));
		}
		int rv = route->remove_processor (_insert, NULL, true, true);
		if (rv != 0) {
			return rv;
		}
		_order      = order;
		_side_chain = side_chain;
		/* or its automation goes on being recorded */
		for (auto const& c : _insert->controls ()) {
			ControlPtr ac = std::dynamic_pointer_cast<AutomationControl> (c.second);
			if (ac && ac->alist ()) {
				AutomationWatch::instance ().remove_automation_watch (ac);
			}
		}
		return 0;
	}

	bool PutBack ()
	{
		RoutePtr route = _route.lock ();
		if (!route || route->processor_by_id (_insert->id ())) {
			return true;
		}
		/* it missed what the session told its plugins meanwhile */
		Session& session = route->session ();
		_insert->set_block_size (session.get_block_size ());
		_insert->set_loop (session.get_play_loop () ? session.locations ()->auto_loop_location () : NULL);
		_insert->flush (); // no echoes from when it was removed
		if (route->add_processor (_insert, Next (route, _insert, _order), NULL, false) != 0) { // bypassed if it was
			return false;
		}
		for (auto const& port : _side_chain) {
			for (std::string const& from : port.second) {
				_insert->sidechain_input ()->connect (_insert->sidechain_input ()->nth (port.first), from);
			}
		}
		for (auto const& c : _insert->controls ()) {
			ControlPtr ac = std::dynamic_pointer_cast<AutomationControl> (c.second);
			if (ac && ac->alist () && ac->automation_state () == Write) {
				AutomationWatch::instance ().add_automation_watch (ac);
			}
		}
		return true;
	}

	std::string Name () const { return _insert->display_name (); }

private:
	std::weak_ptr<Route>                                         _route;
	InsertPtr                                                    _insert;
	Order                                                        _order; // of the track when it was removed
	std::vector<std::pair<uint32_t, std::vector<std::string> > > _side_chain; // its connections
};
}

static void
RemoveOrWarn (std::shared_ptr<KeptPlugin> kept)
{
	if (kept->Remove () != 0) {
		Warn (("The plugin \"" + kept->Name () + "\" couldn't be removed.").c_str ());
	}
}

static void
PutBackOrWarn (std::shared_ptr<KeptPlugin> kept)
{
	if (!kept->PutBack ()) {
		Warn (("The plugin \"" + kept->Name () + "\" couldn't be put back: its inputs and outputs don't fit any more.").c_str ());
	}
}

int
AddPluginStep (RoutePtr route, InsertPtr insert)
{
	int rv = route->add_processor (insert, PreFader);
	if (rv == 0) {
		std::shared_ptr<KeptPlugin> kept = std::make_shared<KeptPlugin> (route, insert);
		AddStep (route, "add " + kept->Name (), [kept] { RemoveOrWarn (kept); }, [kept] { PutBackOrWarn (kept); });
	}
	return rv;
}

int
RemovePluginStep (RoutePtr route, InsertPtr insert)
{
	if (!route->processor_by_id (insert->id ())) {
		return 0; // a second Delete
	}
	std::shared_ptr<KeptPlugin> kept = std::make_shared<KeptPlugin> (route, insert);
	int                         rv   = kept->Remove ();
	if (rv == 0) {
		AddStep (route, "remove " + kept->Name (), [kept] { PutBackOrWarn (kept); }, [kept] { RemoveOrWarn (kept); });
	}
	return rv;
}

bool
MoveProcessorStep (RoutePtr route, ProcessorPtr what, ProcessorPtr before)
{
	ProcessorVector old = Visible (route);
	if (std::find (old.begin (), old.end (), what) == old.end ()) {
		return true; // removed meanwhile
	}
	if (!Reorder (route, what, before)) {
		return false;
	}
	ProcessorVector now = Visible (route);
	if (now == old) {
		return true;
	}
	std::weak_ptr<Route>     wr = route;
	std::weak_ptr<Processor> wp = what;
	auto                     to = [wr, wp] (Order const& order) {
		RoutePtr     route = wr.lock ();
		ProcessorPtr p     = wp.lock ();
		if (route && p && route->processor_by_id (p->id ()) && !Reorder (route, p, Next (route, p, order))) {
			Warn ("The plugin can't be moved back: its inputs and outputs don't fit its new neighbours.");
		}
	};
	Order from (old.begin (), old.end ()), then (now.begin (), now.end ());
	AddStep (route, "move " + what->display_name (), [to, from] { to (from); }, [to, then] { to (then); });
	return true;
}

/* ---- settings ----------------------------------------------------------------- */

/* Whether a plugin has the settings of its preset, for undo to say so again. */
class Untouched
{
public:
	Untouched () {}
	Untouched (InsertPtr insert)
	{
		if (!insert->plugin ()->parameter_changed_since_last_preset ()) {
			_insert = insert;
			_preset = insert->plugin ()->last_preset ().uri;
		}
	}

	void Restore () const
	{
		InsertPtr insert = _insert.lock ();
		if (insert && insert->plugin ()->last_preset ().uri == _preset) {
			insert->plugin ()->Plugin::load_preset (insert->plugin ()->last_preset ()); // only takes note
		}
	}

private:
	std::weak_ptr<PluginInsert> _insert;
	std::string                 _preset;
};

void
BypassStep (ProcessorPtr p, bool bypass)
{
	const bool was    = p->enabled ();
	InsertPtr  insert = std::dynamic_pointer_cast<PluginInsert> (p);
	Untouched  before = insert ? Untouched (insert) : Untouched ();
	p->enable (!bypass);
	App::Get ()->Session ()->set_dirty (); // the engine doesn't for this
	RoutePtr route = std::dynamic_pointer_cast<Route> (p->session ().route_by_id (p->owner () ? p->owner ()->id () : PBD::ID (0)));
	if (!route || p->enabled () == was) {
		return;
	}
	/* a plugin's own bypass can be automated: the engine makes the step for what it records */
	if (insert) {
		ControlPtr c = insert->automation_control (Evoral::Parameter (PluginAutomation, 0, insert->plugin ()->designated_bypass_port ()));
		if (c && c->alist () && c->automation_state () != Off) {
			return;
		}
	}
	std::weak_ptr<Processor> w   = p;
	auto                     set = [w] (bool on) {
		ProcessorPtr p = w.lock ();
		if (p) {
			p->enable (on);
		}
	};
	AddStep (route, (bypass ? "bypass " : "enable ") + p->display_name (), [=] { set (was); before.Restore (); }, [=] { set (!was); });
}

bool
LoadPresetStep (InsertPtr insert, std::string const& uri)
{
	Plugin::PresetRecord const* preset = insert->plugin ()->preset_by_uri (uri);
	if (!preset) {
		return true;
	}
	const std::string label = preset->label;
	insert->plugin ()->set_insert_id (insert->id ()); // names the folder of its files
	std::shared_ptr<XMLNode> before (&insert->plugin ()->get_state ());
	if (!insert->load_preset (*preset)) {
		return false;
	}
	std::shared_ptr<XMLNode>    after (&insert->plugin ()->get_state ());
	RoutePtr                    route = insert->session ().route_by_id (insert->owner ()->id ());
	std::weak_ptr<PluginInsert> w     = insert;
	auto                        set   = [w] (XMLNode const& state) {
		InsertPtr insert = w.lock ();
		if (!insert) {
			return;
		}
		for (uint32_t i = 0; i < insert->get_count (); ++i) {
			insert->plugin (i)->set_insert_id (insert->id ());
			insert->plugin (i)->set_state (state, PBD::Stateful::current_state_version);
		}
		/* the controls keep the values too */
		PluginPtr plugin = insert->plugin ();
		for (uint32_t i = 0; i < plugin->parameter_count (); ++i) {
			if (plugin->parameter_is_control (i) && plugin->parameter_is_input (i)) {
				plugin->ParameterChangedExternally (i, plugin->get_parameter (i));
			}
		}
		insert->plugin ()->announce_property_values ();
	};
	if (route) {
		AddStep (route, "load preset " + label, [set, before] { set (*before); }, [set, after] { set (*after); });
	}
	return true;
}

static void
SetProperty (InsertPtr insert, uint32_t key, Variant const& value)
{
	for (uint32_t i = 0; i < insert->get_count (); ++i) {
		insert->plugin (i)->set_property (key, value);
	}
	insert->plugin ()->announce_property_values ();
}

void
SetPropertyStep (InsertPtr insert, uint32_t key, Variant const& value)
{
	Variant before = insert->plugin ()->get_property_value (key);
	SetProperty (insert, key, value);
	RoutePtr route = insert->session ().route_by_id (insert->owner ()->id ());
	/* shortcut: no step for the first file of a plugin that had none, since a property
	 * can't be cleared; keep the plugin's whole state if that is missed */
	if (!route || before.type () != value.type () || before == value) {
		return;
	}
	std::weak_ptr<PluginInsert> w   = insert;
	auto                        set = [w, key] (Variant const& v) {
		InsertPtr insert = w.lock ();
		if (insert) {
			SetProperty (insert, key, v);
		}
	};
	AddStep (route, "change " + insert->display_name (), [set, before] { set (before); }, [set, value] { set (value); });
}

void
PlaylistStep (std::shared_ptr<Track> track, std::string const& name, std::function<void ()> change)
{
	const PBD::ID before = track->playlist ()->id ();
	change ();
	const PBD::ID after = track->playlist ()->id ();
	if (before == after) {
		return;
	}
	std::weak_ptr<Track> weak = track;
	auto                 use  = [weak] (PBD::ID const& id) {
		std::shared_ptr<Track>    track    = weak.lock ();
		std::shared_ptr<Playlist> playlist = track ? track->session ().playlists ()->by_id (id) : NULL;
		if (playlist && track->get_captured_samples () == 0) { // not deleted since, nor just recorded on
			track->use_playlist (track->data_type (), playlist);
		}
	};
	AddStep (track, name, [use, before] { use (before); }, [use, after] { use (after); });
}

/* ---- controls -------------------------------------------------------------------- */

static InsertPtr
PluginOf (RoutePtr route, ControlPtr c)
{
	InsertPtr out;
	if (route) {
		route->foreach_processor ([&] (std::weak_ptr<Processor> w) {
			InsertPtr insert = std::dynamic_pointer_cast<PluginInsert> (w.lock ());
			if (insert && insert->automation_control (c->id ()) == c) {
				out = insert;
			}
		});
	}
	return out;
}

static double
Width (RoutePtr route, ControlPtr c)
{
	return route && c == route->pan_azimuth_control () && route->pan_width_control () ? route->pan_width_control ()->get_value () : 0;
}

ControlStep::ControlStep (ControlPtr c)
	: _control (c)
	, _route (RouteOf (c))
	, _value (c->get_value ())
	, _width (Width (_route.lock (), c))
{
	InsertPtr insert = PluginOf (_route.lock (), c);
	if (insert) {
		_untouched = std::make_shared<Untouched> (insert);
	}
}

void
ControlStep::Done (double const* value)
{
	ControlPtr c     = _control.lock ();
	RoutePtr   route = _route.lock ();
	/* automated controls play, or record: those steps are the engine's */
	if (!c || !route || (c->alist () && c->automation_state () != Off)) {
		return;
	}
	const double now   = value ? *value : c->get_value ();
	const double width = Width (route, c);
	if (now == _value && width == _width) {
		return;
	}
	std::weak_ptr<AutomationControl> wc  = _control;
	std::weak_ptr<Route>             wr  = _route;
	auto                             set = [wc, wr] (double value, double width) {
		ControlPtr c     = wc.lock ();
		RoutePtr   route = wr.lock ();
		if (!c || !route) {
			return;
		}
		if (c != route->pan_azimuth_control ()) {
			c->set_value (value, PBD::Controllable::NoGroup);
			return;
		}
		PanRoute (route, value);
		if (route->pan_width_control ()) {
			route->pan_width_control ()->set_value (width, PBD::Controllable::NoGroup);
		}
	};
	AddStep (route, "change " + c->name (), [=, v = _value, w = _width, untouched = _untouched] {
		set (v, w);
		if (untouched) {
			untouched->Restore ();
		}
	}, [=] { set (now, width); });
}
