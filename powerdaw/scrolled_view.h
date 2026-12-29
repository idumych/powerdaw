/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: scrolls a view that has a
 * layout. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <ScrollBar.h>
#include <View.h>

#include <algorithm>

const float kLeastHeight = 120;

/* Scrolls one view that has its own layout: as wide as this one, as high as it wants. */
class ScrolledView : public BView
{
public:
	ScrolledView (BView* child)
		: BView ("scrolled", B_FRAME_EVENTS), _child (child)
	{
		SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		AddChild (child);
	}

	void AttachedToWindow () override { Fit (); }
	void FrameResized (float, float) override { Fit (); }

	BSize MinSize () override
	{
		BSize s = _child->MinSize ();
		return BSize (s.width, std::min (s.height, kLeastHeight));
	}
	BSize MaxSize () override { return BSize (B_SIZE_UNLIMITED, B_SIZE_UNLIMITED); }

private:
	void Fit ()
	{
		float want = _child->MinSize ().height;
		float have = Bounds ().Height ();
		_child->MoveTo (0, 0);
		_child->ResizeTo (Bounds ().Width (), std::max (want, have));
		BScrollBar* bar = ScrollBar (B_VERTICAL);
		if (bar) {
			bar->SetRange (0, std::max (0.f, want - have));
			bar->SetProportion (want > 0 ? std::min (1.f, have / want) : 1);
			bar->SetSteps (20, have);
		}
	}

	BView* _child;
};
