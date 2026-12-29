/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: File ▸ Export…
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * libardour's SimpleExport knows the presets, the session range and the master
 * bus. The engine side (Exporter) lives on the app thread; the window follows the
 * ExportStatus, which any thread may read or abort.
 */
#include "export_window.h"
#include "app.h"

#include <Alert.h>
#include <Button.h>
#include <Entry.h>
#include <FilePanel.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Path.h>
#include <PopUpMenu.h>
#include <StatusBar.h>
#include <StringView.h>
#include <TextControl.h>
#include <Window.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include <glibmm.h>

#include "pbd/basename.h"
#include "pbd/error.h"
#include "pbd/mutex.h"
#include "pbd/receiver.h"

#include "ardour/audioengine.h"
#include "ardour/export_filename.h"
#include "ardour/export_format_specification.h"
#include "ardour/export_handler.h"
#include "ardour/export_preset.h"
#include "ardour/export_profile_manager.h"
#include "ardour/export_status.h"
#include "ardour/export_timespan.h"
#include "ardour/location.h"
#include "ardour/session.h"
#include "ardour/session_directory.h"
#include "ardour/simple_export.h"

using namespace ARDOUR;

enum {
	kMsgExport         = 'Xexp',
	kMsgChooseFolder   = 'Xfld',
	kMsgPulse          = 'Xpls',
	kMsgFormChanged    = 'Xfrm',
	/* from the app thread */
	kMsgExportConflict = 'Xcnf', // "file": existing files the export would replace
	kMsgExportStarted  = 'Xsta', // "status": pointer to a shared_ptr<ExportStatus>, ours to delete
	kMsgExportEnded    = 'Xend', // "error", or "cancelled", or "file": the files written
};

/* ---- the engine side, on the app thread ----------------------------------- */

namespace {

/* the last error libardour logs while it lives: the reason an export gives up */
class ErrorCatcher : public Receiver
{
public:
	ErrorCatcher () { listen_to (PBD::error); }
	~ErrorCatcher () { hangup (); }
	void Clear ()
	{
		PBD::Mutex::Lock lm (_lock);
		_last.clear ();
	}
	std::string Last ()
	{
		PBD::Mutex::Lock lm (_lock);
		return _last;
	}

protected:
	void receive (Transmitter::Channel, const char* str) override
	{
		PBD::Mutex::Lock lm (_lock);
		_last = str;
	}

private:
	PBD::Mutex  _lock;
	std::string _last;
};

struct Preset {
	std::string id;
	std::string name;
};

class Exporter : public SimpleExport
{
public:
	Exporter (ARDOUR::Session* s) { set_session (s); }

	std::vector<Preset> Presets ()
	{
		std::vector<Preset> list;
		for (auto const& p : _manager->get_presets ()) {
			list.push_back ({ p->id ().to_s (), p->name () });
		}
		std::sort (list.begin (), list.end (), [] (Preset const& a, Preset const& b) {
			return g_ascii_strcasecmp (a.name.c_str (), b.name.c_str ()) < 0;
		});
		return list;
	}

