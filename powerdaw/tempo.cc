/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: tempo, time signature
 * and metronome. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "tempo.h"
#include "app.h"
#include "routing.h"
#include "snap.h"

#include <Alert.h>
#include <Button.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>
#include <Window.h>

#include <cmath>
#include <cstdlib>
#include <functional>

#include "ardour/amp.h"
#include "ardour/dB.h"
#include "ardour/gain_control.h"
#include "ardour/session.h"
#include "temporal/tempo.h"

using namespace ARDOUR;
using namespace Temporal;

static const uint32 kMsgSet     = 'Mset';
static const uint32 kMsgRemove  = 'Mrem';
static const double kLeastBPM   = 10, kMostBPM = 999;
static const int    kMostBeats  = 32;
static const int    kQuietest   = -40; // dB

static BString
BPMText (TempoPoint const& t)
{
	BString text;
	text.SetToFormat ("%.6g BPM", round (t.quarter_notes_per_minute () * 100) / 100);
	return text;
}

static BString
MeterText (Meter const& m)
{
	BString text;
	text.SetToFormat ("%d/%d", m.divisions_per_bar (), m.note_value ());
	return text;
}

static bool
SameTempo (TempoPoint const& t, double bpm)
{
	return fabs (t.quarter_notes_per_minute () - bpm) < 0.005;
}

static bool
SameMeter (Meter const& m, int beats, int note)
{
	return m == Meter (beats, note);
}

/* What is in force at a time: metric_at (), as tempo_at () and meter_at () leave out what
 * begins just there. */
BString
TempoText (samplepos_t at)
{
	TempoMap::SharedPtr map (TempoMap::use ());
	BString             text (BPMText (map->metric_at (timepos_t (at)).tempo ()));
	return text << " " << MeterText (map->metric_at (timepos_t (at)).meter ());
}

std::vector<TempoChange>
TempoChanges ()
{
	TempoMap::SharedPtr      map (TempoMap::use ());
	std::vector<TempoChange> out;
	auto                     m = map->meters ().begin ();
	auto                     t = map->tempos ().begin ();
	while (t != map->tempos ().end () || m != map->meters ().end ()) {
		bool tempo = m == map->meters ().end () || (t != map->tempos ().end () && t->beats () <= m->beats ());
		bool meter = t == map->tempos ().end () || (m != map->meters ().end () && m->beats () <= t->beats ());
		out.push_back ({ tempo ? t->beats () : m->beats (), "" });
		if (tempo) {
			out.back ().text << BPMText (*t++);
		}
		if (meter) {
			out.back ().text << (tempo ? " " : "") << MeterText (*m++);
		}
	}
	return out;
}

/* One undoable step. Its begin comes first, as the engine adds to it: automation that
 * follows the MIDI regions the update moves. */
static void
ChangeMap (Session* session, const char* name, std::function<void (TempoMap&)> change)
{
	if (session->capture_pending ()) {
		Warn ("Stop before you change the tempo: what is recorded so far would no longer fit it.");
		return;
	}
	TempoMap::WritableSharedPtr map (TempoMap::write_copy ());
	XMLNode*                    before = &map->get_state ();
	change (*map);
	session->begin_reversible_command (name);
	TempoMap::update (map);
	TempoMap::fetch ();
	session->add_command (new TempoCommand (name, before, &map->get_state ()));
	session->commit_reversible_command ();
}

void
SetTempo (Session* session, samplepos_t at, double bpm, int beats, int note)
{
	timepos_t pos (at);
	{
		TempoMap::SharedPtr now (TempoMap::fetch ());
		if (SameTempo (now->metric_at (pos).tempo (), bpm) && SameMeter (now->metric_at (pos).meter (), beats, note)) {
			return;
		}
	}
	ChangeMap (session, "tempo", [&] (TempoMap& map) {
		TempoPoint& tempo = const_cast<TempoPoint&> (map.metric_at (pos).tempo ());
		timepos_t   bar (map.metric_at (pos).meter ().beats ());
		if (!SameTempo (tempo, bpm)) {
			map.change_tempo (tempo, Tempo (bpm, 4));
		}
		map.set_meter (Meter (beats, note), bar); // replaces the one that is there
	});
}

