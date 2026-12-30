/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the side chain inputs of
 * plugins, which listen to another track. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ARDOUR { class PluginInsert; class Processor; class Route; }

class BView;

/* What a plugin's side chain input gets. From a track it is a send in front of that
 * track's fader, which exists for this only; MIDI for a plugin with a MIDI input on a
 * track without MIDI, from a send at the top of a MIDI track. */
struct SideChainInput {
	std::vector<std::weak_ptr<ARDOUR::Route> >                   from;
	std::vector<std::pair<uint32_t, std::vector<std::string> > > other; // a port, and what else is connected to it
};

SideChainInput SideChainOf (std::shared_ptr<ARDOUR::PluginInsert>);
/* on the app thread; false if it isn't possible, as while recording */
bool SetSideChain (std::shared_ptr<ARDOUR::PluginInsert>, SideChainInput const&);
/* one step to undo; from: NULL for none. False if it isn't possible */
bool SideChainStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>, std::shared_ptr<ARDOUR::Route> from);

/* the tracks and buses that can feed the plugin without a loop: MIDI tracks if it takes MIDI */
std::vector<std::shared_ptr<ARDOUR::Route> > SideChainSources (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);

/* if this is the send of a side chain: the plugin it feeds and its track, else NULLs */
std::pair<std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert> > SideChainTarget (std::shared_ptr<ARDOUR::Processor>);

/* the menu in a plugin's window, which updates itself; NULL if the plugin has no side chain */
BView* NewSideChainView (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);
