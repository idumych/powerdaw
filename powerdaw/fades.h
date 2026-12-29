/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: fades and crossfades
 * of audio regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Rect.h>
#include <SupportDefs.h>

#include <functional>
#include <memory>
#include <vector>

#include "ardour/types.h"

namespace ARDOUR { class Playlist; class Region; class Session; }

class BView;

enum FadeEnd { FadeNone, FadeIn, FadeOut };

/* changes when the region's fades do; 0 if it isn't an audio region */
uint64 FadeSignature (std::shared_ptr<ARDOUR::Region> const&);

ARDOUR::samplecnt_t FadeLength (std::shared_ptr<ARDOUR::Region> const&, FadeEnd);

/* length, or the nearest one that leaves room for the fade at the other end */
ARDOUR::samplecnt_t FadeLimit (std::shared_ptr<ARDOUR::Region> const&, FadeEnd, ARDOUR::samplecnt_t length);

/* The curves and handles in a region's timeline box r. The fade at `dragged` is
 * shown with the length it's being dragged to. */
void DrawFades (BView*, std::shared_ptr<ARDOUR::Region> const&, BRect r, BRect update, double pixels_per_sample,
                FadeEnd dragged, ARDOUR::samplecnt_t length);

/* room for the handles: also where the region's name moves out of their way */
bool HasFadeHandles (std::shared_ptr<ARDOUR::Region> const&, BRect r);

/* the handle at a point of the box */
FadeEnd FadeHandleAt (std::shared_ptr<ARDOUR::Region> const&, BRect r, double pixels_per_sample, BPoint);

/* the pop-up menu of a handle, or of the whole region: shape and on/off, and for the
 * region (MIDI too) its place among the ones it overlaps */
void FadeMenu (BView*, BPoint where, ARDOUR::Session*, std::shared_ptr<ARDOUR::Region> const&, FadeEnd);

/* The rest is for the app thread (use RunInApp). */

/* a fade dragged to a new length, as an undoable command */
void SetFadeLength (ARDOUR::Session*, std::shared_ptr<ARDOUR::Region> const&, FadeEnd, ARDOUR::samplecnt_t);

/* Runs `change` on these playlists as one undoable command. The fades follow it:
 *  - Where a region now lies partly over another one, the engine crossfades them with
 *    the upper one's fade: that fade gets the length of the overlap, with constant
 *    power, unless the user chose another length or turned it off. It goes back to
 *    the minimum when the regions part again.
 *  - Fades that no longer fit into their region together are shortened. */
void EditPlaylists (ARDOUR::Session*, const char* name, std::vector<std::shared_ptr<ARDOUR::Playlist> > const&,
                    std::function<void ()> change);

/* Right after a split: the engine gives both sides of the cut its minimal fades, a
 * short gap in what was continuous sound. Turn them off; EditPlaylists turns them on
 * again when the two regions part. */
void JoinSplit (std::shared_ptr<ARDOUR::Playlist> const&, ARDOUR::samplepos_t at);

/* a region dropped where a higher one hides it altogether goes to the top */
void RaiseIfHidden (std::shared_ptr<ARDOUR::Region> const&);
