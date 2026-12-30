/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the session's markers.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "markers.h"
#include "app.h"

#include <Button.h>
#include <LayoutBuilder.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>

#include <algorithm>
#include <memory>
#include <mutex>

#include "pbd/command.h"
#include "pbd/xml++.h"

#include "ardour/location.h"
#include "ardour/session.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using Temporal::timepos_t;

/* ---- what the windows see ------------------------------------------------------ */

/* The engine deletes and changes its Locations on the app thread, under the windows'
 * threads: those get copies. */
static std::mutex                sLock;
static std::vector<Marker>       sMarkers;
static uint32                    sGeneration = 0;
static Session*                  sSession    = NULL;
static PBD::ScopedConnectionList sConnections;

static bool
IsPlain (Location const* l)
{
	return l->is_mark () && !(l->flags () & ~(Location::IsMark | Location::IsCDMarker));
}

struct Reader {
	std::vector<Marker> found;
	void Read (Locations::LocationList const& list)
	{
		for (Location const* l : list) {
			if (IsPlain (l)) {
				found.push_back ({ l->id ().to_s (), l->name (), l->start () });
			}
		}
	}
};

static void
Refresh ()
{
	Reader reader;
	if (sSession) {
		sSession->locations ()->apply (reader, &Reader::Read);
		std::stable_sort (reader.found.begin (), reader.found.end (), [] (Marker const& a, Marker const& b) { return a.at < b.at; });
	}
	std::lock_guard<std::mutex> lock (sLock);
	sMarkers.swap (reader.found);
	++sGeneration;
}

void
WatchMarkers (Session* session)
{
	sConnections.drop_connections ();
	sSession = session;
	if (session) {
		Locations*    l    = session->locations ();
		BeEventLoop*  loop = App::Get ()->EventLoop ();
		auto          some = [] (Location*) { Refresh (); };
		l->added.connect (sConnections, MISSING_INVALIDATOR, some, loop);
		l->removed.connect (sConnections, MISSING_INVALIDATOR, some, loop);
		l->changed.connect (sConnections, MISSING_INVALIDATOR, [] { Refresh (); }, loop);
		Location::name_changed.connect (sConnections, MISSING_INVALIDATOR, some, loop);
		Location::start_changed.connect (sConnections, MISSING_INVALIDATOR, some, loop);
		Location::changed.connect (sConnections, MISSING_INVALIDATOR, some, loop);
		Location::flags_changed.connect (sConnections, MISSING_INVALIDATOR, some, loop);
	}
	Refresh ();
}

std::vector<Marker>
Markers (uint32* generation)
{
	std::lock_guard<std::mutex> lock (sLock);
	if (generation) {
		*generation = sGeneration;
	}
	return sMarkers;
}

/* ---- changes -------------------------------------------------------------------- */

/* One marker or range from before to after; without a state it isn't there. Ardour's own command
 * puts all locations back: that would also take back a loop range made since, or cut the
 * session's end to where it was before the last recording. */
class LocationStep : public PBD::Command
{
public:
	LocationStep (PBD::ID const& id, XMLNode* before, XMLNode* after) : _id (id), _before (before), _after (after) {}

	void operator() () override { Set (_after.get ()); }
	void undo () override { Set (_before.get ()); }

	/* shortcut: adding and deleting can't be undone after the session is opened again, as
	 * the engine can only read back commands of its own; add one there if that is missed */
	bool can_save () const override { return _before && _after; }

	XMLNode& get_state () const override // as MementoCommand<Location> does
	{
		XMLNode* node = new XMLNode ("MementoCommand");
		node->set_property ("obj-id", _id.to_s ());
		node->set_property ("type-name", std::string ("ARDOUR::Location"));
		node->add_child_copy (*_before);
		node->add_child_copy (*_after);
		return *node;
	}

private:
	void Set (XMLNode const* state)
	{
		Session*   session   = App::Get ()->Session ();
		Locations* locations = session->locations ();
		Location*  l         = locations->get_location_by_id (_id);
		if (!state) {
			locations->remove (l);
		} else if (l) {
			l->set_state (*state, PBD::Stateful::current_state_version);
		} else {
			locations->add (new Location (*session, *state));
		}
		session->set_dirty ();
	}

	PBD::ID                  _id;
	std::unique_ptr<XMLNode> _before, _after;
};

