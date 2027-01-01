/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <String.h>
#include <Window.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "routing.h"

namespace ARDOUR { class Session; class Route; class Track; }

class BBitmap;
class BButton;
class BListView;
class BMenu;
class BMenuField;
class BMenuItem;
class BMessageRunner;
class BStringView;
class BTextControl;
class BGroupLayout;
class BScrollBar;
class ControlStep;
class TimelineView;
class AutomationLane;
class LaneHeader;
class TrackHeader;
class MixerStrip;
class StageView;
class InspectorView;
class TouchSlider;
class ProcessorBox;

typedef std::vector<std::shared_ptr<ARDOUR::Route> > RouteVector;

/* the session's routes in presentation order; with_master adds the master bus */
RouteVector SortedRoutes (ARDOUR::Session*, bool with_master);

/* Space starts and stops the transport, Home goes to the start: true if handled */
bool TransportKey (ARDOUR::Session*, BMessage*);

/* for the other windows: Command shortcuts (but Close and Quit) work as in the
 * session window, whose menus have them: true if msg was one and was passed on */
bool EditorShortcut (BMessage*);

/* Shown when no session is open: new, open, and the recent sessions. */
class StartWindow : public BWindow
{
public:
	StartWindow ();
	void MessageReceived (BMessage*) override;
	bool QuitRequested () override;

private:
	BListView* _recent;
	BButton*   _open_recent;
};

/* File ▸ New session…: a name, the parent folder and the sample rate. */
class NewSessionWindow : public BWindow
{
public:
	NewSessionWindow ();
	void MessageReceived (BMessage*) override;

private:
	BTextControl* _name;
	BTextControl* _folder;
	BMenuField*   _rate;
};

/* Track ▸ Add audio track… / Add MIDI track… */
class AddTrackWindow : public BWindow, public SessionWindow
{
public:
	AddTrackWindow (BWindow* parent, ARDOUR::Session*, bool midi);
	void MessageReceived (BMessage*) override;

private:
	ARDOUR::Session* _session;
	bool             _midi;
	BTextControl*    _name;
	BTextControl*    _count;
	BMenuField*      _channels;
	BMenuField*      _instrument;
};

/* The session window: transport, track headers and the timeline. */
/* File ▸ Settings…: the audio backend, used from the next session opened */
class SettingsWindow : public BWindow
{
public:
	SettingsWindow ();
	void MessageReceived (BMessage*) override;
};

/* Views that a window has replaced. A menu field's tracking thread needs the window's lock
 * for a moment after a choice, and deleting the field waits for that thread: doing it while
 * handling a message would lock up. Delete () them at the window's next tick instead. */
class OldViews
{
public:
	~OldViews () { Delete (); }
	void Add (BView* v)
	{
		v->RemoveSelf ();
		_views.push_back (v);
	}
	void Delete ()
	{
		for (BView* v : _views) {
			delete v;
		}
		_views.clear ();
	}

private:
	std::vector<BView*> _views;
};

class EditorWindow : public BWindow
{
public:
	EditorWindow (ARDOUR::Session*);
	~EditorWindow ();
	void MessageReceived (BMessage*) override;
	void DispatchMessage (BMessage*, BHandler*) override;
	void MenusBeginning () override;
	bool QuitRequested () override;
	/* on the app thread, with the window locked, before it's closed */
	void KeepZoom ();

private:
	void Pulse ();
	void RebuildTracks ();
	void UpdateTitle ();
	void DragTrack (int32 index, float screen_y, bool drop);
	void ShowStart ();
	void BuildModern (BView* bar, BButton* start, BButton* stop, BView* tracks);
	void SetView (int32);
	void SelectRoute (std::shared_ptr<ARDOUR::Route>);

	ARDOUR::Session* _session;
	BMessageRunner*  _runner;
	BButton*         _record;
	BButton*         _loop;
	BButton*         _play;
	BButton*         _metronome;
	BButton*         _tempo;
	BMenuItem*       _metronome_item;
	BMenu*           _region_menu;
	BStringView*     _clock;
	BGroupLayout*    _headers;
	TimelineView*    _timeline;
	BScrollBar*      _hscroll;
	BScrollBar*      _vscroll;
	BView*           _header_group;
	std::vector<TrackHeader*> _header_views;
	std::vector<LaneHeader*>  _lane_views;
	OldViews                  _old;
	std::map<std::shared_ptr<ARDOUR::Route>, std::vector<std::shared_ptr<AutomationLane> > > _lanes; // the ones shown
	RouteVector      _routes;
	uint64           _region_signature;
	int64            _last_pos = 0; // of the playhead
	/* the modern look's; NULL in the classic one */
	StageView*       _stage       = NULL;
	InspectorView*   _inspector   = NULL;
	BView*           _tracks_area = NULL; // headers and timeline
	BView*           _mixer_slot  = NULL;
	BButton*         _views[4]    = {};   // Stage, Split, Timeline, Mixer
	BStringView*     _bars        = NULL; // under the clock
	std::shared_ptr<ARDOUR::Route> _selected;
	std::shared_ptr<ARDOUR::Track> _region_track; // of the selected region, when last seen
};