	/* what stops this export, or an empty string; fills in Conflicts () */
	std::string Prepare (std::string const& preset, std::string const& name, std::string const& folder)
	{
		Location* range = _session->locations ()->session_range_location ();
		if (!range || range->start_sample () >= range->end_sample ()) {
			return "There is nothing to export yet. Record something first.";
		}
		if (!check_outputs ()) {
			return "The session has no master bus to export.";
		}
		if (!set_preset (preset)) {
			return "The export format is gone.";
		}
		for (auto const& f : _manager->get_formats ()) {
			if (!f->format) {
				/* libardour drops the formats it needs ffmpeg for when it can't find it */
				return "This format needs the ffmpeg command, which isn't installed. Install the package "
				       "ffmpeg6_tools with HaikuDepot, then start PowerDAW again.";
			}
		}
		set_folder (folder); // makes the folder if it isn't there

		/* the same set-up as SimpleExport::run_export (), so the warnings see the real file names */
		ExportTimespanPtr span = _manager->get_timespans ().front ()->timespans->front ();
		span->set_name (name);
		span->set_realtime (false);
		span->set_range (range->start_sample (), range->end_sample ());
		for (auto const& f : _manager->get_filenames ()) {
			f->filename->set_folder (folder);
			f->filename->set_timespan (span);
		}
		auto warnings = _manager->get_warnings ();
		if (!warnings->errors.empty ()) {
			return warnings->errors.front ();
		}
		_conflicts.assign (warnings->conflicting_filenames.begin (), warnings->conflicting_filenames.end ());

		auto fn = _manager->get_filenames ().begin ();
		for (auto const& f : _manager->get_formats ()) {
			_files.push_back ((*fn++)->filename->get_path (f->format));
		}
		return "";
	}

	std::string Start ()
	{
		std::string reason;
		_errors.Clear (); // loading the formats logs the ones that need ffmpeg
		_manager->prepare_for_export ();
		try {
			if (_handler->do_export () == 0) {
				return "";
			}
		} catch (std::exception& e) {
			/* "Exception thrown by AudioGrapher::…: the reason" */
			reason = e.what ();
			const size_t colon = reason.find (": ");
			if (reason.compare (0, 9, "Exception") == 0 && colon != std::string::npos) {
				reason = reason.substr (colon + 2);
			}
		}
		if (reason.empty ()) {
			reason = _errors.Last ();
		}
		_status->abort (true);
		End ();
		_handler->reset (); // the session keeps the handler of an export that never began
		/* files opened before the one that failed; never one that was there before */
		for (auto const& f : _files) {
			if (std::find (_conflicts.begin (), _conflicts.end (), f) == _conflicts.end ()) {
				BEntry (f.c_str ()).Remove ();
			}
		}
		return "The export could not be started.\n\n" + reason;
	}

	/* the ExportStatus stopped running: give the engine back to normal playback */
	void End ()
	{
		_status->finish (TRS_UI);
		/* the engine may still be in an export cycle after an abort: this object owns what it uses */
		for (int i = 0; i < 500 && AudioEngine::instance ()->freewheeling (); ++i) {
			Glib::usleep (10000);
		}
	}

	std::shared_ptr<ExportStatus>   Status () const { return _status; }
	std::vector<std::string> const& Files () const { return _files; }
	std::vector<std::string> const& Conflicts () const { return _conflicts; }
	std::string                     LastError () { return _errors.Last (); }

private:
	ErrorCatcher             _errors;
	std::vector<std::string> _files;
	std::vector<std::string> _conflicts;
};

/* the export in progress and its window: app thread only */
std::unique_ptr<Exporter> sExporter;
BMessenger                sWindow;

void
SendError (BMessenger window, std::string const& text)
{
	BMessage reply (kMsgExportEnded);
	reply.AddString ("error", text.c_str ());
	window.SendMessage (&reply);
}

void
StartExport (BMessenger window, std::string const& preset, std::string const& name, std::string const& folder, bool replace)
{
	ARDOUR::Session* session = App::Get ()->Session ();
	if (!session || sExporter) {
		return;
	}
	if (session->actively_recording ()) {
		SendError (window, "Stop recording before you export.");
		return;
	}
	StopTransport (session); // a take that was ended while rolling on isn't in a region yet
	std::unique_ptr<Exporter> exporter (new Exporter (session));
	std::string error = exporter->Prepare (preset, name, folder);
	if (!error.empty ()) {
		SendError (window, error);
		return;
	}
	if (!exporter->Conflicts ().empty () && !replace) {
		BMessage reply (kMsgExportConflict);
		for (auto const& f : exporter->Conflicts ()) {
			reply.AddString ("file", f.c_str ());
		}
		window.SendMessage (&reply);
		return;
	}
	error = exporter->Start ();
	if (!error.empty ()) {
		SendError (window, error);
		return;
	}
	BMessage reply (kMsgExportStarted);
	reply.AddPointer ("status", new std::shared_ptr<ExportStatus> (exporter->Status ()));
	sExporter = std::move (exporter);
	window.SendMessage (&reply);
}

void
EndExport (BMessenger window)
{
	if (!sExporter) {
		return;
	}
	const bool aborted = sExporter->Status ()->aborted ();
	const bool failed  = sExporter->Status ()->errors ();
	BMessage   reply (kMsgExportEnded);
	sExporter->End ();
	if (failed) {
		reply.AddString ("error", ("The export failed.\n\n" + sExporter->LastError ()).c_str ());
	} else if (aborted) {
		reply.AddBool ("cancelled", true);
	} else {
		for (auto const& f : sExporter->Files ()) {
			reply.AddString ("file", f.c_str ());
		}
	}
	sExporter.reset (); // removes the files of an aborted export
	window.SendMessage (&reply);
}

} // namespace

