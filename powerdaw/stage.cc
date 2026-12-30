/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the modern look's stage.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "look.h"
#include "windows.h"

using namespace ARDOUR;

StageView::StageView (ARDOUR::Session* session)
	: BView ("stage", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
	, _session (session)
{
	SetViewColor (B_TRANSPARENT_COLOR);
	SetExplicitMinSize (BSize (300, 200));
}

void
StageView::Select (std::shared_ptr<Route>)
{
}

void
StageView::Draw (BRect update)
{
	SetHighColor (look::kStage);
	FillRect (update);
}
