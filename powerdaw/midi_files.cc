/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: standard MIDI files.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "midi_files.h"
#include "app.h"
#include "plugins.h"
#include "session_save.h"

#include <Entry.h>
#include <File.h>
#include <FilePanel.h>
#include <NodeInfo.h>
#include <Path.h>
#include <Window.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <glibmm.h>

#include "pbd/basename.h"
#include "pbd/stateful.h"

#include "ardour/midi_playlist.h"
#include "ardour/midi_region.h"
#include "ardour/midi_track.h"
#include "ardour/session.h"
#include "evoral/EventSink.h"
#include "evoral/SMF.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using namespace Temporal;

/* ---- reading --------------------------------------------------------------------- */

/* from where the file stands, an event the engine will import */
static bool
HasEvents (Evoral::SMF const& smf)
{
	uint32_t           delta, size = 4;
	uint8_t*           buf = (uint8_t*)malloc (size);
	Evoral::event_id_t id;
	int                got;
	while ((got = smf.read_event (&delta, &size, &buf, &id)) == 0) {}
	free (buf);
	return got > 0;
}

std::vector<std::string>
MidiFileParts (std::string const& path)
{
	const std::string        base = PBD::basename_nosuffix (path);
	std::vector<std::string> parts, names;
	Evoral::SMF              smf;
	if (smf.open (path, 1, false) != 0) {
		return parts;
	}
	if (smf.smf_format () == 0) {
		smf.seek_to_start ();
		if (HasEvents (smf)) {
			parts.push_back (base);
		}
	} else if (smf.smf_format () == 1) {
		smf.track_names (names);
		for (size_t n = 0; n < names.size (); ++n) {
			if (smf.seek_to_track (n + 1) != 0 || !HasEvents (smf)) {
				continue;
			}
			std::string number = std::to_string (n + 1);
			if (names.size () == 1) {
				parts.push_back (base);
			} else if (names[n].empty () || names[n] == "t" + number) { // it has none
				parts.push_back (base + " " + number);
			} else {
				std::replace (names[n].begin (), names[n].end (), '/', '-'); // the engine wants none in a region's name
				parts.push_back (names[n]);
			}
		}
	}
	return parts;
}

void
AdoptTempo (Session* session, std::string const& path, samplepos_t at)
{
	std::shared_ptr<RouteList const> routes = session->get_routes ();
	for (auto const& r : *routes) {
		std::shared_ptr<Track> track = std::dynamic_pointer_cast<Track> (r);
		if (track && track->playlist () && track->playlist ()->n_regions () > 0) {
			return;
		}
	}
	TempoMap::SharedPtr now (TempoMap::fetch ());
	Evoral::SMF         smf;
	bool                provided = false;
	if (now->n_tempos () != 1 || now->n_meters () != 1
	    || fabs (now->tempo_at (timepos_t (0)).quarter_notes_per_minute () - 120) > 0.005
	    || !(Meter (now->meter_at (timepos_t (0))) == Meter (4, 4)) || smf.open (path, 1, false) != 0) {
		return;
	}
	std::shared_ptr<TempoMap> theirs = smf.tempo_map (provided);
	if (!theirs || !provided || (at != 0 && (theirs->n_tempos () != 1 || theirs->n_meters () != 1))) {
		return;
	}
	TempoMap::WritableSharedPtr map (TempoMap::write_copy ());
	XMLNode*                    before = &map->get_state ();
	XMLNode*                    after  = &theirs->get_state ();
	if (map->set_state (*after, PBD::Stateful::current_state_version) != 0) {
		TempoMap::abort_update ();
		delete before;
		delete after;
		return;
	}
	session->begin_reversible_command ("tempo");
	TempoMap::update (map);
	TempoMap::fetch ();
	session->add_command (new TempoCommand ("tempo", before, after));
	session->commit_reversible_command ();
}

/* ---- writing --------------------------------------------------------------------- */

