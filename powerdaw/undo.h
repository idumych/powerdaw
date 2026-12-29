/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: undo for plugins, faders,
 * pan, mute and solo. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <functional>
#include <memory>
#include <string>

namespace ARDOUR { class AutomationControl; class PluginInsert; class Processor; class Route; class Track; class Variant; }

/* All on the app thread. Each makes one step in the session's undo history, between the
 * region edits. The steps last until the session is closed: they aren't saved with it. */

/* Route::add_processor and remove_processor, and their results */
int AddPluginStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);
int RemovePluginStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);

/* what goes in front of before, or last without one; false if it doesn't fit there */
bool MoveProcessorStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::Processor> what,
                        std::shared_ptr<ARDOUR::Processor> before);

void BypassStep (std::shared_ptr<ARDOUR::Processor>, bool bypass);

/* false if the preset could not be loaded */
bool LoadPresetStep (std::shared_ptr<ARDOUR::PluginInsert>, std::string const& uri);

/* a file or a text of a plugin */
void SetPropertyStep (std::shared_ptr<ARDOUR::PluginInsert>, uint32_t key, ARDOUR::Variant const&);

/* Runs `change`, which makes the track use another of its playlists (its takes) */
void PlaylistStep (std::shared_ptr<ARDOUR::Track>, std::string const& name, std::function<void ()> change);

class Untouched;

/* A control's value from before a change to after it: a whole drag of a slider, a click.
 * Call before the change, then Done after it. */
class ControlStep
{
public:
	ControlStep (std::shared_ptr<ARDOUR::AutomationControl>);
	/* value: what it was set to, for controls that the engine sets a little later */
	void Done (double const* value = NULL);

private:
	std::weak_ptr<ARDOUR::AutomationControl> _control;
	std::weak_ptr<ARDOUR::Route>             _route;
	double                                   _value;
	double                                   _width; // of the panner, which moves with the position
	std::shared_ptr<Untouched>               _untouched; // of its plugin
};
