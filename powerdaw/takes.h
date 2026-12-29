/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: a track's takes, and which of
 * several regions at one place is heard. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <memory>
#include <string>
#include <vector>

namespace ARDOUR { class Playlist; class Region; class Session; class Track; }

class BMenu;
class BMenuBar;
class BMenuItem;
class BMessage;

/* A take is one of the engine's playlists: a set of regions that the track plays when it
 * is chosen. */

/* the takes to choose from, New take, Rename and Delete */
BMenuItem* NewTakesMenu (const char* label, std::shared_ptr<ARDOUR::Track>);

/* Track ▸ Takes ▸ each track's menu */
void AddTakesItem (BMenu* track_menu, ARDOUR::Session*);

/* Edit ▸ Bring to front, Send to back. RecordingMessage passes their messages on. */
void AddLayerCommands (BMenu* edit);
void SyncLayerItems (BMenuBar*, bool region_selected);
bool LayerMessage (ARDOUR::Session*, BMessage*, std::shared_ptr<ARDOUR::Region> const& selected);

/* a region's pop-up menu: the regions at its place, to bring one to the front */
void AddLayerItems (BMenu*, ARDOUR::Session*, std::shared_ptr<ARDOUR::Region> const&);

/* The rest is for the app thread (use RunInApp). */

std::vector<std::shared_ptr<ARDOUR::Playlist> > Takes (std::shared_ptr<ARDOUR::Track>);

/* Undoable; none of them while recording. Deleting isn't undoable, and is refused for the
 * take in use; recorded files stay. */
void NewTake (std::shared_ptr<ARDOUR::Track>);
void UseTake (std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Playlist>);
void RenameTake (ARDOUR::Session*, std::shared_ptr<ARDOUR::Playlist>, std::string const& name);
void DeleteTake (std::shared_ptr<ARDOUR::Track>, std::shared_ptr<ARDOUR::Playlist>);

/* to the front, or behind every region it overlaps */
void SetLayer (ARDOUR::Session*, std::shared_ptr<ARDOUR::Region>, bool front);
