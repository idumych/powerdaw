/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the side chain inputs of
 * plugins. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "sidechain.h"
#include "app.h"
#include "plugins.h"
#include "routing.h"
#include "undo.h"
#include "windows.h"

#include <LayoutBuilder.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <SpaceLayoutItem.h>

#include <algorithm>

#include "pbd/error.h"

#include "ardour/amp.h"
#include "ardour/audioengine.h"
#include "ardour/internal_send.h"
#include "ardour/io.h"
#include "ardour/midi_track.h"
#include "ardour/plugin_insert.h"
#include "ardour/port.h"
#include "ardour/route.h"
#include "ardour/send.h"
#include "ardour/session.h"

using namespace ARDOUR;

typedef std::shared_ptr<Route>        RoutePtr;
typedef std::shared_ptr<PluginInsert> InsertPtr;
typedef std::shared_ptr<Send>         SendPtr;

/* a send with ports of its own, not one to a bus */
static SendPtr
PortSend (std::shared_ptr<Processor> p)
{
	return std::dynamic_pointer_cast<InternalSend> (p) ? NULL : std::dynamic_pointer_cast<Send> (p);
}

/* A plugin with a MIDI input on a track without MIDI, as Calf Filterclavier on an audio
 * track: its side chain is a MIDI port, which a MIDI track or a MIDI input plays. One
 * with an audio side chain keeps that. */
static bool
TakesMidi (InsertPtr insert)
{
	return insert->natural_input_streams ().n_midi () > 0 && insert->input_streams ().n_midi () == 0
	       && insert->sidechain_input_pins ().n_audio () == 0;
}

/* gives the side chain a MIDI port in place of the audio one it came with, and the
 * plugin's MIDI input that port; false if it can't */
static bool
AddMidiPort (InsertPtr insert)
{
	std::shared_ptr<IO> input = insert->sidechain_input ();
	if (input->n_ports ().n_midi () == 0) {
		while (input->n_ports ().n_audio () > 0) { // the plugin has no pin for it
			input->remove_port (input->ports ()->port (DataType::AUDIO, 0));
		}
		if (input->add_port ("", DataType::MIDI) != 0) {
			return false;
		}
	}
	/* PluginInsert::reset_map maps it when the plugin's configuration changes, but adding
	 * the port doesn't change it on a mono track. The map is saved with the session. */
	ChanMapping map = insert->input_map (0);
	bool        valid;
	map.get (DataType::MIDI, 0, &valid);
	if (!valid) {
		map.set (DataType::MIDI, 0, insert->input_streams ().n_midi ()); // the first side chain port
		PBD::Mutex::Lock lm (AudioEngine::instance ()->process_lock ());
		insert->set_input_map (0, map);
	}
	return true;
}

/* the sends that feed it, with their tracks */
static std::vector<std::pair<RoutePtr, SendPtr> >
Feeds (InsertPtr insert)
{
	std::vector<std::pair<RoutePtr, SendPtr> > out;
	std::shared_ptr<IO>                        input = insert->sidechain_input ();
	if (!input) {
		return out;
	}
	auto routes = insert->session ().get_routes (); // held: another thread can replace the list
	for (RoutePtr const& r : *routes) {
		r->foreach_processor ([&] (std::weak_ptr<Processor> w) {
			SendPtr send = PortSend (w.lock ());
			if (send && send->output () && send->output ()->connected_to (input)) {
				out.push_back (std::make_pair (r, send));
			}
		});
	}
	return out;
}

SideChainInput
SideChainOf (InsertPtr insert)
{
	SideChainInput           out;
	std::shared_ptr<IO> input = insert->sidechain_input ();
	if (!input) {
		return out;
	}
	auto feeds = Feeds (insert);
	for (auto const& f : feeds) {
		out.from.push_back (f.first);
	}
	for (uint32_t n = 0; n < input->n_ports ().n_total (); ++n) {
		std::vector<std::string> names, others;
		input->nth (n)->get_connections (names);
		for (std::string const& name : names) {
			bool ours = false;
			for (auto const& f : feeds) {
				ours |= f.second->output ()->has_port (AudioEngine::instance ()->get_port_by_name (name));
			}
			if (!ours) {
				others.push_back (name);
			}
		}
		if (!others.empty ()) {
			out.other.push_back (std::make_pair (n, others));
		}
	}
	return out;
}

