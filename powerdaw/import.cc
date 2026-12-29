/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: File ▸ Import…
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * The engine copies the files in a thread of its own, while a window shows the
 * progress. The regions and tracks are made on the app thread when it's done.
 */
#include "import.h"
#include "app.h"
#include "fades.h"
#include "midi_files.h"
#include "plugins.h"

#include <Alert.h>
#include <Button.h>
#include <Entry.h>
#include <FilePanel.h>
#include <LayoutBuilder.h>
#include <MessageRunner.h>
#include <Path.h>
#include <StatusBar.h>
#include <Window.h>

#include <algorithm>
#include <string>
#include <vector>

#include "pbd/basename.h"
#include "pbd/pthread_utils.h"

#include "ardour/audiofilesource.h"
#include "ardour/audio_track.h"
#include "ardour/import_status.h"
#include "ardour/midi_track.h"
#include "ardour/plugin_manager.h"
#include "ardour/smf_source.h"
#include "ardour/playlist.h"
#include "ardour/region.h"
#include "ardour/region_factory.h"
#include "ardour/session.h"
#include "ardour/session_event.h"
#include "ardour/source_factory.h"
#include "ardour/track.h"
#include "temporal/tempo.h"

using namespace ARDOUR;

static const uint32 kMsgPulse = 'Ipls';

namespace {
struct Import {
	Session*               session;
	std::shared_ptr<Track> to;
	samplepos_t            at;
	std::vector<uint32>    channels; // of each file in status.paths; 0 for MIDI files
	std::vector<std::vector<std::string>> parts; // of each file, if it is a MIDI file
	std::string            skipped;  // names of the files that can't be read
	bool                   cancelled = false; // by the user; the engine sets status.cancel for errors too
	ImportStatus           status;
	pthread_t              thread;
	BMessenger             window;
};
}

static std::unique_ptr<Import> sImport; // while one runs
static BFilePanel*             sPanel = NULL;

