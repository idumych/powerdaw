/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: fades and crossfades
 * of audio regions. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "fades.h"
#include "look.h"

#include "app.h"
#include "takes.h"

#include <MenuItem.h>
#include <PopUpMenu.h>
#include <Region.h>
#include <Shape.h>
#include <String.h>
#include <View.h>

#include <algorithm>
#include <cmath>

#include "ardour/audioregion.h"
#include "ardour/playlist.h"
#include "ardour/session.h"
#include "ardour/source.h"
#include "evoral/Curve.h"
#include "pbd/stateful_diff_command.h"

using namespace ARDOUR;

typedef std::shared_ptr<AudioRegion> AudioPtr;
typedef std::shared_ptr<Playlist>    PlaylistPtr;

/* the engine's shortest fade, there against clicks: a region without a fade has it */
static const samplecnt_t kMinimalFade = 64;
static const float       kHandleSize  = 9;
static const float       kTrimZone    = 6; // the timeline trims there

static AudioPtr
Audio (std::shared_ptr<Region> const& r)
{
	return std::dynamic_pointer_cast<AudioRegion> (r);
}

static bool
IsActive (AudioPtr const& ar, FadeEnd end)
{
	return end == FadeIn ? ar->fade_in_active () : ar->fade_out_active ();
}

static void
SetActive (AudioPtr const& ar, FadeEnd end, bool on)
{
	if (end == FadeIn) {
		ar->set_fade_in_active (on);
	} else {
		ar->set_fade_out_active (on);
	}
}

static samplecnt_t
Length (AudioPtr const& ar, FadeEnd end)
{
	return std::max<samplecnt_t> (0, (end == FadeIn ? ar->fade_in_length () : ar->fade_out_length ()).samples ());
}

/* A copy of the fade's curve, or of the one that lower regions get. A copy, because
 * evaluating a curve isn't safe while the engine reads it. */
static std::shared_ptr<Evoral::ControlList>
CurveOf (AudioPtr const& ar, FadeEnd end, bool inverse)
{
	std::shared_ptr<AutomationList> l = end == FadeIn ? (inverse ? ar->inverse_fade_in () : ar->fade_in ())
	                                                  : (inverse ? ar->inverse_fade_out () : ar->fade_out ());
	std::shared_ptr<Evoral::ControlList> copy (new Evoral::ControlList (*l));
	copy->create_curve ();
	return copy;
}

/* The engine keeps a fade's points, not the name of its shape. Tell them apart as
 * AudioRegion::set_fade_in () and _out () make them; -1 for another curve. */
static int
ShapeOf (AudioPtr const& ar, FadeEnd end)
{
	std::shared_ptr<AutomationList> c = end == FadeIn ? ar->fade_in () : ar->fade_out ();
	PBD::RWLock::ReaderLock         lock (c->lock ());
	switch (c->size ()) {
		case 2:
			return FadeLinear;
		case 10:
			return FadeSymmetric;
		case 33:
			return FadeConstantPower;
		case 32: {
			/* the point next to full level: 0.8 or 0.99 */
			auto p = c->begin ();
			std::advance (p, end == FadeIn ? 30 : 1);
			return (*p)->value > 0.9 ? FadeSlow : FadeFast;
		}
	}
	return -1;
}

static void
SetShape (AudioPtr const& ar, FadeEnd end, FadeShape shape, samplecnt_t length)
{
	if (end == FadeIn) {
		ar->set_fade_in (shape, length);
	} else {
		ar->set_fade_out (shape, length);
	}
}

static void
SetLength (AudioPtr const& ar, FadeEnd end, samplecnt_t length)
{
	length    = std::max (kMinimalFade, std::min (length, ar->length_samples () - 1));
	int shape = ShapeOf (ar, end);
	if (shape >= 0) {
		/* made anew: stretching rounds the points of a short fade to samples */
		SetShape (ar, end, (FadeShape)shape, length);
	} else if (end == FadeIn) {
		ar->set_fade_in_length (length);
	} else {
		ar->set_fade_out_length (length);
	}
}

