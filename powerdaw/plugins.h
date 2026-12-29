/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: plugins on tracks and
 * busses. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <ListView.h>
#include <View.h>

#include <memory>
#include <string>
#include <vector>

namespace ARDOUR { class PluginInfo; class PluginInsert; class Processor; class Route; }

/* the synth that sounds without any setup */
static const char* const kReasonableSynth = "https://community.ardour.org/node/7596";

class BButton;
class BPopUpMenu;
class ProcessorListView;

/* looks for plugins; on the app thread */
void ScanPlugins ();
/* what that found, by name, without the hidden ones; for any thread */
std::vector<std::shared_ptr<ARDOUR::PluginInfo> > KnownPlugins (bool instruments_only);
std::string PluginTags (std::shared_ptr<ARDOUR::PluginInfo> const&);

/* a menu of the instruments, starting with "None"; the others have a "plugin", its unique_id */
BPopUpMenu* InstrumentMenu ();

/* In a mixer strip: the route's processors in signal order (plugins and the fader),
 * and a button that adds a plugin. Sync () follows the engine. */
class ProcessorBox : public BView
{
public:
	ProcessorBox (std::shared_ptr<ARDOUR::Route>);
	void AttachedToWindow () override;
	void MessageReceived (BMessage*) override;
	void Sync ();

private:
	std::weak_ptr<ARDOUR::Route> _route;
	ProcessorListView*           _list;
	BButton*                     _add;
};

/* The windows below run on their own threads, but are opened and closed on the app thread. */

/* the "Add plugin" window for a route */
void OpenAddPluginWindow (BWindow* parent, std::weak_ptr<ARDOUR::Route>);
/* a plugin's parameters: opens the window, or brings the open one to the front */
void OpenPluginWindow (std::weak_ptr<ARDOUR::Route>, std::weak_ptr<ARDOUR::PluginInsert>);
/* before the session goes */
void ClosePluginWindows ();
