/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: cut, copy, paste and
 * duplicate for regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "clipboard.h"
#include "fades.h"

#include <Beep.h>
#include <Message.h>

#include "ardour/playlist.h"
#include "ardour/region.h"
#include "ardour/region_factory.h"
#include "ardour/session.h"
#include "ardour/track.h"

using namespace ARDOUR;

typedef std::shared_ptr<Region> RegionPtr;
typedef std::shared_ptr<Track>  TrackPtr;

static RegionPtr            sRegion; // on no playlist
static std::weak_ptr<Track> sFrom;

/* a copy; one of a MIDI region gets notes of its own */
static RegionPtr
CopyOf (RegionPtr const& reg)
{
	RegionPtr copy = RegionFactory::create (reg, true, reg->data_type () == DataType::MIDI);
	if (copy && copy->whole_file ()) {
		/* what stands for a whole new file: a playlist would add a copy of it, not it */
		copy = RegionFactory::create (copy, copy->derive_properties ());
	}
	return copy;
}

static void
Add (Session* session, const char* name, TrackPtr const& to, RegionPtr const& reg, timepos_t const& at, BMessenger done, uint32 what)
{
	std::shared_ptr<Playlist> pl = to->playlist ();
	EditPlaylists (session, name, { pl }, [pl, reg, at] {
		pl->add_region (reg, at);
		RaiseIfHidden (reg);
	});
	BMessage select (what);
	select.AddString ("id", reg->id ().to_s ().c_str ());
	done.SendMessage (&select);
}

void
CopyRegion (TrackPtr track, RegionPtr reg)
{
	sRegion = CopyOf (reg);
	sFrom   = track;
}

void
CutRegion (Session* session, TrackPtr track, RegionPtr reg)
{
	CopyRegion (track, reg);
	if (!sRegion) {
		return;
	}
	std::shared_ptr<Playlist> pl = track->playlist ();
	EditPlaylists (session, "cut region", { pl }, [pl, reg] { pl->remove_region (reg); });
}

void
PasteRegion (Session* session, TrackPtr to, samplepos_t at, BMessenger done, uint32 what)
{
	if (sRegion && (!to || to->data_type () != sRegion->data_type ())) {
		to = sFrom.lock ();
		if (to && !session->route_by_id (to->id ())) {
			to.reset (); // removed since
		}
	}
	RegionPtr reg = sRegion && to ? CopyOf (sRegion) : NULL;
	if (!reg) {
		beep ();
		return;
	}
	/* MIDI regions keep their place in bars and beats */
	timepos_t pos (at);
	Add (session, "paste region", to, reg, reg->data_type () == DataType::MIDI ? timepos_t (pos.beats ()) : pos, done, what);
}

void
DuplicateRegion (Session* session, TrackPtr track, RegionPtr reg, BMessenger done, uint32 what)
{
	RegionPtr copy = CopyOf (reg);
	if (copy) {
		Add (session, "duplicate region", track, copy, reg->position () + reg->length (), done, what);
	}
}

void
ClearClipboard ()
{
	sRegion.reset ();
	sFrom.reset ();
}
