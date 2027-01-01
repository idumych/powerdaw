/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: undo for plugins, sends,
 * faders, pan, mute and solo. GPL-2.0-or-later, like the rest of Ardour.
 *
 * A removed plugin isn't deleted, only taken off its track: the undo history keeps it.
 * So undo brings the same one back with everything it had, and the older steps that
 * refer to it (its automation, its parameters) still work. A send is made anew from its
 * state: steps know sends, like all processors, by their ID.
 */
#include "undo.h"
#include "app.h"
#include "plugins.h"
#include "routing.h"
#include "sidechain.h"

#include <algorithm>
#include <functional>

#include "pbd/command.h"

#include "ardour/audioengine.h"
#include "ardour/automation_control.h"
#include "ardour/automation_list.h"
#include "ardour/automation_watch.h"
#include "ardour/internal_send.h"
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
#include "ardour/vca.h"
#include "ardour/vca_manager.h"

using namespace ARDOUR;

typedef std::shared_ptr<AutomationControl> ControlPtr;
typedef std::shared_ptr<PluginInsert>      InsertPtr;
typedef std::shared_ptr<Processor>         ProcessorPtr;
typedef std::shared_ptr<Route>             RoutePtr;
typedef std::vector<ProcessorPtr>          ProcessorVector;
typedef std::shared_ptr<Stripable>         StripablePtr; // a route or a group fader
typedef std::vector<PBD::ID>               Order;

/* ---- the command ------------------------------------------------------------ */

