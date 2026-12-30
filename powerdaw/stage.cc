/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the modern look's stage, PowerMix's
 * floor seen from the listener. Sideways is a track's pan, depth its gain (nearer is louder).
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "automation.h"
#include "look.h"
#include "routing.h"
#include "undo.h"
#include "windows.h"

#include <Bitmap.h>
#include <MessageRunner.h>

#include <algorithm>
#include <cmath>

#include "ardour/automation_control.h"
#include "ardour/dB.h"
#include "ardour/meter.h"
#include "ardour/route.h"
#include "ardour/session.h"

using namespace ARDOUR;

namespace {

enum { kMsgTick = 'Stck' };

const float     kFar   = 1.6f;  // the floor's far edge: silence
const float     kWide  = 10 / 7.f; // the floor's half width, in pans
const rgb_color kFloor = { 16, 26, 51, 255 };

/* the mockup's: 0 dB a little in front, -34 dB at distance 1, then down to silence */
float
Distance (double gain)
{
	if (gain <= 0) {
		return kFar;
	}
	return std::max (0.f, std::min (kFar, (6 - accurate_coefficient_to_dB (gain)) / 40));
}

double
Gain (float z)
{
	return z >= kFar ? 0 : dB_to_coefficient (6 - 40 * z);
}

rgb_color
Alpha (rgb_color c, float a)
{
	c.alpha = uint8 (std::max (0.f, std::min (1.f, a)) * 255);
	return c;
}

} // namespace

StageView::StageView (ARDOUR::Session* session)
	: BView ("stage", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE | B_FRAME_EVENTS)
	, _session (session)
{
	SetViewColor (B_TRANSPARENT_COLOR);
	SetExplicitMinSize (BSize (300, 200));
}

StageView::~StageView ()
{
	delete _runner;
	delete _buffer;
}

void
StageView::AttachedToWindow ()
{
	BView::AttachedToWindow ();
	BMessage tick (kMsgTick);
	_runner = new BMessageRunner (BMessenger (this), &tick, 50000); // 20 Hz
	Sync ();
}

void
StageView::DetachedFromWindow ()
{
	delete _runner;
	_runner = NULL;
	BView::DetachedFromWindow ();
}

void
StageView::FrameResized (float w, float h)
{
	delete _buffer;
	_buffer = NULL;
	BView::FrameResized (w, h);
}

void
StageView::MessageReceived (BMessage* msg)
{
	if (msg->what == kMsgTick) {
		Sync ();
		return;
	}
	BView::MessageReceived (msg);
}

void
StageView::Select (std::shared_ptr<Route> route)
{
	std::string id = route ? route->id ().to_s () : std::string ();
	if (id != _selected) {
		_selected = id;
		Invalidate ();
	}
}

/* The routes as they are now: a track added, removed or renamed is seen at the next tick */
void
StageView::Sync ()
{
	std::vector<Marker> markers;
	for (std::shared_ptr<Route> const& r : SortedRoutes (_session, false)) {
		Marker m;
		m.route = r;
		m.name  = r->name ();
		if (r == _held) {
			m.x = _held_x;
			m.z = _held_z;
		} else {
			std::shared_ptr<AutomationControl> pan = r->pan_azimuth_control ();
			m.x = pan ? pan->get_value () * 2 - 1 : 0;
			m.z = Distance (r->gain_control ()->get_value ());
		}
		float     db    = -INFINITY;
		PeakMeter& meter = *r->peak_meter ();
		uint32    midi  = meter.output_streams ().n_midi (); // these come first
		for (uint32 i = 0; i < std::min<uint32> (2, meter.output_streams ().n_audio ()); ++i) {
			db = std::max (db, meter.meter_level (midi + i, MeterPeak));
		}
		m.level   = std::round (std::max (0.f, std::min (1.f, (db + 54) / 54)) * 40) / 40;
		m.audible = !(r->mute_control ()->get_value () > 0 || r->muted_by_others_soloing ());
		markers.push_back (m);
	}
	if (_held && std::find_if (markers.begin (), markers.end (),
	                           [this] (Marker const& m) { return m.route == _held; }) == markers.end ()) {
		MouseUp (BPoint ()); // removed while dragged
	}

	bool same = markers.size () == _markers.size ();
	for (size_t i = 0; same && i < markers.size (); ++i) {
		Marker const& a = markers[i];
		Marker const& b = _markers[i];
		same = a.route == b.route && a.name == b.name && a.x == b.x && a.z == b.z
		       && a.level == b.level && a.audible == b.audible;
	}
	if (!same) {
		_markers.swap (markers);
		Invalidate ();
	}
}