static void
ShowAlert (std::string const& text)
{
	BAlert* alert = new BAlert ("Import", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	alert->Go (NULL); // doesn't hold up the app thread
}

/* ---- progress ------------------------------------------------------------------ */

class ImportWindow : public BWindow
{
public:
	ImportWindow (Import* import)
		: BWindow (BRect (0, 0, 380, 90), "Import", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _import (import)
	{
		SetFeel (B_MODAL_APP_WINDOW_FEEL);
		_bar = new BStatusBar ("progress");
		_bar->SetMaxValue (1);
		_bar->SetExplicitMinSize (BSize (360, B_SIZE_UNSET));
		_cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		Progress (); // before the layout: a bar without text is only as high as its frame then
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
	~ImportWindow () { delete _runner; }

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what == kMsgPulse) {
			Progress ();
		} else {
			BWindow::MessageReceived (msg);
		}
	}

	/* Cancel, Escape and the close button: EndImport () closes the window */
	bool QuitRequested () override
	{
		_import->cancelled     = true;
		_import->status.cancel = true;
		_cancel->SetEnabled (false);
		return false;
	}

private:
	void Progress ()
	{
		size_t count = _import->status.paths.size ();
		size_t n     = std::min<size_t> (std::max<uint32_t> (_import->status.current, 1), count);
		BString text, of;
		text << "Importing " << BPath (_import->status.paths[n - 1].c_str ()).Leaf ();
		be_plain_font->TruncateString (&text, B_TRUNCATE_MIDDLE, 280);
		if (count > 1) {
			of << n << " of " << count;
		}
		_bar->SetTo (std::min (1.f, (n - 1 + _import->status.progress) / count), text, of);
	}

	Import*         _import; // outlives the window
	BStatusBar*     _bar;
	BButton*        _cancel;
	BMessageRunner* _runner;
};

/* ---- the session's side -------------------------------------------------------- */

/* one region of the whole file (or MIDI file's track), from its channels' sources */
static std::shared_ptr<Region>
WholeFile (SourceList const& sources, std::string const& name)
{
	const bool midi = sources.front ()->type () == DataType::MIDI;
	PBD::PropertyList props;
	props.add (Properties::start, timepos_t (midi ? Temporal::BeatTime : Temporal::AudioTime));
	props.add (Properties::length, sources.front ()->length ());
	props.add (Properties::name, name);
	props.add (Properties::layer, 0);
	props.add (Properties::whole_file, true);
	props.add (Properties::external, true);
	props.add (Properties::opaque, true);
	return RegionFactory::create (sources, props);
}

static std::shared_ptr<Track>
NewMidiTrack (Session* session, std::string name)
{
	PluginInfoPtr synth;
	for (auto const& p : KnownPlugins (true)) {
		if (p->unique_id == kReasonableSynth) {
			synth = p;
		}
	}
	std::replace (name.begin (), name.end (), ':', '-'); // it separates ports from tracks
	auto made = session->new_midi_track (ChanCount (DataType::MIDI, 1), ChanCount (DataType::MIDI, 1), true, synth, NULL,
	                                     std::shared_ptr<RouteGroup> (), 1, name, PresentationInfo::max_order, Normal, true);
	return made.empty () ? NULL : made.front ();
}

static void
Place (Import& import)
{
	for (size_t i = 0; i < import.channels.size (); ++i) {
		if (import.channels[i] == 0) {
			AdoptTempo (import.session, import.status.paths[i], import.at);
		}
	}
	Session*                               session = import.session;
	timepos_t                              next (import.at); // on import.to
	SourceList::const_iterator             source = import.status.sources.begin ();
	std::vector<std::shared_ptr<Playlist>> playlists;
	std::vector<std::pair<std::shared_ptr<Region>, timepos_t>> regions; // for each of the playlists

	for (size_t i = 0; i < import.channels.size (); ++i) {
		if (import.channels[i] == 0) {
			for (auto const& name : import.parts[i]) {
				std::shared_ptr<Region> whole = WholeFile (SourceList (1, *source++), name);
				std::shared_ptr<Track>  track = import.to;
				timepos_t               at (timepos_t (import.at).beats ()); // MIDI follows the tempo
				if (track && track->data_type () == DataType::MIDI && import.parts[i].size () == 1) {
					at   = timepos_t (next.beats ());
					next = at + whole->length ();
				} else {
					track = NewMidiTrack (session, name);
					if (!track) {
						ShowAlert ("No track could be made for \"" + name + "\".");
						continue;
					}
				}
				PBD::PropertyList props; // without them the region would get a copy of the file
				props.add (Properties::name, name);
				playlists.push_back (track->playlist ());
				regions.push_back (std::make_pair (RegionFactory::create (whole, props), at));
			}
			continue;
		}
		SourceList of_file (source, source + import.channels[i]);
		source += import.channels[i];
		std::string             name  = PBD::basename_nosuffix (import.status.paths[i]);
		std::shared_ptr<Region> whole = WholeFile (of_file, name);
		std::shared_ptr<Track>  track = import.to;
		timepos_t               at (import.at);
		if (track && track->data_type () == DataType::AUDIO && track->n_inputs ().n_audio () >= import.channels[i]) {
			at   = next;
			next = next + whole->length ();
		} else {
			std::replace (name.begin (), name.end (), ':', '-'); // it separates ports from tracks
			AudioTrackList made = session->new_audio_track (import.channels[i], 2, std::shared_ptr<RouteGroup> (), 1, name,
			                                                PresentationInfo::max_order, Normal, true);
			if (made.empty ()) {
				ShowAlert ("No track could be made for \"" + name + "\".");
				continue;
			}
			track = made.front ();
		}
		playlists.push_back (track->playlist ());
		regions.push_back (std::make_pair (RegionFactory::create (whole, true, false), at));
		for (auto const& s : of_file) {
			SourceFactory::setup_peakfile (s, true);
		}
	}
	EditPlaylists (session, "import", playlists, [&] {
		for (size_t i = 0; i < regions.size (); ++i) {
			playlists[i]->add_region (regions[i].first, regions[i].second);
			RaiseIfHidden (regions[i].first);
		}
	});
}

static void
EndImport ()
{
	pthread_join (sImport->thread, NULL);
	BLooper* window = NULL;
	if (sImport->window.LockTarget ()) {
		sImport->window.Target (&window);
		window->Quit ();
	}
	std::unique_ptr<Import> import (std::move (sImport));
	if (import->cancelled) {
		return; // the engine has removed the new files
	}
	size_t expected = 0;
	for (size_t i = 0; i < import->channels.size (); ++i) {
		expected += import->channels[i] + import->parts[i].size ();
	}
	if (import->status.cancel || import->status.sources.size () != expected) {
		ShowAlert ("The files could not be imported. The disk may be full, or a file damaged.");
		return;
	}
	Place (*import);
	if (!import->skipped.empty ()) {
		ShowAlert ("These files were left out, as PowerDAW can't read them as audio or MIDI, or they are empty:\n" + import->skipped);
	}
}

static void*
ImportThread (void*)
{
	SessionEvent::create_per_thread_pool ("import events", 64);
	Temporal::TempoMap::fetch ();
	sImport->session->import_files (sImport->status);
	RunInApp (EndImport);
	return NULL;
}

void
ImportRefs (Session* session, BMessage const* refs, std::shared_ptr<Track> to, samplepos_t at)
{
	if (sImport) {
		return;
	}
	if (session->actively_recording ()) {
		ShowAlert ("Stop recording before you import files.");
		return;
	}
	std::unique_ptr<Import> import (new Import);
	import->session = session;
	import->to      = to;
	import->at      = at;
	std::vector<std::pair<std::string, uint32>> files; // path, channels (0: MIDI)
	entry_ref ref;
	for (int32 i = 0; refs->FindRef ("refs", i, &ref) == B_OK; ++i) {
		BEntry        entry (&ref, true);
		BPath         path (&entry);
		SoundFileInfo info;
		std::string   error;
		if (entry.IsFile () && SMFSource::safe_midi_file_extension (path.Path ())) { // the engine goes by it too
			if (!MidiFileParts (path.Path ()).empty ()) {
				files.push_back (std::make_pair (path.Path (), 0));
				continue;
			}
			import->skipped += std::string ("\n") + ref.name;
		} else if (entry.IsFile () && AudioFileSource::get_soundfile_info (path.Path (), info, error) && info.channels > 0 && info.length > 0) {
			files.push_back (std::make_pair (path.Path (), info.channels));
		} else {
			import->skipped += std::string ("\n") + ref.name;
		}
	}
	std::sort (files.begin (), files.end ()); // Tracker has them in the order they were selected
	for (auto const& f : files) {
		import->status.paths.push_back (f.first);
		import->channels.push_back (f.second);
		import->parts.push_back (f.second == 0 ? MidiFileParts (f.first) : std::vector<std::string> ());
	}
	if (files.empty ()) {
		if (!import->skipped.empty ()) {
			ShowAlert ("PowerDAW can't read this as audio or MIDI, or it is empty:\n" + import->skipped);
		}
		return;
	}
	ImportStatus& status           = import->status;
	status.current                 = 1;
	status.total                   = status.paths.size ();
	status.quality                 = SrcBest;
	status.freeze                  = false;
	status.replace_existing_source = false;
	status.split_midi_channels     = false;
	status.import_markers          = false;
	status.midi_track_name_source  = SMFTrackName;
	status.all_done                = false;

	sImport              = std::move (import);
	ImportWindow* window = new ImportWindow (sImport.get ());
	sImport->window      = BMessenger (window);
	window->Show ();
	if (pthread_create_and_store ("import", &sImport->thread, ImportThread, NULL) != 0) {
		window->Lock ();
		window->Quit ();
		sImport.reset ();
		ShowAlert ("The import could not be started.");
	}
}

void
ShowImport ()
{
	if (!sPanel) {
		BMessage chosen (kMsgImportRefs);
		sPanel = new BFilePanel (B_OPEN_PANEL, NULL, NULL, B_FILE_NODE, true, &chosen);
		sPanel->Window ()->SetTitle ("PowerDAW: Import");
		sPanel->SetButtonLabel (B_DEFAULT_BUTTON, "Import");
	}
	sPanel->Show ();
}

bool
Importing ()
{
	return (bool)sImport;
}

bool
CloseImport ()
{
	if (sImport) {
		return false;
	}
	if (sPanel) {
		sPanel->Hide ();
	}
	return true;
}