uint64
FadeSignature (std::shared_ptr<Region> const& reg)
{
	AudioPtr ar = Audio (reg);
	if (!ar) {
		return 0;
	}
	uint64 sig = 0;
	for (FadeEnd end : { FadeIn, FadeOut }) {
		sig = ((sig * 31 + Length (ar, end)) * 31 + ShapeOf (ar, end)) * 31 + IsActive (ar, end);
	}
	return sig;
}

samplecnt_t
FadeLength (std::shared_ptr<Region> const& reg, FadeEnd end)
{
	AudioPtr ar = Audio (reg);
	return ar ? Length (ar, end) : 0;
}

samplecnt_t
FadeLimit (std::shared_ptr<Region> const& reg, FadeEnd end, samplecnt_t length)
{
	samplecnt_t other = FadeLength (reg, end == FadeIn ? FadeOut : FadeIn);
	return std::max (kMinimalFade, std::min (length, reg->length_samples () - other - 1));
}

/* ---- crossfades ------------------------------------------------------------ */

/* How far the region's end lies over the end of another one, which the engine fades
 * out or in there; 0 if it doesn't, or if more than two regions meet. */
static samplecnt_t
CrossfadeLength (AudioPtr const& ar, FadeEnd end, RegionList const& regions)
{
	samplepos_t                 a = ar->position_sample (), b = a + ar->length_samples ();
	samplecnt_t                 found   = 0;
	for (auto const& r : regions) {
		samplepos_t from = r->position_sample (), to = from + r->length_samples ();
		if (r == ar || r->muted () || (end == FadeIn ? from > a || to <= a : from >= b || to < b)) {
			continue; // not at this end
		}
		bool partly = end == FadeIn ? from < a && to < b : from > a && to > b;
		if (found || !partly || r->layer () > ar->layer ()) {
			return 0;
		}
		found = end == FadeIn ? to - a : b - from;
	}
	return found;
}

/* one end of a region, and what it was like before an edit */
struct Edge {
	AudioPtr                region;
	FadeEnd                 end;
	std::shared_ptr<Source> source;
	samplepos_t             at; // where in the source
	samplecnt_t             overlap;
	bool                    follows; // its fade is as long as the overlap, or minimal
	bool                    joined;  // see JoinSplit
};

static samplepos_t
SourceEnd (std::shared_ptr<Region> const& r)
{
	return r->start_sample () + r->length_samples ();
}

/* the regions to the left and right of a cut in one recording, both still in place */
static bool
Continuous (std::shared_ptr<Region> const& left, std::shared_ptr<Region> const& right)
{
	return left->position_sample () + left->length_samples () == right->position_sample ()
	       && SourceEnd (left) == right->start_sample () && left->source (0) == right->source (0);
}

static bool
IsContinuous (AudioPtr const& ar, FadeEnd end, RegionList const& regions)
{
	for (auto const& r : regions) {
		if (end == FadeIn ? Continuous (r, ar) : Continuous (ar, r)) {
			return true;
		}
	}
	return false;
}

static std::vector<Edge>
Edges (std::vector<PlaylistPtr> const& playlists)
{
	std::vector<Edge> out;
	for (auto const& pl : playlists) {
		std::shared_ptr<RegionList> regions = pl->region_list ();
		for (auto const& r : *regions) {
			AudioPtr ar = Audio (r);
			for (FadeEnd end : { FadeIn, FadeOut }) {
				if (!ar) {
					continue;
				}
				samplecnt_t overlap = CrossfadeLength (ar, end, *regions), length = Length (ar, end);
				bool        active  = IsActive (ar, end);
				bool        minimal = length <= kMinimalFade;
				out.push_back ({ ar, end, ar->source (0), end == FadeIn ? ar->start_sample () : SourceEnd (ar), overlap,
				                 active && (minimal || length == overlap), !active && minimal && IsContinuous (ar, end, *regions) });
			}
		}
	}
	return out;
}

