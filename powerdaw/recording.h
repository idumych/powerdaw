/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: punch recording, count-in,
 * input monitoring and level meters. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <View.h>

#include <memory>

#include "automation.h" // TimeScale

namespace ARDOUR { class Region; class Route; class Session; class Track; }

class BButton;
class BMenu;
class BWindow;

/* playing, recording or counting in */
bool IsRolling (ARDOUR::Session*);

/* The session window's Transport menu items and Punch button. They send that window
 * messages, which its MessageReceived gives to RecordingMessage: true if it was one. */
void     AddLoopItems (BMenu* transport);
void     AddRecordingItems (BMenu* transport);
BButton* NewPunchButton ();
/* selected: the region; from, to: the selected area or regions, empty without any */
bool     RecordingMessage (ARDOUR::Session*, BMessage*, std::shared_ptr<ARDOUR::Region> const& selected,
                           ARDOUR::samplepos_t from, ARDOUR::samplepos_t to);

/* a toggle button whose label is red while it is on */
BButton* NewRecordButton (const char* name, BMessage*);

/* from the window's pulse: marks and enables the items and the button */
void SyncRecording (BWindow*, ARDOUR::Session*, bool region_selected, bool any_selected);

/* the punch range in the timeline: a bar in the ruler, lines across the tracks while it's on */
void   DrawPunch (BView*, ARDOUR::Session*, TimeScale const&, BRect update);
uint64 PunchSignature (ARDOUR::Session*);

/* the mixer strip's Monitor menu; a bus or the master gets a disabled one, as a spacer */
BView* NewMonitorMenu (std::shared_ptr<ARDOUR::Route>);

/* A lamp that lights when the level reaches 0 dB and stays lit until it is clicked. The
 * tool tip has the highest level. */
BView* NewClipLamp (std::shared_ptr<ARDOUR::Route>);

/* A track header's level, with a clip lamp on top: the input's while the track is armed. */
class TrackMeter : public BView
{
public:
	TrackMeter (std::shared_ptr<ARDOUR::Route>);
	void Sync ();
	void Draw (BRect) override;
	void MouseDown (BPoint) override;

protected:
	bool GetToolTipAt (BPoint, BToolTip**) override;

private:
	std::shared_ptr<ARDOUR::Route> _route;
	float                          _level; // 0…1
	float                          _db;
	bool                           _armed;
};

/* The rest is for the app thread (use RunInApp). */

/* turns looping off; beeps instead while loop recording */
void SetPunch (ARDOUR::Session*, bool on);

/* undoable; make the range if there is none */
void SetPunchRange (ARDOUR::Session*, ARDOUR::samplepos_t start, ARDOUR::samplepos_t end);
void SetLoopRange (ARDOUR::Session*, ARDOUR::samplepos_t start, ARDOUR::samplepos_t end);

void SetMonitoring (std::shared_ptr<ARDOUR::Track>, ARDOUR::MonitorChoice);