static bool
Feed (InsertPtr insert, RoutePtr from)
{
	Session&       session = insert->session ();
	SendPtr        send (new Send (session, from->pannable (), from->mute_master ()));
	const DataType type = TakesMidi (insert) ? DataType::MIDI : DataType::AUDIO;
	ChanCount      outs (type, type == DataType::MIDI ? 1 : from->amp ()->input_streams ().n_audio ());
	try {
		PBD::Mutex::Lock lm (AudioEngine::instance ()->process_lock ());
		/* a send that has just gone can have had the same number: the engine deletes its ports later */
		AudioEngine::instance ()->clear_pending_port_deletions ();
		send->output ()->ensure_io (outs, false);
	} catch (AudioEngine::PortRegistrationFailure const& e) {
		PBD::error << "Side chain: " << e.what () << endmsg;
		return false;
	}
	/* MIDI before the track's instrument */
	if ((type == DataType::MIDI ? from->add_processor_by_index (send, 0) : from->add_processor (send, PreFader)) != 0) {
		return false;
	}
	/* a mono track to both inputs of a stereo plugin, both channels to a mono one */
	std::shared_ptr<IO> input = insert->sidechain_input ();
	const uint32_t      out   = outs.n (type);
	const uint32_t      in    = input->n_ports ().n (type);
	for (uint32_t i = 0; i < std::max (out, in) && out > 0 && in > 0; ++i) {
		input->connect (input->ports ()->port (type, i % in), send->output ()->ports ()->port (type, i % out)->name ());
	}
	send->set_remove_on_disconnect (true); // it goes with the plugin
	return true;
}

static RoutePtr
Owner (InsertPtr insert)
{
	return std::dynamic_pointer_cast<Route> (insert->session ().route_by_id (insert->owner () ? insert->owner ()->id () : PBD::ID (0)));
}

/* the plugin's side chain, made if it has none */
static bool
MakeSideChain (InsertPtr insert)
{
	RoutePtr route = Owner (insert);
	if (!insert->has_sidechain () && (!route || !route->add_remove_sidechain (insert, true))) {
		return false;
	}
	return !TakesMidi (insert) || AddMidiPort (insert);
}

bool
SetSideChain (InsertPtr insert, SideChainInput const& to)
{
	Session& session = insert->session ();
	RoutePtr route   = Owner (insert);
	if (session.actively_recording ()) {
		return false;
	}
	if (!insert->has_sidechain () && to.from.empty () && to.other.empty ()) {
		return true;
	}
	if (!MakeSideChain (insert)) {
		return false;
	}
	for (auto const& f : Feeds (insert)) {
		f.second->set_remove_on_disconnect (false); // not later, by the engine
		f.first->remove_processor (f.second);
	}
	insert->sidechain_input ()->disconnect ();
	bool done = true;
	for (auto const& w : to.from) {
		RoutePtr from = w.lock ();
		if (from && route && !MakesLoop (from, route)) { // undo can come after new connections
			done &= Feed (insert, from);
		}
	}
	for (auto const& port : to.other) {
		for (std::string const& name : port.second) {
			insert->sidechain_input ()->connect (insert->sidechain_input ()->nth (port.first), name);
		}
	}
	session.set_dirty ();
	return done;
}

