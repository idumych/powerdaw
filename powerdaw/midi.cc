/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: MIDI regions in the
 * timeline. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "midi.h"

#include <View.h>

#include <algorithm>
#include <cmath>
#include <set>

#include "ardour/midi_region.h"
#include "ardour/midi_source.h"
#include "ardour/playlist.h"
#include "ardour/region_factory.h"
#include "ardour/session.h"
#include "ardour/smf_source.h"
#include "ardour/track.h"
#include "pbd/basename.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using Temporal::Beats;
using Temporal::BBT_Argument;
using Temporal::TempoMap;
using Temporal::timecnt_t;
using Temporal::timepos_t;

Beats
SourceOffset (std::shared_ptr<MidiRegion> const& reg)
{
	return reg->position ().beats () - reg->start ().beats ();
}

std::vector<NoteItem>
RegionNotes (std::shared_ptr<MidiRegion> const& reg)
{
	std::vector<NoteItem>      out;
	std::shared_ptr<MidiModel> model = reg->model ();
	if (!model) {
		return out;
	}
	Beats offset = SourceOffset (reg);
	Beats start  = reg->position ().beats ();
	Beats end    = reg->end_position ().beats ();

	MidiModel::ReadLock lock (model->read_lock ());
	for (auto const& n : model->notes ()) {
		Beats t = n->time () + offset;
		if (t >= start && t < end) {
			out.push_back (NoteItem { n, t, n->length (), n->note (), n->velocity (), n->channel () });
		}
	}
	return out;
}

uint64
NotesSignature (std::shared_ptr<Region> const& region)
{
	std::shared_ptr<MidiRegion> reg   = std::dynamic_pointer_cast<MidiRegion> (region);
	std::shared_ptr<MidiModel>  model = reg ? reg->model () : std::shared_ptr<MidiModel> ();
	if (!model) {
		return 0;
	}
	uint64              sig = 17;
	MidiModel::ReadLock lock (model->read_lock ());
	for (auto const& n : model->notes ()) {
		sig = sig * 31 + n->time ().to_ticks ();
		sig = sig * 31 + n->length ().to_ticks ();
		sig = sig * 31 + (n->note () << 16 | n->velocity () << 8 | n->channel ());
	}
	return sig;
}

void
DrawRegionNotes (BView* view, std::shared_ptr<Region> const& region, BRect r, BRect visible, double pixels_per_sample)
{
	std::shared_ptr<MidiRegion> reg = std::dynamic_pointer_cast<MidiRegion> (region);
	if (!reg || !visible.IsValid ()) {
		return;
	}
	std::vector<NoteItem> notes = RegionNotes (reg);
	if (notes.empty ()) {
		return;
	}
	int low = 127, high = 0;
	for (auto const& n : notes) {
		low  = std::min (low, n.pitch);
		high = std::max (high, n.pitch);
	}
	/* at least an octave high, so a single pitch doesn't fill the box */
	int missing = std::max (0, 11 - (high - low));
	low  -= missing / 2;
	high += missing - missing / 2;

	float                 top = r.top + 17, bottom = r.bottom - 3;
	float                 row = (bottom - top) / (high - low + 1);
	samplepos_t           pos = reg->position_sample ();
	TempoMap::SharedPtr   map = TempoMap::use ();
	view->SetHighColor (225, 235, 250);
	for (auto const& n : notes) {
		float left  = r.left + (map->sample_at (n.time) - pos) * pixels_per_sample;
		float right = r.left + (map->sample_at (n.time + n.length) - pos) * pixels_per_sample;
		float y     = top + (high - n.pitch) * row;
		BRect box (floorf (left), floorf (y), std::max (floorf (left) + 1, floorf (right) - 1),
		           std::max (floorf (y) + 1, floorf (y + row) - 1));
		box.right = std::min (box.right, r.right - 1);
		if (box.Intersects (visible)) {
			view->FillRect (box & visible);
		}
	}
}

void
CreateMidiRegion (Session* session, std::shared_ptr<Track> track, samplepos_t at)
{
	std::shared_ptr<Playlist> pl = track->playlist ();
	if (!pl || track->data_type () != DataType::MIDI) {
		return;
	}
	TempoMap::SharedPtr map   = TempoMap::fetch ();
	int                 bar   = map->bbt_at (timepos_t (at)).bars;
	Beats               start = map->quarters_at (BBT_Argument (bar, 1, 0));
	Beats               end   = map->quarters_at (BBT_Argument (bar + 4, 1, 0));

	std::shared_ptr<RegionList> regions = pl->region_list ();
	for (auto const& r : *regions) {
		if (r->position_sample () + r->length_samples () <= at) {
			start = std::max (start, r->end_position ().beats ());
		} else if (r->position_sample () > at) {
			end = std::min (end, r->position ().beats ());
		} else {
			return; // there's one here
		}
	}
	if (end <= start) {
		return;
	}

	std::shared_ptr<MidiSource> source = session->create_midi_source_by_stealing_name (track);
	if (!source) {
		return;
	}
	/* as Ardour does: a whole-file region for the source list, and the one on the track */
	PBD::PropertyList whole;
	whole.add (Properties::start, timepos_t (Temporal::BeatTime));
	whole.add (Properties::length, timecnt_t (end - start, timepos_t (start)));
	whole.add (Properties::automatic, true);
	whole.add (Properties::whole_file, true);
	whole.add (Properties::name, PBD::basename_nosuffix (source->name ()));
	std::shared_ptr<Region> file = RegionFactory::create (source, whole);

	PBD::PropertyList plist;
	plist.add (Properties::name, file->name ());
	std::shared_ptr<Region> region = RegionFactory::create (file, plist);

	session->begin_reversible_command ("create region");
	pl->clear_changes ();
	region->set_position (timepos_t (start));
	pl->add_region (region, timepos_t (start));
	session->add_stateful_diff_command (pl);
	session->commit_reversible_command ();
}

void
FixNegativeStart (Session* session, std::shared_ptr<Region> const& region)
{
	std::shared_ptr<MidiRegion> reg = std::dynamic_pointer_cast<MidiRegion> (region);
	if (!reg || !reg->start ().is_negative ()) {
		return;
	}
	/* MidiRegion::fix_negative_start () would do for one region, but it stretches
	 * the others that share the source (the other half of a split) */
	Beats shift = -reg->start ().beats ();
	reg->model ()->apply_diff_command_as_subcommand (*session, new MidiModel::ShiftCommand (reg->model (), "shift notes", shift));

	std::set<std::shared_ptr<Region> > sharing;
	RegionFactory::get_regions_using_source (reg->midi_source (), sharing);
	for (auto const& r : sharing) {
		if (r == region) {
			r->set_start (timepos_t (Beats ())); // the caller records its changes
		} else if (!r->whole_file ()) {
			r->clear_changes ();
			r->set_start (timepos_t (r->start ().beats () + shift));
			session->add_stateful_diff_command (r);
		}
	}
}
