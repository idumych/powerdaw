/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the Region menu, with gain,
 * normalizing, reversing, stretching and pitch for audio regions, transposing and
 * quantizing for MIDI regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <SupportDefs.h>

#include <memory>
#include <string>

#include "selection.h"

class BMenu;
class BMessage;
class BWindow;

BMenu* NewRegionMenu ();

/* enable and mark its items for these regions, before the menu opens */
void SyncRegionMenu (BMenu*, RegionSelection const&);

/* does what an item of the menu says; false if the message isn't from one. The window gets
 * a message `select` with the "id"s of the regions that take the place of these. */
bool RegionMenuMessage (BWindow*, ARDOUR::Session*, RegionSelection const&, BMessage*, uint32 select);

/* the region's name, with its gain if it has one */
std::string RegionLabel (std::shared_ptr<ARDOUR::Region> const&);

/* changes with the region's gain; 0 if it isn't an audio region */
uint64 GainSignature (std::shared_ptr<ARDOUR::Region> const&);

/* The rest is for the app thread (use RunInApp). Each call makes one undo step. */

void SetRegionGain (ARDOUR::Session*, RegionSelection const&, float dB);

/* These work in a thread of their own, with a progress window if it takes a while. The
 * files of the regions stay as they are: reversing and stretching write new ones. */
void NormalizeRegions (ARDOUR::Session*, RegionSelection const&, float peak_dB);
void ReverseRegions (ARDOUR::Session*, RegionSelection const&, BMessenger done, uint32 what);
/* to length * numerator / denominator, and this much higher */
void StretchRegions (ARDOUR::Session*, RegionSelection const&, int64 numerator, int64 denominator, double semitones,
                     BMessenger done, uint32 what);

void TransposeRegions (ARDOUR::Session*, RegionSelection const&, int semitones);
/* moves the starts of the notes to the nearest multiple of so many ticks (1920 a quarter note) */
void QuantizeRegions (ARDOUR::Session*, RegionSelection const&, int ticks);

/* before the session closes, closes the windows: false while one of the threads runs */
bool CloseRegionFx ();
