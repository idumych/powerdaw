/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: a track's takes, and which of
 * several regions at one place is heard. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "takes.h"
#include "app.h"
#include "fades.h"
#include "routing.h"
#include "undo.h"
#include "windows.h"

#include <Alert.h>
#include <Beep.h>
#include <Button.h>
#include <Invoker.h>
#include <LayoutBuilder.h>
#include <Menu.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <TextControl.h>
#include <Window.h>

#include <algorithm>

#include "ardour/butler.h"
#include "ardour/playlist.h"
#include "ardour/region.h"
#include "ardour/session.h"
#include "ardour/session_playlists.h"
#include "ardour/track.h"

using namespace ARDOUR;

typedef std::shared_ptr<Playlist> PlaylistPtr;
typedef std::shared_ptr<Region>   RegionPtr;
typedef std::shared_ptr<Track>    TrackPtr;

enum {
	kMsgSelectRegion = 'Esel', // to the editor window, its kMsgSelect
	kMsgFront        = 'Lfrt',
	kMsgBack         = 'Lbck',
	kMsgNameTake     = 'Tknm',
	kMsgDeleteTake   = 'Tkdl',
};

/* "id": the region to select; without one, or with one it can't find, none */
static void
SelectInEditor (RegionPtr const& reg)
{
	BMessage msg (kMsgSelectRegion);
	msg.AddString ("id", reg ? reg->id ().to_s ().c_str () : "");
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		if (EditorWindow* w = dynamic_cast<EditorWindow*> (be_app->WindowAt (i))) {
			w->PostMessage (&msg);
		}
	}
}

/* ---- takes ------------------------------------------------------------------------ */

/* also when something was recorded on the track and the transport hasn't stopped since, or
 * the butler is still at work: the regions go to the take that is in use then */
static bool
IsRecording (TrackPtr const& track)
{
	Session& session = track->session ();
	return session.actively_recording () || track->get_captured_samples () > 0 || session.butler ()->transport_work_requested ();
}

static bool
ByName (PlaylistPtr const& a, PlaylistPtr const& b)
{
	return a->sort_id () != b->sort_id () ? a->sort_id () < b->sort_id () : a->name () < b->name ();
}

std::vector<PlaylistPtr>
Takes (TrackPtr track)
{
	std::vector<PlaylistPtr> takes = track->session ().playlists ()->playlists_for_track (track);
	takes.erase (std::remove_if (takes.begin (), takes.end (), [&] (PlaylistPtr const& p) {
		return p->data_type () != track->data_type () || p->hidden ();
	}), takes.end ());
	std::sort (takes.begin (), takes.end (), ByName);
	return takes;
}

void
NewTake (TrackPtr track)
{
	if (IsRecording (track)) {
		beep ();
		return;
	}
	PlaylistStep (track, "new take", [track] { track->use_new_playlist (track->data_type ()); });
	SelectInEditor (NULL);
}

void
UseTake (TrackPtr track, PlaylistPtr take)
{
	if (IsRecording (track)) {
		beep ();
		return;
	}
	PlaylistStep (track, "choose take", [track, take] { track->use_playlist (track->data_type (), take); });
	SelectInEditor (NULL);
}

void
RenameTake (Session* session, PlaylistPtr take, std::string const& name)
{
	session->begin_reversible_command ("rename take");
	take->clear_changes ();
	take->set_name (name);
	session->add_stateful_diff_command (take);
	session->commit_reversible_command ();
}

void
DeleteTake (TrackPtr track, PlaylistPtr take)
{
	if (IsRecording (track) || take->used ()) {
		beep ();
		return;
	}
	take->drop_references (); // the session's list and the undo history let go of it
	track->session ().set_dirty ();
}

