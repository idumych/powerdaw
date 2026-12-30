/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: saving, Save as and
 * snapshots. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "session_save.h"
#include "app.h"
#include "clipboard.h"
#include "midi.h"

#include <Alert.h>
#include <Button.h>
#include <Entry.h>
#include <FilePanel.h>
#include <LayoutBuilder.h>
#include <Menu.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Path.h>
#include <Roster.h>
#include <StatusBar.h>
#include <TextControl.h>
#include <Window.h>

#include <algorithm>
#include <atomic>
#include <ctime>
#include <string>
#include <vector>

#include <glibmm.h>

#include "ardour/directory_names.h"
#include "ardour/filename_extensions.h"
#include "ardour/playlist.h"
#include "ardour/session.h"
#include "ardour/utils.h"
#include "pbd/file_utils.h"

using namespace ARDOUR;

enum {
	kMsgPulse        = 'Vpls',
	kMsgShowSnapshot = 'Vsns',
	kMsgSnapshot     = 'Vsnp',
};

/* a name for the snapshot; an empty one saves the session itself */
static bool
Save (Session* session, std::string const& snapshot)
{
	if (session->capture_pending ()) {
		Warn ("Stop before you save: what you record becomes part of the session then.");
		return false;
	}
	if (session->save_state (snapshot) == 0) {
		return true;
	}
	Warn ("The session \"" + session->name () + "\" could not be saved. The disk may be full or read-only.");
	return false;
}

bool
SaveSession (Session* session)
{
	return Save (session, "");
}

/* ---- snapshots ------------------------------------------------------------------ */

class SnapshotWindow : public BWindow
{
public:
	SnapshotWindow (std::string const& folder)
		: BWindow (BRect (0, 0, 340, 90), "Save snapshot", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _folder (folder)
	{
		char         now[64];
		const time_t t = time (NULL);
		strftime (now, sizeof (now), "%Y-%m-%d %H.%M", localtime (&t));
		_name = new BTextControl ("name", "Name:", now, NULL);
		_name->TextView ()->DisallowChar ('/');
		_name->SetExplicitMinSize (BSize (320, B_SIZE_UNSET));
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* save   = new BButton ("save", "Save", new BMessage (kMsgSnapshot));
		save->MakeDefault (true);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_name)
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (cancel)
				.Add (save)
			.End ();
		_name->MakeFocus (true);
		_name->TextView ()->SelectAll ();
		CenterOnScreen ();
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgSnapshot) {
			BWindow::MessageReceived (msg);
			return;
		}
		const std::string name = legalize_for_path (_name->Text ()), folder = _folder;
		if (name.empty ()) {
			return;
		}
		const std::vector<std::string> there = Session::possible_states (folder);
		if (std::find (there.begin (), there.end (), name) != there.end ()) {
			BAlert* alert = new BAlert ("Save snapshot", ("There is already a snapshot called \"" + name + "\". Do you want to replace it?").c_str (),
			                            "Cancel", "Replace", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->SetShortcut (0, B_ESCAPE);
			if (alert->Go () != 1) {
				return;
			}
		}
		RunInApp ([name, folder] {
			Session* session = App::Get ()->Session ();
			if (session && session->path () == folder) {
				Save (session, name == session->snap_name () ? "" : name);
			} else {
				Warn ("The snapshot was not saved: another session is open now.");
			}
		});
		Quit ();
	}

private:
	std::string   _folder;
	BTextControl* _name;
};

/* the session's .ardour files, with the open one marked */
class SnapshotMenu : public BMenu
{
public:
	SnapshotMenu (Session* session) : BMenu ("Open snapshot"), _session (session) {}

	void AttachedToWindow () override
	{
		RemoveItems (0, CountItems (), true);
		for (auto const& name : Session::possible_states (_session->path ())) {
			BMessage* open = new BMessage (kMsgOpenPath);
			open->AddString ("path", Glib::build_filename (_session->path (), name + statefile_suffix).c_str ());
			BMenuItem* item = new BMenuItem (name.c_str (), open);
			item->SetMarked (name == _session->snap_name ());
			item->SetTarget (be_app);
			AddItem (item);
		}
		BMenu::AttachedToWindow ();
	}

private:
	Session* _session;
};

class SnapshotItem : public BMenuItem
{
public:
	SnapshotItem (Session* session) : BMenuItem ("Save snapshot…", NULL), _session (session) {}

protected:
	status_t Invoke (BMessage*) override
	{
		(new SnapshotWindow (_session->path ()))->Show ();
		return B_OK;
	}

private:
	Session* _session;
};

