/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the regions selected in the
 * timeline, and what is done to all of them. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "selection.h"
#include "clipboard.h"
#include "fades.h"

#include <Message.h>

#include <algorithm>
#include <map>
#include <set>

#include "ardour/playlist.h"
#include "ardour/region.h"
#include "ardour/session.h"
#include "ardour/track.h"

using namespace ARDOUR;

typedef std::shared_ptr<Region>   RegionPtr;
typedef std::shared_ptr<Track>    TrackPtr;
typedef std::shared_ptr<Playlist> PlaylistPtr;

bool
IsIn (RegionSelection const& selection, RegionPtr const& region)
{
	return std::any_of (selection.begin (), selection.end (), [&] (RegionOnTrack const& r) { return r.region == region; });
}

RegionSelection
StillThere (RegionSelection const& selection)
{
	RegionSelection                        out;
	std::map<TrackPtr, std::set<RegionPtr> > on; // region_list () copies: once for each track
	for (auto const& r : selection) {
		auto it = on.find (r.track);
		if (it == on.end ()) {
			it = on.insert ({ r.track, {} }).first;
			if (r.track->playlist ()) {
				std::shared_ptr<RegionList> regions = r.track->playlist ()->region_list ();
				it->second.insert (regions->begin (), regions->end ());
			}
		}
		if (it->second.count (r.region)) {
			out.push_back (r);
		}
	}
	return out;
}

static void
AddOnce (std::vector<PlaylistPtr>& to, PlaylistPtr const& pl)
{
	if (std::find (to.begin (), to.end (), pl) == to.end ()) {
		to.push_back (pl);
	}
}

std::vector<PlaylistPtr>
PlaylistsOf (RegionSelection const& selection)
{
	std::vector<PlaylistPtr> out;
	for (auto const& r : selection) {
		AddOnce (out, r.track->playlist ());
	}
	return out;
}

samplepos_t
FirstPosition (RegionSelection const& selection)
{
	samplepos_t first = max_samplepos;
	for (auto const& r : selection) {
		first = std::min (first, r.region->position_sample ());
	}
	return first;
}

void
TellSelect (BMessenger done, uint32 what, std::vector<RegionPtr> const& regions)
{
	BMessage select (what);
	for (auto const& r : regions) {
		select.AddString ("id", r->id ().to_s ().c_str ());
	}
	done.SendMessage (&select);
}

/* hidden altogether by a higher region that isn't one of these */
static bool
IsHiddenByOther (RegionPtr const& reg, RegionSelection const& these)
{
	std::shared_ptr<RegionList> regions = reg->playlist ()->region_list ();
	return std::any_of (regions->begin (), regions->end (), [&] (RegionPtr const& r) {
		return r->layer () > reg->layer () && r->position_sample () <= reg->position_sample ()
		       && r->position_sample () + r->length_samples () >= reg->position_sample () + reg->length_samples () && !IsIn (these, r);
	});
}

void
MoveRegions (Session* session, RegionSelection const& selection, std::vector<TrackPtr> const& to, RegionPtr const& dragged, samplepos_t by, BMessenger done, uint32 what)
{
	struct Move {
		RegionPtr   from, to; // the same one, or a copy for another track
		PlaylistPtr a, b;
	};
	std::vector<Move>        moves;
	std::vector<PlaylistPtr> playlists;
	bool                     copied = false;
	std::set<RegionPtr>      there;
	for (auto const& r : StillThere (selection)) {
		there.insert (r.region);
	}
	for (size_t i = 0; i < selection.size (); ++i) {
		if (!there.count (selection[i].region) || !to[i]->playlist ()) {
			continue;
		}
		Move m { selection[i].region, selection[i].region, selection[i].track->playlist (), to[i]->playlist () };
		if (m.a != m.b) {
			/* a copy goes to the other track, so undo finds the original untouched */
			m.to   = CopyOf (m.from, false);
			copied = true;
		}
		AddOnce (playlists, m.a);
		AddOnce (playlists, m.b);
		moves.push_back (m);
	}
	if (moves.empty ()) {
		return;
	}
	/* those that lie over each other stay in that order */
	std::stable_sort (moves.begin (), moves.end (), [] (Move const& x, Move const& y) { return x.from->layer () < y.from->layer (); });
	EditPlaylists (session, moves.size () > 1 ? "move regions" : "move region", playlists, [&] {
		RegionSelection stay;
		/* the same for all MIDI regions, so that they stay in step to the tick */
		const Temporal::Beats beats = timepos_t (dragged->position_sample () + by).beats () - dragged->position ().beats ();
		for (auto const& m : moves) {
			timepos_t at (m.from->position_sample () + by);
			if (m.from->data_type () == DataType::MIDI) {
				at = timepos_t (std::max (Temporal::Beats (), m.from->position ().beats () + beats));
			}
			if (m.a == m.b) {
				m.from->set_position (at);
				stay.push_back ({ NULL, m.from });
			} else {
				m.b->add_region (m.to, at);
				m.a->remove_region (m.from);
			}
		}
		for (auto const& r : stay) {
			if (IsHiddenByOther (r.region, stay)) {
				r.region->playlist ()->raise_region_to_top (r.region);
			}
		}
	});
	if (copied) {
		std::vector<RegionPtr> now;
		for (auto const& m : moves) {
			now.push_back (m.to);
		}
		TellSelect (done, what, now);
	}
}

void
DeleteRegions (Session* session, RegionSelection const& selection, const char* name)
{
	RegionSelection there = StillThere (selection);
	if (there.empty ()) {
		return;
	}
	EditPlaylists (session, name, PlaylistsOf (there), [&there] {
		for (auto const& r : there) {
			r.track->playlist ()->remove_region (r.region);
		}
	});
}

void
SplitRegions (Session* session, RegionSelection const& selection, samplepos_t at)
{
	RegionSelection hit;
	for (auto const& r : StillThere (selection)) {
		if (r.region->position_sample () < at && r.region->position_sample () + r.region->length_samples () > at) {
			hit.push_back (r);
		}
	}
	if (hit.empty ()) {
		return;
	}
	EditPlaylists (session, hit.size () > 1 ? "split regions" : "split region", PlaylistsOf (hit), [&hit, at] {
		for (auto const& r : hit) {
			r.track->playlist ()->split_region (r.region, timepos_t (at));
		}
		for (auto const& pl : PlaylistsOf (hit)) {
			JoinSplit (pl, at);
		}
	});
}

void
MuteRegions (Session* session, RegionSelection const& selection, bool mute)
{
	RegionSelection there = StillThere (selection);
	if (there.empty ()) {
		return;
	}
	EditPlaylists (session, mute ? "mute" : "unmute", PlaylistsOf (there), [&there, mute] {
		for (auto const& r : there) {
			r.region->set_muted (mute);
		}
	});
}
