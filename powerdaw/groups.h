/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: track groups, whose tracks
 * share faders and buttons. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <memory>

namespace ARDOUR { class Route; }

namespace PBD { class ID; }

class BView;

/* the mixer strip's Group and VCA menus; updates itself */
BView* NewGroupsView (std::shared_ptr<ARDOUR::Route>);

/* Track ▸ Groups… */
void ShowGroups ();

/* on any thread, one step to undo: a new group, with this track in it unless that is 0 */
void AddGroup (PBD::ID const& route);
/* puts a track in a group, taking it out of the one it's in; no group: 0 */
void PutIn (PBD::ID const& route, PBD::ID const& group);
