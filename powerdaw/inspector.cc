/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the modern look's settings of one track.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "look.h"
#include "windows.h"

using namespace ARDOUR;

InspectorView::InspectorView (ARDOUR::Session* session)
	: BView ("inspector", B_WILL_DRAW)
	, _session (session)
{
	SetViewColor (look::kPanel);
	SetExplicitMinSize (BSize (250, B_SIZE_UNSET));
	SetExplicitMaxSize (BSize (250, B_SIZE_UNLIMITED));
}

void
InspectorView::Select (std::shared_ptr<Route>)
{
}
