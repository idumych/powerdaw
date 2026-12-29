/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: saving, Save as and
 * snapshots. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

namespace ARDOUR { class Session; struct CleanupReport; }

class BFilePanel;
class BMenu;
class BMessage;

/* File ▸ Save as…, Save snapshot… and Open snapshot */
void AddSaveItems (BMenu* file, ARDOUR::Session*);

/* The rest is for the app thread. */

/* false, after telling the user, if the session could not be saved */
bool SaveSession (ARDOUR::Session*);

/* call it after showing a save panel that has a name filled in */
void EnableSaveButton (BFilePanel*);

/* the file panel for Save as…; it sends the app kMsgSaveAs */
void ShowSaveAs (ARDOUR::Session*);

/* Asks, then moves the recordings nothing uses to the session's "dead" folder. What the
 * takes and the other snapshots use stays. Saves the session. */
void CleanUpFiles (ARDOUR::Session*);
/* the moving, without the questions and saving */
bool MoveUnusedFiles (ARDOUR::Session*, ARDOUR::CleanupReport&);

/* Copies the whole session into a new folder, "name" in "directory", with progress and
 * Cancel. The session then goes on in the new folder and the old one stays as last saved. */
void SaveAs (ARDOUR::Session*, BMessage const*);
