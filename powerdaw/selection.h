/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the regions selected in the
 * timeline, and what is done to all of them. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Messenger.h>

#include <memory>
#include <vector>

#include "ardour/types.h"

namespace ARDOUR { class Playlist; class Region; class Session; class Track; }

struct RegionOnTrack {
	std::shared_ptr<ARDOUR::Track>  track;
	std::shared_ptr<ARDOUR::Region> region;
};
typedef std::vector<RegionOnTrack> RegionSelection;

bool IsIn (RegionSelection const&, std::shared_ptr<ARDOUR::Region> const&);

/* the regions that are still on their track: an undo, for one, may have removed some */
RegionSelection StillThere (RegionSelection const&);

/* each playlist once */
std::vector<std::shared_ptr<ARDOUR::Playlist> > PlaylistsOf (RegionSelection const&);

ARDOUR::samplepos_t FirstPosition (RegionSelection const&);

/* The rest is for the app thread (use RunInApp). Each call makes one undo step. */

/* sends `done` a message `what` with the "id" of every region: the editor selects them */
void TellSelect (BMessenger done, uint32 what, std::vector<std::shared_ptr<ARDOUR::Region> > const&);

/* Moves the regions by the same time, that of `dragged` in beats if they are MIDI. to: the track for each of them, its own or another
 * one of its type. Tells `done` if that made new regions. */
void MoveRegions (ARDOUR::Session*, RegionSelection const&, std::vector<std::shared_ptr<ARDOUR::Track> > const& to,
                  std::shared_ptr<ARDOUR::Region> const& dragged, ARDOUR::samplepos_t by, BMessenger done, uint32 what);

void DeleteRegions (ARDOUR::Session*, RegionSelection const&, const char* name);

/* splits those that the position is in */
void SplitRegions (ARDOUR::Session*, RegionSelection const&, ARDOUR::samplepos_t at);

void MuteRegions (ARDOUR::Session*, RegionSelection const&, bool mute);