static bool
IsChange (TempoMap const& map, Beats at)
{
	return map.metric_at (at).tempo ().beats () == at || map.metric_at (at).meter ().beats () == at;
}

void
SetTempoChange (Session* session, Beats at, double bpm, int beats, int note)
{
	{
		TempoMap::SharedPtr now (TempoMap::fetch ());
		if (IsChange (*now, at) && SameTempo (now->metric_at (at).tempo (), bpm) && SameMeter (now->metric_at (at).meter (), beats, note)) {
			return;
		}
	}
	ChangeMap (session, "tempo change", [&] (TempoMap& map) {
		if (!SameMeter (map.metric_at (at).meter (), beats, note) && BarAt (at).from == at) {
			map.set_meter (Meter (beats, note), timepos_t (at));
		}
		TempoPoint& tempo = const_cast<TempoPoint&> (map.metric_at (at).tempo ());
		if (tempo.beats () == at) {
			if (!SameTempo (tempo, bpm)) {
				map.change_tempo (tempo, Tempo (bpm, 4));
			}
		} else if (!SameTempo (tempo, bpm) || !IsChange (map, at)) {
			map.set_tempo (Tempo (bpm, 4), timepos_t (at));
		}
	});
}

void
RemoveTempoChange (Session* session, Beats at)
{
	if (at == Beats () || !IsChange (*TempoMap::fetch (), at)) {
		return;
	}
	ChangeMap (session, "remove tempo change", [&] (TempoMap& map) {
		for (auto const& b : map.bartimes ()) {
			if (b.beats () == at) { // Ardour's: all in one
				map.remove_bartime (b);
				return;
			}
		}
		if (map.metric_at (at).tempo ().beats () == at) {
			map.remove_tempo (map.metric_at (at).tempo ());
		}
		if (map.metric_at (at).meter ().beats () == at) {
			map.remove_meter (map.metric_at (at).meter ());
		}
	});
}

class VolumeSlider : public BSlider
{
public:
	VolumeSlider (int db) : BSlider ("volume", "Metronome volume:", NULL, kQuietest, 6, B_HORIZONTAL) { SetValue (db); }
	const char* UpdateText () const override
	{
		_text.SetToFormat ("%d dB", (int)Value ());
		return _text;
	}

private:
	mutable BString _text;
};

