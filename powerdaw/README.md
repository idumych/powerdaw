# PowerDAW

A native digital audio workstation for Renku OS (and Haiku), built on Ardour's
engine: BWindows, BViews and BMenus over libardour, instead of Ardour's GTK front
end. It's built with the rest of the tree when you configure with `--no-gui` on
Haiku/Renku (`tools/renku/configure.sh`), installed as `lib/ardour9/PowerDAW`, and
started from Tracker or the Deskbar like any app (it finds its libraries
through an `$ORIGIN` rpath and its data from its own location), or from a
Terminal with the `powerdaw` launcher.

PowerDAW is based on [Ardour](https://ardour.org) (GPL-2.0-or-later) and is under
the same licence. It is not affiliated with or endorsed by the Ardour project.

The audio backend is Media Kit by default, so PowerDAW shows up as a node in
Cortex; File ▸ Settings… changes it. For tests, `ARDOUR_BACKEND` and
`ARDOUR_DEVICE` override it (`ARDOUR_BACKEND="None (Dummy)"
ARDOUR_DEVICE="Sine Wave"` needs no sound card).

## Status

| Area | State | Notes |
|---|---|---|
| App, sessions | Works | Start window with recent sessions; File ▸ New session…, Open session… (folder panel), Save, Close, Quit; save prompt on close; recent sessions, window frames and the chosen backend kept in `~/config/settings/PowerDAW_settings`; File ▸ Settings… (also on the start window) picks the audio backend (Media Kit by default); Help ▸ About PowerDAW |
| Editor: transport | Works | Go to start, Play, Stop, Record, Loop (makes a loop range if there is none); Space and Home; a bars\|beats + timecode clock |
| Editor: tracks | Works | Name, Record, Mute, Solo, gain; Track ▸ Add audio track… (mono/stereo, count), Add MIDI track… (no instrument yet); headers and rows scroll together (scroll bar or wheel) under a fixed ruler |
| Editor: timeline | Works | Ruler, regions as named rectangles, playhead that follows while rolling, click to move the playhead, horizontal scrolling; View ▸ Zoom in/out (Alt++, Alt+-) around the playhead, Alt+wheel around the pointer, with a ruler that adapts to the zoom |
| Editor: waveforms | Works | Linear peaks of the first channel; quiet material is a thin band at the default track height |
| Mixer | Works | One strip per track and the master: fader with dB readout, pan, peak meter, Mute, Solo. The strips scroll beside the master. The session window's shortcuts work here and in the Sends windows |
| Editor: editing | Works | Click selects a region, drag moves it along its track, S splits at the playhead (the selected region, else all under it), Delete removes it; Edit ▸ Undo/Redo (Alt+Z, Alt+Shift+Z) |
| Package | Works | `sh powerdaw/tools/build-hpkg.sh` on Renku x86_64 makes `powerdaw-0.1.0-1-x86_64.hpkg` (apps/PowerDAW, Deskbar entry, the `ardour9-*` tools; requires worked out from the binaries). Installed with `pkgman` on a clean Renku VM, it pulled in its 27 dependencies, recorded headless and from the app |
| Trimming, moving between tracks | Works | Drag a region's edge to trim it (it stops at the end of the recorded audio), drag it up or down to another track of the same type; both undo |
| Routing | Works | Each mixer strip has Input and Output menus (hardware, buses, master, None; targets that would make a feedback loop or have another number of channels are left out) showing the current connection. Sends… lists the buses: tick one to send to it, with its own level (always after the fader). Kept in the session. Routing between applications is Cortex's job |
| Buses, renaming, removing | Works | Track ▸ Add bus… (mono/stereo), Rename ▸, Remove ▸ (asks first, can't be undone), also on a secondary click on a track header or mixer strip. Not while recording; an armed track can't be renamed. Fine while playing; removing one takes 0.1 s or more, until the engine has let go of its ports. Pan on a stereo strip narrows the signal towards the edges |
| Not started | — | Plugins and their windows, export, MIDI editing |

Tested on Renku x86_64 in QEMU with the dummy backend (input scripted with
QEMU's pointer and keyboard): create a session, add two tracks, arm them, record
from the sine input, stop, see the regions, play them back with the playhead
moving and the meters showing the level, move a fader, mute, save, quit,
reopen from the recent list and through the open panel. Screenshots are in
`shots/`.

## Haiku HIG check

- Menus: sentence case, `…` only before windows that ask for input, Cmd+N/O/W/S/Q
  as the reserved table says (also in the start window). Shift-Cmd+T adds a
  track, Shift-Cmd+R arms recording, Shift-Cmd+L loops, Shift-Cmd+M opens the
  mixer.
- Deviations:
  - Quit is at the bottom of File (the system apps' convention); there's no app menu.
  - The window title shows "*" for unsaved changes (Ardour's convention), not the
    system's.
  - The track header's gain slider has no end labels (no room); the mixer's
    faders have them.
  - Space and Home are bare-key shortcuts (Ardour's), handled only when the focus
    isn't a text field.
  - Not checked yet: Tab order through every control, and a 15 pt system font.
  - `waf install` doesn't keep file attributes: run `mimeset -f` on the installed
    `lib/ardour9/PowerDAW` once, so Tracker knows its signature and icon.

## Icon

`tools/make-icon.py` draws this front end's own icon (a mixing-desk tile with
three faders and a record lamp) as HVIF; `icon.rdef` is its output. It is not
Ardour's logo.