static void
FollowEdit (std::vector<Edge> const& before, std::vector<PlaylistPtr> const& playlists)
{
	for (Edge const& now : Edges (playlists)) {
		/* splitting and moving to another track make new regions: such an end was
		 * the one at the same place of the same recording */
		auto old = std::find_if (before.begin (), before.end (), [&now] (Edge const& e) {
			return e.end == now.end && e.region == now.region;
		});
		if (old == before.end ()) {
			old = std::find_if (before.begin (), before.end (), [&now] (Edge const& e) {
				return e.end == now.end && e.source == now.source && e.at == now.at && Length (e.region, e.end) == Length (now.region, now.end);
			});
		}
		bool        follows = now.follows;
		samplecnt_t overlap = 0;
		if (old != before.end ()) {
			follows = old->follows && IsActive (now.region, now.end);
			overlap = old->overlap;
			if (old->joined && !now.joined && !IsActive (now.region, now.end)) {
				SetActive (now.region, now.end, true);
				follows = true;
			}
		}
		if (follows && now.overlap != overlap) {
			SetLength (now.region, now.end, now.overlap);
		}
	}
	/* where fades meet inside a region, the engine would add it to itself */
	for (auto const& pl : playlists) {
		std::shared_ptr<RegionList> regions = pl->region_list ();
		for (auto const& r : *regions) {
			AudioPtr ar = Audio (r);
			if (!ar || !ar->fade_in_active () || !ar->fade_out_active ()) {
				continue;
			}
			samplecnt_t in = Length (ar, FadeIn), out = Length (ar, FadeOut), room = ar->length_samples () - 1;
			if (in + out > room && room >= 2 * kMinimalFade) {
				samplecnt_t to = std::max (kMinimalFade, std::min (room - kMinimalFade, room * in / (in + out)));
				SetLength (ar, FadeIn, to);
				SetLength (ar, FadeOut, room - to);
			}
		}
	}
}

void
EditPlaylists (Session* session, const char* name, std::vector<PlaylistPtr> const& playlists, std::function<void ()> change)
{
	std::vector<Edge> before = Edges (playlists);
	session->begin_reversible_command (name);
	for (auto const& pl : playlists) {
		pl->clear_changes ();
		pl->clear_owned_changes ();
	}
	change ();
	FollowEdit (before, playlists);
	for (auto const& pl : playlists) {
		std::vector<PBD::Command*> regions;
		pl->rdiff (regions);
		session->add_commands (regions);
		if (pl->changed ()) {
			session->add_stateful_diff_command (pl);
		}
	}
	if (!session->abort_empty_reversible_command ()) {
		session->commit_reversible_command ();
	}
}

void
JoinSplit (PlaylistPtr const& pl, samplepos_t at)
{
	std::shared_ptr<RegionList> regions = pl->region_list ();
	for (auto const& l : *regions) {
		for (auto const& r : *regions) {
			AudioPtr left = Audio (l), right = Audio (r);
			if (left && right && right->position_sample () == at && Continuous (left, right)
			    && Length (left, FadeOut) <= kMinimalFade && Length (right, FadeIn) <= kMinimalFade) {
				left->set_fade_out_active (false);
				right->set_fade_in_active (false);
			}
		}
	}
}

void
RaiseIfHidden (std::shared_ptr<Region> const& reg)
{
	std::shared_ptr<RegionList> regions = reg->playlist ()->region_list ();
	for (auto const& r : *regions) {
		if (r->layer () > reg->layer () && r->position_sample () <= reg->position_sample ()
		    && r->position_sample () + r->length_samples () >= reg->position_sample () + reg->length_samples ()) {
			reg->playlist ()->raise_region_to_top (reg);
			return;
		}
	}
}

/* ---- one fade -------------------------------------------------------------- */

static void
Edit (Session* session, const char* name, AudioPtr const& ar, std::function<void ()> change)
{
	session->begin_reversible_command (name);
	ar->clear_changes ();
	change ();
	session->add_stateful_diff_command (ar);
	session->commit_reversible_command ();
}

void
SetFadeLength (Session* session, std::shared_ptr<Region> const& reg, FadeEnd end, samplecnt_t length)
{
	AudioPtr ar = Audio (reg);
	if (!ar || (length == Length (ar, end) && IsActive (ar, end))) {
		return;
	}
	Edit (session, end == FadeIn ? "change fade in length" : "change fade out length", ar, [ar, end, length] {
		SetLength (ar, end, length);
		SetActive (ar, end, true);
	});
}

