/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: cut, copy, paste and
 * duplicate for regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "clipboard.h"
#include "fades.h"

#include <Beep.h>
#include <algorithm>
#include <vector>

#include "pbd/failed_constructor.h"

#include "ardour/playlist.h"
#include "ardour/region.h"
#include "ardour/region_factory.h"
#include "ardour/session.h"
#include "ardour/track.h"

using namespace ARDOUR;

typedef std::shared_ptr<Region> RegionPtr;
typedef std::shared_ptr<Track>  TrackPtr;

/* one region of a copied selection, and how far it is from the first one: in samples, or
 * for a MIDI region in beats, which keeps its place in the bar */
struct Piece {
	RegionPtr            region; // on no playlist
	std::weak_ptr<Track> from;
	samplepos_t          samples;
	Temporal::Beats      beats;
};

static std::vector<Piece> sPieces;

RegionPtr
CopyOf (RegionPtr const& reg, bool own_notes)
{
	RegionPtr copy;
	try {
		copy = RegionFactory::create (reg, true, own_notes && reg->data_type () == DataType::MIDI);
	} catch (failed_constructor const&) {
		return copy; // no file for its notes: the disk is full
	}
	if (copy && copy->whole_file ()) {
		/* what stands for a whole new file: a playlist would add a copy of it, not it */
		copy = RegionFactory::create (copy, copy->derive_properties ());
	}
	return copy;
}

static const char* const kNotCopied = "Not everything could be copied, so nothing was changed. The disk may be full.";

/* the lower ones first: pasting puts each new one on top. None if one can't be copied. */
static std::vector<Piece>
PiecesOf (RegionSelection selection)
{
	std::stable_sort (selection.begin (), selection.end (),
	                  [] (RegionOnTrack const& a, RegionOnTrack const& b) { return a.region->layer () < b.region->layer (); });
	std::vector<Piece> out;
	timepos_t          first;
	for (auto const& r : selection) {
		first = &r == &selection[0] ? r.region->position () : std::min (first, r.region->position ());
	}
	for (auto const& r : selection) {
		timepos_t at = r.region->position ();
		RegionPtr copy = CopyOf (r.region);
		if (!copy) {
			Warn (kNotCopied);
			return {};
		}
		out.push_back ({ copy, r.track, at.samples () - first.samples (), at.beats () - first.beats () });
	}
	return out;
}

/* Puts these regions (not copies of them) in with the first one at a position. to: the
 * track for all of them, or NULL for their own. False if no track is left. */
static bool
Add (Session* session, const char* name, std::vector<Piece> const& pieces, TrackPtr to, timepos_t const& at, BMessenger done, uint32 what)
{
	RegionSelection        added;
	std::vector<timepos_t> places;
	std::vector<RegionPtr> regions;
	for (auto const& p : pieces) {
		TrackPtr track = to ? to : p.from.lock ();
		if (!track || !session->route_by_id (track->id ())) {
			continue; // removed since
		}
		added.push_back ({ track, p.region });
		regions.push_back (p.region);
		places.push_back (p.region->data_type () == DataType::MIDI ? timepos_t (at.beats () + p.beats) : timepos_t (at.samples () + p.samples));
	}
	if (added.empty ()) {
		return false;
	}
	EditPlaylists (session, name, PlaylistsOf (added), [&] {
		for (size_t i = 0; i < added.size (); ++i) {
			added[i].track->playlist ()->add_region (added[i].region, places[i]);
		}
	});
	TellSelect (done, what, regions);
	return true;
}

bool
CopyRegions (RegionSelection const& selection)
{
	std::vector<Piece> pieces = PiecesOf (StillThere (selection));
	if (pieces.empty ()) {
		return false;
	}
	sPieces = pieces;
	return true;
}

void
CutRegions (Session* session, RegionSelection const& selection)
{
	if (CopyRegions (selection)) {
		DeleteRegions (session, selection, selection.size () > 1 ? "cut regions" : "cut region");
	}
}