static bool
Step (RoutePtr route, InsertPtr insert, SideChainInput const& after)
{
	const SideChainInput before = SideChainOf (insert);
	if (!SetSideChain (insert, after)) {
		SetSideChain (insert, before);
		return false;
	}
	std::vector<std::shared_ptr<Stripable> > owners { route };
	for (auto const& w : after.from) {
		if (RoutePtr from = w.lock ()) {
			owners.push_back (from);
		}
	}
	const PBD::ID        id   = insert->id ();
	std::weak_ptr<Route> weak = route;
	auto                 set  = [weak, id] (SideChainInput const& to) {
		RoutePtr  route  = weak.lock ();
		InsertPtr insert = route ? std::dynamic_pointer_cast<PluginInsert> (route->processor_by_id (id)) : NULL;
		if (insert && !SetSideChain (insert, to)) {
			PBD::warning << "The side chain of " << insert->display_name () << " couldn't be set" << endmsg;
		}
	};
	AddStep (owners, "side chain", [set, before] { set (before); }, [set, after] { set (after); });
	return true;
}

bool
SideChainStep (RoutePtr route, InsertPtr insert, RoutePtr from)
{
	SideChainInput after;
	if (from) {
		after.from.push_back (from);
	}
	return Step (route, insert, after);
}

/* a MIDI input, by its port's name */
static bool
SideChainStep (RoutePtr route, InsertPtr insert, std::string const& port)
{
	if (insert->session ().actively_recording () || !MakeSideChain (insert)) { // the MIDI port, to find it
		return false;
	}
	SideChainInput      after;
	std::shared_ptr<IO> input = insert->sidechain_input ();
	for (uint32_t n = 0; n < input->n_ports ().n_total (); ++n) {
		if (input->nth (n)->type () == DataType::MIDI) {
			after.other.push_back (std::make_pair (n, std::vector<std::string> { port }));
			break;
		}
	}
	return !after.other.empty () && Step (route, insert, after);
}

RouteVector
SideChainSources (RoutePtr route, InsertPtr insert)
{
	RouteVector out;
	const bool  midi = TakesMidi (insert);
	for (RoutePtr const& r : SortedRoutes (&route->session (), false)) {
		const bool fits = midi ? std::dynamic_pointer_cast<MidiTrack> (r) != NULL : r->amp () && r->amp ()->input_streams ().n_audio () > 0;
		if (r != route && fits && !MakesLoop (r, route)) {
			out.push_back (r);
		}
	}
	return out;
}

std::pair<RoutePtr, InsertPtr>
SideChainTarget (std::shared_ptr<Processor> p)
{
	std::pair<RoutePtr, InsertPtr> out;
	SendPtr                        send = PortSend (p);
	if (!send || !send->output ()) {
		return out;
	}
	auto routes = send->session ().get_routes (); // held: another thread can replace the list
	for (RoutePtr const& r : *routes) {
		r->foreach_processor ([&] (std::weak_ptr<Processor> w) {
			InsertPtr insert = std::dynamic_pointer_cast<PluginInsert> (w.lock ());
			if (insert && insert->sidechain_input () && send->output ()->connected_to (insert->sidechain_input ())) {
				out = std::make_pair (r, insert);
			}
		});
	}
	return out;
}

/* ---- the menu ---------------------------------------------------------------- */

class SideChainView : public BView
{
public:
	SideChainView (RoutePtr route, InsertPtr insert)
		: BView ("side_chain", B_PULSE_NEEDED)
		, _insert (insert)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		std::weak_ptr<Route>        wr   = route;
		std::weak_ptr<PluginInsert> wi   = insert;
		BPopUpMenu*                 menu = new FilledMenu<BPopUpMenu> ("side_chain", [wr, wi] (BMenu* menu) { Fill (menu, wr, wi); });
		menu->SetRadioMode (false);
		menu->SetLabelFromMarked (false);
		_field = new BMenuField ("side_chain", "Side chain:", menu);
		_field->SetToolTip (TakesMidi (insert) ? "The MIDI track or MIDI input that plays the plugin's MIDI input"
		                                       : "The track or bus that the plugin listens to, taken before its fader");
		BLayoutBuilder::Group<> (this, B_HORIZONTAL, 0)
			.Add (_field)
			.AddGlue ();
		Pulse ();
	}

	void Pulse () override
	{
		InsertPtr insert = _insert.lock ();
		if (!insert) {
			return;
		}
		const SideChainInput   now   = SideChainOf (insert);
		const bool        one_port = now.from.empty () && now.other.size () == 1 && now.other[0].second.size () == 1;
		const std::string label    = now.from.size () + now.other.size () == 0 ? "None"
		                             : now.from.size () == 1 && now.other.empty () ? Name (now.from[0])
		                             : one_port                                     ? PortName (now.other[0].second[0])
		                             : now.from.empty ()                            ? "Other"
		                                                                            : "Several";
		if (label != _field->MenuItem ()->Label ()) {
			_field->MenuItem ()->SetLabel (label.c_str ());
		}
	}

