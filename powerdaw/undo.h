/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: undo for plugins, sends,
 * faders, pan, mute and solo. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pbd/id.h"

namespace ARDOUR { class AutomationControl; class InternalSend; class PluginInsert; class Processor; class Route; class Send; class Session; class Stripable; class Track; class Variant; }

/* the ones a strip lists, in signal order */
std::vector<std::shared_ptr<ARDOUR::Processor> > VisibleProcessors (std::shared_ptr<ARDOUR::Route>);

/* All on the app thread. Each makes one step in the session's undo history, between the
 * region edits. The steps last until the session is closed: they aren't saved with it. */

/* A step that calls undo and redo, which must not make steps themselves. It goes when one of
 * its owners is removed. */
void AddStep (std::vector<std::shared_ptr<ARDOUR::Stripable> > const& owners, std::string const& name,
              std::function<void()> undo, std::function<void()> redo);

/* Route::add_processor and remove_processor, and their results */
int AddPluginStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);
int RemovePluginStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::PluginInsert>);

/* what goes in front of before, or last without one; false if it doesn't fit there */
bool MoveProcessorStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::Processor> what,
                        std::shared_ptr<ARDOUR::Processor> before);

/* a send behind the fader; the one there is if the bus has one already, NULL if it can't be added */
std::shared_ptr<ARDOUR::Send> AddSendStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::Route> bus, double gain);
int RemoveSendStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::InternalSend>);
void BypassStep (std::shared_ptr<ARDOUR::Processor>, bool bypass);

/* false if the preset could not be loaded */
bool LoadPresetStep (std::shared_ptr<ARDOUR::PluginInsert>, std::string const& uri);

/* a file or a text of a plugin */
void SetPropertyStep (std::shared_ptr<ARDOUR::PluginInsert>, uint32_t key, ARDOUR::Variant const&);

/* The menu items. While recording the engine refuses: the take isn't in the history yet. */
void UndoOrRedo (ARDOUR::Session*, bool redo);

/* Runs `change`, which makes the track use another of its playlists (its takes) */
void PlaylistStep (std::shared_ptr<ARDOUR::Track>, std::string const& name, std::function<void ()> change);

class Untouched;

/* A control's value from before a change to after it: a whole drag of a slider, a click.
 * With it those of the other tracks in its group, if that shares the control.
 * Call before the change, then Done after it. */
class ControlStep
{
public:
	ControlStep (std::shared_ptr<ARDOUR::AutomationControl>);
	/* value: what it was set to, for controls that the engine sets a little later.
	 * False if nothing changed, so there's no step */
	bool Done (double const* value = NULL);

private:
	struct Setting {
		std::weak_ptr<ARDOUR::Stripable> owner;
		PBD::ID                          id;
		double                           value;
		double                           width; // of the panner, which moves with the position
	};
	std::vector<Setting>       _before; // the control's own first
	std::shared_ptr<Untouched>               _untouched; // of its plugin
};
