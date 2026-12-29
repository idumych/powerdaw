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
| App, sessions | Works | Start window with recent sessions; File ▸ New session…, Open session… (a session folder or a `.ardour` file in it), Save, Close, Quit; save prompt on close; recent sessions, window frames and the chosen backend kept in `~/config/settings/PowerDAW_settings`; File ▸ Settings… (also on the start window) picks the audio backend (Media Kit by default); Help ▸ About PowerDAW |
| Save as, snapshots | Works | File ▸ Save as… (Alt+Shift+S) copies the whole session, recordings included, into a new folder, with progress (by file) and Cancel, and goes on there; the old session stays as it was last saved, byte for byte. Files the old session used from elsewhere come along; its other snapshots don't. File ▸ Save snapshot… keeps the current state under a name, with its own copies of the MIDI files, and the session goes on; Open snapshot opens one, and the title shows which |
| Opening: what's missing | Works | One alert lists the audio and MIDI files that can't be found (their regions are silent) and the plugins that aren't installed. Saving keeps both: when they are back, so are the sound and the settings. A session from an older Ardour is copied to `backup/NAME-7003.ardour` in its folder before anything is saved, and the alert says so |
| Editor: transport | Works | Go to start, Play, Stop, Record, Loop (makes a loop range if there is none); Space and Home; a bars\|beats + timecode clock |
| Autosave, crash recovery | Works | Every two minutes, if there are changes and nothing is being recorded, they are kept beside the saved session (`NAME.pending`). After a crash the session opens with a question: Recover, or Open as last saved. A take that was being recorded comes back too, up to a second or so before the end. The saved MIDI files are put back when changes are given up; Ardour's own pending save would leave the edited notes in them |
| Editor: tracks | Works | Name, Record, Mute, Solo, gain; Track ▸ Add audio track… (mono/stereo, count), Add MIDI track… (with an instrument); headers and rows scroll together (scroll bar or wheel) under a fixed ruler |
| Editor: timeline | Works | Ruler, regions as named rectangles, playhead that follows while rolling, click to move the playhead, horizontal scrolling; View ▸ Zoom in/out (Alt++, Alt+-) around the playhead, Alt+wheel around the pointer, with a ruler that adapts to the zoom |
| Editor: waveforms | Works | Linear peaks of the first channel; quiet material is a thin band at the default track height |
| Mixer | Works | One strip per track and the master: fader with dB readout, pan, peak meter, Mute, Solo. The strips scroll beside the master. The session window's shortcuts work here and in the Sends windows |
| Editor: editing | Works | Click selects a region, drag moves it along its track, S splits at the playhead (the selected region, else all under it), Delete removes it; Edit ▸ Undo/Redo (Alt+Z, Alt+Shift+Z). The last 20 steps can still be undone after reopening the session; redo steps aren't kept |
| Cut, copy, paste, duplicate | Works | Edit ▸ Cut, Copy, Paste, Duplicate (Alt+X, C, V, D) for the selected region. Paste puts it at the playhead, on the track last clicked if that is of the same type, else on its own one; Duplicate right after the original. A copy of a MIDI region has notes of its own. All undo. One region at a time |
| Importing audio | Works | File ▸ Import… (Alt+I) puts each chosen file on a new track at the playhead. Files dragged from Tracker land where they are dropped: one after the other on an audio track with enough channels, else on new tracks. They are copied into the session and converted to its sample rate, with progress and Cancel. WAV, FLAC and mp3 tried; whatever isn't audio is left out and named. Undo takes the regions back, not the new tracks |
| Metronome, tempo | Works | Metronome (Alt+K) clicks on every beat while playing or recording, higher on the first of a bar; it isn't exported. The button beside it shows the tempo and time signature at the playhead and opens Transport ▸ Tempo… to change them, with the metronome's volume. MIDI regions follow the tempo, audio stays where it is in time. Undoes. Not yet: adding a tempo change in the middle of a session, a count-in, a ruler with bars |
| Fades | Works | Every audio region has a handle at each top corner: drag it to set the fade in or out (its length shows while dragging). A secondary click on a handle, or on the region, has the shape (linear, constant power, symmetric, slow, fast) and Active. Splitting inside a fade ends that fade, as in Ardour |
| Crossfades | Works | Drag or trim a region a little over another one: the engine crossfades them with the upper region's fade, which PowerDAW gives the length of the overlap and constant power. It follows when either region is moved or trimmed, and goes away when they part. A fade you set to another length, or turned off, stays as it is. Not where three regions meet |
| Package | Works | `sh powerdaw/tools/build-hpkg.sh` on Renku x86_64 makes `powerdaw-0.1.0-3-x86_64.hpkg` (apps/PowerDAW, Deskbar entry, the `ardour9-*` tools; requires worked out from the binaries). Installed with `pkgman` on a clean Renku VM, it pulled in its 27 dependencies, recorded headless and from the app |
| Trimming, moving between tracks | Works | Drag a region's edge to trim it (it stops at the end of the recorded audio), drag it up or down to another track of the same type; both undo |
| Routing | Works | Each mixer strip has Input and Output menus (hardware, buses, master, None; targets that would make a feedback loop or have another number of channels are left out) showing the current connection. Sends… lists the buses: tick one to send to it, with its own level (always after the fader). Kept in the session. Routing between applications is Cortex's job |
| Buses, renaming, removing | Works | Track ▸ Add bus… (mono/stereo), Rename ▸, Remove ▸ (asks first, can't be undone), also on a secondary click on a track header or mixer strip. Not while recording; an armed track can't be renamed. Fine while playing; the engine lets go of a removed one in the background, so its name is free at once. Pan on a stereo strip narrows the signal towards the edges |
| MIDI: regions | Works | Double-click an empty place in a MIDI track, or Track ▸ Add MIDI region at the playhead: up to four bars from the start of the bar. The boxes show the notes. The left edge can be dragged to an earlier bar: the notes stay where they are in time |
| MIDI: piano roll | Works | Double-click a MIDI region, or Edit ▸ Open piano roll (Alt+Shift+P). Double-click adds a note (keep dragging for a longer one), click or Shift+click or a dragged frame selects, drag moves, the right edge resizes, Delete removes; arrow keys move by a semitone (Shift: an octave) or a grid step; a Velocity slider; snapping from bars to 1/32, triplets and off, with bar and beat lines from the tempo map. Alt+Z undoes. The keys at the left sound through the track. Alt+X/C/V/D cut, copy, paste at the playhead and duplicate. The view follows the playhead (View ▸ Follow playhead) |
| MIDI: keyboards and synths | Works | With the Media Kit backend, every published Midi Kit producer and consumer is a MIDI port, also when it appears later. New MIDI tracks listen to the first keyboard. A looped-back track is recorded within one MIDI tick (0.26 ms) of where it was played. Loop recording, of audio too, keeps every pass as a region. A device that goes away and comes back gets its connections back while the engine runs. Tested with programs that publish endpoints, not with a real device |
| Plugins | Works | In each mixer strip: Add plugin… (LV2 and LADSPA, with a search field), a lamp to bypass, double-click to open, drag to reorder, Delete to remove. A plugin's window has a control per parameter, file and text properties, presets (load, save, delete) and Bypass. Rescan in the Add plugin window finds plugins installed since the start. Not yet: plugins' own windows, side chains |
| Undo for plugins and the mixer | Works | Adding, removing, moving and bypassing a plugin, its parameters (one drag is one step), files, texts and presets, and faders, pan, mute and solo undo in one list with the region edits, also while playing. A plugin that comes back is the same one, with its settings, automation, lane and side chain connections. These steps last until the session is closed; the region, note and automation steps around them are kept. They go when their track is removed. Not undoable: sends, and the first file chosen for a plugin that had none |
| Instruments | Works | Track ▸ Add MIDI track… offers the instruments. ACE Reasonable Synth sounds at once; ACE Fluid Synth needs a soundfont, chosen in its window (`pkgman install generaluser_gs` has one) |
| Export | Works | File ▸ Export… (Alt+E): a name, a folder and one of Ardour's export presets (WAV, CD, FLAC, Ogg/Vorbis, Streaming, mp3); with progress and Cancel, asks before it replaces files, and removes the files of a cancelled export. Export: the mix from the master bus, or each track and bus as its own file ("NAME_TRACK.wav", after its fader and pan, never normalized; a track that goes through a bus is in the bus's file too). Range: the whole session, the loop or punch range, a named range, from one marker to the next, or typed times. The files of tracks that go straight to the master add up to the mix. mp3 needs the `ffmpeg6_tools` package. On the Media Kit backend it runs as fast as the CPU allows (`tools/renku/export.lua` measures it) |
| Media Kit backend: recording | Works | Recorded audio lands where it was heard: input goes in by its time stamps, and both latencies are reported to the engine; a source at another sample rate is resampled. Measured with `tools/renku/loopback.cc` and `record_loopback.lua`: 0 samples off, where it was 948 late (1,024-sample buffers at 48 kHz). Not tested with a real sound card's input: test machines have none |
| Media Kit backend: many channels | Works | As many inputs and outputs as the system's audio input and output have, up to 64, counted when the engine starts. The inputs are connected; "out 1+2" goes to the system mixer, and the other outputs are there to connect in Cortex, one by one or all together as "out 1-N". Tested with `tools/renku/test_card.cc`, a node with 8 or 24 channels, not with a real card |
| MIDI files | Works | File ▸ Import… and files dragged from Tracker take .mid and .midi files too: each track with events becomes a MIDI track with ACE Reasonable Synth, under its own name; a file with one track goes onto the MIDI track it is dropped on. A session without regions that still has its first tempo, 120 BPM 4/4, takes the file's tempos and time signatures. File ▸ Export MIDI region… and Export MIDI track… (the one last clicked) write what plays, with the tempos and time signatures, as a type 0 file. Checked by comparing files: notes, controllers, program changes and system exclusive come back at the same tick. Not yet: markers and lyrics, one file for several tracks |
| MIDI: controllers | Works | The lane under the piano roll shows velocities, CC 1, 7, 10, 11, 64 or pitch bend: drag to draw, drag with the second button to remove. Only the channel of the region's first note |
| Automation | Works | Automation in a track's or bus's header shows a lane under it: gain, pan, mute or a parameter of its plugins. Double-click adds a point, drag moves it, Delete removes it; these undo. Per parameter: Manual, Play, Write (records while playing) and Touch (plays, and records while a control is held); faders, pan, mute and the plugin windows are recorded and follow the playback, and one Undo takes back what was recorded for a control in one pass (all of a plugin's parameters together). After Write the engine switches to Touch. Lanes with automation are shown when a session opens. Not yet: several lanes per track, the master's lane, moving several points |
| Testing on real hardware | Begun | On one desktop PC with on-board sound, a ten-track Ardour session played cleanly, and recording worked, though quietly. Other sound cards, USB interfaces and MIDI devices are untested. `tests/hardware.md` is a checklist for the person at the machine. `powerdaw-diagnose` (Terminal) writes a text file with the sound cards, the Media Kit's nodes and latencies, MIDI devices, dropouts, crash reports and a sound test to the Desktop, and sends it nowhere |
| Long runs | Works | Four hours in a virtual machine, windows open: a 60 s loop of audio, a synth, plugins and automation, with a save, a recording (no input device) and an export every ten minutes. PowerDAW grew from 185 to 192 MB, nearly level in the last hour; threads, ports and semaphores stayed the same. The captured sound had one 60 ms gap, and 144 jumps of a third of a millisecond that look like the emulated card's |
| Stress test | Works | `POWERDAW_STRESS=1 python3 ./waf` also builds `PowerDAW-stress`, never installed: the app with random changes to tracks, buses, connections, sends, plugins, instruments, regions, notes, automation and windows while it plays and loops, and closing and opening the session (`powerdaw/stress.cc`). `tools/renku/stress.sh SESSION_FOLDER FIRST_SEED LAST_SEED` runs it on copies of a session, and logs every engine error with the change before it, xruns, times and, after a crash or hang, what each thread was doing. Changing tracks while playing still makes short dropouts: the engine sorts its tracks on the audio thread |
| Not started | — | Plugins' own windows |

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