/* a menu item that calls f on the app thread */
class FadeItem : public BMenuItem
{
public:
	FadeItem (const char* label, bool marked, std::function<void ()> f) : BMenuItem (label, NULL), _f (f) { SetMarked (marked); }

protected:
	status_t Invoke (BMessage*) override
	{
		RunInApp (_f);
		return B_OK;
	}

private:
	std::function<void ()> _f;
};

static void
AddFadeItems (BMenu* menu, Session* session, AudioPtr const& ar, FadeEnd end)
{
	bool active = IsActive (ar, end);
	menu->AddItem (new FadeItem ("Active", active, [session, ar, end, active] {
		Edit (session, end == FadeIn ? "set fade in active" : "set fade out active", ar, [ar, end, active] { SetActive (ar, end, !active); });
	}));
	menu->AddSeparatorItem ();
	static const struct { FadeShape shape; const char* label; } shapes[] = {
		{ FadeLinear, "Linear" },
		{ FadeConstantPower, "Constant power" },
		{ FadeSymmetric, "Symmetric" },
		{ FadeSlow, "Slow" },
		{ FadeFast, "Fast" },
	};
	int current = ShapeOf (ar, end);
	for (auto const& s : shapes) {
		FadeShape shape = s.shape;
		menu->AddItem (new FadeItem (s.label, shape == current, [session, ar, end, shape] {
			Edit (session, end == FadeIn ? "set fade in shape" : "set fade out shape", ar, [ar, end, shape] { SetShape (ar, end, shape, Length (ar, end)); });
		}));
	}
}

void
FadeMenu (BView* view, BPoint where, Session* session, std::shared_ptr<Region> const& reg, FadeEnd end)
{
	AudioPtr    ar   = Audio (reg);
	BPopUpMenu* menu = new BPopUpMenu ("fades", false, false);
	if (end != FadeNone) {
		AddFadeItems (menu, session, ar, end);
	} else if (ar) {
		for (FadeEnd e : { FadeIn, FadeOut }) {
			BMenu* sub = new BMenu (e == FadeIn ? "Fade in" : "Fade out");
			AddFadeItems (sub, session, ar, e);
			menu->AddItem (sub);
		}
		menu->AddSeparatorItem ();
	}
	if (end == FadeNone) {
		AddLayerItems (menu, session, reg);
	}
	menu->SetAsyncAutoDestruct (true);
	menu->Go (view->ConvertToScreen (where), true, true, true);
}

/* ---- drawing --------------------------------------------------------------- */

bool
HasFadeHandles (std::shared_ptr<Region> const& reg, BRect r)
{
	/* both handles, the trim zones, and as much again to move the region by */
	return Audio (reg) && r.Width () >= 2 * (kTrimZone + kHandleSize) + 30;
}

/* The handle is inside the fade, at its inner end, but never on the edge that trims
 * nor on the other handle. */
static BRect
HandleFrame (AudioPtr const& ar, BRect r, double pps, FadeEnd end, samplecnt_t length)
{
	float x;
	if (end == FadeIn) {
		x = std::min (r.left + (float)(length * pps) - kHandleSize, r.right - kTrimZone - 2 * kHandleSize - 2);
		x = std::max<float> (x, r.left + kTrimZone);
	} else {
		x = std::max (r.right - (float)(length * pps), r.left + kTrimZone + kHandleSize + 2);
		x = std::min (x, r.right - kTrimZone - kHandleSize);
	}
	x = end == FadeIn ? ceilf (x) : floorf (x);
	return BRect (x, r.top, x + kHandleSize - 1, r.top + kHandleSize - 1);
}

FadeEnd
FadeHandleAt (std::shared_ptr<Region> const& reg, BRect r, double pps, BPoint where)
{
	if (HasFadeHandles (reg, r)) {
		AudioPtr ar = Audio (reg);
		for (FadeEnd end : { FadeIn, FadeOut }) {
			if (HandleFrame (ar, r, pps, end, Length (ar, end)).Contains (where)) {
				return end;
			}
		}
	}
	return FadeNone;
}

