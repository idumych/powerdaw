/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the Region menu.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * What reads or writes whole files runs in a thread, like an import, and its regions are
 * put in place on the app thread when all are done.
 */
#include "region_fx.h"
#include "app.h"
#include "fades.h"
#include "midi.h"

#include <Alert.h>
#include <Button.h>
#include <LayoutBuilder.h>
#include <Menu.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <StatusBar.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <functional>

#include <fftw3.h>
#include <rubberband/RubberBandStretcher.h>

#include "ardour/audioregion.h"
#include "ardour/dB.h"
#include "ardour/midi_region.h"
#include "ardour/midi_stretch.h"
#include "ardour/pitch.h"
#include "ardour/playlist.h"
#include "ardour/region_factory.h"
#include "ardour/reverse.h"
#include "ardour/session.h"
#include "ardour/session_event.h"
#include "ardour/source.h"
#include "ardour/stretch.h"
#include "ardour/track.h"
#include "pbd/progress.h"
#include "pbd/pthread_utils.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using Temporal::Beats;

typedef std::shared_ptr<Region>      RegionPtr;
typedef std::shared_ptr<AudioRegion> AudioPtr;

enum {
	kMsgMute      = 'Rmut',
	kMsgGain      = 'Rgai',
	kMsgNormalize = 'Rnrm',
	kMsgReverse   = 'Rrev',
	kMsgStretch   = 'Rstr',
	kMsgTranspose = 'Rtrn',
	kMsgQuantize  = 'Rqua', // "ticks"
	kMsgOK        = 'Rok ',
	kMsgTyped     = 'Rtyp',
	kMsgPulse     = 'Rpls',
};

static const float kLeastGain = -60, kMostGain = 40; // dB

static void
ShowAlert (std::string const& text, bool wait = false)
{
	BAlert* alert = new BAlert ("Region", text.c_str (), "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
	wait ? (void)alert->Go () : (void)alert->Go (NULL); // the app thread doesn't wait
}

static RegionSelection
OfType (RegionSelection const& selection, DataType type)
{
	RegionSelection out;
	std::copy_if (selection.begin (), selection.end (), std::back_inserter (out), [type] (RegionOnTrack const& r) { return r.region->data_type () == type; });
	return out;
}

static float
GainOf (RegionPtr const& reg)
{
	AudioPtr ar = std::dynamic_pointer_cast<AudioRegion> (reg);
	return ar ? ar->scale_amplitude () : 1;
}

std::string
RegionLabel (RegionPtr const& reg)
{
	std::string name = reg->name ();
	float       gain = GainOf (reg);
	float       dB   = accurate_coefficient_to_dB (fabsf (gain));
	if (!(fabsf (dB) < 0.05)) { // else it would say 0.0
		char text[32];
		snprintf (text, sizeof (text), " (%+.1f dB)", dB);
		name += text;
	}
	return name;
}

uint64
GainSignature (RegionPtr const& reg)
{
	return reg->data_type () == DataType::AUDIO ? llrintf (GainOf (reg) * 1e6f) : 0;
}

void
SetRegionGain (Session* session, RegionSelection const& selection, float dB)
{
	RegionSelection there = OfType (StillThere (selection), DataType::AUDIO);
	if (there.empty ()) {
		return;
	}
	EditPlaylists (session, "region gain", PlaylistsOf (there), [&there, dB] {
		for (auto const& r : there) {
			std::dynamic_pointer_cast<AudioRegion> (r.region)->set_scale_amplitude (dB_to_coefficient (dB));
		}
	});
}

/* ---- in a thread --------------------------------------------------------------- */

namespace {
struct Work : public PBD::Progress {
	Session*               session;
	const char*            name;  // of the undo step
	const char*            title; // of the progress window
	RegionSelection        regions;
	std::function<bool (Work&, RegionPtr const&)> run; // one region, in the thread; false if it failed
	std::function<void (AudioPtr const&, double)> apply; // with the found value, if there is no new region
	bool                   midi = false; // MIDI regions too
	std::vector<double>    values;  // for each region, from run ()
	std::vector<RegionPtr> results; // the same
	std::vector<std::weak_ptr<Source> > made; // all new sources, also those of a region that was not finished
	PBD::ScopedConnection  made_connection;
	TimeFXRequest          request; // its cancel stops the engine's stretching
	std::atomic<float>     done { 0 };
	std::atomic<bool>      stop { false };
	bool                   failed = false;
	sem_id                 finished;
	pthread_t              thread;
	BMessenger             window, tell;
	uint32                 select = 0;

	void set_overall_progress (float p) override
	{
		done = p;
		if (stop) {
			cancel ();
		}
	}
	void Stop ()
	{
		stop           = true;
		request.cancel = true;
	}
};
}

static std::unique_ptr<Work> sWork; // while one runs

class WorkWindow : public BWindow
{
public:
	WorkWindow (Work* work)
		: BWindow (BRect (0, 0, 380, 90), work->title, B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _work (work)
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
	~WorkWindow () { delete _runner; }

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what == kMsgPulse) {
			Progress ();
		} else {
			BWindow::MessageReceived (msg);
		}
	}

	/* Cancel, Escape and the close button: EndWork () closes the window */
	bool QuitRequested () override
	{
		_work->Stop ();
		_cancel->SetEnabled (false);
		return false;
	}

private:
	void Progress ()
	{
		BString text;
		if (_work->regions.size () == 1) {
			text << _work->regions[0].region->name ().c_str ();
		} else {
			text << _work->regions.size () << " regions";
		}
		be_plain_font->TruncateString (&text, B_TRUNCATE_MIDDLE, 340);
		_bar->SetTo (std::min (1.f, _work->done.load ()), text);
	}

	Work*           _work; // outlives the window
	BStatusBar*     _bar;
	BButton*        _cancel;
	BMessageRunner* _runner;
};