void
PasteRegions (Session* session, TrackPtr to, samplepos_t at, BMessenger done, uint32 what)
{
	std::vector<Piece> pieces;
	for (auto const& p : sPieces) {
		if (to && (to->data_type () != p.region->data_type () || p.from.lock () != sPieces[0].from.lock ())) {
			to.reset ();
		}
	}
	for (auto const& p : sPieces) {
		TrackPtr track = to ? to : p.from.lock ();
		if (track && session->route_by_id (track->id ())) { // else it was removed: no copy, which can be a new MIDI file
			RegionPtr copy = CopyOf (p.region);
			if (!copy) {
				Warn (kNotCopied);
				return;
			}
			pieces.push_back ({ copy, p.from, p.samples, p.beats });
		}
	}
	if (!Add (session, pieces.size () > 1 ? "paste regions" : "paste region", pieces, to, timepos_t (at), done, what)) {
		beep ();
	}
}

void
DuplicateRegions (Session* session, RegionSelection const& selection, BMessenger done, uint32 what)
{
	RegionSelection there = StillThere (selection);
	if (there.empty ()) {
		return;
	}
	timepos_t end = there[0].region->end_position ();
	for (auto const& r : there) {
		end = std::max (end, r.region->end_position ());
	}
	Add (session, there.size () > 1 ? "duplicate regions" : "duplicate region", PiecesOf (there), NULL, end, done, what);
}

/* ---- areas ---------------------------------------------------------------------- */

static std::vector<Piece>
PiecesOf (Area const& area)
{
	std::vector<Piece>    out;
	const Temporal::Beats first = timepos_t (area.start).beats ();
	for (auto const& track : area.tracks) {
		if (!track->playlist ()) {
			continue;
		}
		RegionList regions (*track->playlist ()->region_list ());
		regions.sort ([] (RegionPtr const& a, RegionPtr const& b) { return a->layer () < b->layer (); });
		for (auto const& r : regions) {
			const samplepos_t from = r->position_sample (), to = from + r->length_samples ();
			if (to <= area.start || from >= area.end) {
				continue;
			}
			RegionPtr copy = CopyOf (r);
			if (!copy) {
				Warn (kNotCopied);
				return {};
			}
			copy->set_locked (false); // or it can't be cut
			copy->set_position (r->position ());
			if (from < area.start) {
				copy->cut_front (timepos_t (area.start));
			}
			if (to > area.end) {
				copy->cut_end (timepos_t (area.end));
			}
			const samplepos_t at = std::max (from, area.start);
			out.push_back ({ copy, track, at - area.start, std::max (Temporal::Beats (), timepos_t (at).beats () - first) });
		}
	}
	return out;
}

bool
CopyArea (Area const& area)
{
	std::vector<Piece> pieces = PiecesOf (area);
	if (pieces.empty ()) {
		beep ();
		return false;
	}
	sPieces = pieces;
	return true;
}

void
DeleteArea (Session* session, Area const& area, const char* name)
{
	std::vector<std::shared_ptr<Playlist> > playlists;
	for (auto const& track : area.tracks) {
		std::shared_ptr<Playlist> pl = track->playlist ();
		if (!pl || std::find (playlists.begin (), playlists.end (), pl) != playlists.end ()) {
			continue;
		}
		RegionList regions (*pl->region_list ());
		if (std::any_of (regions.begin (), regions.end (), [&area] (RegionPtr const& r) {
			    return r->position_sample () < area.end && r->position_sample () + r->length_samples () > area.start;
		    })) {
			playlists.push_back (pl);
		}
	}
	if (playlists.empty ()) {
		return;
	}
	EditPlaylists (session, name, playlists, [&] {
		for (auto const& pl : playlists) {
			for (samplepos_t edge : { area.start, area.end }) {
				const RegionList regions (*pl->region_list ()); // splitting changes it
				for (auto const& r : regions) {
					if (r->position_sample () < edge && r->position_sample () + r->length_samples () > edge) {
						pl->split_region (r, timepos_t (edge));
					}
				}
			}
			const RegionList regions (*pl->region_list ());
			for (auto const& r : regions) {
				/* by its middle: a MIDI region's ends are on ticks, not on the area's samples */
				const samplepos_t middle = r->position_sample () + r->length_samples () / 2;
				if (middle >= area.start && middle < area.end) {
					pl->remove_region (r);
				}
			}
		}
	});
}

void
CutArea (Session* session, Area const& area)
{
	if (CopyArea (area)) {
		DeleteArea (session, area, "cut area");
	}
}

void
DuplicateArea (Session* session, Area const& area, BMessenger done, uint32 what)
{
	if (!Add (session, "duplicate area", PiecesOf (area), NULL, timepos_t (area.end), done, what)) {
		beep ();
	}
}

void
ClearClipboard ()
{
	sPieces.clear ();
}