class RenameTakeWindow : public BWindow, public SessionWindow
{
public:
	RenameTakeWindow (PlaylistPtr take)
		: BWindow (BRect (0, 0, 320, 80), "Rename take", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _take (take)
	{
		_name = new BTextControl ("name", "Name:", take->name ().c_str (), NULL);
		_name->SetExplicitMinSize (BSize (260, B_SIZE_UNSET));
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* rename = new BButton ("rename", "Rename", new BMessage (kMsgNameTake));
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
		if (msg->what != kMsgNameTake) {
			BWindow::MessageReceived (msg);
			return;
		}
		std::string name = _name->Text ();
		if (name.find_first_not_of (' ') == std::string::npos) {
			_name->MakeFocus (true);
			return;
		}
		std::weak_ptr<Playlist> weak = _take;
		RunInApp ([weak, name] {
			PlaylistPtr take    = weak.lock ();
			Session*    session = App::Get ()->Session ();
			if (take && session && take->name () != name) {
				RenameTake (session, take, name);
			}
		});
		Quit ();
	}

private:
	std::weak_ptr<Playlist> _take;
	BTextControl*           _name;
};

class DeleteTakeAlert : public BAlert, public SessionWindow
{
public:
	DeleteTakeAlert (TrackPtr track, PlaylistPtr take)
		: BAlert ("Delete take", ("Delete the take \"" + take->name () + "\" of \"" + track->name ()
		          + "\"? Its regions go with it; recorded files stay in the session's folder. This can't be undone.").c_str (),
		          "Cancel", "Delete", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT)
		, _invoker (track, take)
	{
		SetShortcut (0, B_ESCAPE);
		SetDefaultButton (ButtonAt (0));
	}

	void Ask () { Go (&_invoker); }

private:
	/* called on the alert's thread */
	class Invoker : public BInvoker
	{
	public:
		Invoker (TrackPtr track, PlaylistPtr take) : BInvoker (new BMessage (kMsgDeleteTake), NULL), _track (track), _take (take) {}
		status_t Invoke (BMessage*) override
		{
			if (Message ()->GetInt32 ("which", 0) == 1) {
				std::weak_ptr<Track>    track = _track;
				std::weak_ptr<Playlist> take  = _take;
				RunInApp ([track, take] {
					TrackPtr    t = track.lock ();
					PlaylistPtr p = take.lock ();
					if (t && p) {
						DeleteTake (t, p);
					}
				});
			}
			return B_OK;
		}

	private:
		std::weak_ptr<Track>    _track;
		std::weak_ptr<Playlist> _take;
	};