/* Takes what was made out of the session again. The files are deleted with their sources,
 * when nothing in the engine uses these any more. */
static void
Discard (Work& work)
{
	for (auto const& reg : work.results) {
		RegionFactory::map_remove (std::weak_ptr<Region> (reg));
	}
	work.results.clear ();
	for (auto const& w : work.made) {
		if (std::shared_ptr<Source> s = w.lock ()) {
			s->mark_for_remove ();
			work.session->remove_source (w, false); // false: the undo history stays
		}
	}
}

static void
EndWork ()
{
	pthread_join (sWork->thread, NULL);
	delete_sem (sWork->finished);
	BLooper* window = NULL;
	if (sWork->window.LockTarget ()) {
		sWork->window.Target (&window);
		window->Quit ();
	}
	std::unique_ptr<Work>  work (std::move (sWork));
	RegionSelection        there;
	std::vector<RegionPtr> now;
	if (!work->stop && !work->failed) {
		there = StillThere (work->regions);
	}
	if (there.empty ()) {
		Discard (*work);
	} else {
		EditPlaylists (work->session, work->name, PlaylistsOf (there), [&] {
			for (size_t i = 0; i < work->regions.size (); ++i) {
				RegionOnTrack const& old = work->regions[i];
				if (!IsIn (there, old.region)) {
					continue;
				}
				if (!work->results[i]) {
					work->apply (std::dynamic_pointer_cast<AudioRegion> (old.region), work->values[i]);
					continue;
				}
				/* the result stands for the whole new file, this is the one for the track */
				RegionPtr reg = RegionFactory::create (work->results[i], work->results[i]->derive_properties ());
				/* a side of a split isn't continuous with the other one any more: see JoinSplit () */
				AudioPtr ar = std::dynamic_pointer_cast<AudioRegion> (reg);
				if (ar && !ar->fade_in_active () && FadeLength (reg, FadeIn) <= 64) {
					ar->set_fade_in_active (true);
				}
				if (ar && !ar->fade_out_active () && FadeLength (reg, FadeOut) <= 64) {
					ar->set_fade_out_active (true);
				}
				old.track->playlist ()->replace_region (old.region, reg, old.region->position ());
				now.push_back (reg);
			}
		});
	}
	if (!now.empty ()) {
		TellSelect (work->tell, work->select, now);
	}
	if (work->failed && !work->stop) {
		ShowAlert ("The region could not be processed, and nothing was changed. The disk may be full, or a file missing.");
	}
}