class TempoWindow : public BWindow, public SessionWindow
{
public:
	/* change: for the change at `at` or a new one there, else for what is in force */
	TempoWindow (BWindow* parent, Session* session, samplepos_t at, bool change = false)
		: BWindow (BRect (0, 0, 320, 160), "Tempo", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _session (session)
		, _at (at)
		, _change (change)
	{
		SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
		AddToSubset (parent);

		TempoMap::SharedPtr map (TempoMap::fetch ());
		Temporal::TempoPoint const& tempo = map->metric_at (timepos_t (at)).tempo ();
		Temporal::MeterPoint const& meter = map->metric_at (timepos_t (at)).meter ();

		BString text;
		text.SetToFormat ("%.6g", round (tempo.quarter_notes_per_minute () * 100) / 100);
		_bpm = new BTextControl ("bpm", "Tempo (BPM):", text, NULL);
		text.SetToFormat ("%d", meter.divisions_per_bar ());
		_beats = new BTextControl ("beats", "Beats per bar:", text, NULL);
		_beats->TextView ()->SetMaxBytes (2);

		BPopUpMenu* notes = new BPopUpMenu ("note");
		for (int n = 1; n <= 32; n *= 2) {
			BMessage* m = new BMessage ('note');
			m->AddInt32 ("note", n);
			text.SetToFormat ("1/%d", n);
			BMenuItem* item = new BMenuItem (text, m);
			item->SetMarked (n == meter.note_value ());
			notes->AddItem (item);
		}
		_note = new BMenuField ("note", "One beat is:", notes);

		float gain = session->click_gain ()->gain_control ()->get_value ();
		_volume    = new VolumeSlider (gain > 0 ? lrintf (accurate_coefficient_to_dB (gain)) : kQuietest);

		text = "For the whole session";
		if (map->n_tempos () > 1 || map->n_meters () > 1) {
			text.SetToFormat ("The tempo from bar %d, the time signature from bar %d, up to the next change",
			                  (int)tempo.bbt ().bars, (int)meter.bbt ().bars);
		}
		BButton* remove = NULL;
		BButton* set    = new BButton ("set", "Set", new BMessage (kMsgSet));
		if (change) {
			_beat           = timepos_t (at).beats ();
			BBT_Time bbt    = map->bbt_at (_beat);
			bool     exists = IsChange (*map, _beat);
			text.SetToFormat ("From bar %d, up to the next change", (int)bbt.bars);
			if (!bbt.is_bar ()) { // made in Ardour
				text.SetToFormat ("From bar %d, beat %d, up to the next change", (int)bbt.bars, (int)bbt.beats);
				_beats->SetEnabled (false);
				_note->SetEnabled (false);
			}
			SetTitle (exists ? "Tempo change" : "Add tempo change");
			if (!exists) {
				set->SetLabel ("Add");
			} else if (_beat > Beats ()) {
				remove = new BButton ("remove", "Remove", new BMessage (kMsgRemove));
			}
		}
		BStringView* where = new BStringView ("where", text);

		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		set->MakeDefault (true);
		BGroupLayout* buttons = BLayoutBuilder::Group<> (B_HORIZONTAL).AddGlue ().Add (cancel).Add (set);
		if (remove) {
			buttons->AddView (0, remove);
		}

		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.AddGrid ()
				.AddTextControl (_bpm, 0, 0)
				.AddTextControl (_beats, 0, 1)
				.AddMenuField (_note, 0, 2)
			.End ()
			.Add (where)
			.Add (_volume)
			.Add (buttons);

		if (change) {
			_volume->Hide ();
		}

		_bpm->MakeFocus (true);
		_bpm->TextView ()->SelectAll ();
		CenterIn (parent->Frame ());
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what == kMsgRemove) {
			Session* session = _session;
			Beats    beat    = _beat;
			RunInApp ([=] { RemoveTempoChange (session, beat); });
			Quit ();
			return;
		}
		if (msg->what != kMsgSet) {
			BWindow::MessageReceived (msg);
			return;
		}
		BString typed (_bpm->Text ());
		typed.ReplaceAll (',', '.');
		char*  end   = NULL;
		double bpm   = strtod (typed, &end);
		int    beats = atoi (_beats->Text ());
		if (end == typed.String () || *end || !(bpm >= kLeastBPM && bpm <= kMostBPM)) {
			Refuse (_bpm, "The tempo has to be a number from 10 to 999.");
			return;
		}
		if (beats < 1 || beats > kMostBeats) {
			Refuse (_beats, "A bar can have 1 to 32 beats.");
			return;
		}
		int      note    = _note->Menu ()->FindMarked () ? _note->Menu ()->FindMarked ()->Message ()->GetInt32 ("note", 4) : 4;
		float    gain    = _volume->Value () <= kQuietest ? 0 : dB_to_coefficient (_volume->Value ());
		Session*    session = _session;
		samplepos_t at      = _at;
		if (_change) {
			Beats beat = _beat;
			RunInApp ([=] { SetTempoChange (session, beat, bpm, beats, note); });
			Quit ();
			return;
		}
		RunInApp ([=] {
			std::shared_ptr<GainControl> volume = session->click_gain ()->gain_control ();
			if (fabs (volume->get_value () - gain) > 0.001) {
				volume->set_value (gain, PBD::Controllable::NoGroup);
				session->set_dirty ();
			}
			SetTempo (session, at, bpm, beats, note);
		});
		Quit ();
	}

private:
	void Refuse (BTextControl* field, const char* text)
	{
		BAlert* alert = new BAlert ("Tempo", text, "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->SetFlags (alert->Flags () | B_CLOSE_ON_ESCAPE);
		alert->Go ();
		field->MakeFocus (true);
		field->TextView ()->SelectAll ();
	}

	Session*      _session;
	samplepos_t   _at;
	bool          _change;
	Beats         _beat; // of the change
	BTextControl* _bpm;
	BTextControl* _beats;
	BMenuField*   _note;
	BSlider*      _volume;
};

void
ShowTempoWindow (BWindow* parent, Session* session, samplepos_t at)
{
	(new TempoWindow (parent, session, at))->Show ();
}

void
ShowTempoChangeWindow (BWindow* parent, Session* session, Beats at)
{
	(new TempoWindow (parent, session, SampleAt (at), true))->Show ();
}