void
AddLocationStep (Session* session, const char* name, PBD::ID const& id, XMLNode* before, XMLNode* after)
{
	session->begin_reversible_command (name);
	session->commit_reversible_command (new LocationStep (id, before, after));
	session->set_dirty ();
}

static Location*
Find (Session* session, std::string const& id)
{
	Location* l = session->locations ()->get_location_by_id (PBD::ID (id));
	return l && IsPlain (l) ? l : NULL;
}

/* in bars or in samples, as the session keeps its places: then it moves with the tempo or not */
static timepos_t
Place (Session* session, samplepos_t at)
{
	Temporal::TempoMap::fetch ();
	timepos_t pos (std::max<samplepos_t> (0, at));
	return session->time_domain () == Temporal::BeatTime ? timepos_t (pos.beats ()) : pos;
}

void
AddMarker (Session* session, samplepos_t at)
{
	timepos_t pos = Place (session, at);
	for (Marker const& m : Markers ()) {
		if (m.at == pos) {
			return;
		}
	}
	std::string name;
	session->locations ()->next_available_name (name, "Marker ");
	Location* l = new Location (*session, pos, pos, name, Location::IsMark);
	session->locations ()->add (l);
	AddLocationStep (session, "add marker", l->id (), NULL, &l->get_state ());
}

void
RenameMarker (Session* session, std::string const& id, std::string const& name)
{
	Location* l = Find (session, id);
	if (l && l->name () != name) {
		XMLNode* before = &l->get_state ();
		l->set_name (name);
		AddLocationStep (session, "rename marker", l->id (), before, &l->get_state ());
	}
}

void
MoveMarker (Session* session, std::string const& id, samplepos_t at)
{
	Location* l = Find (session, id);
	if (l && l->start_sample () != at) {
		XMLNode* before = &l->get_state ();
		if (l->move_to (Place (session, at)) != 0) { // locked in Ardour
			delete before;
			return;
		}
		AddLocationStep (session, "move marker", l->id (), before, &l->get_state ());
	}
}

void
DeleteMarker (Session* session, std::string const& id)
{
	if (Location* l = Find (session, id)) {
		PBD::ID  gone   = l->id ();
		XMLNode* before = &l->get_state ();
		session->locations ()->remove (l);
		AddLocationStep (session, "delete marker", gone, before, NULL);
	}
}

void
GoToMarker (Session* session, bool next)
{
	Temporal::TempoMap::fetch ();
	samplepos_t now = session->audible_sample ();
	/* while playing, "previous" soon after a marker means the one before that */
	samplepos_t limit = session->transport_rolling () ? now - session->nominal_sample_rate () / 2 : now;
	samplepos_t to    = next ? -1 : 0;
	for (Marker const& m : Markers ()) {
		samplepos_t at = m.at.samples ();
		if (next ? at > now : at < limit) {
			to = at;
			if (next) {
				break;
			}
		}
	}
	if (to >= 0) {
		session->request_locate (to);
	}
}

/* ---- the name --------------------------------------------------------------------- */

class RenameMarkerWindow : public BWindow
{
public:
	RenameMarkerWindow (Marker const& m)
		: BWindow (BRect (0, 0, 320, 80), "Rename marker", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _id (m.id)
	{
		_name = new BTextControl ("name", "Name:", m.name.c_str (), NULL);
		_name->SetExplicitMinSize (BSize (260, B_SIZE_UNSET));
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* rename = new BButton ("rename", "Rename", new BMessage ('renm'));
		SetDefaultButton (rename);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_name)
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (cancel)
				.Add (rename)
			.End ();
		_name->MakeFocus (true);
		_name->TextView ()->SelectAll ();
		CenterOnScreen ();
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != 'renm') {
			BWindow::MessageReceived (msg);
			return;
		}
		std::string id = _id, name = _name->Text ();
		if (name.find_first_not_of (' ') == std::string::npos) {
			_name->MakeFocus (true);
			return;
		}
		RunInApp ([id, name] {
			if (Session* session = App::Get ()->Session ()) { // it may have been closed since
				RenameMarker (session, id, name);
			}
		});
		Quit ();
	}

private:
	std::string   _id;
	BTextControl* _name;
};

void
ShowRenameMarker (Marker const& m)
{
	(new RenameMarkerWindow (m))->Show ();
}
