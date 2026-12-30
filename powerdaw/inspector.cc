/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the modern look's settings of one track.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "automation.h"
#include "look.h"
#include "plugins.h"
#include "routing.h"
#include "windows.h"

#include <LayoutBuilder.h>

#include <cmath>

#include "ardour/automation_control.h"
#include "ardour/route.h"
#include "ardour/track.h"
#include "ardour/utils.h"

using namespace ARDOUR;

enum {
	kMsgInsGain = 'Igai',
	kMsgInsPan  = 'Ipan',
	kMsgInsMute = 'Imut',
	kMsgInsSolo = 'Isol',
	kMsgInsRec  = 'Irec',
};

static const float kSide  = 14;
static const float kTop   = 16;
static const float kName  = 26; // the name's row
static const float kCards = 54; // Gain and Pan
static const float kLabel = 22; // above a slider or a list

static float
Scaled (float px)
{
	return be_plain_font->Size () * px / 13; // the mockup's sizes are for a 13 px font
}

static BButton*
Toggle (const char* label, uint32 what, look::Button::Kind kind)
{
	BButton* b = new look::Button (label, label, new BMessage (what), kind);
	b->SetBehavior (BButton::B_TOGGLE_BEHAVIOR);
	b->SetExplicitMinSize (BSize (40, B_SIZE_UNSET));
	b->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, B_SIZE_UNSET));
	return b;
}

static void
Set (BButton* b, bool on)
{
	if ((b->Value () == B_CONTROL_ON) != on) {
		b->SetValue (on ? B_CONTROL_ON : B_CONTROL_OFF);
	}
}

