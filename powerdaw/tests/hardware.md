# Testing PowerDAW on a real computer

PowerDAW has mostly run in virtual machines so far. This list finds the most important
problems first, so stop anywhere. It takes about an hour, plus the long take.

You need headphones or speakers, and a microphone (a headset or a laptop's own will do).
Useful if you have them: a cable from the sound output to the input, a sound card or USB
interface with more than two inputs, a USB MIDI keyboard.

**When something goes wrong:** write down the step number and what you saw or heard, then
run `powerdaw-diagnose` (step 2) before you restart anything. If a window says PowerDAW
crashed, choose **Save report**: the report goes to the Desktop, and the diagnosis reads it.

Turn the volume down before each step that plays something.

## 1. Install and start

1. Connect the sound card and the keyboard first.
2. Copy the package to the Desktop, open Terminal and type
   `pkgman install ~/Desktop/powerdaw-*.hpkg`. Answer yes; it also gets the packages it needs.
3. Deskbar ▸ Applications ▸ PowerDAW. A window with **Recent sessions** opens.

*If not:* what does Terminal say after `powerdaw`?

## 2. Automatic check (the most useful two minutes)

1. Open Media in Deskbar ▸ Preferences and click **Audio settings**. Are **Audio input** and
   **Audio output** the devices you want? If you change one, also click **Restart media services**.
2. Quit PowerDAW. Put the microphone next to the speaker, or connect the cable from output
   to input.
3. In Terminal: `powerdaw-diagnose`, then Return when it asks. You hear four short chirps.
4. It writes **PowerDAW diagnosis …** to the Desktop. Lines with `PROBLEM` are shown at the end.

In the file, under "Sound test":

- `0 xruns` twice. More means dropouts even without any load.
- `heard the chirps … (… ms) from where they were played`. With a cable, less than 2 ms is
  good. With a microphone add 3 ms for each metre of air. All four should be the same.
- `input 1: loudest …`: the noise in a quiet room should be below about -50 dBFS.

If the chirps come out slow, broken up or not at all, and the sound card is a USB one: note
its name, choose the built-in sound in Media, and go on with that. In a virtual machine a USB
sound card ran at an eighth of its speed on a USB 3 port, so this may happen.

## 3. Sound output

1. PowerDAW ▸ **New session…**, name it `Test`, **Create**.
2. Track ▸ **Add MIDI track…**, leave *ACE Reasonable Synth* chosen, **Add**.
3. Double-click in the empty track. A box appears. Double-click the box: the piano roll opens.
4. Click the keys at its left side. You hear a tone.
5. Double-click a few times in the grid to add notes. In the session window click on the ruler just
   before the box, then press Space. The notes play in both ears.

*Note:* crackling, wrong pitch or speed, one ear only, and how long after the click a tone comes.
About a quarter of a second is what the virtual machine had.

## 4. Record

1. Track ▸ **Add audio track…**, *Number of tracks* 2, **Add**.
2. Window ▸ **Mixer**. The microphone is usually on **Input 1**, so choose *Input 1* in the
   **Input** menu of both Audio 1 and Audio 2.
3. In the session window, click **Record** in the header of Audio 1. Talk: the meter
   at the right end of that header moves. If the lamp on top of it lights, the input is too loud.
   You don't hear yourself through PowerDAW, unless Transport ▸ **Hear armed tracks** is on.
4. Click **Record** in the bar at the top, then **Play**. Clap about once a second for ten
   seconds. **Stop**.
5. Click **Record** in the header of Audio 1 again to switch it off, then **Go to start**, **Play**.

*Should happen:* a blue box with your claps in it, and they sound clean.
*Note:* no meter, an empty box, noise, hum, crackling, wrong pitch, or only one channel.
The input's volume is in Media, under the card's name ▸ **Input**.

## 5. Does it land in time?

1. Speakers on, microphone next to one of them (or the cable from output to input).
2. Click **Record** in the header of Audio 2 only. Then **Go to start**, **Record** at the top,
   **Play**. Let your claps play through the speaker for ten seconds. **Stop**.
3. Click on the ruler just before a clap, then View ▸ **Zoom in** (Alt and +) about ten times.

*Should happen:* the clap in Audio 2 is right below the same one in Audio 1.
*Note:* how far apart they are on the ruler, whether Audio 2 is early or late, and whether the
first and the last clap are the same distance apart. If that grows, the input and output run at
different speeds; it's likely when they are two different devices.

## 6. More than two inputs

1. Choose the card in Media for input and output, then start PowerDAW again.
2. Add as many mono tracks as the card has inputs. Track 1 gets Input 1, and so on.
3. Click **Record** in each header, and speak into one input after another.

*Should happen:* each input moves its own meter only, and the menus go up to the card's last input.
*Note:* the card's name, how many inputs the menu lists, and inputs in the wrong order.

## 7. USB MIDI keyboard

1. Plug it in before you start PowerDAW, and add a MIDI track.
2. In the Mixer, the track's **Input** menu should offer the keyboard and have it chosen.
3. Play. You hear the synth, late (see step 3), but no note may hang.
4. Click **Record** in the track's header, record a few bars as in step 4, and play them back. Look at
   them in the piano roll.
5. Pull the plug while PowerDAW runs, wait five seconds, and plug it in again. Does it still play?

*Note:* the keyboard's name, missing notes, hanging notes, pedal or pitch wheel that do nothing.

## 8. Under load

1. Add ten more audio tracks, and with **Add plugin…** in the Mixer an *ACE Reverb* to eight of them.
2. Press Space. While it plays, move and resize windows, scroll and zoom, start GLTeapot
   (Deskbar ▸ Demos), and copy a big folder.
3. Quit PowerDAW, save, then `powerdaw-diagnose --no-sound`. Under "System log" the last line
   with `PowerDAW audio: stopped after …` says how many cycles were `late`: each one is a dropout.

*Note:* what you did when it crackled.

## 9. A long take

1. Record one or two tracks for at least 30 minutes, longer if you can. Leave the computer alone,
   then use it for something else for a while.
2. **Stop**. Play the first and the last minute.

*Should happen:* one box as long as you recorded, sound to the very end.
*Note:* the time it stopped at if it did, gaps, and whether PowerDAW got slow.

## 10. Save and export

1. File ▸ **Save**, then File ▸ **Export…**, **Export**. Open the file in MediaPlayer.
2. Quit, start again, open the session from **Recent sessions**.

*Should happen:* the file sounds like the session, and the session looks as you left it.

## 11. Newer features

Work on a copy: File ▸ **Save as…**. Any of these, in any order:

1. Drag over empty space to select several regions, and drag them to another bar. Alt+Z.
2. Region ▸ **Stretch and pitch…** on a recording, 120 %. Does it sound right?
3. Set **Snap to** to Bar, turn on **Metronome** and Transport ▸ **Count-in**, and record a few bars.
   Do the claps lie on the bar lines?
4. Select a region, Transport ▸ **Punch in and out**, and record over it. Only that part is replaced.
5. In the Mixer, put two tracks in a group with the **Group** menu, and move one fader.
6. File ▸ **Export…**, *Each track and bus, as its own file*.
7. While a session with many tracks plays, add a track, a plugin and a connection. Does it crackle?
8. If you have a MIDI controller with faders: Window ▸ **Control surfaces…**, add it, choose its
   ports, and move its faders and buttons. If it has motors, do they follow the mixer?
9. Window ▸ **Video…** with a film. Does the picture follow when you play, and when you click
   on the ruler?
10. `pkgman install namku rktuner` (from the Spritz Depot repository), then add them with
    **Add plugin…**. Do their own controls show, and do the knobs do what they say?

11. Hold Alt and drag over a few tracks to select part of them. Alt+C, click the ruler somewhere
    else, Alt+V.
12. Drag along the time ruler to make a loop, turn on **Loop** and play. Drag an end of the green bar.
13. Drag a track by its name to another place. Try View ▸ **Fit session**, and in the Mixer
    View ▸ **Narrow strips**.
14. File ▸ **Clean up unused files…**. Do the files in the folder `dead` belong there, and does
    the session still play as before?

*Note:* clicks that sound uneven, and claps that are always early or late by the same amount.

## At the end

Run `powerdaw-diagnose` once more. Read the text file: it holds the system's and sound card's
details, no recordings. It is sent nowhere; pass it on together with your notes:

    Computer:
    Sound card or interface, and how it's connected:
    Steps that worked:
    Steps that didn't, and what happened:
    Step 5: claps ___ ms apart, Audio 2 early / late
