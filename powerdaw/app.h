/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <Application.h>
#include <Message.h>
#include <Rect.h>
#include <String.h>

#include <mutex>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "pbd/event_loop.h"
#include "pbd/rwlock.h"
#include "pbd/signals.h"

namespace ARDOUR { class Session; }

class BFilePanel;
class EditorWindow;
class MixerWindow;
class StartWindow;

enum {
	kMsgNewSession     = 'Nnew', // show the "New session" window
	kMsgOpenSession    = 'Nopn', // show the open panel
	kMsgOpenPath       = 'Opth', // "path": session folder
	kMsgCreateSession  = 'Ccrt', // "name", "folder", "rate"
	kMsgSave           = 'Nsav',
	kMsgCleanUp        = 'Nclu',
	kMsgShowSaveAs     = 'Wsas',
	kMsgSaveAs         = 'Nsas', // "directory", "name": of the new session
	kMsgCloseSession   = 'Ncls',
	kMsgShowMixer      = 'Wmix',
	kMsgShowSettings   = 'Wset',
	kMsgShowExport     = 'Wexp',
	kMsgShowImport     = 'Wimp',
	kMsgImportRefs     = 'Rimp', // "refs": audio and MIDI files for new tracks at the playhead
	kMsgSaveMidi       = 'Nmid', // "directory", "name": of the MIDI file to write
	kMsgAutosave       = 'Nasv',
	kMsgModernLook     = 'Wlok', // the other look
	kMsgSetBackend     = 'Sbkn', // "name": audio backend for the next session
	kMsgRunSlot        = 'Rslt', // there are calls to run
	kMsgWindowClosed   = 'Wcls', // "which": 'edit' or 'mixr'
};

/* PBD::EventLoop on the BApplication's thread: libardour signals connected with
 * this loop run on the app thread, before its next message. */
class BeEventLoop : public PBD::EventLoop
{
public:
	BeEventLoop () : PBD::EventLoop ("gui") {}
	bool call_slot (InvalidationRecord*, const std::function<void()>&) override;
	PBD::RWLock& slot_invalidation_rwlock () override { return _lock; }
	void run ();
	void drop_calls (); // those of RunInApp ()

private:
	struct QueuedCall {
		InvalidationRecord*   ir;
		std::function<void()> fn;
	};
	void Wake (); // with _calls_lock

	PBD::RWLock            _lock;
	std::mutex             _calls_lock;
	std::deque<QueuedCall> _calls;
	bool                   _woken = false; // a kMsgRunSlot is on its way
};

/* Run f on the app thread, the only thread that talks to the session
 * (it owns the SessionEvent pool that requests need). Safe from any thread. */
void RunInApp (std::function<void()> f);

/* Shows a warning; doesn't wait until it is read unless told to (not on the app thread). */
void Warn (std::string const& text, bool wait = false);

class App : public BApplication
{
public:
	App ();
	~App ();

	void ReadyToRun () override;
	void ArgvReceived (int32 argc, char** argv) override;
	void RefsReceived (BMessage*) override;
	void DispatchMessage (BMessage*, BHandler*) override;
	void MessageReceived (BMessage*) override;
	void AboutRequested () override;
	bool QuitRequested () override;

	/* ARDOUR_BACKEND, else the one chosen in Settings, else Media Kit, else the dummy */
	std::string BackendName ();

	ARDOUR::Session* Session () const { return _session; }
	BeEventLoop*     EventLoop () { return &_loop; }

	BMessage& Settings () { return _settings; }
	const std::vector<std::string>& Recent () const { return _recent; }

	/* Save as… gave the open session a new folder */
	void SessionMoved (const std::string& folder);

	static App* Get () { return static_cast<App*> (be_app); }

private:
	bool StartEngine (uint32 rate);
	void OpenSession (const std::string& path);
	void CreateSession (const std::string& name, const std::string& folder, uint32 rate);
	bool CloseSession (bool ask);
	void SessionReady (ARDOUR::Session*, const std::string& folder);
	void ShowStart ();
	void ShowEditor ();
	void ShowMixer ();
	void CloseViews ();
	void SetModernLook (bool);
	void AddRecent (const std::string& folder);
	void LoadSettings ();
	void SaveSettings ();
	void MediaServerChanged (uint32 what);

	BeEventLoop       _loop;
	std::pair<team_id, team_id> _media_teams { -1, -1 }; // when the engine was started
	ARDOUR::Session*  _session;
	PBD::ScopedConnection _save_requested;
	std::string       _session_folder;

	StartWindow*  _start;
	EditorWindow* _editor;
	MixerWindow*  _mixer;
	BMessenger    _settings_window;
	BFilePanel*   _open_panel;
	std::string   _argv_session;

	BMessage                 _settings; // "editor_frame", "mixer_frame" BRects
	std::vector<std::string> _recent;
};

/* On the app thread: stop the transport and wait until what was recorded is in regions.
 * Exporting or closing the session before that throws the take away. False if it takes too
 * long: the disk is slow, or the sound card has stopped. */
bool StopTransport (ARDOUR::Session*);
static const char* const kStillWriting = "PowerDAW is still writing the last recording. Try again in a moment.";

std::string SessionDisplayName (const std::string& folder);
