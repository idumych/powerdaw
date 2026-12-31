/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: automation lanes, and
 * controls that record it. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Slider.h>
#include <View.h>

#include <memory>
#include <string>
#include <vector>

#include "ardour/types.h"
#include "temporal/timeline.h"

namespace ARDOUR { class AutomationControl; class Route; }

class BButton;
class BMenuField;
class BStringView;

/* on the app thread: a value set in one go (a button, a menu), which is one step to undo.
 * In Touch mode it's a touch of its own, so it's recorded. */
void SetAutomated (std::shared_ptr<ARDOUR::AutomationControl>, double value);
/* on the app thread: a click on Mute or Solo. The button is lit too when a VCA, or a solo
 * further along, does it, so what counts is the control's own state, not the button's. */
void ToggleOwn (std::shared_ptr<ARDOUR::AutomationControl>);

/* on the app thread, around the values that belong to one hold of a control: one step to undo */
void StartTouch (std::weak_ptr<ARDOUR::AutomationControl>);
void StopTouch (std::weak_ptr<ARDOUR::AutomationControl>, double const* value = NULL);
/* on the app thread, after a touch that the engine began and ended itself */
void EndPass (std::shared_ptr<ARDOUR::AutomationControl>);

/* A slider that tells the engine when the user takes hold of it and lets go, which is
 * what Touch mode records between, and one step to undo. The value itself goes the usual way. */
class TouchSlider : public BSlider
{
public:
	using BSlider::BSlider;
	~TouchSlider ();
	void SetControl (std::weak_ptr<ARDOUR::AutomationControl> c) { _control = c; }
	void MouseDown (BPoint) override;
	void MouseUp (BPoint) override;
	void KeyDown (const char*, int32) override;
	void KeyUp (const char*, int32) override;
	void MessageReceived (BMessage*) override;
	void DrawBar () override;
	void DrawThumb () override;
	BRect ThumbFrame () const override;
	/* what the bar is filled with in the modern look */
	void SetFill (rgb_color c) { _fill = c; }

private:
	void Touch ();
	void Release ();
	std::weak_ptr<ARDOUR::AutomationControl> _control;
	bool                                     _touching = false;
	rgb_color                                _fill     = { 91, 155, 255, 255 };
};

/* where the timeline shows a time: x in view coordinates */
struct TimeScale {
	double pixels_per_sample;
	float  scroll;
	float X (ARDOUR::samplepos_t s) const { return s * pixels_per_sample - scroll; }
	ARDOUR::samplepos_t Sample (float x) const { return std::max (0., (x + scroll) / pixels_per_sample); }
};

const float kLaneHeight = 60;

/* The automation of one parameter of a track or bus, under its row in the timeline.
 * Double-click adds a point, dragging moves it, Delete removes the selected one.
 * Only used on the editor window's thread. */
class AutomationLane
{
public:
	typedef std::vector<std::shared_ptr<AutomationLane> > Vector;

	/* shows the gain */
	AutomationLane (std::shared_ptr<ARDOUR::Route>);

	/* one for each parameter of the route that is automated */
	static Vector Automated (std::shared_ptr<ARDOUR::Route>);
	/* one more for these: an automated parameter they don't show, else the next one in the
	 * menu; NULL if they show all */
	static std::shared_ptr<AutomationLane> Another (std::shared_ptr<ARDOUR::Route>, Vector const& shown);

	void   Draw (BView*, BRect lane, BRect update, TimeScale const&);
	/* true if the click was the lane's: moves and the release go to it too */
	bool   MouseDown (BPoint, BRect lane, TimeScale const&, int32 clicks);
	void   MouseMoved (BPoint, BRect lane, TimeScale const&);
	void   MouseUp ();
	void   ClearSelection () { _selected = false; }
	/* deletes the selected point; false if there is none */
	bool   DeletePoint ();
	/* changes when the lane has to be drawn again */
	uint64 Signature () const;

	std::shared_ptr<ARDOUR::Route>             route () const { return _route.lock (); }
	std::shared_ptr<ARDOUR::AutomationControl> control ();
	std::string const&                         name () const { return _name; }
	void Show (std::weak_ptr<ARDOUR::AutomationControl>, std::string const& name);

private:
	struct Point {
		Temporal::timepos_t when;
		ARDOUR::samplepos_t at;
		double              value;
	};
	std::vector<Point> Points () const;
	float  Y (BRect lane, double value) const;
	double Value (BRect lane, float y) const;

	std::weak_ptr<ARDOUR::Route>             _route;
	std::weak_ptr<ARDOUR::AutomationControl> _control;
	std::string                              _name;
	bool                _selected = false;
	bool                _dragging = false;
	Point               _point; // the selected one, as it is in the list
	Point               _moved; // where the drag has it
	BPoint              _from;
	std::weak_ptr<ARDOUR::AutomationControl> _plugins; // the one chosen, while its plugin is off the track
	std::string         _plugins_name;
	ARDOUR::samplepos_t _least = 0, _most = 0; // between its neighbours
};

/* the lane's part of the header column: parameter, mode and value */
class LaneHeader : public BView
{
public:
	/* its + and - buttons send add and remove to the window */
	LaneHeader (std::shared_ptr<AutomationLane>, float width, BMessage* add, BMessage* remove);
	void AttachedToWindow () override;
	void Draw (BRect) override;
	void MessageReceived (BMessage*) override;
	void Sync ();

private:
	std::shared_ptr<AutomationLane> _lane;
	BMenuField*                     _parameter;
	BMenuField*                     _mode;
	BButton*                        _add;
	BButton*                        _remove;
	BStringView*                    _value;
};