InspectorView::InspectorView (ARDOUR::Session* session)
	: BView ("inspector", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
	, _session (session)
{
	SetViewColor (look::kPanel);
	SetExplicitMinSize (BSize (250, B_SIZE_UNSET));
	SetExplicitMaxSize (BSize (250, B_SIZE_UNLIMITED));

	_gain = new TouchSlider ("gain", NULL, new BMessage (kMsgInsGain), 0, 1000, B_HORIZONTAL, B_TRIANGLE_THUMB);
	_gain->SetModificationMessage (new BMessage (kMsgInsGain));
	_gain->SetBarThickness (4);
	_pan = new TouchSlider ("pan", NULL, new BMessage (kMsgInsPan), 0, 100, B_HORIZONTAL, B_TRIANGLE_THUMB);
	_pan->SetModificationMessage (new BMessage (kMsgInsPan));
	_pan->SetBarThickness (4);
	_mute = Toggle ("Mute", kMsgInsMute, look::Button::Mute);
	_solo = Toggle ("Solo", kMsgInsSolo, look::Button::Plain);
	_rec  = Toggle ("Record", kMsgInsRec, look::Button::Record);

	BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
		.SetInsets (kSide, kTop, kSide, kTop)
		.AddStrut (kName + 12 + kCards + 4) // drawn by Draw ()
		.AddStrut (kLabel)
		.Add (_gain)
		.AddStrut (kLabel)
		.Add (_pan)
		.AddStrut (12)
		.AddGroup (B_HORIZONTAL, 6)
			.Add (_mute)
			.Add (_solo)
			.Add (_rec)
		.End ()
		.AddStrut (kLabel + 6)
		.AddGroup (B_VERTICAL, 0)
			.GetLayout (&_plugins)
		.End ()
		.AddStrut (14)
		.AddGroup (B_VERTICAL, 0)
			.GetLayout (&_io)
		.End ()
		.AddGlue ();
	Select (NULL);
}

void
InspectorView::AttachedToWindow ()
{
	BView::AttachedToWindow ();
	for (BControl* c : { (BControl*)_gain, (BControl*)_pan, (BControl*)_mute, (BControl*)_solo, (BControl*)_rec }) {
		c->SetTarget (this);
	}
}

void
InspectorView::Select (std::shared_ptr<Route> r)
{
	if (r && r == _route) {
		return;
	}
	_route = r;
	/* their menu fields may still be tracking: see OldViews */
	for (BGroupLayout* g : { _plugins, _io }) {
		while (g->CountItems () > 0) {
			_old.Add (g->ItemAt (0)->View ()); // takes it out of the layout too
		}
	}
	_box = NULL;
	_gain->SetControl (r ? r->gain_control () : NULL);
	_pan->SetControl (r ? r->pan_azimuth_control () : NULL);
	for (BControl* c : { (BControl*)_gain, (BControl*)_pan, (BControl*)_mute, (BControl*)_solo, (BControl*)_rec }) {
		c->SetEnabled (r != NULL);
	}
	_name = _kind = _db = _pan_text = "";
	if (r) {
		std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
		_kind = r->is_master () ? "Master" : !t ? "Bus" : t->data_type () == DataType::MIDI ? "MIDI" : "Audio";
		_solo->SetEnabled (!r->is_master ());
		_rec->SetEnabled (t != NULL);
		_pan->SetEnabled (r->pan_azimuth_control () != NULL);
		BView* io = NewRoutingView (r);
		_plugins->AddView (_box = new ProcessorBox (r));
		_io->AddView (io);
		/* the menus would rather be wider than the inspector: let them truncate */
		for (BView* v : { (BView*)_box, io }) {
			v->SetExplicitMinSize (BSize (50, B_SIZE_UNSET));
			look::Dress (v);
		}
		_last_user = 0;
	}
	Sync ();
	Invalidate ();
}

void
InspectorView::Sync ()
{
	_old.Delete ();
	if (!_route) {
		return;
	}
	if (_box) {
		_box->Sync ();
	}
	double  gain = _route->gain_control ()->get_value ();
	BString db;
	if (gain <= 0) {
		db = "-inf dB";
	} else {
		db.SetToFormat ("%.1f dB", 20 * log10 (gain));
	}
	std::shared_ptr<AutomationControl> pan = _route->pan_azimuth_control ();
	BString                            pan_text ("-");
	if (pan) {
		int p = lrint ((pan->get_value () - 0.5) * 200); // 0 is left, 1 right
		pan_text = p == 0 ? BString ("C") : BString ().SetToFormat ("%s %d", p < 0 ? "L" : "R", abs (p));
	}
	if (db != _db || pan_text != _pan_text || _route->name () != _name.String ()) {
		_db       = db;
		_pan_text = pan_text;
		_name     = _route->name ().c_str ();
		Invalidate (BRect (0, 0, Bounds ().right, kTop + kName + 12 + kCards));
	}
	if (system_time () - _last_user < 500000) {
		return; // let the engine apply the user's change first
	}
	int32 pos = lrint (1000 * gain_to_slider_position_with_max (gain, 2.0));
	if (pos != _gain->Value ()) {
		_gain->SetValue (pos);
		_gain->Invalidate ();
	}
	if (_pan->IsEnabled () != (pan != NULL)) {
		_pan->SetEnabled (pan != NULL); // the outputs changed
		_pan->SetControl (pan);
	}
	if (pan && lrint (pan->get_value () * 100) != _pan->Value ()) {
		_pan->SetValue (lrint (pan->get_value () * 100));
		_pan->Invalidate ();
	}
	Set (_mute, _route->mute_control ()->get_value () > 0);
	Set (_solo, _route->solo_control ()->get_value () > 0);
	if (std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (_route)) {
		Set (_rec, t->rec_enable_control ()->get_value () > 0);
	}
}

/* the same calls as the track headers' and the mixer's */
void
InspectorView::MessageReceived (BMessage* msg)
{
	std::shared_ptr<Route> r = _route;
	int32                  value = 0;
	msg->FindInt32 ("be:value", &value); // the value at click time
	const double on = value == B_CONTROL_ON ? 1 : 0;
	switch (msg->what) {
		case kMsgInsGain:
		case kMsgInsPan:
		case kMsgInsMute:
		case kMsgInsSolo:
		case kMsgInsRec:
			if (!r) {
				return;
			}
			_last_user = system_time ();
			/* look::DrawThumb's round thumb is taller than the triangle BSlider redraws */
			(msg->what == kMsgInsPan ? _pan : _gain)->Invalidate ();
			break;
		default:
			BView::MessageReceived (msg);
			return;
	}
	std::shared_ptr<AutomationControl> c;
	switch (msg->what) {
		case kMsgInsGain: {
			c            = r->gain_control ();
			double value = slider_position_to_gain_with_max (_gain->Value () / 1000.0, 2.0);
			RunInApp ([c, value] { c->set_value (value, PBD::Controllable::UseGroup); });
			break;
		}
		case kMsgInsPan: {
			double azimuth = _pan->Value () / 100.0;
			RunInApp ([r, azimuth] { PanRoute (r, azimuth); });
			break;
		}
		case kMsgInsMute:
			c = r->mute_control ();
			RunInApp ([c, on] { SetAutomated (c, on); });
			break;
		case kMsgInsSolo:
			c = r->solo_control ();
			RunInApp ([c, on] { SetAutomated (c, on); });
			break;
		case kMsgInsRec:
			if (std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r)) {
				c = t->rec_enable_control ();
				RunInApp ([c, on] { c->set_value (on, PBD::Controllable::UseGroup); });
			}
			break;
	}
}