/* ---- the window -------------------------------------------------------------- */

class ExportWindow : public BWindow
{
public:
	ExportWindow (std::vector<Preset> const& presets, std::string const& name, std::string const& folder, double seconds);
	~ExportWindow ();
	void MessageReceived (BMessage*) override;
	bool QuitRequested () override;

private:
	void Export (bool replace);
	void Running (bool);
	void Pulse ();
	void FormChanged ();
	void ShowAlert (std::string const& text);

	BTextControl*   _name;
	BTextControl*   _folder;
	BMenuField*     _format;
	BButton*        _choose;
	BStatusBar*     _bar;
	BString         _idle_text; // what gets exported
	BButton*        _cancel;
	BButton*        _export;
	BFilePanel*     _panel;
	BMessageRunner* _runner;
	bool            _starting; // the app thread is setting the export up
	bool            _ending;   // … or cleaning up after it
	bool            _quit_when_done;

	std::shared_ptr<ExportStatus> _status; // set while an export runs
};

ExportWindow::ExportWindow (std::vector<Preset> const& presets, std::string const& name, std::string const& folder, double seconds)
	: BWindow (BRect (0, 0, 460, 200), "Export", B_TITLED_WINDOW,
	           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE | B_ASYNCHRONOUS_CONTROLS)
	, _panel (NULL)
	, _runner (NULL)
	, _starting (false)
	, _ending (false)
	, _quit_when_done (false)
{
	SetFeel (B_MODAL_APP_WINDOW_FEEL); // the engine can't do anything else meanwhile

	_name   = new BTextControl ("name", "Name:", name.c_str (), NULL);
	_folder = new BTextControl ("folder", "Folder:", folder.c_str (), NULL);
	_name->TextView ()->DisallowChar ('/');
	_name->SetModificationMessage (new BMessage (kMsgFormChanged));
	_folder->SetModificationMessage (new BMessage (kMsgFormChanged));
	_folder->SetExplicitMinSize (BSize (280, B_SIZE_UNSET));

	BPopUpMenu* menu = new BPopUpMenu ("format");
	for (auto const& p : presets) {
		BMessage* m = new BMessage (kMsgFormChanged);
		m->AddString ("id", p.id.c_str ());
		menu->AddItem (new BMenuItem (p.name.c_str (), m));
	}
	BMenuItem* first = menu->FindItem ("WAV @ session-rate");
	if (!first) {
		first = menu->ItemAt (0);
	}
	if (first) {
		first->SetMarked (true);
	}
	_format = new BMenuField ("format", "Format:", menu);
	_choose = new BButton ("choose", "Choose…", new BMessage (kMsgChooseFolder));

	_idle_text.SetToFormat ("The whole session, %d:%04.1f, from the master bus", (int) (seconds / 60), seconds - 60 * (int) (seconds / 60));

	_bar = new BStatusBar ("progress");
	_bar->SetMaxValue (1);
	_bar->SetText (_idle_text);

	_cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
	_export = new BButton ("export", "Export", new BMessage (kMsgExport));
	_export->MakeDefault (true);

	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.AddGrid ()
			.AddTextControl (_name, 0, 0, B_ALIGN_RIGHT, 1, 2)
			.AddMenuField (_format, 0, 1, B_ALIGN_RIGHT, 1, 2)
			.AddTextControl (_folder, 0, 2)
			.Add (_choose, 2, 2)
		.End ()
		.Add (_bar)
		.AddGroup (B_HORIZONTAL)
			.AddGlue ()
			.Add (_cancel)
			.Add (_export)
		.End ();

	_name->MakeFocus (true);
	_name->TextView ()->SelectAll ();
	CenterOnScreen ();
}