void
AddSaveItems (BMenu* file, Session* session)
{
	BMenuItem* save_as = new BMenuItem ("Save as…", new BMessage (kMsgShowSaveAs), 'S', B_SHIFT_KEY);
	save_as->SetTarget (be_app);
	file->AddItem (save_as);
	file->AddItem (new SnapshotItem (session));
	file->AddItem (new SnapshotMenu (session));
	BMenuItem* clean_up = new BMenuItem ("Clean up unused files…", new BMessage (kMsgCleanUp));
	clean_up->SetTarget (be_app);
	file->AddItem (clean_up);
}

/* ---- Clean up ------------------------------------------------------------------- */

bool
MoveUnusedFiles (Session* session, CleanupReport& report)
{
	if (!StopTransport (session)) {
		return false;
	}
	ClosePianoRolls ();
	ClearClipboard ();

	/* the other windows read the files that the engine closes */
	std::vector<BWindow*> waiting;
	for (int32 i = 0; BWindow* w = be_app->WindowAt (i); ++i) {
		if (w->LockWithTimeout (2000000) == B_OK) {
			waiting.push_back (w);
		}
	}
	PBD::ScopedConnection connection;
	/* without an answer the engine deletes the unused playlists: the other takes */
	Session::AskAboutPlaylistDeletion.connect_same_thread (connection, [] (std::shared_ptr<Playlist>) { return -2; });
	const bool done = session->cleanup_sources (report) == 0;
	session->history ().clear (); // the engine only does when it has moved something
	for (BWindow* w : waiting) {
		w->Unlock ();
	}
	return done;
}

void
CleanUpFiles (Session* session)
{
	if (session->actively_recording ()) {
		Warn ("Stop recording before you clean up.");
		return;
	}
	BAlert* ask = new BAlert ("Clean up", "Move the recordings that this session doesn't use any more to the folder \"dead\" in its folder?\n\n"
	                          "What its tracks, their other takes and its snapshots use stays. "
	                          "The session is saved, and nothing done before can be undone.",
	                          "Cancel", "Clean up", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	ask->SetShortcut (0, B_ESCAPE);
	if (ask->Go () != 1) {
		return;
	}
	if (!StopTransport (session)) {
		Warn (kStillWriting);
		return;
	}
	CleanupReport report;
	const bool    done  = MoveUnusedFiles (session, report);
	const bool    saved = SaveSession (session);

	if (!done) {
		Warn ("Not everything could be cleaned up. A snapshot may be damaged, or the disk full or read-only.");
		return;
	}
	if (!saved) {
		return; // and said so
	}
	if (report.paths.empty ()) {
		BAlert* none = new BAlert ("Clean up", "There are no unused files.", "OK");
		none->SetFlags (none->Flags () | B_CLOSE_ON_ESCAPE);
		none->Go (NULL);
		return;
	}
	char*   size = g_format_size_full (report.space, G_FORMAT_SIZE_IEC_UNITS);
	BString text;
	text << (int32)report.paths.size () << (report.paths.size () == 1 ? " file (" : " files (")
	     << size << ") moved to the folder \"dead\". Move it to the Trash when you are sure you don't need them.";
	g_free (size);
	BAlert* result = new BAlert ("Clean up", text, "Open folder", "OK");
	result->SetShortcut (1, B_ESCAPE);
	entry_ref ref;
	if (result->Go () == 0 && get_ref_for_path (Glib::build_filename (session->path (), dead_dir_name).c_str (), &ref) == B_OK) {
		be_roster->Launch (&ref);
	}
}

/* ---- Save as -------------------------------------------------------------------- */

namespace {
struct Progress {
	std::atomic<float> fraction { 0 };
	std::atomic<int64> file { 0 };
	std::atomic<int64> files { 0 };
	std::atomic<bool>  cancel { false };
};
}

class SaveAsWindow : public BWindow
{
public:
	SaveAsWindow (Progress& progress)
		: BWindow (BRect (0, 0, 380, 90), "Save as", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _progress (progress)
	{
		SetFeel (B_MODAL_APP_WINDOW_FEEL);
		_bar = new BStatusBar ("progress", "Copying the session");
		_bar->SetMaxValue (1);
		_bar->SetExplicitMinSize (BSize (360, B_SIZE_UNSET));
		_cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_bar)
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (_cancel)
			.End ();
		CenterOnScreen ();
		BMessage pulse (kMsgPulse);
		_runner = new BMessageRunner (BMessenger (this), &pulse, 100000);
	}
	~SaveAsWindow () { delete _runner; }

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgPulse) {
			BWindow::MessageReceived (msg);
		} else if (_progress.files > 0) {
			BString files;
			files << _progress.file << " of " << _progress.files;
			_bar->SetTo (_progress.fraction, NULL, files);
		}
	}

	/* Cancel, Escape and the close button: SaveAs () closes the window */
	bool QuitRequested () override
	{
		_progress.cancel = true;
		_cancel->SetEnabled (false);
		return false;
	}

