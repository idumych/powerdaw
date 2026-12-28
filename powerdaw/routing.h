/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: where tracks and buses
 * get their signal from and send it to; adding buses, renaming and removing.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Point.h>

#include <memory>

namespace ARDOUR { class Session; class Route; }

class BMenu;
class BStringView;
class BView;

/* the mixer strip's Input and Output menus and its Sends… button; updates itself */
BView* NewRoutingView (std::shared_ptr<ARDOUR::Route>);

/* a strip's or track header's name: follows renames, secondary click opens RouteMenu */
BStringView* NewRouteName (std::shared_ptr<ARDOUR::Route>);

/* call from MouseDown: the Rename…/Remove menu on a secondary click */
void RouteMenu (BView*, BPoint where, std::shared_ptr<ARDOUR::Route>);

/* Track ▸ Add bus…, Rename ▸ and Remove ▸ */
void AddRoutingItems (BMenu* track_menu, ARDOUR::Session*);

/* on the app thread: 0 is left, 1 is right */
void PanRoute (std::shared_ptr<ARDOUR::Route>, double azimuth);

/* closes this file's windows, before the session goes */
void CloseRoutingWindows ();