namespace {
struct Event {
	int64_t              tick;
	std::vector<uint8_t> bytes;
};

/* collects what a region or playlist plays */
struct Events : public Evoral::EventSink<samplepos_t> {
	Events (Beats const& s) : start (s) {}
	uint32_t write (samplepos_t at, Evoral::EventType, uint32_t size, const uint8_t* buf) override
	{
		if (size > 0) {
			Add (timepos_t (at).beats (), std::vector<uint8_t> (buf, buf + size));
		}
		return size;
	}
	void Add (Beats const& at, std::vector<uint8_t> const& bytes)
	{
		list.push_back ({ std::max<int64_t> (0, (at - start).to_ticks ()), bytes });
	}

	Beats              start;
	std::vector<Event> list;
};
}

static void
AddNumber (std::vector<uint8_t>& to, uint32_t n) // a variable length quantity
{
	for (int shift = 28; shift > 0; shift -= 7) {
		if (n >> shift) {
			to.push_back (0x80 | ((n >> shift) & 0x7f));
		}
	}
	to.push_back (n & 0x7f);
}

static void
AddTempo (Events& events, Beats const& at, Tempo const& tempo)
{
	uint32_t us = std::min<double> (0xffffff, round (60e6 / tempo.quarter_notes_per_minute ()));
	events.Add (at, { 0xff, 0x51, 3, uint8_t (us >> 16), uint8_t (us >> 8), uint8_t (us) });
}

static void
AddMeter (Events& events, Beats const& at, Meter const& meter)
{
	events.Add (at, { 0xff, 0x58, 4, uint8_t (meter.divisions_per_bar ()), uint8_t (log2 (meter.note_value ())), 24, 8 });
}

/* A file of type 0: its track's name, the tempos and time signatures from events.start
 * to the end, and the events. */