/* the curve's height at each pixel of the columns from..to; x counts from the fade's left end */
static std::vector<BPoint>
CurvePoints (std::shared_ptr<Evoral::ControlList> const& c, BRect box, float from, float to)
{
	std::vector<BPoint> out;
	double              length = c->when (false).samples ();
	int                 n      = (int)(to - from) + 1;
	if (n < 2 || length <= 0 || c->size () < 2) {
		return out;
	}
	std::vector<float> gain (n);
	double             scale = length / box.Width ();
	c->curve ().get_vector (Temporal::timepos_t ((samplepos_t)std::max (0., (from - box.left) * scale)),
	                        Temporal::timepos_t ((samplepos_t)std::min (length, (to - box.left) * scale)), &gain[0], n);
	for (int i = 0; i < n; ++i) {
		out.push_back (BPoint (from + i, box.bottom - gain[i] * box.Height ()));
	}
	return out;
}

static void
DrawCurve (BView* view, std::vector<BPoint> const& points)
{
	for (size_t i = 1; i < points.size (); ++i) {
		view->StrokeLine (points[i - 1], points[i]);
	}
}

void
DrawFades (BView* view, std::shared_ptr<Region> const& reg, BRect r, BRect update, double pps, FadeEnd dragged, samplecnt_t dragged_length)
{
	AudioPtr ar      = Audio (reg);
	BRect    visible = r.InsetByCopy (1, 1) & update;
	if (!ar || !visible.IsValid ()) {
		return;
	}
	view->PushState ();
	BRegion clip (visible);
	view->ConstrainClippingRegion (&clip);
	for (FadeEnd end : { FadeIn, FadeOut }) {
		samplecnt_t length = end == dragged ? dragged_length : Length (ar, end);
		bool        active = end == dragged || IsActive (ar, end);
		float       width  = length * pps;
		BRect       box (r.left, r.top + 1, r.left + width, r.bottom - 1);
		if (end == FadeOut) {
			box.OffsetTo (r.right - width, box.top);
		}
		float from = std::max (box.left, floorf (visible.left) - 1), to = std::min (box.right, ceilf (visible.right) + 1);
		if (width >= 2 && to - from >= 1) {
			std::vector<BPoint> curve = CurvePoints (CurveOf (ar, end, false), box, from, to);
			if (active && curve.size () > 1) {
				/* what the fade takes away is darker */
				BShape shade;
				shade.MoveTo (BPoint (curve.front ().x, box.top));
				for (BPoint const& p : curve) {
					shade.LineTo (p);
				}
				shade.LineTo (BPoint (curve.back ().x, box.top));
				shade.Close ();
				view->SetDrawingMode (B_OP_ALPHA);
				view->SetBlendingMode (B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
				view->SetHighColor (look::Modern () ? make_color (0, 0, 0, 120) : make_color (20, 40, 80, 110));
				view->MovePenTo (B_ORIGIN);
				view->FillShape (&shade);
				view->SetDrawingMode (B_OP_COPY);
			}
			if (active && ar->playlist () && CrossfadeLength (ar, end, *ar->playlist ()->region_list ()) > 0) { // a crossfade: the other region's curve crosses it
				view->SetHighColor (255, 150, 90);
				DrawCurve (view, CurvePoints (CurveOf (ar, end, true), box, from, to));
			}
			view->SetHighColor (active ? (rgb_color) { 255, 225, 110, 255 } : (rgb_color) { 150, 165, 185, 255 });
			DrawCurve (view, curve);
		}
		if (HasFadeHandles (reg, r)) {
			BRect handle = HandleFrame (ar, r, pps, end, length);
			view->SetHighColor (active ? (rgb_color) { 255, 225, 110, 255 } : (rgb_color) { 150, 165, 185, 255 });
			view->FillRect (handle);
			view->SetHighColor (look::Modern () ? look::kGround : make_color (30, 50, 80));
			view->StrokeRect (handle);
		}
		if (end == dragged) {
			BString text;
			text.SetToFormat ("%.3f s", length / (double)ar->session ().nominal_sample_rate ());
			float w = view->StringWidth (text);
			float x = end == FadeIn ? box.right + 4 : box.left - w - 4;
			x       = std::max (r.left + 4, std::min (x, r.right - w - 4));
			view->SetHighColor (255, 255, 255);
			view->SetDrawingMode (B_OP_OVER);
			view->DrawString (text, BPoint (x, r.bottom - 5));
			view->SetDrawingMode (B_OP_COPY);
		}
	}
	view->PopState ();
}