/* The modern look's views, for the session window. All of them read the session at 25 Hz or
 * less by themselves, and send kMsgRouteSelected to their window when a track is clicked. */
enum {
	kMsgRouteSelected = 'Vsel', // "route": its PBD::ID as a string
};

/* stage.cc: PowerMix's floor. A track's place is its pan and gain; dragging moves it. */
class StageView : public BView
{
public:
	StageView (ARDOUR::Session*);
	~StageView ();
	void Select (std::shared_ptr<ARDOUR::Route>);
	void AttachedToWindow () override;
	void DetachedFromWindow () override;
	void FrameResized (float, float) override;
	void MessageReceived (BMessage*) override;
	void Draw (BRect) override;
	void MouseDown (BPoint) override;
	void MouseMoved (BPoint, uint32, const BMessage*) override;
	void MouseUp (BPoint) override;

private:
	struct Marker {
		std::shared_ptr<ARDOUR::Route> route;
		std::string name;
		float x, z;   // pan -1..1, distance 0 (loud) .. kFar (silent)
		float level;  // of the meter, 0..1
		bool  audible;
		BRect hit, tag; // where its column and name were drawn
	};
	void   Sync ();
	BPoint Spot (float x, float z) const;
	void   Compose ();

	ARDOUR::Session*        _session;
	BMessageRunner*         _runner = NULL;
	BBitmap*                _buffer = NULL; // drawn here, then copied: no flicker
	std::vector<Marker>     _markers;
	std::string             _selected; // the PBD::ID
	std::shared_ptr<ARDOUR::Route> _held; // being dragged
	float                   _held_x = 0, _held_z = 0; // where to
	BPoint                  _grab; // the pointer's offset from its spot
	BPoint                  _down;
	bool                    _moved = false;
	std::shared_ptr<std::unique_ptr<ControlStep> > _pan_step; // only on the app thread
};

/* inspector.cc: the settings of the selected track */
class InspectorView : public BView
{
public:
	InspectorView (ARDOUR::Session*);
	void Select (std::shared_ptr<ARDOUR::Route>); // or NULL
	std::shared_ptr<ARDOUR::Route> Selected () const { return _route; }
	void Sync (); // from the window's pulse
	void AttachedToWindow () override;
	void MessageReceived (BMessage*) override;
	void Draw (BRect) override;

private:
	ARDOUR::Session*               _session;
	std::shared_ptr<ARDOUR::Route> _route;
	TouchSlider*                   _gain;
	TouchSlider*                   _pan;
	BButton*                       _mute;
	BButton*                       _solo;
	BButton*                       _rec;
	BGroupLayout*                  _plugins; // the route's ProcessorBox goes in here
	BGroupLayout*                  _io;      // and its routing view
	ProcessorBox*                  _box = NULL;
	OldViews                       _old;
	bigtime_t                      _last_user = 0;
	BString                        _name, _kind, _db, _pan_text; // drawn at the top
};

/* mixer_window.cc: one strip per track, then the master bus. Works in any window; updates
 * itself 20 times a second while it is in one. */
class MixerView : public BView
{
public:
	MixerView (ARDOUR::Session*);
	~MixerView ();
	void AttachedToWindow () override;
	void AllAttached () override;
	void DetachedFromWindow () override;
	void MessageReceived (BMessage*) override;
	bool Narrow () const { return _narrow; }
	void SetNarrow (bool); // and saves it
	float FullWidth () const; // with every strip in view

private:
	void Rebuild ();
	void UpdateScrollBar ();

	ARDOUR::Session* _session;
	BMessageRunner*  _runner;
	BGroupLayout*    _strips;
	BGroupLayout*    _master; // stays in view beside the scrolled strips
	BScrollBar*      _hscroll;
	std::vector<MixerStrip*> _strip_views;
	OldViews         _old;
	RouteVector      _routes;
	bool             _narrow; // without routing, monitoring, groups and plugins
};

/* Window ▸ Mixer: a MixerView. */
class MixerWindow : public BWindow
{
public:
	MixerWindow (ARDOUR::Session*);
	void MessageReceived (BMessage*) override;
	void DispatchMessage (BMessage*, BHandler*) override;
	bool QuitRequested () override;

private:
	ARDOUR::Session* _session;
	MixerView*       _view;
	BMenuItem*       _narrow; // View ▸ Narrow strips
};
