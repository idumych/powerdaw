/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "look.h"
#include "clipboard.h"
#include "import.h"
#include "markers.h"
#include "routing.h"
#include "surfaces.h"
#include "midi.h"
#include "plugins.h"
#include "recording.h"
#include "midi_files.h"
#include "session_load.h"
#include "session_save.h"
#include "region_fx.h"
#include "export_window.h"
#include "windows.h"

#include <AboutWindow.h>
#include <Alert.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FilePanel.h>
#include <FindDirectory.h>
#include <MediaRoster.h>
#include <MessageRunner.h>
#include <Path.h>
#include <Roster.h>

#include <cstdlib>
#include <iostream>

#include <cstring>
#include <syslog.h>

#include <glibmm.h>

#include "pbd/basename.h"
#include "pbd/error.h"
#include "pbd/failed_constructor.h"
#include "pbd/receiver.h"

#include "ardour/ardour.h"
#include "ardour/audioengine.h"
#include "ardour/audio_backend.h"
#include "ardour/audiofilesource.h"
#include "ardour/automation_watch.h"
#include "ardour/butler.h"
#include "ardour/filename_extensions.h"
#include "ardour/plugin_manager.h"
#include "ardour/session.h"
#include "ardour/session_event.h"

using namespace ARDOUR;

static const char* kSignature    = "application/x-vnd.renku-powerdaw";
static const char* kSettingsName = "PowerDAW_settings";

/* ---- event loop -------------------------------------------------------- */

bool
BeEventLoop::call_slot (InvalidationRecord* ir, const std::function<void()>& f)
{
	if (be_app && find_thread (NULL) == be_app->Thread ()) {
		f ();
		return true;
	}
	if (ir) {
		if (!ir->valid ()) {
			return true;
		}
		ir->ref ();
		ir->event_loop = this;
	}
	/* shortcut: this takes a lock and allocates; fine for the non-realtime signals the UI
	 * connects to, use a lock-free ring if a realtime-thread signal is added */
	std::lock_guard<std::mutex> lm (_calls_lock);
	_calls.push_back ({ ir, f });
	Wake ();
	return true;
}

/* One message for all calls that wait. It must not wait for room in the app's port: the app
 * thread may be waiting for the caller's window. If there is none, the next message runs them. */
void
BeEventLoop::Wake ()
{
	if (!_woken) {
		BMessage wake (kMsgRunSlot);
		_woken = be_app_messenger.SendMessage (&wake, (BHandler*)NULL, 0) == B_OK;
	}
}

void
BeEventLoop::run ()
{
	size_t count;
	{
		std::lock_guard<std::mutex> lm (_calls_lock);
		_woken = false;
		count  = _calls.size (); // not those that these make: other messages get their turn
	}
	while (count-- > 0) {
		QueuedCall call;
		{
			std::lock_guard<std::mutex> lm (_calls_lock);
			if (_calls.empty ()) {
				break; // dropped by the last one
			}
			call = _calls.front ();
			_calls.pop_front ();
		}
		{
			PBD::RWLock::ReaderLock lm (_lock);
			if (!call.ir || call.ir->valid ()) {
				call.fn ();
			}
		}
		if (call.ir) {
			call.ir->unref ();
		}
	}
}

void
BeEventLoop::drop_calls ()
{
	std::deque<QueuedCall> dropped; // deleted without the lock
	std::lock_guard<std::mutex> lm (_calls_lock);
	for (auto it = _calls.begin (); it != _calls.end ();) {
		if (it->ir) {
			++it; // a signal's: it goes with its connection
		} else {
			dropped.push_back (*it);
			it = _calls.erase (it);
		}
	}
}

void
RunInApp (std::function<void()> f)
{
	App::Get ()->EventLoop ()->call_slot (NULL, f);
}

/* ---- log ---------------------------------------------------------------- */

