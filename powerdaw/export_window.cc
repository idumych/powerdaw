/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: File ▸ Export…
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * libardour's SimpleExport knows the presets, the session range and the master
 * bus; stems get a channel configuration for each track and bus instead. The engine side (Exporter) lives on the app thread; the window follows the
 * ExportStatus, which any thread may read or abort.
 */
#include "export_window.h"
#include "app.h"
#include "windows.h"

#include <Alert.h>
#include <Roster.h>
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
#include <cmath>
#include <cstdlib>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include <glibmm.h>

#include "pbd/basename.h"
#include "pbd/error.h"
#include "pbd/mutex.h"
#include "pbd/receiver.h"

#include "ardour/audio_port.h"
#include "ardour/audioengine.h"
#include "ardour/export_channel.h"
#include "ardour/export_channel_configuration.h"
#include "ardour/export_filename.h"
#include "ardour/export_format_specification.h"
#include "ardour/export_handler.h"
#include "ardour/export_preset.h"
#include "ardour/export_profile_manager.h"
#include "ardour/export_status.h"
#include "ardour/export_timespan.h"
#include "ardour/io.h"
#include "ardour/location.h"
#include "ardour/route.h"
#include "ardour/playlist.h"
#include "ardour/session.h"
#include "ardour/session_directory.h"
#include "ardour/simple_export.h"
#include "ardour/track.h"

using namespace ARDOUR;

