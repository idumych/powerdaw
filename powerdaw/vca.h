/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: VCA faders, which move the
 * level, mute and solo of the tracks and buses assigned to them.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <functional>
#include <memory>
#include <string>

namespace ARDOUR { class Route; class Session; class VCA; }

class BMenu;
class BView;

/* the mixer's strips for them, one for each; updates itself */
BView* NewVcaStrips (ARDOUR::Session*);

/* the choices for a track or bus, and what the menu shows: a name, "None" or "Several" */
void FillVcaMenu (BMenu*, std::weak_ptr<ARDOUR::Route>);
std::string VcaLabel (std::shared_ptr<ARDOUR::Route>);

/* Track ▸ Add VCA fader */
void AddVca ();

/* on the app thread, one step to undo each */
void AssignVcaStep (std::shared_ptr<ARDOUR::Route>, std::shared_ptr<ARDOUR::VCA>, bool on);
void AddVcaStep (ARDOUR::Session*);
void RemoveVcaStep (std::shared_ptr<ARDOUR::VCA>);

/* the track follows the same VCAs after the change as before, at the same level */
void KeepVcas (std::shared_ptr<ARDOUR::Route>, std::function<void ()> change);

/* when no window has one any more, before the session goes */
void LetGoOfVcas ();
