/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: control surfaces, the engine's
 * Generic MIDI and Mackie Control drivers. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

namespace ARDOUR { class Session; }

/* Window ▸ Control surfaces…: opens it, or brings it to the front */
void ShowSurfaces (ARDOUR::Session*);

/* once, at the start: buttons for what the front end does (undo, markers, zoom) */
void ConnectSurfaceActions ();
