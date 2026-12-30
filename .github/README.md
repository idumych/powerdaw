# PowerDAW

![PowerDAW: record it, mix it, the BeOS way](../powerdaw/hero.png)

A native digital audio workstation for Renku OS: [Ardour](https://ardour.org)'s engine with a
BeAPI interface, playing and recording through the Media Kit and routed in Cortex.

> **[Download PowerDAW 0.2.0](https://github.com/idumych/powerdaw/releases/tag/v0.2.0)** for Renku OS:
> `pkgman install ./powerdaw-0.2.0-1-x86_64.hpkg`, then Deskbar ▸ Applications ▸ PowerDAW.
> The arm64 package has only been tried in an emulator.

![Audio tracks, a synth track with its notes, and a volume curve](../powerdaw/shots/05-synth-and-automation.png)

![The mixer](../powerdaw/shots/06-mixer.png)

![View ▸ Modern look: the 3D stage over the timeline, with the track inspector](../powerdaw/shots/07-modern-look.png)

**An early release.** On Renku OS x86_64 it records and edits audio and MIDI, mixes with buses,
sends, LV2, VST3 and LADSPA plugins and automation, imports audio files, and exports to WAV, FLAC, Ogg and
mp3. It is tested mostly in virtual machines; an earlier build was tried on one real PC with on-board
sound. USB interfaces and MIDI devices are not proven yet, so keep copies of sessions that matter. [powerdaw/README.md](../powerdaw/README.md) says what works and what doesn't.

- `powerdaw/`: the native interface
- `libs/backends/mediakit/`: the Media Kit audio backend
- `tools/renku/`: configure script and headless tests
- everything else is Ardour 9.12, with small fixes to build on Renku

To build a package on Renku OS x86_64: `sh powerdaw/tools/build-hpkg.sh`

PowerDAW is a fork of Ardour under the same licence, GPL-2.0-or-later (see [COPYING](../COPYING)).
It is not affiliated with or endorsed by the Ardour project; please don't report its problems there.
Report them [here](https://github.com/idumych/powerdaw/issues), with the text file `powerdaw-diagnose` makes if it's
about sound; read it first, as it lists your hardware and system log.