private:
	Progress&       _progress;
	BStatusBar*     _bar;
	BButton*        _cancel;
	BMessageRunner* _runner;
};

void
EnableSaveButton (BFilePanel* panel)
{
	/* the panel enables Save only once the user types */
	if (panel->Window ()->Lock ()) {
		BButton* save = dynamic_cast<BButton*> (panel->Window ()->FindView ("default button"));
		if (save) {
			save->SetEnabled (true);
		}
		panel->Window ()->Unlock ();
	}
}

void
ShowSaveAs (Session* session)
{
	static BFilePanel* panel = NULL;
	if (!panel) {
		BMessage chosen (kMsgSaveAs);
		panel = new BFilePanel (B_SAVE_PANEL, NULL, NULL, B_DIRECTORY_NODE, false, &chosen);
		panel->Window ()->SetTitle ("PowerDAW: Save session as");
	}
	const std::string folder = PBD::canonical_path (session->path ());
	panel->SetPanelDirectory (Glib::path_get_dirname (folder).c_str ());
	panel->SetSaveText ((session->name () + " copy").c_str ());
	panel->Show ();
	EnableSaveButton (panel);
}

void
SaveAs (Session* session, BMessage const* msg)
{
	entry_ref   directory;
	const char* name = NULL;
	if (msg->FindRef ("directory", &directory) != B_OK || msg->FindString ("name", &name) != B_OK || !*name) {
		return;
	}
	if (session->actively_recording ()) {
		Warn ("Stop recording before you save the session under a new name.");
		return;
	}
	Session::SaveAs to;
	to.new_parent_folder = BPath (&directory).Path ();
	to.new_name          = name;
	to.switch_to         = true;
	to.include_media     = true;
	to.copy_media        = true;
	to.copy_external     = true;
	const std::string old = PBD::canonical_path (session->path ());
	if (Glib::file_test (Glib::build_filename (to.new_parent_folder, legalize_for_path (to.new_name)), Glib::FILE_TEST_EXISTS)) {
		Warn ("There is already something called \"" + to.new_name + "\" in that folder. Choose another name.");
		return;
	}
	if ((PBD::canonical_path (to.new_parent_folder) + "/").compare (0, old.size () + 1, old + "/") == 0) {
		Warn ("The copy can't go into the folder of the session itself. Choose another place.");
		return;
	}
	if (!StopTransport (session)) {
		Warn (kStillWriting);
		return;
	}

	Progress      progress;
	SaveAsWindow* window = new SaveAsWindow (progress);
	window->Show ();

	/* While the engine puts the new paths into the session, nobody may read the old ones:
	 * the other windows wait from when everything is copied. */
	std::vector<BWindow*>  waiting;
	PBD::ScopedConnection  connection;
	to.Progress.connect_same_thread (connection, [&] (float fraction, int64_t file, int64_t files) {
		progress.fraction = fraction;
		progress.file     = file;
		progress.files    = files;
		if (file == files && waiting.empty () && !progress.cancel) {
			for (int32 i = 0; BWindow* w = be_app->WindowAt (i); ++i) {
				if (w != window && w->LockWithTimeout (2000000) == B_OK) {
					waiting.push_back (w);
				}
			}
		}
		return !progress.cancel;
	});
	const bool saved = session->save_as (to) == 0;
	for (BWindow* w : waiting) {
		w->Unlock ();
	}
	window->Lock ();
	window->Quit ();

	if (saved) {
		App::Get ()->SessionMoved (to.final_session_folder_name);
		return;
	}
	if (!progress.cancel) {
		Warn ("The session could not be saved as \"" + to.new_name + "\".\n\n" + to.failure_message
		           + "\n\nThe session you have open is unchanged.");
	}
}