private:
	static std::string Name (std::weak_ptr<Route> w)
	{
		RoutePtr r = w.lock ();
		return r ? r->name () : "None";
	}

	static std::string PortName (std::string const& port)
	{
		std::string name = AudioEngine::instance ()->get_pretty_name_by_name (port);
		return name.empty () ? port.substr (port.find (':') + 1) : name;
	}

	static void Fill (BMenu* menu, std::weak_ptr<Route> wr, std::weak_ptr<PluginInsert> wi)
	{
		RoutePtr  route  = wr.lock ();
		InsertPtr insert = wi.lock ();
		if (!route || !insert) {
			return;
		}
		const SideChainInput now  = SideChainOf (insert);
		auto            item = [&] (std::string const& name, std::weak_ptr<Route> from, bool none) {
			return new CallItem (name.c_str (), [=] {
				RunInApp ([=] {
					RoutePtr  route  = wr.lock ();
					InsertPtr insert = wi.lock ();
					RoutePtr  source = from.lock ();
					if (!route || !insert || !route->processor_by_id (insert->id ()) || (!none && !source)) {
						return;
					}
					if (source && MakesLoop (source, route)) {
						return; // connected otherwise while the menu was open
					}
					if (!SideChainStep (route, insert, source)) {
						Warn ("The side chain couldn't be changed. Stop recording first.");
					}
				});
			});
		};
		BMenuItem* none = item ("None", std::weak_ptr<Route> (), true);
		none->SetMarked (now.from.empty () && now.other.empty ());
		menu->AddItem (none);
		menu->AddSeparatorItem ();
		for (RoutePtr const& r : SideChainSources (route, insert)) {
			BMenuItem* i = item (r->name (), r, false);
			for (auto const& w : now.from) {
				if (w.lock () == r) {
					i->SetMarked (true);
				}
			}
			menu->AddItem (i);
		}
		if (!TakesMidi (insert)) {
			return;
		}
		/* the MIDI inputs: keyboards and the like */
		std::vector<std::string> ports;
		AudioEngine::instance ()->get_physical_outputs (DataType::MIDI, ports);
		bool first = true;
		for (std::string const& port : ports) {
			if (port.find ("x-virtual-keyboard") != std::string::npos) {
				continue; // PowerDAW has no virtual keyboard
			}
			if (first) {
				menu->AddSeparatorItem ();
				first = false;
			}
			BMenuItem* i = new CallItem (PortName (port).c_str (), [=] {
				RunInApp ([=] {
					RoutePtr  route  = wr.lock ();
					InsertPtr insert = wi.lock ();
					if (route && insert && route->processor_by_id (insert->id ()) && !SideChainStep (route, insert, port)) {
						Warn ("The side chain couldn't be changed. Stop recording first.");
					}
				});
			});
			for (auto const& o : now.other) {
				i->SetMarked (i->IsMarked () || std::find (o.second.begin (), o.second.end (), port) != o.second.end ());
			}
			menu->AddItem (i);
		}
	}

	std::weak_ptr<PluginInsert> _insert;
	BMenuField*                 _field;
};

BView*
NewSideChainView (RoutePtr route, InsertPtr insert)
{
	return insert->sidechain_input_pins ().n_audio () > 0 || TakesMidi (insert) ? new SideChainView (route, insert) : NULL;
}