/* the mockup's perspective: the listener stands at z = 0, at the bottom middle */
BPoint
StageView::Spot (float x, float z) const
{
	float w = Bounds ().Width () + 1, h = Bounds ().Height () + 1;
	float s = 1 / (1 + z * 2.1f);
	return BPoint (w / 2 + x * w * 0.4464f * s, h * 0.06f + h * 0.86f * s);
}

void
StageView::Draw (BRect)
{
	BRect bounds = Bounds ();
	if (!_buffer) {
		_buffer = new BBitmap (bounds.OffsetToCopy (0, 0), B_RGB32, true);
		_buffer->AddChild (new BView (_buffer->Bounds (), "buffer", B_FOLLOW_NONE, 0));
	}
	if (_buffer->Lock ()) {
		Compose ();
		_buffer->ChildAt (0)->Sync ();
		_buffer->Unlock ();
	}
	DrawBitmap (_buffer, bounds.LeftTop ());
}

void
StageView::Compose ()
{
	BView* v = _buffer->ChildAt (0);
	BRect  b = v->Bounds ();
	float  w = b.Width () + 1, h = b.Height () + 1;

	v->SetDrawingMode (B_OP_COPY);
	v->SetHighColor (look::kStage);
	v->FillRect (b);

	BPoint floor[4] = { Spot (-kWide, 0), Spot (kWide, 0), Spot (kWide, kFar), Spot (-kWide, kFar) };
	v->SetHighColor (kFloor);
	v->FillPolygon (floor, 4);
	v->SetHighColor (look::kAccentLine);
	for (int k = -10; k <= 10; ++k) {
		v->StrokeLine (Spot (k / 7.f, 0), Spot (k / 7.f, kFar));
	}
	for (int k = 0; k <= 12; ++k) {
		v->StrokeLine (Spot (-kWide, k * kFar / 12), Spot (kWide, k * kFar / 12));
	}

	/* the listener, in front of the floor, with left and right at its sides */
	BFont font (be_bold_font);
	font.SetSize (12);
	v->SetFont (&font);
	font_height fh;
	font.GetHeight (&fh);
	BPoint ear = Spot (0, 0) + BPoint (0, std::max (8.f, (h - Spot (0, 0).y) / 2));
	v->SetHighColor (look::kSoft);
	v->FillEllipse (ear, 5, 5);
	v->StrokeLine (ear + BPoint (-12, 0), ear + BPoint (-8, 0));
	v->StrokeLine (ear + BPoint (8, 0), ear + BPoint (12, 0));
	v->SetHighColor (look::kMuted);
	v->DrawString ("L", ear + BPoint (-26, fh.ascent / 2 - 1));
	v->DrawString ("R", ear + BPoint (18, fh.ascent / 2 - 1));

	/* each track a column standing on its spot, as tall as it is loud now */
	struct Column {
		size_t index;
		BPoint front[4], top[4], side[4];
		BPoint spot;
		float  glow;
		BRect  tag;
	};
	std::vector<Column> columns;
	for (size_t i = 0; i < _markers.size (); ++i) {
		Marker const& m = _markers[i];
		Column        c;
		c.index      = i;
		BPoint p     = c.spot = Spot (m.x, m.z);
		float  k     = 1 / (1 + m.z * 2.1f);
		float  half  = 21 * k * (h > 400 ? 1.6f : 1);
		float  tall  = (h * 0.13f + h * 0.4f * m.level) * k + 5;
		BPoint move ((w / 2 - p.x) * 0.05f * k, -half * 0.4f);
		BPoint a (p.x - half, p.y), bb (p.x + half, p.y), cc (p.x + half, p.y - tall), d (p.x - half, p.y - tall);
		c.front[0] = a, c.front[1] = bb, c.front[2] = cc, c.front[3] = d;
		c.top[0] = d, c.top[1] = cc, c.top[2] = cc + move, c.top[3] = d + move;
		if (move.x > 0) {
			c.side[0] = bb, c.side[1] = cc, c.side[2] = cc + move, c.side[3] = bb + move;
		} else {
			c.side[0] = a, c.side[1] = d, c.side[2] = d + move, c.side[3] = a + move;
		}
		c.glow       = half * 1.9f;
		float tw     = font.StringWidth (m.name.c_str ()) + 18;
		float th     = fh.ascent + fh.descent + 6;
		float lx     = p.x + move.x, ly = p.y - tall + move.y - 5;
		c.tag        = BRect (floorf (lx - tw / 2), floorf (ly - th), floorf (lx + tw / 2), floorf (ly));
		columns.push_back (c);
	}
	std::stable_sort (columns.begin (), columns.end (), [this] (Column const& a, Column const& b) {
		return _markers[a.index].z > _markers[b.index].z; // far to near
	});
	/* name tags move up until they're clear of each other, the nearest first */
	std::vector<BRect> placed;
	for (auto c = columns.rbegin (); c != columns.rend (); ++c) {
		for (bool clash = true; clash && c->tag.top > 4;) {
			clash = false;
			for (BRect const& o : placed) {
				if (fabsf (o.left + o.right - c->tag.left - c->tag.right) / 2 < 56 && fabsf (o.top - c->tag.top) < 24) {
					clash = true;
					c->tag.OffsetBy (0, -4);
					break;
				}
			}
		}
		placed.push_back (c->tag);
	}

	v->SetDrawingMode (B_OP_ALPHA);
	v->SetBlendingMode (B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
	for (Column const& c : columns) {
		Marker&   m        = _markers[c.index];
		bool      selected = !_selected.empty () && m.route->id ().to_s () == _selected;
		rgb_color color    = look::RouteColor (*m.route);
		float     alpha    = m.audible ? 1 : 0.35f;
		v->SetHighColor (Alpha (color, alpha * (0.2f + 0.3f * m.level)));
		v->FillEllipse (c.spot, c.glow, c.glow * 0.32f);
		v->SetHighColor (Alpha (color, alpha * 0.45f));
		v->FillPolygon (c.side, 4);
		v->SetHighColor (Alpha (color, alpha * 0.95f));
		v->FillPolygon (c.top, 4);
		v->SetHighColor (Alpha (color, alpha * 0.62f));
		v->FillPolygon (c.front, 4);
		v->SetHighColor (Alpha (selected ? look::kText : color, alpha));
		v->SetPenSize (selected ? 2.5f : 1);
		v->StrokePolygon (c.front, 4);
		v->StrokePolygon (c.top, 4);
		v->SetPenSize (1);

		look::FillRound (v, c.tag, 8, selected ? look::kAccent : look::kPanel);
		look::StrokeRound (v, c.tag, 8, look::kBorder);
		v->SetHighColor (selected ? look::kGround : look::kText);
		v->DrawString (m.name.c_str (), BPoint (c.tag.left + 9, c.tag.bottom - 3 - fh.descent));

		BRect hit (c.spot, c.spot);
		for (BPoint const* poly : { c.front, c.top, c.side }) {
			for (int k = 0; k < 4; ++k) {
				hit = hit | BRect (poly[k], poly[k]);
			}
		}
		m.hit = hit;
		m.tag = c.tag;
	}

	const char* hint = "Drag a track: sideways to pan, nearer to make it louder";
	BFont plain (be_plain_font);
	plain.SetSize (12);
	v->SetFont (&plain);
	float hw = plain.StringWidth (hint) + 20;
	if (hw + 80 < w && h > 160) {
		BRect box (14, h - 9 - fh.ascent - fh.descent - 8, 14 + hw, h - 9);
		look::FillRound (v, box, 8, look::kPanel);
		v->SetHighColor (look::kSoft);
		v->DrawString (hint, BPoint (box.left + 10, box.bottom - 4 - fh.descent));
	}
	v->SetDrawingMode (B_OP_COPY);
}

void
StageView::MouseDown (BPoint where)
{
	/* a name, else the nearest column under the pointer; of those as near, the last drawn */
	std::shared_ptr<Route> hit;
	for (bool tags : { true, false }) {
		float nearest = kFar + 1;
		for (Marker const& m : _markers) {
			if ((tags ? m.tag : m.hit).Contains (where) && (tags || m.z <= nearest)) {
				hit     = m.route;
				nearest = m.z;
				_held_x = m.x;
				_held_z = m.z;
			}
		}
		if (hit) {
			break;
		}
	}
	if (!hit) {
		return;
	}
	_held  = hit;
	_down  = where;
	_grab  = where - Spot (_held_x, _held_z);
	_moved = false;
	SetMouseEventMask (B_POINTER_EVENTS, B_LOCK_WINDOW_FOCUS);

	Select (hit);
	BMessage msg (kMsgRouteSelected);
	msg.AddString ("route", hit->id ().to_s ().c_str ());
	Window ()->PostMessage (&msg);
}

void
StageView::MouseMoved (BPoint where, uint32 transit, const BMessage* drag)
{
	if (!_held) {
		BView::MouseMoved (where, transit, drag);
		return;
	}
	std::shared_ptr<Route> r = _held;
	if (!_moved) {
		if (fabsf (where.x - _down.x) < 3 && fabsf (where.y - _down.y) < 3) {
			return;
		}
		/* the gain like holding the mixer's fader. StartTouch holds one control at a time,
		 * so the pan gets its own touch and undo step here. */
		_moved    = true;
		_pan_step = std::make_shared<std::unique_ptr<ControlStep> > ();
		std::weak_ptr<AutomationControl>         gain = r->gain_control ();
		std::shared_ptr<AutomationControl>       pan  = r->pan_azimuth_control ();
		std::shared_ptr<std::unique_ptr<ControlStep> > step = _pan_step;
		RunInApp ([gain, pan, step] {
			StartTouch (gain);
			if (pan) {
				step->reset (new ControlStep (pan));
				pan->start_touch (Temporal::timepos_t (pan->session ().transport_sample ()));
			}
		});
	}
	/* back from the screen to the floor */
	BPoint p = where - _grab;
	float  h = Bounds ().Height () + 1, w = Bounds ().Width () + 1;
	float  s = std::max (1 / (1 + kFar * 2.1f), std::min (1.f, (p.y - h * 0.06f) / (h * 0.86f)));
	_held_z  = std::min (kFar, (1 / s - 1) / 2.1f);
	_held_x  = std::max (-1.f, std::min (1.f, (p.x - w / 2) / (w * 0.4464f * s)));

	std::shared_ptr<AutomationControl> gain = r->gain_control ();
	double value = Gain (_held_z), azimuth = (_held_x + 1) / 2;
	RunInApp ([gain, value] { gain->set_value (value, PBD::Controllable::UseGroup); });
	if (r->pan_azimuth_control ()) {
		RunInApp ([r, azimuth] { PanRoute (r, azimuth); });
	}
	Sync ();
}

void
StageView::MouseUp (BPoint)
{
	if (_held && _moved) {
		std::weak_ptr<AutomationControl>   gain = _held->gain_control ();
		std::shared_ptr<AutomationControl> pan  = _held->pan_azimuth_control ();
		std::shared_ptr<std::unique_ptr<ControlStep> > step = _pan_step;
		RunInApp ([gain, pan, step] {
			StopTouch (gain);
			if (pan && *step) {
				pan->stop_touch (Temporal::timepos_t (pan->session ().transport_sample ()));
				EndPass (pan);
				(*step)->Done ();
			}
		});
	}
	_held.reset ();
}
