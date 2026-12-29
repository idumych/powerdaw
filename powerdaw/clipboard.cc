/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: cut, copy, paste and
 * duplicate for regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "clipboard.h"
#include "fades.h"

#include <Beep.h>
#include <algorithm>
#include <vector>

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
	RegionPtr copy = RegionFactory::create (reg, true, own_notes && reg->data_type () == DataType::MIDI);
	if (copy && copy->whole_file ()) {
		/* what stands for a whole new file: a playlist would add a copy of it, not it */
		copy = RegionFactory::create (copy, copy->derive_properties ());
	}
	return copy;
}

/* the lower ones first: pasting puts each new one on top */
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
		if (RegionPtr copy = CopyOf (r.region)) {
			out.push_back ({ copy, r.track, at.samples () - first.samples (), at.beats () - first.beats () });
		}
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

void
CopyRegions (RegionSelection const& selection)
{
	RegionSelection there = StillThere (selection);
	if (!there.empty ()) {
		sPieces = PiecesOf (there);
	}
}

void
CutRegions (Session* session, RegionSelection const& selection)
{
	CopyRegions (selection);
	DeleteRegions (session, selection, selection.size () > 1 ? "cut regions" : "cut region");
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
			if (RegionPtr copy = CopyOf (p.region)) {
				pieces.push_back ({ copy, p.from, p.samples, p.beats });
			}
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

void
ClearClipboard ()
{
	sPieces.clear ();
}
