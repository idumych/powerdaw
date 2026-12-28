/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: File ▸ Export…
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

namespace ARDOUR { class Session; }

/* Both on the app thread. */
void ShowExport (ARDOUR::Session*);

/* Closes the export window; false (and the window comes to the front) while an
 * export runs, which reads the session until it's done or cancelled. */
bool CloseExport ();
