/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: Window ▸ Video, a video file
 * that follows the playhead. GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

namespace ARDOUR { class Session; }

void ShowVideo (ARDOUR::Session*); // on the app thread