class LogReceiver : public Receiver
{
protected:
	void receive (Transmitter::Channel chn, const char* str) override
	{
		switch (chn) {
			case Transmitter::Debug:
			case Transmitter::Info:
				return;
			case Transmitter::Warning: std::cerr << "[WARNING] "; break;
			case Transmitter::Error:   std::cerr << "[ERROR] "; break;
			case Transmitter::Fatal:   std::cerr << "[FATAL] "; break;
			case Transmitter::Throw:   abort ();
		}
		std::cerr << str << std::endl;
		syslog (LOG_WARNING, "PowerDAW: %s", str); // for powerdaw-diagnose: started from Tracker, stderr goes nowhere
		if (chn == Transmitter::Fatal) {
			::exit (9);
		}
	}
};
static LogReceiver log_receiver;

/* ---- helpers ------------------------------------------------------------- */

std::string
SessionDisplayName (const std::string& folder)
{
	return Glib::path_get_basename (folder);
}

bool
StopTransport (ARDOUR::Session* session)
{
	AudioEngine* engine = AudioEngine::instance ();
	samplecnt_t  clock  = -1;
	/* the butler makes the regions, after the transport has stopped */
	for (int i = 0; !session->transport_stopped () || session->butler ()->transport_work_requested (); ++i) {
		if (i == 600) {
			return false;
		}
		if (i % 100 == 0 && !session->transport_stopped ()) {
			if (i >= 200 && engine->running () && engine->processed_samples () == clock) {
				/* the sound card or the media services are gone, and with them the
				 * clock that stops it */
				engine->stop ();
			} else {
				session->request_stop (); // again, as a locate on its way can start it once more
			}
			clock = engine->processed_samples ();
		}
		Glib::usleep (10000);
	}
	return true;
}

static BPath
SettingsPath ()
{
	BPath path;
	find_directory (B_USER_SETTINGS_DIRECTORY, &path);
	path.Append (kSettingsName);
	return path;
}

/* ---- App ----------------------------------------------------------------- */

App::App ()
	: BApplication (kSignature)
	, _session (NULL)
	, _start (NULL)
	, _editor (NULL)
	, _mixer (NULL)
	, _open_panel (NULL)
{
	LoadSettings ();
}

App::~App ()
{
	delete _open_panel;
}

static const char* const kModernLook = "modern_look";

void
App::LoadSettings ()
{
	BFile file (SettingsPath ().Path (), B_READ_ONLY);
	if (file.InitCheck () == B_OK) {
		_settings.Unflatten (&file);
	}
	const char* s;
	for (int32 i = 0; _settings.FindString ("recent", i, &s) == B_OK; ++i) {
		_recent.push_back (s);
	}
	_settings.RemoveName ("recent");
	look::SetModern (_settings.GetBool (kModernLook, false));
}

void
App::SaveSettings ()
{
	BMessage out (_settings);
	for (auto const& r : _recent) {
		out.AddString ("recent", r.c_str ());
	}
	BFile file (SettingsPath ().Path (), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck () == B_OK) {
		out.Flatten (&file);
	}
}

void
App::AddRecent (const std::string& folder)
{
	for (auto i = _recent.begin (); i != _recent.end (); ++i) {
		if (*i == folder) {
			_recent.erase (i);
			break;
		}
	}
	_recent.insert (_recent.begin (), folder);
	if (_recent.size () > 10) {
		_recent.resize (10);
	}
	SaveSettings ();
}

