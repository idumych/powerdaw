/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: see look.h.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "look.h"

#include <ControlLook.h>
#include <InterfaceDefs.h>
#include <ListView.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <GroupView.h>
#include <MenuItem.h>
#include <ScrollView.h>
#include <ScrollBar.h>
#include <Slider.h>
#include <String.h>
#include <TextView.h>
#include <Window.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "ardour/route.h"
#include "ardour/track.h"

namespace look {

static std::atomic<bool> modern (false);

bool Modern () { return modern; }
void SetModern (bool on) { modern = on; }

/* PowerMix's */
const rgb_color kGround     = { 11, 13, 17, 255 };
const rgb_color kPanel      = { 16, 19, 26, 255 };
const rgb_color kRaised     = { 24, 28, 36, 255 };
const rgb_color kCard       = { 21, 25, 34, 255 };
const rgb_color kBorder     = { 42, 48, 64, 255 };
const rgb_color kLine       = { 29, 36, 51, 255 };
const rgb_color kText       = { 230, 233, 239, 255 };
const rgb_color kSoft       = { 195, 201, 212, 255 };
const rgb_color kMuted      = { 138, 147, 163, 255 };
const rgb_color kAccent     = { 91, 155, 255, 255 };
const rgb_color kAccentDim  = { 23, 36, 66, 255 };
const rgb_color kAccentLine = { 47, 79, 143, 255 };
const rgb_color kAccentText = { 169, 198, 255, 255 };
const rgb_color kWarn       = { 255, 200, 87, 255 };
const rgb_color kWarnDim    = { 58, 42, 18, 255 };
const rgb_color kRecord     = { 226, 68, 68, 255 };
const rgb_color kStage      = { 11, 15, 26, 255 };

rgb_color Panel () { return modern ? kPanel : ui_color (B_PANEL_BACKGROUND_COLOR); }
rgb_color PanelText () { return modern ? kText : ui_color (B_PANEL_TEXT_COLOR); }
rgb_color Document () { return modern ? kGround : ui_color (B_DOCUMENT_BACKGROUND_COLOR); }
rgb_color DocumentText () { return modern ? kText : ui_color (B_DOCUMENT_TEXT_COLOR); }
rgb_color Selected () { return modern ? kAccent : ui_color (B_KEYBOARD_NAVIGATION_COLOR); }
rgb_color Ruler () { return modern ? kAccentDim : ui_color (B_PANEL_BACKGROUND_COLOR); }
rgb_color RulerText () { return modern ? kAccentText : ui_color (B_PANEL_TEXT_COLOR); }
rgb_color Line () { return modern ? kLine : tint_color (ui_color (B_PANEL_BACKGROUND_COLOR), B_DARKEN_2_TINT); }

rgb_color
RouteColor (ARDOUR::Route const& r)
{
	if (r.is_master ()) {
		return kText;
	}
	ARDOUR::Track const* t = dynamic_cast<ARDOUR::Track const*> (&r);
	if (!t) {
		return kAccent;
	}
	return t->data_type () == ARDOUR::DataType::MIDI ? (rgb_color) { 61, 220, 151, 255 } : (rgb_color) { 255, 122, 107, 255 };
}

rgb_color
Mix (rgb_color a, rgb_color b, float t)
{
	return mix_color (a, b, (uint8)lrintf (std::max (0.f, std::min (1.f, t)) * 255));
}

void
FillRound (BView* v, BRect r, float radius, rgb_color c)
{
	v->SetHighColor (c);
	v->FillRoundRect (r, radius, radius);
}

void
StrokeRound (BView* v, BRect r, float radius, rgb_color c)
{
	v->SetHighColor (c);
	v->StrokeRoundRect (r, radius, radius);
}

void
Dress (BView* v)
{
	/* PowerMix has the system's menu bar too: it's the same in every window. A menu field
	 * draws its text in the system's colours: it stays light to be read. */
	if (!modern || dynamic_cast<BScrollBar*> (v) || dynamic_cast<BMenuField*> (v) || (dynamic_cast<BMenuBar*> (v) && v->Window () && v->Window ()->KeyMenuBar () == v)) {
		return;
	}
	const bool field = dynamic_cast<BListView*> (v) || dynamic_cast<BTextView*> (v);
	if (v->ViewColor () != B_TRANSPARENT_COLOR) {
		v->SetViewColor (field ? kRaised : kPanel);
	}
	v->SetLowColor (field ? kRaised : kPanel);
	v->SetHighColor (kText);
	/* a slider draws in a bitmap whose view took the system's colours when it was attached */
	BSlider* slider = dynamic_cast<BSlider*> (v);
	if (slider && slider->OffscreenView () && slider->OffscreenView ()->LockLooper ()) {
		slider->OffscreenView ()->SetLowColor (kPanel);
		slider->OffscreenView ()->UnlockLooper ();
	}
	for (BView* child = v->ChildAt (0); child; child = child->NextSibling ()) {
		Dress (child);
	}
	v->Invalidate ();
}

/* ---- menu fields, menu bars, scroll bars ----------------------------------------------- */

static void
DrawChevron (BView* v, BPoint c, rgb_color ink, bool down = true, bool horizontal = false)
{
	v->SetHighColor (ink);
	v->SetPenSize (1.5);
	if (horizontal) { // pointing left or right
		const float d = down ? 2 : -2;
		v->StrokeLine (BPoint (c.x - d, c.y - 4), BPoint (c.x + d, c.y));
		v->StrokeLine (BPoint (c.x + d, c.y), BPoint (c.x - d, c.y + 4));
	} else {
		const float d = down ? 2 : -2;
		v->StrokeLine (BPoint (c.x - 4, c.y - d), BPoint (c.x, c.y + d));
		v->StrokeLine (BPoint (c.x, c.y + d), BPoint (c.x + 4, c.y - d));
	}
	v->SetPenSize (1);
}

static float
Baseline (BView* v, BRect r)
{
	font_height fh;
	v->GetFontHeight (&fh);
	return floorf ((r.top + r.bottom + fh.ascent - fh.descent) / 2);
}

void
MenuField::DrawAfterChildren (BRect)
{
	if (!modern) {
		return;
	}
	const BRect f = MenuBar ()->Frame ();
	const bool  on = IsEnabled ();
	PushState ();
	SetDrawingMode (B_OP_ALPHA);
	/* Dress () leaves a menu field the system's colours: take the parent's */
	const rgb_color back = Parent () && Parent ()->ViewColor () != B_TRANSPARENT_COLOR ? Parent ()->ViewColor () : kPanel;
	SetHighColor (back);
	FillRect (Bounds ());
	if (Label () && *Label ()) {
		SetHighColor (on ? kSoft : kMuted);
		DrawString (Label (), BPoint (Bounds ().left + 1, Baseline (this, f)));
	}
	BRect box (f);
	box.InsetBy (0.5, 0.5);
	FillRound (this, box, 6, on ? kRaised : kPanel);
	StrokeRound (this, box, 6, IsFocus () || MenuBar ()->IsFocus () ? kAccentText : kBorder);
	BString text (MenuItem () ? MenuItem ()->Label () : "");
	TruncateString (&text, B_TRUNCATE_END, std::max (0.f, box.Width () - 30));
	SetHighColor (on ? kText : kMuted);
	DrawString (text, BPoint (box.left + 9, Baseline (this, box)));
	DrawChevron (this, BPoint (box.right - 12, (box.top + box.bottom) / 2), kMuted);
	PopState ();
}

/* BMenuItem::IsSelected () is protected: a member pointer taken through a subclass reaches it */
struct ItemAccess : BMenuItem {
	static bool Selected (BMenuItem* i) { return (i->*(&ItemAccess::IsSelected)) (); }
};

void
MenuBar::Draw (BRect update)
{
	if (!modern) {
		BMenuBar::Draw (update);
		return;
	}
	BRect b = Bounds ();
	SetHighColor (kPanel);
	FillRect (b);
	SetHighColor (kLine);
	StrokeLine (b.LeftBottom (), b.RightBottom ());
	SetDrawingMode (B_OP_ALPHA);
	for (int32 i = 0; BMenuItem* item = ItemAt (i); ++i) {
		BRect      r   = item->Frame ();
		const bool sel = ItemAccess::Selected (item);
		if (sel) {
			FillRound (this, r.InsetByCopy (1, 2), 4, kRaised);
		}
		SetHighColor (!item->IsEnabled () ? kMuted : sel ? kText : kSoft);
		DrawString (item->Label (), BPoint (floorf ((r.left + r.right - StringWidth (item->Label ())) / 2), Baseline (this, r)));
	}
	SetDrawingMode (B_OP_COPY);
}

void
ScrollBar::Draw (BRect update)
{
	if (!modern) {
		BScrollBar::Draw (update);
		return;
	}
	const bool vertical = Orientation () == B_VERTICAL;
	BRect      b        = Bounds ();
	SetHighColor (kPanel);
	FillRect (b);
	SetHighColor (kLine);
	vertical ? StrokeLine (b.LeftTop (), b.LeftBottom ()) : StrokeLine (b.LeftTop (), b.RightTop ());

	/* BScrollBar::_UpdateThumbFrame ()'s arithmetic */
	scroll_bar_info info;
	get_scroll_bar_info (&info);
	float min, max, prop, small, large;
	GetRange (&min, &max);
	prop = Proportion ();
	GetSteps (&small, &large);
	BRect in = b.InsetByCopy (1, 1);
	float size   = vertical ? in.Height () : in.Width ();
	float button = (vertical ? in.Width () : in.Height ()) + 1;
	size -= button * (info.double_arrows ? 4 : 2) + 1;

	SetDrawingMode (B_OP_ALPHA);
	const bool scrolls = min < max && prop >= 0 && prop < 1;
	const rgb_color arrow = scrolls ? kMuted : kBorder;
	auto arrow_at = [&] (float at, bool forward) {
		BPoint c = vertical ? BPoint ((b.left + b.right) / 2 + 0.5, at) : BPoint (at, (b.top + b.bottom) / 2 + 0.5);
		DrawChevron (this, c, arrow, forward, !vertical);
	};
	const float start = vertical ? in.top : in.left, end = vertical ? in.bottom : in.right;
	arrow_at (start + button / 2, false);
	arrow_at (end - button / 2, true);
	if (info.double_arrows) {
		arrow_at (start + button * 1.5, true);
		arrow_at (end - button * 1.5, false);
	}
	if (scrolls) {
		float p = prop == 0 ? std::min (1.f, large / (2 * (max - min))) : prop;
		float thumb = info.proportional ? std::max ((float)info.min_knob_size, size * p) : info.min_knob_size;
		thumb = floorf (thumb + 0.5) - 1;
		float offset = floorf ((Value () - min) / (max - min) * (size - thumb - 1)) + button * (info.double_arrows ? 2 : 1) + 1;
		BRect t (in);
		if (vertical) {
			t.top += offset;
			t.bottom = t.top + thumb;
			t.InsetBy (3, 1);
		} else {
			t.left += offset;
			t.right = t.left + thumb;
			t.InsetBy (1, 3);
		}
		FillRound (this, t, 3, kBorder);
	}
	SetDrawingMode (B_OP_COPY);
}

BView*
ScrollArea (const char* name, BView* target, orientation o, BScrollBar** bar, border_style border)
{
	const bool h = o == B_HORIZONTAL;
	if (!modern) {
		BScrollView* scroll = new BScrollView (name, target, 0, h, !h, border);
		*bar                = scroll->ScrollBar (o);
		return scroll;
	}
	BGroupView* group = new BGroupView (h ? B_VERTICAL : B_HORIZONTAL, 0);
	BScrollView* scroll = new BScrollView (name, target, 0, false, false, B_NO_BORDER);
	scroll->SetExplicitMinSize (h ? BSize (50, B_SIZE_UNSET) : BSize (B_SIZE_UNSET, 30)); // it scrolls: no need to fit the content
	group->AddChild (scroll);
	group->AddChild (*bar = new ScrollBar ("bar", target, 0, 0, o));
	return group;
}

/* ---- sliders ------------------------------------------------------------------------ */

void
DrawBar (BSlider* s, rgb_color fill)
{
	BView* v = s->OffscreenView ();
	BRect  r = s->BarFrame ();
	v->PushState ();
	v->FillRect (r, B_SOLID_LOW); // BSlider::Draw () leaves the bar's frame to DrawBar ()
	v->SetDrawingMode (B_OP_ALPHA);
	if (s->Orientation () == B_VERTICAL) {
		r.InsetBy (std::max (0.f, floorf ((r.Width () - 4) / 2)), 0);
	} else {
		r.InsetBy (0, std::max (0.f, floorf ((r.Height () - 4) / 2)));
	}
	FillRound (v, r, 2, kBorder);
	BRect full (r);
	if (s->Orientation () == B_VERTICAL) {
		full.top = r.bottom - s->Position () * r.Height ();
	} else {
		full.right = r.left + s->Position () * r.Width ();
	}
	FillRound (v, full, 2, s->IsEnabled () ? fill : kMuted);
	v->PopState ();
}

/* the round thumb's centre: on the bar, where a triangle's is beside it */
static BPoint
ThumbCentre (BSlider* s)
{
	BRect  t = s->BSlider::ThumbFrame ();
	BRect  b = s->BarFrame ();
	BPoint c ((t.left + t.right) / 2, (t.top + t.bottom) / 2);
	(s->Orientation () == B_VERTICAL ? c.x : c.y) = s->Orientation () == B_VERTICAL ? (b.left + b.right) / 2 : (b.top + b.bottom) / 2;
	return c;
}

BRect
ThumbFrame (BSlider* s)
{
	const BPoint c = ThumbCentre (s);
	return BRect (c.x - 8, c.y - 8, c.x + 8, c.y + 8);
}

void
DrawThumb (BSlider* s)
{
	BView* v = s->OffscreenView ();
	BPoint c = ThumbCentre (s);
	v->PushState ();
	v->SetDrawingMode (B_OP_ALPHA);
	v->SetHighColor (s->IsEnabled () ? kText : kMuted);
	v->FillEllipse (c, 6, 6);
	if (s->IsFocus () && s->Window ()->IsActive ()) {
		v->SetHighColor (kAccent);
		v->SetPenSize (2);
		v->StrokeEllipse (c, 6, 6);
	}
	v->PopState ();
}

/* ---- buttons ------------------------------------------------------------------------ */

static void
DrawIcon (BView* v, Button::Icon icon, BPoint c, rgb_color ink)
{
	auto at = [c] (float x, float y) { return BPoint (c.x + x, c.y + y); };
	v->SetHighColor (ink);
	v->SetPenSize (1.7);
	switch (icon) {
		case Button::Start:
			v->FillRect (BRect (at (-6, -5), at (-4, 5)));
			v->FillTriangle (at (5, -5), at (-3, 0), at (5, 5));
			break;
		case Button::Play:
			v->FillTriangle (at (-4, -6), at (-4, 6), at (6, 0));
			break;
		case Button::Stop:
			v->FillRect (BRect (at (-4.5, -4.5), at (4.5, 4.5)));
			break;
		case Button::Dot:
			v->FillEllipse (c, 5, 5);
			break;
		case Button::Plus:
			v->StrokeLine (at (0, -5), at (0, 5));
			// fall through
		case Button::Minus:
			v->StrokeLine (at (-5, 0), at (5, 0));
			break;
		case Button::NoIcon:
			break;
	}
	v->SetPenSize (1);
}

void
Button::Draw (BRect update)
{
	if (!modern) {
		BButton::Draw (update);
		return;
	}
	const bool on   = Value () == B_CONTROL_ON;
	const bool dark = _icon == NoIcon || _kind != Primary;
	rgb_color  back = Parent () && Parent ()->ViewColor () != B_TRANSPARENT_COLOR ? Parent ()->ViewColor () : kPanel;
	rgb_color  fill = on ? kAccentDim : kRaised, line = on ? kAccentLine : kBorder, ink = on ? kAccentText : kSoft;
	switch (_kind) {
		case Primary:
			fill = line = on ? kAccentText : kAccent;
			ink         = kGround;
			break;
		case Record:
			fill = on ? kRecord : kRaised;
			line = on ? kRecord : kBorder;
			ink  = on ? make_color (255, 255, 255) : make_color (255, 122, 107);
			break;
		case Mute:
			if (on) {
				fill = kWarnDim;
				line = Mix (kWarnDim, kWarn, 0.4);
				ink  = kWarn;
			}
			break;
		case Segment:
			fill = line = on ? make_color (38, 44, 57) : back;
			ink         = on ? kText : kMuted;
			break;
		case Plain:
			break;
	}
	if (!IsEnabled ()) {
		ink = Mix (ink, fill, dark ? 0.6 : 0.4);
	}

	PushState ();
	SetHighColor (back);
	FillRect (update);
	SetDrawingMode (B_OP_ALPHA);
	BRect       b = Bounds ();
	const float r = _kind == Primary ? std::min (b.Width (), b.Height ()) / 2 : 6;
	FillRound (this, b, r, fill);
	StrokeRound (this, b, r, IsFocus () && Window ()->IsActive () ? kAccentText : line);
	if (_icon != NoIcon) {
		DrawIcon (this, _icon, BPoint (floorf (b.Width () / 2), floorf (b.Height () / 2)), ink);
	} else if (Label ()) {
		BString text (Label ());
		TruncateString (&text, B_TRUNCATE_END, b.Width () - 4);
		font_height fh;
		GetFontHeight (&fh);
		SetDrawingMode (B_OP_OVER);
		SetHighColor (ink);
		DrawString (text, BPoint (floorf ((b.Width () - StringWidth (text)) / 2), floorf ((b.Height () + fh.ascent - fh.descent) / 2)));
	}
	PopState ();
}

} // namespace look
