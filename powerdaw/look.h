/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: View ▸ Modern look, after
 * PowerMix's. The views are the same in both looks; they ask here for their colours, and
 * the controls below draw themselves. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Button.h>
#include <MenuBar.h>
#include <MenuField.h>
#include <ScrollBar.h>
#include <GraphicsDefs.h>
#include <Rect.h>

#include <memory>

namespace ARDOUR { class Route; }

class BSlider;
class BView;

namespace look {

/* Only changes while the session has no window open: App::SetModernLook () */
bool Modern ();
void SetModern (bool);

/* each look keeps its own: the modern editor window is taller at least */
inline const char* EditorFrameSetting () { return Modern () ? "modern_editor_frame" : "editor_frame"; }

/* the modern look's own */
extern const rgb_color kGround;     // behind everything
extern const rgb_color kPanel;      // toolbar, headers, strips
extern const rgb_color kRaised;     // buttons, fields
extern const rgb_color kCard;       // regions
extern const rgb_color kBorder;     // of what is raised
extern const rgb_color kLine;       // separators
extern const rgb_color kText;
extern const rgb_color kSoft;       // secondary text
extern const rgb_color kMuted;      // labels
extern const rgb_color kAccent;     // blue
extern const rgb_color kAccentDim;  // behind what is selected or on
extern const rgb_color kAccentLine; // around it
extern const rgb_color kAccentText;
extern const rgb_color kWarn;       // yellow: mute, automation
extern const rgb_color kWarnDim;
extern const rgb_color kRecord;     // red
extern const rgb_color kStage;      // behind the 3D view

/* in both looks: the system's colours in the classic one */
rgb_color Panel ();
rgb_color PanelText ();
rgb_color Document ();     // behind the timeline's rows
rgb_color DocumentText ();
rgb_color Line ();         // between rows, headers and strips
rgb_color Selected ();     // what is selected, where a drag goes
rgb_color Ruler ();        // behind the timeline's rulers
rgb_color RulerText ();

/* audio tracks red, MIDI tracks green, buses blue, the master white */
rgb_color RouteColor (ARDOUR::Route const&);
rgb_color Mix (rgb_color a, rgb_color b, float t);

void FillRound (BView*, BRect, float radius, rgb_color);
void StrokeRound (BView*, BRect, float radius, rgb_color);

/* Gives a view and those in it the modern look's colours; does nothing in the classic one.
 * Call it once they have been added to each other, again for views added later. */
void Dress (BView*);

/* a slider's bar and thumb, from its DrawBar () and DrawThumb () */
void DrawBar (BSlider*, rgb_color fill);
void DrawThumb (BSlider*);
/* the round thumb's, for the slider's ThumbFrame (): BSlider redraws that much as it moves */
BRect ThumbFrame (BSlider*);

/* A BButton that draws itself in the modern look. */
class Button : public BButton
{
public:
	enum Kind {
		Plain,
		Primary, // Play
		Record,
		Mute,
		Segment, // one of a row
	};
	enum Icon { NoIcon, Start, Play, Stop, Dot, Plus, Minus };
	Button (const char* name, const char* label, BMessage* msg, Kind kind = Plain, Icon icon = NoIcon)
		: BButton (name, label, msg), _kind (kind), _icon (icon) {}

	/* in the modern look the icon replaces the label, which stays for the tool tip */
	void Draw (BRect) override;

private:
	Kind _kind;
	Icon _icon;
};

/* Haiku draws these in the system's colours, whatever the view's are: in the modern look they
 * draw themselves, and behave as before. */

/* paints the field over its own menu bar, which draws its text in the system's colour */
class MenuField : public BMenuField
{
public:
	MenuField (const char* name, const char* label, BMenu* menu) : BMenuField (name, label, menu)
	{
		if (Modern ()) {
			SetFlags (Flags () | B_DRAW_ON_CHILDREN);
		}
	}
	void DrawAfterChildren (BRect) override;
};

/* a window's menu bar */
class MenuBar : public BMenuBar
{
public:
	using BMenuBar::BMenuBar;
	void Draw (BRect) override;
};

/* the thumb where BScrollBar has it, so clicks land where they did */
class ScrollBar : public BScrollBar
{
public:
	using BScrollBar::BScrollBar;
	void Draw (BRect) override;
};

/* A BScrollView with one bar, or in the modern look a borderless one beside a ScrollBar; the bar
 * is returned in *bar. */
BView* ScrollArea (const char* name, BView* target, orientation, BScrollBar** bar, border_style border);

} // namespace look