enum {
	kMsgExport         = 'Xexp',
	kMsgChooseFolder   = 'Xfld',
	kMsgOpenFolder     = 'Xopf',
	kMsgPulse          = 'Xpls',
	kMsgFormChanged    = 'Xfrm',
	kMsgRange          = 'Xrng', // "start", "end": int64 samples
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

/* what the window asks for */
struct ExportJob {
	std::string preset;
	std::string name;
	std::string folder;
	samplepos_t start;
	samplepos_t end;
	bool        stems;   // a file for each track and bus, else one of the master bus
	bool        replace; // files that are there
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
	std::string Prepare (ExportJob const& job)
	{
		if (job.start >= job.end) {
			return "There is nothing to export yet. Record something first.";
		}
		if (!job.stems && !check_outputs ()) {
			return "The session has no master bus to export.";
		}
		if (!set_preset (job.preset)) {
			return "The export format is gone.";
		}
		for (auto const& f : _manager->get_formats ()) {
			if (!f->format) {
				/* libardour drops the formats it needs ffmpeg for when it can't find it */
				return "This format needs the ffmpeg command, which isn't installed. Install the package "
				       "ffmpeg6_tools with HaikuDepot, then start PowerDAW again.";
			}
		}
		if (job.stems && !AddStems ()) {
			return "There are no tracks or buses with sound to export.";
		}
		set_folder (job.folder); // makes the folder if it isn't there

		/* the same set-up as SimpleExport::run_export (), so the warnings see the real file names */
		auto spans = _manager->get_timespans ().front ()->timespans;
		if (spans->empty ()) {
			spans->push_back (_handler->add_timespan ()); // nothing is recorded, but a range was typed
		}
		ExportTimespanPtr span = spans->front ();
		span->set_name (job.name);
		span->set_realtime (false);
		span->set_range (job.start, job.end);
		for (auto const& f : _manager->get_filenames ()) {
			f->filename->set_folder (job.folder);
			f->filename->set_timespan (span);
			if (job.stems) {
				f->filename->include_timespan = true; // "name_track.wav"
			}
		}
		auto warnings = _manager->get_warnings ();
		if (!warnings->errors.empty ()) {
			return warnings->errors.front ();
		}
		_conflicts.assign (warnings->conflicting_filenames.begin (), warnings->conflicting_filenames.end ());

		auto fn = _manager->get_filenames ().begin ();
		for (auto const& f : _manager->get_formats ()) {
			for (auto const& c : _manager->get_channel_configs ()) {
				(*fn)->filename->set_channel_config (c->config);
				_files.push_back ((*fn)->filename->get_path (f->format));
			}
			(*fn++)->filename->set_channel_config (ExportChannelConfigPtr ()); // it would keep the ports
		}
		if (std::set<std::string> (_files.begin (), _files.end ()).size () < _files.size ()) {
			return "Two tracks would get the same file name. Rename one of them.";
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
	/* one configuration for each track and bus: what it sends on, after its fader and pan */
	bool AddStems ()
	{
		_manager->clear_channel_configs ();
		bool any = false;
		for (auto const& r : SortedRoutes (_session, false)) {
			const uint32_t n = r->n_outputs ().n_audio ();
			if (n == 0 || !r->active ()) {
				continue; // MIDI without an instrument
			}
			ExportChannelConfigPtr config = _manager->add_channel_config ()->config;
			config->set_name (r->name ());
			for (uint32_t i = 0; i < n; ++i) {
				PortExportChannel* channel = new PortExportChannel;
				channel->add_port (r->output ()->audio (i));
				config->register_channel (ExportChannelPtr (channel));
			}
			any = true;
		}
		/* each file made as loud as the next: their levels wouldn't be those of the mix */
		for (auto const& f : _manager->get_formats ()) {
			f->format->set_normalize (false);
		}
		return any;
	}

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
StartExport (BMessenger window, ExportJob const& job)
{
	ARDOUR::Session* session = App::Get ()->Session ();
	if (!session || sExporter) {
		return;
	}
	if (session->actively_recording ()) {
		SendError (window, "Stop recording before you export.");
		return;
	}
	if (!StopTransport (session)) { // a take that was ended while rolling on isn't in a region yet
		SendError (window, kStillWriting);
		return;
	}
	std::unique_ptr<Exporter> exporter (new Exporter (session));
	std::string error = exporter->Prepare (job);
	if (!error.empty ()) {
		SendError (window, error);
		return;
	}
	if (!exporter->Conflicts ().empty () && !job.replace) {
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

namespace {
struct Range {
	std::string name;
	samplepos_t start;
	samplepos_t end;
};
}

/* the whole session, the loop and punch ranges, named ranges, and from each marker to the next */
static std::vector<Range>
Ranges (ARDOUR::Session* session)
{
	std::vector<Range>                             ranges;
	std::vector<std::pair<samplepos_t, std::string> > marks;
	samplepos_t                                    start = 0, end = 0;
	Location*                                      whole = session->locations ()->session_range_location ();
	if (whole) {
		start = whole->start_sample ();
		end   = whole->end_sample ();
	}
	ranges.push_back ({ "Whole session", start, end });
	for (Location* l : session->locations ()->list ()) {
		if (l->is_auto_loop ()) {
			ranges.push_back ({ "Loop range", l->start_sample (), l->end_sample () });
		} else if (l->is_auto_punch ()) {
			ranges.push_back ({ "Punch range", l->start_sample (), l->end_sample () });
		} else if (l->is_range_marker () && !l->is_hidden ()) {
			ranges.push_back ({ l->name (), l->start_sample (), l->end_sample () });
		} else if (l->is_mark () && !l->is_hidden ()) {
			marks.push_back (std::make_pair (l->start_sample (), l->name ()));
		}
	}
	std::sort (marks.begin (), marks.end ());
	if (!marks.empty ()) {
		marks.insert (marks.begin (), std::make_pair (start, std::string ("Start")));
		marks.push_back (std::make_pair (end, std::string ("End")));
	}
	for (size_t i = 1; i < marks.size (); ++i) {
		if (marks[i - 1].first < marks[i].first) {
			ranges.push_back ({ marks[i - 1].second + " to " + marks[i].second, marks[i - 1].first, marks[i].first });
		}
	}
	return ranges;
}

/* "3:07.250" */
static std::string
TimeText (samplepos_t at, samplecnt_t rate)
{
	const long long ms = llrint (at * 1000. / rate);
	char            text[32];
	snprintf (text, sizeof (text), "%lld:%02lld.%03lld", ms / 60000, ms / 1000 % 60, ms % 1000);
	return text;
}

/* hours:minutes:seconds, the first ones may be left out; -1 if it isn't a time */
static samplepos_t
ParseTime (const char* text, samplecnt_t rate)
{
	double seconds = 0;
	for (int part = 0; part < 3; ++part) {
		char* end;
		if (*text < '0' || *text > '9') { // strtod also takes signs, spaces and names
			return -1;
		}
		seconds = seconds * 60 + strtod (text, &end);
		if (*end == '\0') {
			return llrint (seconds * rate);
		}
		if (*end != ':') {
			return -1;
		}
		text = end + 1;
	}
	return -1;
}

class ExportWindow : public BWindow
{
public:
	ExportWindow (std::vector<Preset> const& presets, std::string const& name, std::string const& folder,
	              std::vector<Range> const& ranges, samplecnt_t rate);
	~ExportWindow ();
	void MessageReceived (BMessage*) override;
	bool QuitRequested () override;

private:
	void Export (bool replace);
	void Running (bool);
	void Pulse ();
	void FormChanged ();
	void SetRange (samplepos_t start, samplepos_t end);
	int32 Ask (BAlert* alert);
	void ShowAlert (std::string const& text);

	BTextControl*   _name;
	BTextControl*   _folder;
	BMenuField*     _format;
	BMenuField*     _what;
	BMenuField*     _range;
	BTextControl*   _from;
	BTextControl*   _to;
	BButton*        _choose;
	BStatusBar*     _bar;
	BString         _idle_text; // what gets exported
	BButton*        _cancel;
	BButton*        _open;
	BString         _exported; // the folder of the last export
	BButton*        _export;
	BFilePanel*     _panel;
	BMessageRunner* _runner;
	bool            _starting; // the app thread is setting the export up
	bool            _ending;   // … or cleaning up after it
	bool            _quit_when_done;

	samplecnt_t     _rate;
	samplepos_t     _start; // -1 if what is typed isn't a time
	samplepos_t     _end;

	std::shared_ptr<ExportStatus> _status; // set while an export runs
};

ExportWindow::ExportWindow (std::vector<Preset> const& presets, std::string const& name, std::string const& folder,
                            std::vector<Range> const& ranges, samplecnt_t rate)
	: BWindow (BRect (0, 0, 460, 200), "Export", B_TITLED_WINDOW,
	           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE | B_ASYNCHRONOUS_CONTROLS)
	, _panel (NULL)
	, _runner (NULL)
	, _starting (false)
	, _ending (false)
	, _quit_when_done (false)
	, _rate (rate)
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

	menu = new BPopUpMenu ("what");
	menu->AddItem (new BMenuItem ("The mix, from the master bus", new BMessage (kMsgFormChanged)));
	menu->AddItem (new BMenuItem ("Each track and bus, as its own file", new BMessage (kMsgFormChanged)));
	menu->ItemAt (0)->SetMarked (true);
	_what = new BMenuField ("what", "Export:", menu);

	menu = new BPopUpMenu ("range");
	for (auto const& range : ranges) {
		BMessage* m = new BMessage (kMsgRange);
		m->AddInt64 ("start", range.start);
		m->AddInt64 ("end", range.end);
		menu->AddItem (new BMenuItem (range.name.c_str (), m));
	}
	menu->AddItem (new BMenuItem ("As typed", new BMessage (kMsgFormChanged)));
	menu->ItemAt (0)->SetMarked (true);
	_range = new BMenuField ("range", "Range:", menu);
	_from  = new BTextControl ("from", "From:", "", NULL);
	_to    = new BTextControl ("to", "To:", "", NULL);
	_from->SetModificationMessage (new BMessage (kMsgFormChanged));
	_to->SetModificationMessage (new BMessage (kMsgFormChanged));

	_bar = new BStatusBar ("progress");
	_bar->SetMaxValue (1);

	_cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
	_export = new BButton ("export", "Export", new BMessage (kMsgExport));
	_export->MakeDefault (true);
	_open = new BButton ("open", "Open folder", new BMessage (kMsgOpenFolder));
	_open->SetEnabled (false); // until there is something in it

	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.AddGrid ()
			.AddTextControl (_name, 0, 0, B_ALIGN_RIGHT, 1, 2)
			.AddMenuField (_format, 0, 1, B_ALIGN_RIGHT, 1, 2)
			.AddTextControl (_folder, 0, 2)
			.Add (_choose, 2, 2)
			.AddMenuField (_what, 0, 3, B_ALIGN_RIGHT, 1, 2)
			.AddMenuField (_range, 0, 4, B_ALIGN_RIGHT, 1, 2)
			.Add (_from->CreateLabelLayoutItem (), 0, 5)
			.AddGroup (B_HORIZONTAL, B_USE_DEFAULT_SPACING, 1, 5, 2)
				.Add (_from->CreateTextViewLayoutItem ())
				.Add (_to)
			.End ()
		.End ()
		.Add (_bar)
		.AddGroup (B_HORIZONTAL)
			.Add (_open)
			.AddGlue ()
			.Add (_cancel)
			.Add (_export)
		.End ();

	SetRange (ranges[0].start, ranges[0].end);
	_name->MakeFocus (true);
	_name->TextView ()->SelectAll ();
	CenterOnScreen ();
}

ExportWindow::~ExportWindow ()
{
	delete _runner;
	delete _panel;
}

/* This window is as modal as an alert: a click on it would cover the alert it waits for,
 * and neither would answer. So it's a normal one meanwhile. */
int32
ExportWindow::Ask (BAlert* alert)
{
	SetFeel (B_NORMAL_WINDOW_FEEL);
	int32 answer = alert->Go ();
	SetFeel (B_MODAL_APP_WINDOW_FEEL);
	return answer;
}

void
ExportWindow::ShowAlert (std::string const& text)
{
	BAlert* alert = new BAlert ("Export", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	Ask (alert);
}

void
ExportWindow::SetRange (samplepos_t start, samplepos_t end)
{
	_start = start;
	_end   = end;
	_from->SetText (TimeText (start, _rate).c_str ());
	_to->SetText (TimeText (end, _rate).c_str ());
	FormChanged ();
}

void
ExportWindow::FormChanged ()
{
	/* a time that wasn't edited stays exact to the sample */
	const bool new_start = _start < 0 || TimeText (_start, _rate) != _from->Text ();
	const bool new_end   = _end < 0 || TimeText (_end, _rate) != _to->Text ();
	if (new_start) {
		_start = ParseTime (_from->Text (), _rate);
	}
	if (new_end) {
		_end = ParseTime (_to->Text (), _rate);
	}
	if (new_start || new_end) {
		_range->Menu ()->ItemAt (_range->Menu ()->CountItems () - 1)->SetMarked (true);
	}
	const bool times = _start >= 0 && _end >= 0;
	const bool range = times && _start < _end;
	const bool busy  = _starting || _ending || _status;
	_export->SetEnabled (!busy && range && _name->TextView ()->TextLength () > 0 && _folder->TextView ()->TextLength () > 0);
	_cancel->SetLabel ("Cancel");
	if (range) {
		_idle_text = "Length ";
		_idle_text << TimeText (_end - _start, _rate).c_str ();
	} else {
		_idle_text = times ? "The range is empty" : "Times are minutes:seconds, such as 1:30.5";
	}
	if (!busy) {
		_bar->SetTo (0, _idle_text);
	}
}

void
ExportWindow::Running (bool running)
{
	_name->SetEnabled (!running);
	_folder->SetEnabled (!running);
	_format->SetEnabled (!running);
	_what->SetEnabled (!running);
	_range->SetEnabled (!running);
	_from->SetEnabled (!running);
	_to->SetEnabled (!running);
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

	const BMessenger self (this);
	const ExportJob  job { id, _name->Text (), _folder->Text (), _start, _end, _what->Menu ()->FindMarkedIndex () == 1, replace };
	RunInApp ([=] { StartExport (self, job); });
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

		case kMsgOpenFolder: {
			entry_ref ref;
			status_t  err = get_ref_for_path (_exported, &ref);
			if (err == B_OK) {
				err = be_roster->Launch (&ref);
			}
			if (err != B_OK && err != B_ALREADY_RUNNING) { // Tracker is
				ShowAlert ("The folder could not be opened.");
			}
			break;
		}

		case kMsgRange:
			SetRange (msg->GetInt64 ("start", 0), msg->GetInt64 ("end", 0));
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
			const int32 most = 12;
			for (; msg->FindString ("file", n, &file) == B_OK; ++n) {
				if (n < most) {
					text << "\n" << BPath (file).Leaf ();
				}
			}
			if (n > most) {
				text << "\nand " << n - most << " more";
			}
			text.Prepend (n == 1 ? "This file is already in the folder. Do you want to replace it?\n"
			                     : "These files are already in the folder. Do you want to replace them?\n");
			BAlert* alert = new BAlert ("Export", text, "Cancel", "Replace", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->SetShortcut (0, B_ESCAPE);
			if (Ask (alert) == 1) {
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
				_exported = _folder->Text ();
				_open->SetEnabled (true);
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
	/* The engine lets the session range grow with its own edits, known by their names, but
	 * not with an import or a region moved to another track: "Whole session" would leave
	 * their sound out. A range that Ardour's user set stays as it is. */
	for (auto const& r : SortedRoutes (session, false)) {
		std::shared_ptr<Track> track = std::dynamic_pointer_cast<Track> (r);
		if (track && track->playlist () && !track->playlist ()->empty ()) {
			const std::pair<timepos_t, timepos_t> extent = track->playlist ()->get_extent ();
			session->maybe_update_session_range (extent.first, extent.second);
		}
	}

	ExportWindow* w = new ExportWindow (Exporter (session).Presets (), session->snap_name (),
	                                    session->session_directory ().export_path (),
	                                    Ranges (session), session->nominal_sample_rate ());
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