static void*
WorkThread (void*)
{
	SessionEvent::create_per_thread_pool ("region events", 64);
	Temporal::TempoMap::fetch ();
	Work& work = *sWork;
	pthread_t self = pthread_self ();
	work.session->SourceAdded.connect_same_thread (work.made_connection, [&work, self] (std::weak_ptr<Source> s) {
		if (pthread_equal (pthread_self (), self)) {
			work.made.push_back (s);
		}
	});
	for (size_t i = 0; i < work.regions.size () && !work.stop && !work.failed; ++i) {
		work.descend (1.f / work.regions.size ());
		if (!work.run (work, work.regions[i].region)) {
			work.failed = true;
		}
		work.values.resize (i + 1);
		work.results.resize (i + 1);
		work.ascend ();
	}
	work.values.resize (work.regions.size ());
	work.results.resize (work.regions.size ());
	work.made_connection.disconnect ();
	release_sem (work.finished);
	RunInApp (EndWork);
	return NULL;
}

static void
StartWork (Session* session, RegionSelection const& selection, std::unique_ptr<Work> work)
{
	work->session = session;
	work->regions = work->midi ? StillThere (selection) : OfType (StillThere (selection), DataType::AUDIO);
	if (sWork || work->regions.empty ()) {
		return;
	}
	if (session->actively_recording ()) {
		ShowAlert ("Stop recording before you process regions."); // the progress window would block Stop
		return;
	}
	work->finished = create_sem (0, "region work");
	sWork          = std::move (work);
	if (pthread_create_and_store ("region work", &sWork->thread, WorkThread, NULL) != 0) {
		delete_sem (sWork->finished);
		sWork.reset ();
		ShowAlert ("The processing could not be started.");
		return;
	}
	/* no window that only flashes up */
	if (acquire_sem_etc (sWork->finished, 1, B_RELATIVE_TIMEOUT, 300000) != B_OK) {
		WorkWindow* window = new WorkWindow (sWork.get ());
		sWork->window      = BMessenger (window);
		window->Show ();
	}
}

void
NormalizeRegions (Session* session, RegionSelection const& selection, float peak_dB)
{
	std::unique_ptr<Work> work (new Work);
	work->name  = "normalize";
	work->title = "Normalize";
	work->run   = [] (Work& w, RegionPtr const& r) {
		w.values.push_back (std::dynamic_pointer_cast<AudioRegion> (r)->maximum_amplitude (&w));
		return true;
	};
	work->apply = [peak_dB] (AudioPtr const& ar, double peak) {
		if (peak > GAIN_COEFF_SMALL) { // not silent
			/* a little under full level, which would look like clipping */
			ar->set_scale_amplitude (std::min (dB_to_coefficient (peak_dB), 1 - FLT_EPSILON) / peak);
		}
	};
	StartWork (session, selection, std::move (work));
}

void
ReverseRegions (Session* session, RegionSelection const& selection, BMessenger done, uint32 what)
{
	std::unique_ptr<Work> work (new Work);
	work->name   = "reverse";
	work->title  = "Reverse";
	work->tell   = done;
	work->select = what;
	work->run    = [] (Work& w, RegionPtr const& r) {
		Reverse fx (*w.session);
		if (fx.run (r, &w) != 0) {
			return false;
		}
		RegionPtr reg = fx.results.front ();
		/* stretching it later starts from the new files, not from what a stretched
		 * region was made of */
		reg->set_ancestral_data (timepos_t (samplepos_t (0)), reg->length (), 1, 1);
		w.results.push_back (reg);
		return true;
	};
	StartWork (session, selection, std::move (work));
}

