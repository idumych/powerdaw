/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: where tracks and buses
 * get their signal from and send it to; adding buses, renaming and removing.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <MenuItem.h>
#include <Point.h>

#include <functional>
#include <memory>
#include <string>

namespace ARDOUR { class Session; class Route; class Stripable; }

class BStringView;
class BView;

/* a menu (BMenu or BPopUpMenu) filled each time it opens */
template <class Base>
class FilledMenu : public Base
{
public:
	FilledMenu (const char* name, std::function<void (BMenu*)> fill) : Base (name), _fill (fill) {}

protected:
	bool AddDynamicItem (BMenu::add_state state) override
	{
		if (state == BMenu::B_INITIAL_ADD) {
			while (BMenuItem* item = this->RemoveItem ((int32)0)) {
				delete item;
			}
			_fill (this);
		}
		return false;
	}

private:
	std::function<void (BMenu*)> _fill;
};

/* a menu item that calls f, on the window's or the menu's thread */
class CallItem : public BMenuItem
{
public:
	CallItem (const char* label, std::function<void ()> f) : BMenuItem (label, NULL), _f (f) {}

protected:
	status_t Invoke (BMessage*) override
	{
		if (IsEnabled ()) { // a pop-up menu invokes disabled items too
			_f ();
		}
		return B_OK;
	}

private:
	std::function<void ()> _f;
};

/* Windows that hold on to a route or the session: CloseRoutingWindows () finds them. */
class SessionWindow
{
public:
	virtual ~SessionWindow () {}
};

/* the mixer strip's Input and Output menus and its Sends… button; updates itself */
BView* NewRoutingView (std::shared_ptr<ARDOUR::Route>);

/* On the app thread. Puts r in front of before (last without one) in the session window and
 * the mixer; undoable. */
void MoveRoute (ARDOUR::Session*, std::shared_ptr<ARDOUR::Route> r, std::shared_ptr<ARDOUR::Route> before);
/* a new track or bus after r with the same settings, plugins and regions */
void DuplicateRoute (std::shared_ptr<ARDOUR::Route> r);

/* a strip's or track header's name: follows renames, secondary click opens RouteMenu */
BStringView* NewRouteName (std::shared_ptr<ARDOUR::Route>);

/* call from MouseDown: the Rename…/Remove menu on a secondary click */
void RouteMenu (BView*, BPoint where, std::shared_ptr<ARDOUR::Route>);

/* Track ▸ Add bus…, Rename ▸ and Remove ▸ */
void AddRoutingItems (BMenu* track_menu, ARDOUR::Session*);

/* a window that asks for a new name; title: "Rename track" */
void AskForName (std::shared_ptr<ARDOUR::Stripable>, const char* title);

/* on the app thread: removes a track or bus, also while playing */
void RemoveRoute (ARDOUR::Session&, std::weak_ptr<ARDOUR::Route>);

/* whether a signal from one to the other would come back to where it started */
bool MakesLoop (std::shared_ptr<ARDOUR::Route> from, std::shared_ptr<ARDOUR::Route> to);

/* on the app thread: 0 is left, 1 is right */
void PanRoute (std::shared_ptr<ARDOUR::Route>, double azimuth);

/* closes this file's windows and lets go of removed tracks, before the session goes */
void CloseRoutingWindows ();
/* just the windows, when the session stays open */
void CloseSessionWindows ();