static bool
WriteFile (const char* path, std::string const& name, Events const& played, Beats const& end)
{
	TempoMap::SharedPtr map (TempoMap::fetch ());
	Events              all (played.start);
	std::vector<uint8_t> title = { 0xff, 0x03 };
	AddNumber (title, name.size ());
	title.insert (title.end (), name.begin (), name.end ());
	all.Add (all.start, title);
	AddMeter (all, all.start, map->meter_at (timepos_t (all.start)));
	AddTempo (all, all.start, map->tempo_at (timepos_t (all.start)));
	for (auto const& m : map->meters ()) {
		if (m.beats () > all.start && m.beats () < end) {
			AddMeter (all, m.beats (), m);
		}
	}
	/* shortcut: a tempo ramp is written as its first tempo. Write steps once PowerDAW can make ramps. */
	for (auto const& t : map->tempos ()) {
		if (t.beats () > all.start && t.beats () < end) {
			AddTempo (all, t.beats (), t);
		}
	}
	all.list.insert (all.list.end (), played.list.begin (), played.list.end ());
	std::stable_sort (all.list.begin (), all.list.end (), [] (Event const& a, Event const& b) { return a.tick < b.tick; });
	all.list.push_back ({ std::max ((end - all.start).to_ticks (), all.list.back ().tick), { 0xff, 0x2f, 0 } });

	std::vector<uint8_t> track;
	int64_t              last = 0;
	for (Event const& e : all.list) {
		AddNumber (track, e.tick - last);
		last = e.tick;
		if (e.bytes[0] == 0xf0) { // system exclusive, with its length
			track.push_back (0xf0);
			AddNumber (track, e.bytes.size () - 1);
			track.insert (track.end (), e.bytes.begin () + 1, e.bytes.end ());
		} else {
			track.insert (track.end (), e.bytes.begin (), e.bytes.end ());
		}
	}
	const uint32_t       size = track.size ();
	std::vector<uint8_t> head = { 'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 0, 0, 1, uint8_t (ticks_per_beat >> 8), uint8_t (ticks_per_beat & 0xff),
	                              'M', 'T', 'r', 'k', uint8_t (size >> 24), uint8_t (size >> 16), uint8_t (size >> 8), uint8_t (size) };

	/* beside the old file, which stays if the disk is full */
	const std::string part = std::string (path) + ".part";
	BFile             file (part.c_str (), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	bool ok = file.InitCheck () == B_OK && file.Write (head.data (), head.size ()) == (ssize_t)head.size ()
	          && file.Write (track.data (), size) == (ssize_t)size && file.Sync () == B_OK;
	BNodeInfo (&file).SetType ("audio/midi");
	file.Unset ();
	if (!ok || rename (part.c_str (), path) != 0) {
		BEntry (part.c_str ()).Remove ();
		return false;
	}
	return true;
}

static std::weak_ptr<Track>  sTrack;
static std::weak_ptr<Region> sRegion;
static bool                  sWholeTrack;

void
ShowExportMidi (std::shared_ptr<Track> track, std::shared_ptr<Region> region)
{
	static BFilePanel* panel = NULL;
	if (!panel) {
		BMessage chosen (kMsgSaveMidi);
		panel = new BFilePanel (B_SAVE_PANEL, NULL, NULL, B_FILE_NODE, false, &chosen);
	}
	sTrack      = track;
	sRegion     = region;
	sWholeTrack = !region;
	panel->Window ()->SetTitle (region ? "PowerDAW: Export MIDI region" : "PowerDAW: Export MIDI track");
	std::string name = region ? region->name () : track->name ();
	std::replace (name.begin (), name.end (), '/', '-');
	panel->SetSaveText ((name + ".mid").c_str ());
	panel->Show ();
	EnableSaveButton (panel);
}

std::string
WriteMidiFile (std::shared_ptr<Track> track, std::shared_ptr<Region> of_track, std::string const& path)
{
	std::shared_ptr<MidiRegion> region = std::dynamic_pointer_cast<MidiRegion> (of_track);
	TempoMap::fetch ();
	Events events (region ? region->position ().beats () : Beats ());
	Beats  end;
	if (region) {
		region->render (events, 0, Sustained, NULL);
		end = region->end_position ().beats ();
	} else {
		std::shared_ptr<MidiTrack>    midi     = std::dynamic_pointer_cast<MidiTrack> (track);
		std::shared_ptr<MidiPlaylist> playlist = std::dynamic_pointer_cast<MidiPlaylist> (midi->playlist ());
		playlist->render (&midi->playback_filter ()); // as the engine does before it plays
		RTMidiBuffer const& played = *playlist->rendered ();
		for (size_t i = 0; i < played.size (); ++i) {
			uint32_t       size;
			uint8_t const* bytes = played.bytes (played[i], size);
			events.write (played[i].timestamp, Evoral::MIDI_EVENT, size, bytes);
		}
		end = playlist->get_extent ().second.beats ();
	}
	if (events.list.empty ()) {
		return region ? "There is nothing to export: the region has no notes that can be heard."
		              : "There is nothing to export: the track has no notes that can be heard.";
	}
	if (!WriteFile (path.c_str (), region ? region->name () : track->name (), events, end)) {
		return "\"" + Glib::path_get_basename (path) + "\" could not be written. The disk may be full or read-only.";
	}
	return "";
}

void
ExportMidi (BMessage const* msg)
{
	std::shared_ptr<Track>  track  = sTrack.lock ();
	std::shared_ptr<Region> region = sRegion.lock ();
	entry_ref               folder;
	BString                 name;
	if ((sWholeTrack ? !track : !region) || msg->FindRef ("directory", &folder) != B_OK || msg->FindString ("name", &name) != B_OK) {
		return; // closed or deleted while the panel was open
	}
	BPath path (&folder);
	path.Append (name);
	const std::string problem = WriteMidiFile (track, region, path.Path ());
	if (!problem.empty ()) {
		Warn (problem.c_str ());
	}
}