/* librubberband (1.8) and its pitch shifters for LADSPA are two copies of the same code,
 * and only that knows about its use of FFTW:
 *  - When its last stretcher goes, it calls fftw_cleanup (), which takes away the other
 *    copy's plans too: removing a pitch shifter crashed after a region was stretched. So
 *    one stretcher stays.
 *  - A pitch shifter can make plans on the audio thread while a region is stretched here,
 *    which FFTW allows only after fftw_make_planner_thread_safe (). */
static void
PrepareRubberBand ()
{
	static RubberBand::RubberBandStretcher* one = NULL;
	if (!one) {
		fftw_make_planner_thread_safe ();
		static const float silence[4096] = { 0 };
		const float*       channel       = silence;
		one = new RubberBand::RubberBandStretcher (48000, 1);
		one->setMaxProcessSize (4096);
		one->study (&channel, 4096, true);
		one->process (&channel, 4096, true); // makes the plans
	}
}

void
StretchRegions (Session* session, RegionSelection const& selection, int64 numerator, int64 denominator, double semitones, BMessenger done, uint32 what)
{
	using RubberBand::RubberBandStretcher;
	PrepareRubberBand ();
	std::unique_ptr<Work> work (new Work);
	work->name                   = numerator == denominator ? "pitch shift" : "time stretch";
	work->title                  = "Stretch and pitch";
	work->tell                   = done;
	work->select                 = what;
	work->request.time_fraction  = Temporal::ratio_t (numerator, denominator);
	work->request.pitch_fraction = pow (2, semitones / 12);
	/* what Ardour's own window starts with */
	work->request.opts           = RubberBandStretcher::OptionTransientsCrisp;
	if (semitones != 0) {
		work->request.opts |= RubberBandStretcher::OptionPitchHighQuality;
	}
	work->midi = numerator != denominator; // their pitch is Transpose's
	work->run  = [] (Work& w, RegionPtr const& r) {
		std::unique_ptr<Filter> fx;
		if (r->data_type () == DataType::MIDI) {
			fx.reset (new MidiStretch (*w.session, w.request));
		} else {
			fx.reset (new RBStretch (*w.session, w.request));
		}
		if (fx->run (r, &w) != 0) {
			return false;
		}
		RegionPtr reg = fx->results.front ();
		reg->set_name (RegionFactory::new_region_name (r->name ())); // the engine's "@150" loses a letter the second time
		w.results.push_back (reg);
		return true;
	};
	StartWork (session, selection, std::move (work));
}

/* ---- MIDI ---------------------------------------------------------------------- */

/* change () adds what happens to one note to the command */
static void
EditNotes (Session* session, const char* name, RegionSelection const& selection,
           std::function<void (std::shared_ptr<MidiRegion> const&, MidiModel::NoteDiffCommand*, NoteItem const&)> change)
{
	bool begun = false;
	for (auto const& r : OfType (StillThere (selection), DataType::MIDI)) {
		std::shared_ptr<MidiRegion> reg = std::dynamic_pointer_cast<MidiRegion> (r.region);
		if (!reg->model ()) {
			continue;
		}
		MidiModel::NoteDiffCommand* cmd = reg->model ()->new_note_diff_command (name);
		for (auto const& n : RegionNotes (reg)) {
			change (reg, cmd, n);
		}
		if (cmd->changes ().empty ()) {
			delete cmd;
			continue;
		}
		if (!begun) {
			session->begin_reversible_command (name);
			begun = true;
		}
		reg->model ()->apply_diff_command_as_subcommand (*session, cmd);
	}
	if (begun) {
		session->commit_reversible_command ();
	}
}

void
TransposeRegions (Session* session, RegionSelection const& selection, int semitones)
{
	EditNotes (session, "transpose", selection, [semitones] (std::shared_ptr<MidiRegion> const& reg, MidiModel::NoteDiffCommand* cmd, NoteItem const& n) {
		if (semitones && n.pitch + semitones >= 0 && n.pitch + semitones <= 127) { // others can't: they stay
			reg->model ()->transpose (cmd, n.note, semitones);
		}
	});
}