namespace {
class Step : public PBD::Command
{
public:
	Step (std::vector<StripablePtr> const& owners, std::function<void()> undo, std::function<void()> redo)
		: _undo (undo), _redo (redo)
	{
		/* the step goes when its track is removed, or the bus it sends to */
		for (StripablePtr const& owner : owners) {
			owner->DropReferences.connect_same_thread (*this, [this] {
				_undo = _redo = NULL; // what they hold on to
				drop_references ();
			});
		}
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

void
AddStep (std::vector<StripablePtr> const& owners, std::string const& name, std::function<void()> undo, std::function<void()> redo)
{
	Session* session = App::Get ()->Session ();
	session->begin_reversible_command (name);
	session->commit_reversible_command (new Step (owners, undo, redo));
	session->set_dirty ();
}

static void
AddStep (RoutePtr route, std::string const& name, std::function<void()> undo, std::function<void()> redo)
{
	AddStep (std::vector<StripablePtr> { route }, name, undo, redo);
}

/* the track, bus or group fader a control is on: none if its plugin was removed */
static StripablePtr
OwnerOf (ControlPtr c)
{
	Session* session = App::Get ()->Session ();
	if (c && session) {
		auto routes = session->get_routes (); // held: another thread can replace the list
		for (auto const& r : *routes) {
			if (r->automation_control_recurse (c->id ()) == c) {
				return r;
			}
		}
		for (auto const& v : session->vca_manager ().vcas ()) {
			if (v->automation_control (c->id ()) == c) {
				return v;
			}
		}
	}
	return StripablePtr ();
}

static ControlPtr
FindControl (std::weak_ptr<Stripable> owner, PBD::ID const& id)
{
	StripablePtr s     = owner.lock ();
	RoutePtr     route = std::dynamic_pointer_cast<Route> (s);
	return route ? route->automation_control_recurse (id) : s ? s->automation_control (id) : ControlPtr ();
}

/* ---- adding, removing, moving --------------------------------------------------- */

ProcessorVector
VisibleProcessors (RoutePtr route)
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

static Order
VisibleIDs (RoutePtr route)
{
	Order out;
	for (ProcessorPtr const& p : VisibleProcessors (route)) {
		out.push_back (p->id ());
	}
	return out;
}

/* what was behind id in order and is still there; NULL: it was the last */
static ProcessorPtr
Next (RoutePtr route, PBD::ID const& id, Order const& order)
{
	auto i = std::find (order.begin (), order.end (), id);
	while (i != order.end () && ++i != order.end ()) {
		ProcessorPtr next = route->processor_by_id (*i);
		if (next) {
			return next;
		}
	}
	return ProcessorPtr ();
}

static bool
Reorder (RoutePtr route, ProcessorPtr p, ProcessorPtr before)
{
	ProcessorVector order = VisibleProcessors (route);
	order.erase (std::remove (order.begin (), order.end (), p), order.end ());
	order.insert (std::find (order.begin (), order.end (), before), p);
	if (order == VisibleProcessors (route)) {
		return true;
	}
	if (route->reorder_processors (Route::ProcessorList (order.begin (), order.end ())) != 0) {
		return false;
	}
	/* The engine does it in its next cycle. Wait for that: the next step has to find it
	 * done, and a plugin removed before it would come back with the queued order. */
	for (int i = 0; i < 500 && route->session ().engine ().running () && VisibleProcessors (route) != order; ++i) {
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
		const Order          order      = VisibleIDs (route);
		const SideChainInput side_chain = SideChainOf (_insert);
		SetSideChain (_insert, SideChainInput ()); // or the engine removes the sends some time later
		int rv = route->remove_processor (_insert, NULL, true, true);
		if (rv != 0) {
			SetSideChain (_insert, side_chain);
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
		if (route->add_processor (_insert, Next (route, _insert->id (), _order), NULL, false) != 0) { // bypassed if it was
			return false;
		}
		SetSideChain (_insert, _side_chain);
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
	std::weak_ptr<Route> _route;
	InsertPtr            _insert;
	Order                _order; // of the track when it was removed
	SideChainInput       _side_chain;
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
	const Order from = VisibleIDs (route);
	if (std::find (from.begin (), from.end (), what->id ()) == from.end ()) {
		return true; // removed meanwhile
	}
	if (!Reorder (route, what, before)) {
		return false;
	}
	if (VisibleIDs (route) == from) {
		return true;
	}
	std::weak_ptr<Route> wr = route;
	const PBD::ID        id = what->id ();
	auto                 to = [wr, id] (Order const& order) {
		RoutePtr     route = wr.lock ();
		ProcessorPtr p     = route ? route->processor_by_id (id) : ProcessorPtr ();
		if (p && !Reorder (route, p, Next (route, id, order))) {
			Warn ("The plugin can't be moved back: its inputs and outputs don't fit its new neighbours.");
		}
	};
	const Order then = VisibleIDs (route);
	AddStep (route, "move " + what->display_name (), [to, from] { to (from); }, [to, then] { to (then); });
	return true;
}

/* ---- sends ------------------------------------------------------------------- */

namespace {
/* A send to a bus. The bus keeps a list of its sends, so one that was removed can't wait
 * in the history as plugins do: it's made anew, with the same IDs and settings. */
class KeptSend
{
public:
	KeptSend (RoutePtr route, std::shared_ptr<InternalSend> send) : _route (route), _bus (send->target_route ()), _id (send->id ()) {}

	int Remove ()
	{
		RoutePtr     route = _route.lock ();
		ProcessorPtr send  = route ? route->processor_by_id (_id) : ProcessorPtr ();
		if (!send) {
			return 0;
		}
		std::shared_ptr<XMLNode> state (&send->get_state ());
		state->remove_property ("bitslot"); // its number: another send can have it by now, a new one is as good
		const Order              order = VisibleIDs (route);
		int                      rv    = route->remove_processor (send);
		if (rv == 0) {
			_state = state;
			_order = order;
		}
		return rv;
	}

	/* false if that isn't possible any more */
	bool PutBack ()
	{
		RoutePtr route = _route.lock (), bus = _bus.lock ();
		if (!route || !bus || !_state || route->internal_send_for (bus)) {
			return true;
		}
		if (MakesLoop (route, bus)) {
			return false; // connections made meanwhile
		}
		std::shared_ptr<InternalSend> send;
		{
			/* as the engine does it when it loads a session */
			PBD::Mutex::Lock lm (AudioEngine::instance ()->process_lock ());
			send.reset (new InternalSend (route->session (), route->pannable (), route->mute_master (), route, RoutePtr (), Delivery::Aux, true));
			if (send->set_state (*_state, PBD::Stateful::current_state_version) != 0) {
				return false;
			}
		}
		return route->add_processor (send, Next (route, _id, _order), NULL, false) == 0;
	}

	std::string Name () const
	{
		RoutePtr bus = _bus.lock ();
		return bus ? bus->name () : "";
	}

private:
	std::weak_ptr<Route>     _route, _bus;
	const PBD::ID            _id;
	std::shared_ptr<XMLNode> _state;
	Order                    _order;
};
}

static void
SendStep (std::shared_ptr<KeptSend> kept, RoutePtr route, RoutePtr bus, bool added)
{
	auto remove = [kept] {
		if (kept->Remove () != 0) {
			Warn (("The send to \"" + kept->Name () + "\" couldn't be removed. Stop recording first.").c_str ());
		}
	};
	auto put_back = [kept] {
		if (!kept->PutBack ()) {
			Warn (("The send to \"" + kept->Name () + "\" couldn't be put back: it would make a loop, or the track is recording.").c_str ());
		}
	};
	if (added) {
		AddStep ({ route, bus }, "add send to " + kept->Name (), remove, put_back);
	} else {
		AddStep ({ route, bus }, "remove send to " + kept->Name (), put_back, remove);
	}
}

std::shared_ptr<Send>
AddSendStep (RoutePtr route, RoutePtr bus, double gain)
{
	std::shared_ptr<Send> send = route->internal_send_for (bus);
	if (send) {
		return send;
	}
	route->session ().add_internal_send (bus, route->before_processor_for_placement (PostFader), route);
	std::shared_ptr<InternalSend> added = std::dynamic_pointer_cast<InternalSend> (route->internal_send_for (bus));
	if (added) {
		added->gain_control ()->set_value (gain, PBD::Controllable::NoGroup);
		SendStep (std::make_shared<KeptSend> (route, added), route, bus, true);
	}
	return added;
}

int
RemoveSendStep (RoutePtr route, std::shared_ptr<InternalSend> send)
{
	RoutePtr bus = send->target_route ();
	if (!bus || !route->processor_by_id (send->id ())) {
		return 0; // removed meanwhile
	}
	std::shared_ptr<KeptSend> kept = std::make_shared<KeptSend> (route, send);
	int                       rv   = kept->Remove ();
	if (rv == 0) {
		SendStep (kept, route, bus, false);
	}
	return rv;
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
	std::weak_ptr<Route> wr  = route;
	const PBD::ID        id  = p->id ();
	auto                 set = [wr, id] (bool on) {
		RoutePtr     route = wr.lock ();
		ProcessorPtr p     = route ? route->processor_by_id (id) : ProcessorPtr ();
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
Width (StripablePtr s, ControlPtr c)
{
	return s && c == s->pan_azimuth_control () && s->pan_width_control () ? s->pan_width_control ()->get_value () : 0;
}

/* what set_value takes: a mute or solo of its own, whatever its group faders do */
static double
Value (ControlPtr c)
{
	return c->toggled () ? c->get_save_value () : c->get_value ();
}

ControlStep::ControlStep (ControlPtr c)
{
	std::vector<ControlPtr> all { c };
	for (ControlPtr const& other : c->grouped_controls ()) { // a track group sets them too
		if (other != c) {
			all.push_back (other);
		}
	}
	for (ControlPtr const& each : all) {
		StripablePtr owner = OwnerOf (each);
		if (owner) {
			_before.push_back ({ owner, each->id (), Value (each), Width (owner, each) });
		}
	}
	InsertPtr insert = _before.empty () ? InsertPtr () : PluginOf (std::dynamic_pointer_cast<Route> (_before[0].owner.lock ()), c);
	if (insert) {
		_untouched = std::make_shared<Untouched> (insert);
	}
}

bool
ControlStep::Done (double const* value)
{
	std::vector<Setting>      before, after;
	std::vector<StripablePtr> owners;
	std::string               name;
	for (Setting const& was : _before) {
		StripablePtr owner = was.owner.lock ();
		ControlPtr   c     = FindControl (owner, was.id);
		/* automated controls play, or record: those steps are the engine's */
		if (!c || (c->alist () && c->automation_state () != Off)) {
			continue;
		}
		Setting now = was;
		now.value   = value && (c->toggled () || &was == &_before[0]) ? *value : Value (c);
		now.width   = Width (owner, c);
		if (now.value == was.value && now.width == was.width) {
			continue;
		}
		before.push_back (was);
		after.push_back (now);
		if (owners.empty ()) {
			owners.push_back (owner); // the step goes with the one that was touched
			name = c->name ();
		}
	}
	if (before.empty ()) {
		return false;
	}
	auto set = [] (std::vector<Setting> const& all) {
		for (Setting const& s : all) {
			ControlPtr c     = FindControl (s.owner, s.id);
			RoutePtr   route = std::dynamic_pointer_cast<Route> (s.owner.lock ());
			if (!c) {
				continue;
			}
			if (!route || c != route->pan_azimuth_control ()) {
				c->set_value (s.value, PBD::Controllable::NoGroup);
				continue;
			}
			PanRoute (route, s.value);
			if (route->pan_width_control ()) {
				route->pan_width_control ()->set_value (s.width, PBD::Controllable::NoGroup);
			}
		}
	};
	AddStep (owners, "change " + name, [set, before, untouched = _untouched] {
		set (before);
		if (untouched) {
			untouched->Restore ();
		}
	}, [set, after] { set (after); });
	return true;
}

void
UndoOrRedo (Session* session, bool redo)
{
	if (session->actively_recording () || session->capture_pending ()) {
		Warn (std::string ("Stop before you ") + (redo ? "redo" : "undo") + ": what you record becomes the last step then.");
	} else if (AutomationWatch::instance ().writing ()) {
		Warn (std::string ("Stop before you ") + (redo ? "redo" : "undo") + ": automation is being recorded.");
	} else if (redo) {
		session->redo (1);
	} else {
		session->undo (1);
	}
}