	Invoker _invoker;
};

static void
FillTakes (BMenu* menu, TrackPtr track)
{
	const bool               can     = !IsRecording (track);
	std::weak_ptr<Track>     weak    = track;
	PlaylistPtr              current = track->playlist ();
	std::vector<PlaylistPtr> takes   = Takes (track);
	std::weak_ptr<Playlist>  now     = current;

	BMenuItem* item = new CallItem ("New take", [weak] {
		RunInApp ([weak] {
			if (TrackPtr t = weak.lock ()) {
				NewTake (t);
			}
		});
	});
	item->SetEnabled (can);
	menu->AddItem (item);
	menu->AddSeparatorItem ();
	BMenu* remove = new BMenu ("Delete");
	for (auto const& p : takes) {
		std::weak_ptr<Playlist> take  = p;
		std::string             label = p->name () + (p->empty () ? " (empty)" : "");
		item                          = new CallItem (label.c_str (), [weak, take] {
			RunInApp ([weak, take] {
				TrackPtr    t = weak.lock ();
				PlaylistPtr p = take.lock ();
				if (t && p) {
					UseTake (t, p);
				}
			});
		});
		item->SetMarked (p == current);
		item->SetEnabled (can);
		menu->AddItem (item);
		if (!p->used ()) {
			remove->AddItem (new CallItem (label.c_str (), [weak, take] {
				TrackPtr    t = weak.lock ();
				PlaylistPtr p = take.lock ();
				if (t && p) {
					(new DeleteTakeAlert (t, p))->Ask ();
				}
			}));
		}
	}
	menu->AddSeparatorItem ();
	menu->AddItem (new CallItem (("Rename \"" + current->name () + "\"…").c_str (), [now] {
		if (PlaylistPtr p = now.lock ()) {
			(new RenameTakeWindow (p))->Show ();
		}
	}));
	remove->SetEnabled (can && remove->CountItems () > 0);
	menu->AddItem (remove);
}

BMenuItem*
NewTakesMenu (const char* label, TrackPtr track)
{
	std::weak_ptr<Track> weak = track;
	return new BMenuItem (new FilledMenu<BMenu> (label, [weak] (BMenu* menu) {
		if (TrackPtr t = weak.lock ()) {
			FillTakes (menu, t);
		}
	}));
}

void
AddTakesItem (BMenu* track_menu, Session* session)
{
	track_menu->AddItem (new FilledMenu<BMenu> ("Takes", [session] (BMenu* menu) {
		for (auto const& r : SortedRoutes (session, false)) {
			if (TrackPtr t = std::dynamic_pointer_cast<Track> (r)) {
				menu->AddItem (NewTakesMenu (t->name ().c_str (), t));
			}
		}
	}));
}

/* ---- layers ------------------------------------------------------------------------ */

/* the regions of the same track that this one overlaps, and itself: the top one first */
static std::vector<RegionPtr>
RegionsHere (RegionPtr const& reg)
{
	std::vector<RegionPtr> out;
	PlaylistPtr            pl = reg->playlist ();
	if (!pl) {
		return out;
	}
	const samplepos_t           start = reg->position_sample (), end = start + reg->length_samples ();
	std::shared_ptr<RegionList> all = pl->region_list ();
	for (auto const& r : *all) {
		if (r->position_sample () < end && r->position_sample () + r->length_samples () > start) {
			out.push_back (r);
		}
	}
	std::sort (out.begin (), out.end (), [] (RegionPtr const& a, RegionPtr const& b) { return a->layer () > b->layer (); });
	return out;
}

void
SetLayer (Session* session, RegionPtr reg, bool front)
{
	PlaylistPtr pl = reg->playlist ();
	if (!pl) {
		return;
	}
	EditPlaylists (session, front ? "bring region to front" : "send region to back", { pl }, [pl, reg, front] {
		front ? pl->raise_region_to_top (reg) : pl->lower_region_to_bottom (reg);
	});
	/* the one to see there now, so sending to the back again goes on to the next */
	std::vector<RegionPtr> here = RegionsHere (reg);
	SelectInEditor (front || here.empty () ? reg : here.front ());
}

void
AddLayerCommands (BMenu* edit)
{
	edit->AddItem (new BMenuItem ("Bring to front", new BMessage (kMsgFront), 'F', B_SHIFT_KEY));
	edit->AddItem (new BMenuItem ("Send to back", new BMessage (kMsgBack), 'B', B_SHIFT_KEY));
}

void
SyncLayerItems (BMenuBar* bar, bool region_selected)
{
	for (uint32 what : { kMsgFront, kMsgBack }) {
		BMenuItem* item = bar->FindItem (what);
		if (item && item->IsEnabled () != region_selected) {
			item->SetEnabled (region_selected);
		}
	}
}

bool
LayerMessage (Session* session, BMessage* msg, RegionPtr const& selected)
{
	if (msg->what != kMsgFront && msg->what != kMsgBack) {
		return false;
	}
	if (selected) {
		const bool front = msg->what == kMsgFront;
		RunInApp ([session, selected, front] { SetLayer (session, selected, front); });
	}
	return true;
}

void
AddLayerItems (BMenu* menu, Session* session, RegionPtr const& reg)
{
	std::vector<RegionPtr> here  = RegionsHere (reg);
	BMenu*                 front = new BMenu ("Bring to front");
	for (auto const& r : here) {
		BMenuItem* item = new CallItem (r->name ().c_str (), [session, r] {
			RunInApp ([session, r] { SetLayer (session, r, true); });
		});
		item->SetMarked (r == here.front ());
		front->AddItem (item);
	}
	BMenuItem* back = new CallItem ("Send to back", [session, reg] {
		RunInApp ([session, reg] { SetLayer (session, reg, false); });
	});
	front->SetEnabled (here.size () > 1);
	back->SetEnabled (here.size () > 1);
	menu->AddItem (front);
	menu->AddItem (back);
}
