/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: what the user has to know when a
 * session is opened. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "session_load.h"
#include "app.h"
#include "import.h"

#include <Alert.h>
#include <MessageRunner.h>

#include <set>
#include <vector>

#include <glibmm.h>

#include "pbd/error.h"

#include "ardour/directory_names.h"
#include "ardour/rc_configuration.h"
#include "ardour/session.h"

using namespace ARDOUR;

typedef std::set<std::string> Names;

static bool  sRecovered; // the unsaved changes from before a crash, since BeforeLoading ()
static Names sMissing; // files, since BeforeLoading ()
static Names sCopies;  // what was in the session's backup folder then

/* the engine puts the old session file there, before the first session of a newer version
 * is saved over it */
static Names
Copies (std::string const& folder)
{
	Names             names;
	const std::string backup = Glib::build_filename (folder, backup_dir_name);
	if (Glib::file_test (backup, Glib::FILE_TEST_IS_DIR)) {
		Glib::Dir dir (backup);
		names.insert (dir.begin (), dir.end ());
	}
	return names;
}

void
ConnectLoading ()
{
	static PBD::ScopedConnectionList connections;
	Session::MissingFile.connect_same_thread (connections, [] (Session*, std::string path, DataType) {
		sMissing.insert (path);
		return -1; // silence (or no notes) in its place, and go on
	});
	/* before the windows are there, on the app thread, as the engine waits for the answer */
	Session::AskAboutPendingState.connect_same_thread (connections, [] {
		BAlert* alert = new BAlert ("Recover session",
		                            "PowerDAW ended without closing this session. Changes that were not saved, and what was being recorded, can be recovered.\n\n"
		                            "Opening it as it was last saved gives them up. Recorded audio files stay in the session's folder.",
		                            "Open as last saved", "Recover", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		sRecovered = alert->Go () == 1;
		return (int)sRecovered;
	});
}

void
StartAutosave ()
{
	if (Config->get_periodic_safety_backups ()) {
		BMessage save (kMsgAutosave);
		new BMessageRunner (be_app_messenger, &save, std::max<bigtime_t> (Config->get_periodic_safety_backup_interval (), 1) * 1000000);
	}
}

void
Autosave (Session* session)
{
	if (!session->exporting () && !Importing ()) {
		session->maybe_write_autosave (); // not while it records: the engine keeps a log then
	}
}

void
BeforeLoading (std::string const& folder)
{
	sRecovered = false;
	sMissing.clear ();
	sCopies = Copies (folder);
}

/* a paragraph with the first names; the log has them all */
static std::string
List (const char* title, Names const& names)
{
	const size_t most = 12;
	std::string  text = title;
	size_t       n    = 0;
	for (auto const& name : names) {
		PBD::warning << title << " " << name << endmsg;
		if (++n <= most) {
			text += "\n    " + name;
		}
	}
	if (n > most) {
		text += "\n    and " + std::to_string (n - most) + " more";
	}
	return text;
}

void
AfterLoading (Session* session, std::string const& version)
{
	if (sRecovered) {
		session->set_dirty (); // the engine has it as saved, and removes the copy when it closes
	}
	std::vector<std::string> parts;
	if (!sMissing.empty ()) {
		parts.push_back (List (sMissing.size () == 1 ? "This file is missing, so its regions are silent:" : "These files are missing, so their regions are silent:", sMissing)
		                 + (sMissing.size () == 1 ? "\nPut it back in its place, or in the session's audiofiles folder," : "\nPut them back in their places, or in the session's audiofiles folder,")
		                 + " and open the session again. Saving it meanwhile does no harm.");
	}
	const std::list<std::string> plugins = session->unknown_processors ();
	if (!plugins.empty ()) {
		parts.push_back (List (plugins.size () == 1 ? "This plugin isn't installed, so it does nothing:" : "These plugins aren't installed, so they do nothing:",
		                       Names (plugins.begin (), plugins.end ()))
		                 + (plugins.size () == 1 ? "\nIts settings are kept in the session. Install it" : "\nTheir settings are kept in the session. Install them")
		                 + " and open the session again.");
	}
	for (auto const& copy : Copies (session->path ())) {
		if (sCopies.count (copy) == 0) {
			parts.push_back ("The session was last saved by an older version" + (version.empty () ? "" : ", " + version)
			                 + ". Once you save it here, that version may not read all of it any more. The session file as it was is kept as \""
			                 + Glib::build_filename (backup_dir_name, copy) + "\" in the session's folder.");
			break;
		}
	}
	if (parts.empty ()) {
		return;
	}
	std::string text;
	for (auto const& part : parts) {
		text += (text.empty () ? "" : "\n\n") + part;
	}
	BAlert* alert = new BAlert ("Open session", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	alert->Go (NULL);
}