ExportWindow::~ExportWindow ()
{
	delete _runner;
	delete _panel;
}

void
ExportWindow::ShowAlert (std::string const& text)
{
	BAlert* alert = new BAlert ("Export", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	alert->Go ();
}

void
ExportWindow::FormChanged ()
{
	_export->SetEnabled (!_starting && !_ending && !_status && _name->TextView ()->TextLength () > 0 && _folder->TextView ()->TextLength () > 0);
	_cancel->SetLabel ("Cancel");
}

void
ExportWindow::Running (bool running)
{
	_name->SetEnabled (!running);
	_folder->SetEnabled (!running);
	_format->SetEnabled (!running);
	_choose->SetEnabled (!running);
	FormChanged ();
}

void
ExportWindow::Export (bool replace)
{
	BMenuItem*  item = _format->Menu ()->FindMarked ();
	const char* id   = NULL;
	if (_starting || _status || !_export->IsEnabled () || !item || item->Message ()->FindString ("id", &id) != B_OK) {
		return;
	}
	_starting = true;
	Running (true);
	_bar->Reset ();
	_bar->SetMaxValue (1);
	_bar->SetText ("Starting…");

	const BMessenger  self (this);
	const std::string preset = id, name = _name->Text (), folder = _folder->Text ();
	RunInApp ([=] { StartExport (self, preset, name, folder, replace); });
}

void
ExportWindow::Pulse ()
{
	if (!_status) {
		return;
	}
	if (!_status->running ()) {
		_status.reset ();
		delete _runner;
		_runner = NULL;
		_ending = true;
		const BMessenger self (this);
		RunInApp ([=] { EndExport (self); });
		return;
	}
	const char* what = "Exporting…";
	double      done = 0;
	switch (_status->active_job) {
		case ExportStatus::Exporting:
			if (_status->total_samples > 0) {
				done = _status->processed_samples / (double) _status->total_samples;
			}
			break;
		case ExportStatus::Normalizing:
		case ExportStatus::Encoding:
			what = _status->active_job == ExportStatus::Encoding ? "Encoding…" : "Normalizing…";
			if (_status->total_postprocessing_cycles > 0) {
				done = _status->current_postprocessing_cycle / (double) _status->total_postprocessing_cycles;
			}
			break;
		default:
			what = "Finishing…";
			done = 1;
	}
	BString percent;
	percent.SetToFormat ("%d%%", (int) (100 * std::min (done, 1.)));
	_bar->SetTo (std::min (done, 1.), what, percent);
}

bool
ExportWindow::QuitRequested ()
{
	/* Cancel, Escape and the close button stop a running export first. EndExport ()
	 * answers when the engine is back to normal. */
	if (_status) {
		_status->abort ();
		_quit_when_done = CurrentMessage () && !CurrentMessage ()->HasPointer ("source"); // not the Cancel button
		return false;
	}
	return !_starting && !_ending;
}

void
ExportWindow::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgExport:
			Export (false);
			break;

		case kMsgFormChanged:
			FormChanged ();
			break;

		case kMsgChooseFolder: {
			if (!_panel) {
				BMessenger self (this);
				_panel = new BFilePanel (B_OPEN_PANEL, &self, NULL, B_DIRECTORY_NODE, false, NULL, NULL, true);
				_panel->Window ()->SetTitle ("PowerDAW: Export folder");
				_panel->SetButtonLabel (B_DEFAULT_BUTTON, "Choose");
			}
			if (BEntry (_folder->Text ()).IsDirectory ()) {
				_panel->SetPanelDirectory (_folder->Text ());
			}
			_panel->Show ();
			break;
		}

		case B_REFS_RECEIVED: {
			entry_ref ref;
			if (msg->FindRef ("refs", &ref) == B_OK) {
				BEntry entry (&ref, true);
				_folder->SetText (BPath (&entry).Path ());
			}
			break;
		}

		case kMsgExportConflict: {
			_starting = false;
			Running (false);
			_bar->SetText (_idle_text);
			BString     text;
			const char* file;
			int32       n = 0;
			for (; msg->FindString ("file", n, &file) == B_OK; ++n) {
				text << "\n" << BPath (file).Leaf ();
			}
			text.Prepend (n == 1 ? "This file is already in the folder. Do you want to replace it?\n"
			                     : "These files are already in the folder. Do you want to replace them?\n");
			BAlert* alert = new BAlert ("Export", text, "Cancel", "Replace", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->SetShortcut (0, B_ESCAPE);
			if (alert->Go () == 1) {
				Export (true);
			}
			break;
		}

		case kMsgExportStarted: {
			std::shared_ptr<ExportStatus>* status = NULL;
			if (msg->FindPointer ("status", (void**)&status) == B_OK) {
				_status = *status;
				delete status;
				_starting = false;
				_runner   = new BMessageRunner (BMessenger (this), new BMessage (kMsgPulse), 100000);
			}
			break;
		}

		case kMsgPulse:
			Pulse ();
			break;

		case kMsgExportEnded: {
			_starting = _ending = false;
			Running (false);
			const char* text = NULL;
			_bar->Reset ();
			_bar->SetMaxValue (1);
			_bar->SetText (_idle_text);
			if (msg->FindString ("error", &text) == B_OK) {
				ShowAlert (text);
			} else if (msg->FindString ("file", &text) == B_OK) {
				type_code type;
				int32     n = 0;
				msg->GetInfo ("file", &type, &n);
				BString done;
				if (n == 1) {
					done << "Exported " << BPath (text).Leaf ();
				} else {
					done << "Exported " << n << " files";
				}
				_bar->SetTo (1, done);
				_cancel->SetLabel ("Close");
			} else {
				_bar->SetText ("Export cancelled");
			}
			if (_quit_when_done) {
				PostMessage (B_QUIT_REQUESTED);
			}
			break;
		}

		default:
			BWindow::MessageReceived (msg);
	}
}

/* ---- the app's side ------------------------------------------------------------- */

void
ShowExport (ARDOUR::Session* session)
{
	if (sWindow.LockTarget ()) {
		BLooper* looper = NULL;
		sWindow.Target (&looper);
		dynamic_cast<BWindow*> (looper)->Activate ();
		looper->Unlock ();
		return;
	}
	Location* range = session->locations ()->session_range_location ();
	double    secs  = range ? (range->end_sample () - range->start_sample ()) / (double) session->nominal_sample_rate () : 0;

	ExportWindow* w = new ExportWindow (Exporter (session).Presets (), session->snap_name (),
	                                    session->session_directory ().export_path (), secs);
	sWindow = BMessenger (w);
	w->Show ();
}

bool
CloseExport ()
{
	if (!sWindow.LockTarget ()) {
		return true;
	}
	BLooper* looper = NULL;
	sWindow.Target (&looper);
	if (sExporter) {
		dynamic_cast<BWindow*> (looper)->Activate ();
		looper->Unlock ();
		return false;
	}
	looper->Quit ();
	return true;
}