void
QuantizeRegions (Session* session, RegionSelection const& selection, int ticks)
{
	EditNotes (session, "quantize", selection, [ticks] (std::shared_ptr<MidiRegion> const& reg, MidiModel::NoteDiffCommand* cmd, NoteItem const& n) {
		/* on the session's grid, and never out of the region, where it would be silent */
		int64 start = reg->position ().beats ().to_ticks (), end = reg->end_position ().beats ().to_ticks ();
		int64 at    = (n.time.to_ticks () + ticks / 2) / ticks * ticks;
		if (at >= end) {
			at -= ticks;
		}
		at = std::max (at, start);
		if (at != n.time.to_ticks ()) {
			cmd->change (n.note, MidiModel::NoteDiffCommand::StartTime, Beats::ticks (at) - SourceOffset (reg));
		}
	});
}

/* ---- windows ------------------------------------------------------------------- */

static bool
Number (BTextControl* field, double& number)
{
	BString typed (field->Text ());
	typed.ReplaceAll (',', '.');
	char* end = NULL;
	number    = strtod (typed, &end);
	while (*end == ' ') {
		++end;
	}
	return end != typed.String () && !*end && std::isfinite (number);
}

static void
Refuse (BTextControl* field, const char* text)
{
	ShowAlert (text, true);
	field->MakeFocus (true);
	field->TextView ()->SelectAll ();
}

/* one number from min to max */
class NumberWindow : public BWindow
{
public:
	NumberWindow (BWindow* parent, const char* title, const char* label, const char* button, double value, double min, double max,
	              bool whole, std::function<void (double)> ok)
		: BWindow (BRect (0, 0, 280, 90), title, B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _min (min)
		, _max (max)
		, _whole (whole)
		, _ok (ok)
	{
		SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
		AddToSubset (parent);
		BString text;
		text.SetToFormat ("%.4g", round (value * 100) / 100 + 0.); // no "-0"
		_number         = new BTextControl ("number", label, text, NULL);
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* apply  = new BButton ("ok", button, new BMessage (kMsgOK));
		apply->MakeDefault (true);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_number)
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (cancel)
				.Add (apply)
			.End ();
		_number->MakeFocus (true);
		_number->TextView ()->SelectAll ();
		CenterIn (parent->Frame ());
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgOK) {
			BWindow::MessageReceived (msg);
			return;
		}
		double number;
		if (!Number (_number, number) || number < _min || number > _max || (_whole && number != rint (number))) {
			BString text;
			text.SetToFormat ("This has to be a %s from %g to %g.", _whole ? "whole number" : "number", _min, _max);
			Refuse (_number, text);
			return;
		}
		_ok (number);
		Quit ();
	}

private:
	BTextControl*                _number;
	double                       _min, _max;
	bool                         _whole;
	std::function<void (double)> _ok;
};