void
Warn (std::string const& text, bool wait)
{
	BAlert* alert = new BAlert ("PowerDAW", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	wait ? (void)alert->Go () : (void)alert->Go (NULL);
}

void
App::ArgvReceived (int32 argc, char** argv)
{
	if (argc > 1) {
		/* relative to the folder it was typed in: this can be a running PowerDAW's */
		BPath path (argv[argc - 1]);
		if (argv[argc - 1][0] != '/' && CurrentMessage ()) {
			path.SetTo (CurrentMessage ()->GetString ("cwd", "."), argv[argc - 1]);
		}
		std::string session = path.Path () ? path.Path () : argv[argc - 1];
		if (_editor || _start) {
			OpenSession (session);
		} else {
			_argv_session = session; // opened in ReadyToRun
		}
	}
}

void
App::RefsReceived (BMessage* msg)
{
	entry_ref ref;
	if (msg->FindRef ("refs", &ref) != B_OK) {
		return;
	}
	BEntry entry (&ref, true);
	BPath  path;
	if (entry.GetPath (&path) != B_OK) {
		return; // a link to nothing
	}
	std::string p = path.Path ();
	if (_start || _editor) {
		OpenSession (p);
	} else {
		_argv_session = p;
	}
}

void
App::ReadyToRun ()
{
	if (!ARDOUR::init (true, LOCALEDIR, true)) {
		Warn ("The audio engine could not be started.");
		Quit ();
		return;
	}
	PBD::EventLoop::set_event_loop_for_thread (&_loop);
	SessionEvent::create_per_thread_pool ("gui", 4096);
	ConnectSurfaceActions ();
	log_receiver.listen_to (PBD::warning);
	log_receiver.listen_to (PBD::error);
	log_receiver.listen_to (PBD::fatal);

	AudioEngine::create ();
	ConnectLoading ();
	StartAutosave ();
	if (BMediaRoster* roster = BMediaRoster::Roster ()) {
		roster->StartWatching (be_app_messenger, B_MEDIA_SERVER_QUIT);
		roster->StartWatching (be_app_messenger, B_MEDIA_SERVER_STARTED);
	}
	/* peak files (waveforms) are only written when the front end asks, as the GTK one does */
	AudioFileSource::set_build_peakfiles (true);
	AudioFileSource::set_build_missing_peakfiles (true);

	if (!_argv_session.empty ()) {
		OpenSession (_argv_session);
		_argv_session.clear ();
	}
	if (!_session) {
		ShowStart ();
	}
}

std::string
App::BackendName ()
{
	const char* name = getenv ("ARDOUR_BACKEND");
	if (name && *name) {
		return name;
	}
	const char* chosen = NULL;
	if (_settings.FindString ("backend", &chosen) == B_OK && chosen && *chosen) {
		return chosen;
	}
	for (AudioBackendInfo const* info : AudioEngine::instance ()->available_backends ()) {
		if (info->name == std::string ("Media Kit")) {
			return info->name;
		}
	}
	return "None (Dummy)";
}

void
App::AboutRequested ()
{
	BAboutWindow* about = new BAboutWindow ("PowerDAW", kSignature);
	about->SetVersion ("0.1.1 (Ardour " VERSIONSTRING ")");
	about->AddDescription ("A digital audio workstation for Renku OS, built on Ardour's engine. "
	                       "PowerDAW is not affiliated with or endorsed by the Ardour project.");
	/* AddCopyright () would add "All Rights Reserved", which the GPL contradicts */
	const char* copyright[] = { "© 2026 the PowerDAW authors", NULL };
	about->AddText ("Copyright", copyright);
	const char* ardour[] = { "Paul Davis, Robin Gareus and the Ardour developers (ardour.org)", NULL };
	about->AddText ("Based on Ardour, by", ardour);
	about->AddText ("Licence: GNU General Public License, version 2 or later.");
	about->Show ();
}

/* The media server ended, or started anew: our node isn't connected to anything any more */
/* the media services, to tell a restart */
static std::pair<team_id, team_id>
MediaTeams ()
{
	return { be_roster->TeamFor ("application/x-vnd.Be.media-server"), be_roster->TeamFor ("application/x-vnd.Be.addon-host") };
}

void
App::MediaServerChanged (uint32 what)
{
	if (MediaTeams () == _media_teams) {
		return; // "started" also comes when a sound card or a camera was plugged in or out
	}
	AudioEngine* engine = AudioEngine::instance ();
	if (!_session || !engine->current_backend () || engine->current_backend_name () != "Media Kit") {
		return;
	}
	if (_session->exporting ()) { // which doesn't need it
		BMessage again (what);
		BMessageRunner::StartSending (be_app_messenger, &again, 500000, 1);
		return;
	}
	const bool rolling = IsRolling (_session);
	const bool stopped = StopTransport (_session); // keeps what was recorded so far
	if (rolling) {
		Warn (stopped ? "The system's media services were restarted, so PowerDAW stopped. What was recorded until then is kept."
		              : "The system's media services were restarted, and PowerDAW is still writing the last recording. Save the session in a moment.");
	}
	if (what == B_MEDIA_SERVER_STARTED) {
		engine->stop ();
		_media_teams = MediaTeams ();
		if (engine->start () != 0) {
			Warn ("PowerDAW has no sound any more, as the system's media services were restarted. Save the session and open it again.");
		}
	}
}

bool
App::StartEngine (uint32 rate)
{
	AudioEngine* engine = AudioEngine::instance ();

	/* the backend is picked by name, so the Media Kit backend drops in:
	 * ARDOUR_BACKEND="Media Kit" (default: the dummy backend) */
	std::string backend = BackendName ();
	if (!engine->current_backend () || engine->current_backend_name () != backend) {
		if (!engine->set_backend (backend, "ardour", "")) {
			std::string text = "The audio backend \"" + backend + "\" isn't available.";
			Warn (text);
			return false;
		}
		const char* device = getenv ("ARDOUR_DEVICE");
		if (device && *device) {
			engine->set_device_name (device);
		} else if (backend == "None (Dummy)") {
			engine->set_device_name ("Sine Wave");
		}
	}
	if (engine->running ()) {
		engine->stop ();
	}
	if (engine->set_sample_rate (rate) != 0) {
		PBD::error << "cannot set sample rate " << rate << endmsg;
	}
	_media_teams = MediaTeams ();
	if (engine->start () != 0) {
		Warn ("The audio engine could not be started.");
		return false;
	}
	static bool plugins_listed = false;
	if (!plugins_listed) {
		/* a GUI lists plugins itself once the engine runs. This looks through all LV2 and
		 * LADSPA folders. New VST3 plugins are first tried in a program of their own,
		 * which can crash or hang without us. The Add plugin window can do it again. */
		PluginManager::instance ().enable_scan_timeout ();
		ScanPlugins ();
		plugins_listed = true;
	}
	return true;
}

void
App::OpenSession (const std::string& path)
{
	/* a session folder, or one .ardour file (snapshot) in it */
	std::string folder = path;
	std::string state;
	if (Glib::file_test (path, Glib::FILE_TEST_IS_REGULAR)) {
		size_t const suffix = strlen (statefile_suffix);
		if (path.size () <= suffix || path.compare (path.size () - suffix, std::string::npos, statefile_suffix) != 0) {
			std::string text = "\"" + Glib::path_get_basename (path) + "\" isn't an Ardour session. Choose a session folder or a file ending in .ardour.";
			Warn (text);
			if (!_session) {
				ShowStart ();
			}
			return;
		}
		folder = Glib::path_get_dirname (path);
		state  = Glib::path_get_basename (path.substr (0, path.size () - suffix));
	}
	if (_session && !CloseSession (true)) {
		return;
	}
	if (state.empty ()) {
		state = Session::get_snapshot_from_instant (folder);
		if (!Glib::file_test (Glib::build_filename (folder, state + statefile_suffix), Glib::FILE_TEST_EXISTS)) {
			state.clear (); // renamed or deleted since
		}
	}
	if (state.empty ()) {
		state = PBD::basename_nosuffix (folder);
		/* the snapshot needn't be named after its folder: take the only one there */
		if (Glib::file_test (folder, Glib::FILE_TEST_IS_DIR) && !Glib::file_test (Glib::build_filename (folder, state + statefile_suffix), Glib::FILE_TEST_EXISTS)) {
			std::vector<std::string> found;
			Glib::Dir dir (folder);
			for (auto const& n : dir) {
				if (n.size () > strlen (statefile_suffix) && n.compare (n.size () - strlen (statefile_suffix), std::string::npos, statefile_suffix) == 0) {
					found.push_back (n.substr (0, n.size () - strlen (statefile_suffix)));
				}
			}
			if (found.size () == 1) {
				state = found.front ();
			} else if (!found.empty ()) {
				Warn ("\"" + folder + "\" has several snapshots. Open one of its .ardour files.");
				ShowStart ();
				return;
			}
		}
	}
	std::string file = Glib::build_filename (folder, state + statefile_suffix);
	float        rate;
	SampleFormat format;
	std::string  version;
	if (!Glib::file_test (file, Glib::FILE_TEST_EXISTS) || Session::get_info_from_path (file, rate, format, version) != 0) {
		std::string text = "\"" + folder + "\" isn't an Ardour session folder.";
		Warn (text);
		ShowStart ();
		return;
	}
	if (!StartEngine ((uint32)rate)) {
		ShowStart ();
		return;
	}
	ARDOUR::Session* s = NULL;
	BeforeLoading (folder);
	try {
		s = new ARDOUR::Session (*AudioEngine::instance (), folder, state);
	} catch (std::exception& e) {
		PBD::error << "cannot load session: " << e.what () << endmsg; // reaches the system log too
	} catch (...) {
		PBD::error << "cannot load session" << endmsg;
	}
	if (!s) {
		Warn ("The session could not be opened. The log has the details.");
		ShowStart ();
		return;
	}
	s->restore_history (""); // the engine saves it with the session, but leaves loading it to the front end
	SessionReady (s, folder);
	AfterLoading (s, version);
}

void
App::CreateSession (const std::string& name, const std::string& parent, uint32 rate)
{
	std::string folder = Glib::build_filename (parent, name);
	if (Glib::file_test (folder, Glib::FILE_TEST_EXISTS)) {
		std::string text = "There is already a session called \"" + name + "\" in that folder.";
		Warn (text);
		if (!_session) {
			ShowStart ();
		}
		return;
	}
	if (_session && !CloseSession (true)) {
		return;
	}
	create_directory (parent.c_str (), 0755);
	if (!StartEngine (rate)) {
		ShowStart ();
		return;
	}
	BusProfile bus_profile;
	bus_profile.master_out_channels = 2;
	ARDOUR::Session* s = NULL;
	try {
		s = new ARDOUR::Session (*AudioEngine::instance (), folder, name, &bus_profile);
	} catch (std::exception& e) {
		PBD::error << "cannot create session: " << e.what () << endmsg;
	} catch (...) {
		PBD::error << "cannot create session" << endmsg;
	}
	if (!s) {
		Warn ("The session could not be created. The log has the details.");
		ShowStart ();
		return;
	}
	SessionReady (s, folder);
}

void
App::SessionReady (ARDOUR::Session* s, const std::string& folder)
{
	_session        = s;
	_session_folder = folder;
	AutomationWatch::instance ().set_session (s); // records in Write and Touch; lets go of the session itself
	AddRecent (folder);
	WatchMarkers (s);
	/* after a take: the log that would recover it is gone then */
	s->SaveSessionRequested.connect_same_thread (_save_requested, [] (std::string) { be_app_messenger.SendMessage (kMsgAutosave); });

	/* the windows notice added and removed tracks themselves (their pulse) */

	if (_start) {
		_start->PostMessage (B_QUIT_REQUESTED);
		_start = NULL;
	}
	ShowEditor ();
}

void
App::SessionMoved (const std::string& folder)
{
	_session_folder = folder;
	AddRecent (folder);
}

void
App::DispatchMessage (BMessage* msg, BHandler* handler)
{
	_loop.run (); // whichever message this is, see BeEventLoop::Wake
	BApplication::DispatchMessage (msg, handler);
}

bool
App::CloseSession (bool ask)
{
	if (!_session) {
		return true;
	}
	if (!CloseExport () || !CloseImport () || !CloseRegionFx ()) {
		return false;
	}
	while (!StopTransport (_session)) { // before the question: a take it ends has to be saved too
		BAlert* alert = new BAlert ("PowerDAW", "PowerDAW is still writing the last recording. If you close the session now, that recording is lost.",
		                            "Close anyway", "Wait", NULL, B_WIDTH_AS_USUAL, B_STOP_ALERT);
		alert->SetShortcut (1, B_ESCAPE);
		if (alert->Go () == 0) {
			break;
		}
	}
	if (ask && _session->dirty ()) {
		std::string text = "Save changes to the session \"" + _session->name () + "\" before closing?";
		BAlert* alert = new BAlert ("PowerDAW", text.c_str (), "Cancel", "Don't save", "Save",
		                            B_WIDTH_AS_USUAL, B_OFFSET_SPACING, B_WARNING_ALERT);
		alert->SetShortcut (0, B_ESCAPE);
		int32 choice = alert->Go ();
		if (choice == 0) {
			return false;
		}
		if (choice == 2 && !SaveSession (_session)) {
			return false;
		}
	}
	/* the windows read the session: close them before it goes */
	ClosePluginWindows ();
	CloseViews ();
	CloseRoutingWindows (); // last: it waits until no window holds a removed track any more
	SaveSettings ();

	WatchMarkers (NULL);
	ClearClipboard ();
	/* what the windows asked for while this closed them has pointers to the session */
	_loop.drop_calls ();
	delete _session;
	_session = NULL;
	_session_folder.clear ();
	return true;
}

/* the session's main windows, keeping their frames */
void
App::CloseViews ()
{
	ClosePianoRolls ();
	if (_mixer && _mixer->Lock ()) {
		_settings.RemoveName ("mixer_frame");
		_settings.AddRect ("mixer_frame", _mixer->Frame ());
		_mixer->Quit ();
	}
	_mixer = NULL;
	if (_editor && _editor->Lock ()) {
		_settings.RemoveName (look::EditorFrameSetting ());
		_settings.AddRect (look::EditorFrameSetting (), _editor->Frame ());
		_editor->KeepZoom ();
		_editor->Quit ();
	}
	_editor = NULL;
}

/* They are made again in the other look; the session doesn't notice. */
void
App::SetModernLook (bool on)
{
	if (!_session || on == look::Modern () || !CloseExport () || !CloseImport () || !CloseRegionFx ()) {
		return;
	}
	const bool mixer = _mixer;
	CloseViews ();
	CloseSessionWindows ();
	look::SetModern (on);
	_settings.SetBool (kModernLook, on);
	SaveSettings ();
	ShowEditor ();
	if (mixer) {
		ShowMixer ();
	}
}

void
App::ShowStart ()
{
	if (_start) {
		_start->Activate ();
		return;
	}
	_start = new StartWindow ();
	_start->Show ();
}

void
App::ShowEditor ()
{
	if (!_editor) {
		_editor = new EditorWindow (_session);
		_editor->Show ();
	} else {
		_editor->Activate ();
	}
}

void
App::ShowMixer ()
{
	if (!_session) {
		return;
	}
	if (!_mixer) {
		_mixer = new MixerWindow (_session);
		_mixer->Show ();
	} else {
		_mixer->Activate ();
	}
}

void
App::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgShowSettings:
			if (_settings_window.IsValid ()) {
				BLooper* looper = NULL;
				_settings_window.Target (&looper);
				BWindow* w = dynamic_cast<BWindow*> (looper);
				if (w && w->Lock ()) {
					w->Activate ();
					w->Unlock ();
				}
			} else {
				SettingsWindow* w = new SettingsWindow ();
				_settings_window  = BMessenger (w);
				w->Show ();
			}
			break;
		case kMsgSetBackend: {
			const char* name = NULL;
			if (msg->FindString ("name", &name) == B_OK) {
				_settings.RemoveName ("backend");
				_settings.AddString ("backend", name);
				SaveSettings ();
			}
			break;
		}
		case B_MEDIA_SERVER_QUIT:
		case B_MEDIA_SERVER_STARTED:
			MediaServerChanged (msg->what);
			break;

		case kMsgRunSlot:
			break; // see DispatchMessage

		case kMsgNewSession: {
			NewSessionWindow* w = new NewSessionWindow ();
			w->Show ();
			break;
		}

		case kMsgOpenSession:
			if (!_open_panel) {
				_open_panel = new BFilePanel (B_OPEN_PANEL, NULL, NULL, B_FILE_NODE | B_DIRECTORY_NODE, false);
				_open_panel->Window ()->SetTitle ("PowerDAW: Open session");
				_open_panel->SetButtonLabel (B_DEFAULT_BUTTON, "Open");
			}
			if (!_recent.empty ()) {
				BPath parent;
				BPath (_recent.front ().c_str ()).GetParent (&parent);
				BEntry dir (parent.Path ());
				if (dir.Exists ()) {
					_open_panel->SetPanelDirectory (parent.Path ());
				}
			}
			_open_panel->Show ();
			break;

		case B_REFS_RECEIVED:
			RefsReceived (msg);
			break;

		case kMsgOpenPath: {
			const char* path;
			if (msg->FindString ("path", &path) == B_OK) {
				OpenSession (path);
			}
			break;
		}

		case kMsgCreateSession: {
			const char* name;
			const char* folder;
			int32       rate = 48000;
			msg->FindInt32 ("rate", &rate);
			if (msg->FindString ("name", &name) == B_OK && msg->FindString ("folder", &folder) == B_OK) {
				CreateSession (name, folder, rate);
			}
			break;
		}

		case kMsgSave:
			if (_session) {
				SaveSession (_session);
			}
			break;

		case kMsgCleanUp:
			if (_session) {
				CleanUpFiles (_session);
			}
			break;

		case kMsgShowSaveAs:
			if (_session) {
				ShowSaveAs (_session);
			}
			break;

		case kMsgSaveAs:
			if (_session) {
				SaveAs (_session, msg);
			}
			break;

		case kMsgCloseSession:
			if (CloseSession (msg->GetBool ("ask", true))) { // the stress test doesn't
				ShowStart ();
			}
			break;

		case kMsgShowMixer:
			ShowMixer ();
			break;

		case kMsgShowExport:
			if (_session) {
				ShowExport (_session);
			}
			break;

		case kMsgShowImport:
			if (_session) {
				ShowImport ();
			}
			break;

		case kMsgImportRefs:
			if (_session) {
				ImportRefs (_session, msg, NULL, _session->audible_sample ());
			}
			break;

		case kMsgAutosave:
			if (_session) {
				Autosave (_session);
			}
			break;

		case kMsgModernLook:
			SetModernLook (!look::Modern ());
			break;

		case kMsgSaveMidi:
			ExportMidi (msg);
			break;

		case kMsgWindowClosed: {
			int32 which = 0;
			msg->FindInt32 ("which", &which);
			BRect frame;
			if (which == 'mixr') {
				_mixer = NULL;
				if (msg->FindRect ("frame", &frame) == B_OK) {
					_settings.RemoveName ("mixer_frame");
					_settings.AddRect ("mixer_frame", frame);
				}
			} else if (which == 'edit') {
				if (msg->FindRect ("frame", &frame) == B_OK) {
					_settings.RemoveName (look::EditorFrameSetting ());
					_settings.AddRect (look::EditorFrameSetting (), frame);
				}
			} else if (which == 'strt') {
				_start = NULL;
			}
			SaveSettings ();
			break;
		}

		default:
			BApplication::MessageReceived (msg);
	}
}

bool
App::QuitRequested ()
{
	if (!CloseSession (true)) {
		return false;
	}
	if (_start && _start->Lock ()) {
		_start->Quit ();
		_start = NULL;
	}
	SaveSettings ();
	AudioEngine::instance ()->stop ();
	return true;
}

/* The paths libardour reads, as configured (the launcher sets the same ones),
 * unless something already set them: Tracker and Deskbar start the binary as is. */
static void
set_ardour_paths ()
{
	setenv ("ARDOUR_DATA_PATH", POWERDAW_DATADIR, 0);
	setenv ("ARDOUR_CONFIG_PATH", POWERDAW_CONFDIR, 0);
	setenv ("ARDOUR_DLL_PATH", POWERDAW_DLLDIR, 0);
	setenv ("VAMP_PATH", POWERDAW_DLLDIR "/vamp", 0);
}

int
main (int, char**)
{
	set_ardour_paths ();
	App app;
	app.Run ();
	/* shortcut: no ARDOUR::cleanup (), the process ends right after; call it
	 * if the app ever needs to outlive its engine */
	return 0;
}