void
InspectorView::Draw (BRect)
{
	const BRect b = Bounds ();
	SetHighColor (look::kLine);
	StrokeLine (b.LeftTop (), b.LeftBottom ());
	SetDrawingMode (B_OP_ALPHA);

	BFont       font (be_bold_font);
	font_height fh;
	auto        text = [this, &font, &fh] (const char* s, float x, float baseline, rgb_color c) {
		SetFont (&font);
		SetHighColor (c);
		DrawString (s, BPoint (x, baseline));
	};
	auto use = [&font, &fh] (const BFont* f, float px) {
		font = *f;
		font.SetSize (Scaled (px));
		font.GetHeight (&fh);
	};

	/* the name, its colour and what it is */
	float mid = kTop + kName / 2;
	if (_route) {
		look::FillRound (this, BRect (kSide, mid - 6.5, kSide + 13, mid + 6.5), 4, look::RouteColor (*_route));
	}
	use (be_plain_font, 13);
	const float kind_w = font.StringWidth (_kind);
	text (_kind, b.right - kSide - kind_w, mid + (fh.ascent - fh.descent) / 2, look::kMuted);
	use (be_bold_font, 18);
	BString name (_route ? _name : BString ("No track selected"));
	font.TruncateString (&name, B_TRUNCATE_END, b.right - 2 * kSide - 22 - kind_w - 8);
	text (name, kSide + (_route ? 22 : 0), mid + (fh.ascent - fh.descent) / 2, _route ? look::kText : look::kMuted);

	/* Gain and Pan */
	const float w = floorf ((b.Width () - 2 * kSide - 8) / 2);
	const char* labels[] = { "Gain", "Pan" };
	const char* values[] = { _db, _pan_text };
	for (int i = 0; i < 2; ++i) {
		BRect card (kSide + i * (w + 8), kTop + kName + 12, kSide + i * (w + 8) + w, kTop + kName + 12 + kCards);
		look::FillRound (this, card, 10, look::kCard);
		look::StrokeRound (this, card, 10, look::kLine);
		use (be_plain_font, 12);
		text (labels[i], card.left + 11, card.top + 9 + fh.ascent, look::kMuted);
		const float under = card.top + 9 + fh.ascent + fh.descent + 2;
		use (be_fixed_font, 15);
		text (values[i], card.left + 11, under + fh.ascent, look::kText);
	}

	/* what the controls below are */
	use (be_plain_font, 12);
	text ("Gain", kSide, _gain->Frame ().top - 6, look::kMuted);
	text ("Pan", kSide, _pan->Frame ().top - 6, look::kMuted);
	use (be_bold_font, 13);
	text ("Plugins", kSide, _plugins->Frame ().top - 8, look::kText);
	SetDrawingMode (B_OP_COPY);
}