/* new length, for one region in seconds too, and pitch */
class StretchWindow : public BWindow
{
public:
	StretchWindow (BWindow* parent, Session* session, RegionSelection const& regions, uint32 select)
		: BWindow (BRect (0, 0, 280, 130), "Stretch and pitch", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _session (session)
		, _regions (regions)
		, _samples (regions[0].region->length_samples ())
		, _editor (parent)
		, _select (select)
	{
		SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
		AddToSubset (parent);
		_percent   = new BTextControl ("percent", "Length (%):", "100", NULL);
		_length    = new BTextControl ("length", "Length (seconds):", Seconds (100), NULL);
		_semitones = new BTextControl ("semitones", "Pitch (semitones):", "0", NULL);
		_percent->SetModificationMessage (new BMessage (kMsgTyped));
		_length->SetModificationMessage (new BMessage (kMsgTyped));
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* apply  = new BButton ("ok", "Apply", new BMessage (kMsgOK));
		apply->MakeDefault (true);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.AddGrid ()
				.AddTextControl (_percent, 0, 0)
				.AddTextControl (_length, 0, 1)
				.AddTextControl (_semitones, 0, 2)
			.End ()
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (cancel)
				.Add (apply)
			.End ();
		_semitones->SetEnabled (!OfType (regions, DataType::AUDIO).empty ()); // MIDI has Transpose
		if (regions.size () > 1) {
			_length->SetEnabled (false); // each has its own
			_length->SetText ("");
		}
		_percent->MakeFocus (true);
		_percent->TextView ()->SelectAll ();
		CenterIn (parent->Frame ());
	}

	void MessageReceived (BMessage* msg) override
	{
		double percent, seconds, semitones;
		if (msg->what == kMsgTyped) {
			/* the other field follows; setting that sends this message as well */
			if (_length->TextView ()->IsFocus () && Number (_length, seconds)) {
				BString text;
				text.SetToFormat ("%.6g", 100 * seconds * Rate () / _samples);
				_percent->SetText (text);
				_by_length = true;
			} else if (_percent->TextView ()->IsFocus () && Number (_percent, percent)) {
				if (_length->IsEnabled ()) {
					_length->SetText (Seconds (percent));
				}
				_by_length = false;
			}
			return;
		}
		if (msg->what != kMsgOK) {
			BWindow::MessageReceived (msg);
			return;
		}
		/* the ratio of two whole numbers, exact to the sample */
		int64 numerator = 0, denominator = 0;
		if (_by_length && Number (_length, seconds)) {
			numerator   = llrint (std::min (seconds, 1e6) * Rate ());
			denominator = _samples;
		} else if (!_by_length && Number (_percent, percent)) {
			numerator   = llrint (std::min (percent, 1e6) * 1000);
			denominator = 100000;
		}
		if (denominator <= 0 || numerator * 4 < denominator || numerator > denominator * 4) {
			Refuse (_by_length ? _length : _percent, "The new length has to be from 25 to 400 percent of what it is now.");
			return;
		}
		if (!Number (_semitones, semitones) || fabs (semitones) > 24) {
			Refuse (_semitones, "The pitch can change by -24 to 24 semitones.");
			return;
		}
		if (numerator != denominator || semitones != 0) {
			Session*        session = _session;
			RegionSelection regions = _regions;
			BMessenger      editor  = _editor;
			uint32          select  = _select;
			RunInApp ([=] { StretchRegions (session, regions, numerator, denominator, semitones, editor, select); });
		}
		Quit ();
	}

private:
	double  Rate () const { return _session->nominal_sample_rate (); }
	BString Seconds (double percent) const
	{
		BString text;
		text.SetToFormat ("%.3f", _samples / Rate () * percent / 100);
		return text;
	}

	Session*        _session;
	RegionSelection _regions;
	samplecnt_t     _samples; // of the first one
	BMessenger      _editor;
	uint32          _select;
	bool            _by_length = false; // the length was typed last, not the percentage
	BTextControl*   _percent;
	BTextControl*   _length;
	BTextControl*   _semitones;
};

bool
CloseRegionFx ()
{
	if (sWork) {
		return false;
	}
	for (int32 i = be_app->CountWindows () - 1; i >= 0; --i) {
		BWindow* w = be_app->WindowAt (i);
		if (dynamic_cast<NumberWindow*> (w) || dynamic_cast<StretchWindow*> (w)) {
			if (w->LockWithTimeout (500000) != B_OK) {
				return false; // its alert is up
			}
			w->Quit (); // it holds regions
		}
	}
	return true;
}

/* ---- the menu ------------------------------------------------------------------ */

BMenu*
NewRegionMenu ()
{
	BMenu* menu = new BMenu ("Region");
	menu->AddItem (new BMenuItem ("Mute", new BMessage (kMsgMute)));
	menu->AddSeparatorItem ();
	menu->AddItem (new BMenuItem ("Gain…", new BMessage (kMsgGain)));
	menu->AddItem (new BMenuItem ("Normalize…", new BMessage (kMsgNormalize)));
	menu->AddItem (new BMenuItem ("Reverse", new BMessage (kMsgReverse)));
	menu->AddItem (new BMenuItem ("Stretch and pitch…", new BMessage (kMsgStretch)));
	menu->AddSeparatorItem ();
	menu->AddItem (new BMenuItem ("Transpose…", new BMessage (kMsgTranspose)));
	BMenu* quantize = new BMenu ("Quantize");
	static const struct { const char* label; int ticks; } grids[] = {
		{ "1/4", 1920 }, { "1/8", 960 }, { "1/8 triplet", 640 }, { "1/16", 480 }, { "1/16 triplet", 320 }, { "1/32", 240 },
	};
	for (auto const& g : grids) {
		BMessage* msg = new BMessage (kMsgQuantize);
		msg->AddInt32 ("ticks", g.ticks);
		quantize->AddItem (new BMenuItem (g.label, msg));
	}
	menu->AddItem (quantize);
	return menu;
}

static bool
AllMuted (RegionSelection const& selection)
{
	return !selection.empty () && std::all_of (selection.begin (), selection.end (), [] (RegionOnTrack const& r) { return r.region->muted (); });
}

void
SyncRegionMenu (BMenu* menu, RegionSelection const& selection)
{
	bool audio = !OfType (selection, DataType::AUDIO).empty (), midi = !OfType (selection, DataType::MIDI).empty ();
	menu->FindItem (kMsgMute)->SetEnabled (audio || midi);
	menu->FindItem (kMsgMute)->SetMarked (AllMuted (selection));
	for (uint32 what : { kMsgGain, kMsgNormalize, kMsgReverse }) {
		menu->FindItem (what)->SetEnabled (audio);
	}
	menu->FindItem (kMsgStretch)->SetEnabled (audio || midi);
	menu->FindItem (kMsgTranspose)->SetEnabled (midi);
	menu->FindItem ("Quantize")->SetEnabled (midi);
}

bool
RegionMenuMessage (BWindow* window, Session* session, RegionSelection const& selection, BMessage* msg, uint32 select)
{
	RegionSelection audio = OfType (selection, DataType::AUDIO);
	BMessenger      me (window);
	switch (msg->what) {
		case kMsgMute: {
			bool mute = !AllMuted (selection);
			RunInApp ([=] { MuteRegions (session, selection, mute); });
			return true;
		}
		case kMsgGain:
			if (!audio.empty ()) {
				float now = accurate_coefficient_to_dB (fabsf (GainOf (audio[0].region)));
				(new NumberWindow (window, "Region gain", "Gain (dB):", "Set", now, kLeastGain, kMostGain, false, [=] (double dB) {
					RunInApp ([=] { SetRegionGain (session, audio, dB); });
				}))->Show ();
			}
			return true;
		case kMsgNormalize:
			if (!audio.empty ()) {
				static std::atomic<double> last { -1 };
				(new NumberWindow (window, "Normalize", "Peak level (dBFS):", "Normalize", last, kLeastGain, 0, false, [=] (double dB) {
					last = dB;
					RunInApp ([=] { NormalizeRegions (session, audio, dB); });
				}))->Show ();
			}
			return true;
		case kMsgReverse:
			RunInApp ([=] { ReverseRegions (session, audio, me, select); });
			return true;
		case kMsgStretch:
			if (!selection.empty ()) {
				(new StretchWindow (window, session, selection, select))->Show ();
			}
			return true;
		case kMsgTranspose:
			if (audio.size () < selection.size ()) {
				(new NumberWindow (window, "Transpose", "Semitones:", "Transpose", 0, -60, 60, true, [=] (double by) {
					RunInApp ([=] { TransposeRegions (session, selection, by); });
				}))->Show ();
			}
			return true;
		case kMsgQuantize: {
			int32 ticks = msg->GetInt32 ("ticks", 480);
			RunInApp ([=] { QuantizeRegions (session, selection, ticks); });
			return true;
		}
	}
	return false;
}
