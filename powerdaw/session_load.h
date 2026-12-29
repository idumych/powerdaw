/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: what the user has to know when a
 * session is opened. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <string>

namespace ARDOUR { class Session; }

/* All on the app thread. */

/* once, when the engine is there: answers what it asks while it loads a session */
void ConnectLoading ();

/* Every two minutes the app gets kMsgAutosave. If there are changes, that keeps a copy of
 * them beside the saved session, which is offered after a crash. */
void StartAutosave ();
void Autosave (ARDOUR::Session*);

/* before a session is loaded from this folder */
void BeforeLoading (std::string const& folder);

/* When it's open: one alert with the files and plugins that are missing, and with where
 * the engine keeps the old file of a session from an older version, "Ardour 8.6". */
void AfterLoading (ARDOUR::Session*, std::string const& version);
