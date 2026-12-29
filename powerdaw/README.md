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
| Editor: transport | Works | Go to start, Play, Stop, Record, Loop (makes a loop range if there is none); Space and Home; a bars\|beats + timecode clock |
| Punch recording | Works | Punch (Transport ▸ Punch in and out, Alt+Shift+U) records only inside the punch range, shown red in the timeline while it's on. Without a range it takes the selected region, else the loop, else four bars from the playhead's. Transport ▸ Punch range sets either end at the playhead, or the range from the selected region or the loop; that undoes. The recorded region starts and ends on the range to the sample. The engine either loops or punches: turning one on turns the other off, and Punch can't be turned on while loop recording. Not yet: dragging the range's ends |
| Count-in | Works | Transport ▸ Count-in: one bar of clicks before recording starts, plus the beats since the bar line when it starts inside a bar. Kept in the session; the metronome needn't be on. What is recorded isn't shifted by it |
| Takes | Works | Track ▸ Takes ▸, also on a secondary click on a track header or mixer strip: New take gives the track an empty set of regions to record into, the others stay in the menu to switch back to, also while playing. Rename; Delete asks first, can't be undone and leaves the recorded files. New take, switching and renaming undo. An empty take isn't saved. Passes recorded over each other in one take are layers: Edit ▸ Send to back (Alt+Shift+B) shows the next one, and Bring to front ▸ on a secondary click on a region lists them all; MIDI regions too. A pass in which no MIDI came in makes no region |
| Input monitoring | Works | Each track's Monitor menu in the mixer: Input (always hear the input), Disk (never), or Auto, which plays the input of an armed audio track only if Transport ▸ Hear armed tracks is on; a MIDI track's instrument sounds in any case. Hear armed tracks is off at first, as a microphone near loudspeakers howls. Kept in the session; undoes |
| Level meters | Works | Every track header has one, of the input while the track is armed, before and during recording; while playing outside the punch range, of what is played. The lamp on top, there and in the mixer, lights at 0 dB and stays lit until it's clicked; the tool tip has the highest level so far |
| Editor: tracks | Works | Name, Record, Mute, Solo, gain; Track ▸ Add audio track… (mono/stereo, count), Add MIDI track… (with an instrument); headers and rows scroll together (scroll bar or wheel) under a fixed ruler |
| Editor: timeline | Works | Ruler, regions as named rectangles, playhead that follows while rolling, click to move the playhead, horizontal scrolling; View ▸ Zoom in/out (Alt++, Alt+-) around the playhead, Alt+wheel around the pointer, with a ruler that adapts to the zoom |
| Editor: waveforms | Works | Linear peaks of the first channel; quiet material is a thin band at the default track height |
| Mixer | Works | One strip per track and the master: fader with dB readout, pan, peak meter, Mute, Solo. The strips scroll beside the master. The session window's shortcuts work here and in the Sends windows |
| Editor: editing | Works | Click selects a region, drag moves it along its track, S splits at the playhead (the selected region, else all under it), Delete removes it; Edit ▸ Undo/Redo (Alt+Z, Alt+Shift+Z). The last 20 steps can still be undone after reopening the session; redo steps aren't kept |
| Cut, copy, paste, duplicate | Works | Edit ▸ Cut, Copy, Paste, Duplicate (Alt+X, C, V, D) for the selected region. Paste puts it at the playhead, on the track last clicked if that is of the same type, else on its own one; Duplicate right after the original. A copy of a MIDI region has notes of its own. All undo. One region at a time |
| Importing audio | Works | File ▸ Import audio… (Alt+I) puts each chosen file on a new track at the playhead. Files dragged from Tracker land where they are dropped: one after the other on an audio track with enough channels, else on new tracks. They are copied into the session and converted to its sample rate, with progress and Cancel. WAV, FLAC and mp3 tried; whatever isn't audio is left out and named. Undo takes the regions back, not the new tracks |
| Metronome, tempo | Works | Metronome (Alt+K) clicks on every beat while playing or recording, higher on the first of a bar; it isn't exported. The button beside it shows the tempo and time signature at the playhead and opens Transport ▸ Tempo… to change them, with the metronome's volume. MIDI regions follow the tempo, audio stays where it is in time. Undoes |
| Bars ruler, tempo changes | Works | Bars and beats under the time ruler, after every tempo and time signature change. Transport ▸ Add tempo change… puts one at the start of the playhead's bar; the ruler shows it, a double-click edits it, a secondary click has Edit… and Remove. Later changes keep their bar. Undoes, also after reopening the session. Not yet: moving a change, gradual changes |
| Markers | Works | Under the bars: Transport ▸ Add marker (Alt+M) at the playhead, Previous marker and Next marker (Alt+Left, Alt+Right). Click one to go there, drag to move it, double-click to rename it, Delete or a secondary click to delete it. They keep their bar when the tempo changes, unless the session is set to audio time in Ardour. All undo; adding and deleting only until the session is closed. Loop, punch and other ranges, cues, arrangement sections and dropout marks aren't shown here |
| Snapping | Works | Snap to, left of the rulers: bar, beat, 1/8 to 1/32 with triplets, or the nearest marker, for moving and trimming regions, dropped files, placing the playhead and moving markers. Hold Control to place freely. Kept between runs. Paste uses the playhead as it is; fades and automation points don't snap |
| Fades | Works | Every audio region has a handle at each top corner: drag it to set the fade in or out (its length shows while dragging). A secondary click on a handle, or on the region, has the shape (linear, constant power, symmetric, slow, fast) and Active. Splitting inside a fade ends that fade, as in Ardour |
| Crossfades | Works | Drag or trim a region a little over another one: the engine crossfades them with the upper region's fade, which PowerDAW gives the length of the overlap and constant power. It follows when either region is moved or trimmed, and goes away when they part. A fade you set to another length, or turned off, stays as it is. Not where three regions meet |
| Package | Works | `sh powerdaw/tools/build-hpkg.sh` on Renku x86_64 makes `powerdaw-0.1.0-4-x86_64.hpkg` (apps/PowerDAW, Deskbar entry, the `ardour9-*` tools; requires worked out from the binaries). Installed with `pkgman` on a clean Renku VM, it pulled in its 27 dependencies, recorded headless and from the app |
| Trimming, moving between tracks | Works | Drag a region's edge to trim it (it stops at the end of the recorded audio), drag it up or down to another track of the same type; both undo |
| Routing | Works | Each mixer strip has Input and Output menus (hardware, buses, master, None; targets that would make a feedback loop or have another number of channels are left out) showing the current connection. Sends… lists the buses: tick one to send to it, with its own level, after the fader or (Pre-fader) before it. All of it undoes, and is kept in the session. Routing between applications is Cortex's job |
| Buses, renaming, removing | Works | Track ▸ Add bus… (mono/stereo), Rename ▸, Remove ▸ (asks first, can't be undone), also on a secondary click on a track header or mixer strip. Not while recording; an armed track can't be renamed. Fine while playing; the engine lets go of a removed one in the background, so its name is free at once. Pan on a stereo strip narrows the signal towards the edges |
| MIDI: regions | Works | Double-click an empty place in a MIDI track, or Track ▸ Add MIDI region at the playhead: up to four bars from the start of the bar. The boxes show the notes. The left edge can be dragged to an earlier bar: the notes stay where they are in time |
| MIDI: piano roll | Works | Double-click a MIDI region, or Edit ▸ Open piano roll (Alt+Shift+P). Double-click adds a note (keep dragging for a longer one), click or Shift+click or a dragged frame selects, drag moves, the right edge resizes, Delete removes; arrow keys move by a semitone (Shift: an octave) or a grid step; a Velocity slider; snapping from bars to 1/32, triplets and off, with bar and beat lines from the tempo map. Alt+Z undoes. The keys at the left sound through the track. Alt+X/C/V/D cut, copy, paste at the playhead and duplicate. The view follows the playhead (View ▸ Follow playhead) |
| MIDI: keyboards and synths | Works | With the Media Kit backend, every published Midi Kit producer and consumer is a MIDI port, also when it appears later. New MIDI tracks listen to the first keyboard. A looped-back track is recorded within one MIDI tick (0.26 ms) of where it was played. Loop recording, of audio too, keeps every pass as a region. A device that goes away and comes back gets its connections back while the engine runs. Tested with programs that publish endpoints, not with a real device |
| Plugins | Works | In each mixer strip: Add plugin… (LV2 and LADSPA, with a search field), a lamp to bypass, double-click to open, drag to reorder, Delete to remove. A plugin's window has a control per parameter, file and text properties, presets (load, save, delete) and Bypass. Rescan in the Add plugin window finds plugins installed since the start. A plugin with a side chain input has a Side chain menu there: the track or bus it listens to, taken before that one's fader ([picture](shots/mixer-03-side-chain.png)); ACE Compressor and ACE Expander also have a Sidechain switch of their own, which has to be on. Not yet: plugins' own windows |
| Groups | Works | The Group menu in a mixer strip puts the track or bus in a group, or in a new one; the strips of a group carry its colour. Track ▸ Groups… has its name and colour, On, what it shares (faders, mute, solo, record) and a list of tracks to tick. Moving one fader moves the others by the same number of dB. Undoes, and is kept in the session ([picture](shots/mixer-01-group-and-vca.png)) |
| VCA faders | Works | Track ▸ Add VCA fader, or the VCA menu in a strip, which also assigns tracks and buses, to several if wanted. A VCA has a fader, Mute and Solo for all of them, and shows how many follow it; a track's own fader shows its level with the VCA's in it. A secondary click has Rename… and Remove. A track that leaves a VCA keeps its level. Assigning, fader, Mute and Solo undo, adding and removing a VCA don't. Not yet: automating a VCA's fader, a VCA for VCAs |
| Undo for plugins and the mixer | Works | Adding, removing, moving and bypassing a plugin or a send, a send's level, a plugin's side chain, its parameters (one drag is one step), files, texts and presets, and faders, pan, mute, solo, groups and VCAs undo in one list with the region edits, also while playing. A plugin that comes back is the same one, with its settings, automation, lane and side chain. These steps last until the session is closed; the region, note and automation steps around them are kept. They go when their track is removed. A send comes back with its settings, unless new connections would make a loop with it. Not undoable: the first file chosen for a plugin that had none |
| Instruments | Works | Track ▸ Add MIDI track… offers the instruments. ACE Reasonable Synth sounds at once; ACE Fluid Synth needs a soundfont, chosen in its window (`pkgman install generaluser_gs` has one) |
| Export | Works | File ▸ Export… (Alt+E): a name, a folder and one of Ardour's export presets (WAV, CD, FLAC, Ogg/Vorbis, Streaming, mp3); exports the whole session from the master bus with progress and Cancel, asks before it replaces files, and removes the files of a cancelled export. mp3 needs the `ffmpeg6_tools` package. On the Media Kit backend it runs as fast as the CPU allows (`tools/renku/export.lua` measures it) |
| Media Kit backend: recording | Works | Recorded audio lands where it was heard: input goes in by its time stamps, and both latencies are reported to the engine; a source at another sample rate is resampled. Measured with `tools/renku/loopback.cc` and `record_loopback.lua`: 0 samples off, where it was 948 late (1,024-sample buffers at 48 kHz). Not tested with a real sound card's input: test machines have none |
| Media Kit backend: many channels | Works | As many inputs and outputs as the system's audio input and output have, up to 64, counted when the engine starts. The inputs are connected; "out 1+2" goes to the system mixer, and the other outputs are there to connect in Cortex, one by one or all together as "out 1-N". Tested with `tools/renku/test_card.cc`, a node with 8, 18 or 24 channels; a real 18-channel USB card opened with all its inputs. Its driver can stamp pairs of inputs whole buffers apart, so channels recorded together from such a card may be tens of milliseconds apart |
| MIDI: controllers | Works | The lane under the piano roll shows velocities, CC 1, 7, 10, 11, 64 or pitch bend: drag to draw, drag with the second button to remove. Only the channel of the region's first note |
| Automation | Works | Automation in the header of a track, a bus or the master (the last row) shows a lane under it: gain, pan, mute or a parameter of its plugins; + in a lane adds one for another parameter, − hides it ([picture](shots/mixer-02-automation-lanes.png)). Double-click adds a point, drag moves it, Delete removes it; these undo. Per parameter: Manual, Play, Write (records while playing) and Touch (plays, and records while a control is held); faders, pan, mute and the plugin windows are recorded and follow the playback, and one Undo takes back what was recorded for a control in one pass (all of a plugin's parameters together). After Write the engine switches to Touch. Lanes with automation are shown when a session opens. Not yet: moving several points |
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
