/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: a stress test. Built instead
 * of being shipped: `POWERDAW_STRESS=1 ./waf` makes build/powerdaw/PowerDAW-stress, the
 * app with this file added. tools/renku/stress.sh runs it.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * It opens the session it's given and changes it at random while it plays, the way the
 * windows do it: on the app thread, or by sending the windows their own messages. Every
 * error and warning of the engine is printed with the change before it. From the
 * environment:
 *   STRESS_SEED     which random numbers (1)
 *   STRESS_CHANGES  how many changes in each round (300)
 *   STRESS_ROUNDS   how many times to save, close and open the session again (1)
 *   STRESS_PAUSE    the longest time between two changes, in ms (60)
 *   STRESS_ONLY     only changes whose name contains one of these words
 */
#include "app.h"
#include "automation.h"
#include "clipboard.h"
#include "fades.h"
#include "markers.h"
#include "groups.h"
#include "import.h"
#include "midi.h"
#include "midi_files.h"
#include "plugins.h"
#include "recording.h"
#include "routing.h"
#include "snap.h"
#include "takes.h"
#include "sidechain.h"
#include "session_load.h"
#include "session_save.h"
#include "region_fx.h"
#include "selection.h"
#include "tempo.h"
#include "undo.h"
#include "vca.h"
#include "windows.h"

#include <Directory.h>
#include <Entry.h>
#include <ListView.h>
#include <StringView.h>
#include <OS.h>
#include <image.h>
#include <signal.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <set>
#include <sstream>

#include <glib/gstdio.h>
#include <glibmm.h>

#include "pbd/error.h"
#include "pbd/receiver.h"
#include "pbd/stateful_diff_command.h"

#include "ardour/automation_watch.h"
#include "ardour/amp.h"
#include "ardour/audio_track.h"
#include "ardour/audioengine.h"
#include "ardour/automation_control.h"
#include "ardour/automation_list.h"
#include "ardour/bundle.h"
#include "ardour/file_source.h"
#include "ardour/filename_extensions.h"
#include "ardour/internal_send.h"
#include "ardour/io.h"
#include "ardour/location.h"
#include "ardour/lua_api.h"
#include "ardour/midi_region.h"
#include "ardour/playlist.h"
#include "ardour/plugin_insert.h"
#include "ardour/rc_configuration.h"
#include "ardour/region_factory.h"
#include "ardour/route.h"
#include "ardour/route_group.h"
#include "ardour/session.h"
#include "ardour/session_playlists.h"
#include "ardour/solo_isolate_control.h"
#include "ardour/track.h"
#include "ardour/vca.h"
#include "ardour/vca_manager.h"

using namespace ARDOUR;
using Temporal::Beats;
using Temporal::timepos_t;

typedef std::shared_ptr<Route> RoutePtr;
typedef std::shared_ptr<Track> TrackPtr;

static const char* const kReference = "Reference"; // a tone nothing touches: a gap in it is a dropout

static std::mt19937      rng;
static std::atomic<int>  errors, xruns, change;
static std::atomic<const char*> doing ("start");

static int      Random (int n) { return n > 0 ? rng () % n : 0; }
static bool     Chance (int percent) { return Random (100) < percent; }
static double   Fraction () { return Random (1001) / 1000.; }
static Session* TheSession () { return App::Get ()->Session (); }

static int
Setting (const char* name, int otherwise)
{
	const char* v = getenv (name);
	return v ? atoi (v) : otherwise;
}

class StressLog : public Receiver
{
	void receive (Transmitter::Channel channel, const char* text) override
	{
		if (channel == Transmitter::Error || channel == Transmitter::Warning || channel == Transmitter::Fatal) {
			errors += channel != Transmitter::Warning;
			fprintf (stderr, "STRESS %s after change %d (%s): %s\n", channel == Transmitter::Warning ? "warning" : "ERROR",
			         change.load (), doing.load (), text);
		}
	}
};

/* ---- crashes ------------------------------------------------------------------- */

/* Prints the calls that led here, for stress.sh to look up. Needs frame pointers (the
 * development build has them). x86_64 only, like the rest so far. */
static void
PrintStack (addr_t pc, addr_t frame)
{
	char        text[8192];
	size_t      used = 0;
	thread_info me;
	get_thread_info (find_thread (NULL), &me);
	used += snprintf (text, sizeof (text), "STACK of thread %d \"%s\"\n", (int)me.thread, me.name);
	for (int depth = 0; depth < 40 && used < sizeof (text) - 1200; ++depth) {
		image_info image;
		int32      cookie = 0;
		while (get_next_image_info (0, &cookie, &image) == B_OK) {
			if (pc >= (addr_t)image.text && pc < (addr_t)image.text + image.text_size) {
				used += snprintf (text + used, sizeof (text) - used, "AT %s 0x%lx\n", image.name, pc - (addr_t)image.text);
				break;
			}
		}
		if (frame < (addr_t)me.stack_base || frame + 16 > (addr_t)me.stack_end) {
			break;
		}
		pc    = ((addr_t*)frame)[1];
		frame = ((addr_t*)frame)[0];
	}
	write (2, text, used);
}

static void
OnSignal (int signal, siginfo_t*, void* context)
{
	static std::atomic<int> crashed;
	const mcontext_t&       at = ((ucontext_t*)context)->uc_mcontext;
	if (signal != SIGUSR2) {
		if (crashed++) {
			snooze (10000000); // the first one ends the program
		}
		fprintf (stderr, "STRESS CRASH signal %d after change %d (%s)\n", signal, change.load (), doing.load ());
	}
	PrintStack (at.rip, at.rbp);
	if (signal == SIGUSR2) {
		return;
	}
	/* what the others were doing */
	thread_info info;
	int32       cookie = 0;
	while (get_next_thread_info (0, &cookie, &info) == B_OK) {
		if (info.thread != find_thread (NULL)) {
			send_signal (info.thread, SIGUSR2);
			snooze (20000);
		}
	}
	_exit (3);
}

static void
CatchCrashes ()
{
	struct sigaction action;
	memset (&action, 0, sizeof (action));
	action.sa_sigaction = OnSignal;
	action.sa_flags     = SA_SIGINFO | SA_RESTART;
	for (int signal : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGUSR2 }) {
		sigaction (signal, &action, NULL);
	}
}

/* ---- picking things --------------------------------------------------------- */

template <typename T> static T
Pick (std::vector<T> const& from)
{
	return from.empty () ? T () : from[Random (from.size ())];
}

static RouteVector
Routes (std::function<bool (RoutePtr)> wanted = [] (RoutePtr) { return true; })
{
	RouteVector out;
	for (auto const& r : SortedRoutes (TheSession (), false)) {
		if (r->name () != kReference && wanted (r)) {
			out.push_back (r);
		}
	}
	return out;
}

static bool IsTrack (RoutePtr r) { return r->is_track (); }
static bool IsBus (RoutePtr r) { return !r->is_track (); }
static bool IsMidi (RoutePtr r)
{
	TrackPtr t = std::dynamic_pointer_cast<Track> (r);
	return t && t->data_type () == DataType::MIDI;
}

static bool
PickRegion (TrackPtr& track, std::shared_ptr<Region>& region, bool midi = false)
{
	track = std::dynamic_pointer_cast<Track> (Pick (Routes (midi ? IsMidi : IsTrack)));
	if (!track) {
		return false;
	}
	std::shared_ptr<RegionList> all = track->playlist ()->region_list ();
	region = Pick (std::vector<std::shared_ptr<Region>> (all->begin (), all->end ()));
	return region != NULL;
}

/* one to four regions, on any tracks */
static RegionSelection
PickRegions (bool midi = false)
{
	RegionSelection out;
	for (int i = 1 + Random (4); i > 0; --i) {
		TrackPtr                track;
		std::shared_ptr<Region> region;
		if (PickRegion (track, region, midi) && !IsIn (out, region)) {
			out.push_back ({ track, region });
		}
	}
	return out;
}

static std::shared_ptr<PluginInsert>
PickPlugin (RoutePtr& route)
{
	std::vector<std::pair<RoutePtr, std::shared_ptr<PluginInsert>>> all;
	for (auto const& r : Routes ()) {
		r->foreach_processor ([&] (std::weak_ptr<Processor> w) {
			std::shared_ptr<PluginInsert> p = std::dynamic_pointer_cast<PluginInsert> (w.lock ());
			if (p && p->display_to_user ()) {
				all.push_back (std::make_pair (r, p));
			}
		});
	}
	auto picked = Pick (all);
	route       = picked.first;
	return picked.second;
}

static std::shared_ptr<AutomationControl>
PickControl ()
{
	RoutePtr route = Pick (Routes ());
	if (!route) {
		return NULL;
	}
	std::vector<std::shared_ptr<AutomationControl>> all { route->gain_control (), route->mute_control () };
	if (route->pan_azimuth_control ()) {
		all.push_back (route->pan_azimuth_control ());
	}
	RoutePtr                      owner;
	std::shared_ptr<PluginInsert> plugin = PickPlugin (owner);
	if (plugin) {
		for (auto const& p : plugin->what_can_be_automated ()) {
			std::shared_ptr<AutomationControl> c = plugin->automation_control (p);
			if (c && c->alist ()) {
				all.push_back (c);
			}
		}
	}
	return Pick (all);
}

static double
Within (std::shared_ptr<AutomationControl> c)
{
	return c->interface_to_internal (Fraction ());
}

template <typename W> static BWindow*
Window ()
{
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		if (W* w = dynamic_cast<W*> (be_app->WindowAt (i))) {
			return w;
		}
	}
	return NULL;
}

/* one of the mixer's plugin lists that has something to do that to */
static void
TellPluginList (uint32 what)
{
	BWindow* mixer = Window<MixerWindow> ();
	if (!mixer || !mixer->Lock ()) {
		return;
	}
	std::vector<BListView*>       lists;
	std::function<void (BView*)> look = [&] (BView* v) {
		for (BView* name = v; name; name = name->NextSibling ()) {
			BStringView* text = dynamic_cast<BStringView*> (name);
			if (text && !strcmp (text->Text (), kReference)) {
				return; // its strip
			}
		}
		for (; v; v = v->NextSibling ()) {
			BListView* list = dynamic_cast<BListView*> (v);
			if (list && !strcmp (list->Name (), "processors") && list->CountItems () > 1) {
				lists.push_back (list);
			}
			look (v->ChildAt (0));
		}
	};
	look (mixer->ChildAt (0));
	if (BListView* list = Pick (lists)) {
		const int32 first = what == 'Pmup'; // the menu has that disabled for the first one
		list->Select (first + Random (list->CountItems () - first));
		mixer->PostMessage (what, list);
	}
	mixer->Unlock ();
}

static void
TellEditor (uint32 what, std::shared_ptr<Region> select = NULL)
{
	BWindow* editor = Window<EditorWindow> ();
	if (!editor) {
		return;
	}
	if (select) {
		BMessage msg ('Esel');
		msg.AddString ("id", select->id ().to_s ().c_str ());
		editor->PostMessage (&msg);
	}
	BMessage msg (what);
	msg.AddInt32 ("index", Random (SortedRoutes (TheSession (), true).size ()));
	msg.AddInt32 ("lane", Random (3));
	editor->PostMessage (&msg);
}

/* ---- changes ----------------------------------------------------------------- */

static void
AddTrack (bool midi)
{
	const std::string name  = "T" + std::to_string (Random (30));
	Session*          s     = TheSession ();
	const int         count = 1 + Random (2);
	if (midi) {
		s->new_midi_track (ChanCount (DataType::MIDI, 1), ChanCount (DataType::MIDI, 1), Config->get_strict_io (), Pick (KnownPlugins (true)), NULL,
		                   std::shared_ptr<RouteGroup> (), count, name, PresentationInfo::max_order, Normal, true);
		return;
	}
	for (auto const& t : s->new_audio_track (1 + Random (2), 2, std::shared_ptr<RouteGroup> (), count, name, PresentationInfo::max_order, Normal, true)) {
		t->set_strict_io (Config->get_strict_io ());
	}
}

static void
Connect ()
{
	RoutePtr r = Pick (Routes ());
	if (!r) {
		return;
	}
	Session* s = TheSession ();
	if (Chance (25) && !s->actively_recording ()) {
		std::vector<std::shared_ptr<Bundle>> fit;
		auto bundles = s->bundles (); // held: another thread can replace the list
		for (auto const& b : *bundles) {
			if (b->ports_are_outputs () && b->nchannels () == r->n_inputs ()) {
				fit.push_back (b);
			}
		}
		std::shared_ptr<Bundle> b = Pick (fit);
		b ? (void) r->input ()->connect_ports_to_bundle (b, true) : (void) r->input ()->disconnect ();
		return;
	}
	/* only to buses that come later: no feedback */
	RouteVector to = Routes ([r] (RoutePtr b) {
		return IsBus (b) && (r->is_track () || r->id () < b->id ()) && b->input ()->bundle ()->nchannels ().n_audio () == r->n_outputs ().n_audio ();
	});
	to.push_back (s->master_out ());
	RoutePtr bus = Pick (to);
	Chance (10) ? (void) r->output ()->disconnect () : (void) r->output ()->connect_ports_to_bundle (bus->input ()->bundle (), true, true);
}

static void
SendTo ()
{
	RoutePtr from = Pick (Routes ());
	RoutePtr bus  = from ? Pick (Routes ([from] (RoutePtr b) { return IsBus (b) && b != from && (from->is_track () || from->id () < b->id ()); })) : NULL;
	if (!bus) {
		return;
	}
	std::shared_ptr<Send> send = from->internal_send_for (bus);
	if (!send) {
		AddSendStep (from, bus, Fraction ());
		return;
	}
	switch (Random (3)) {
		case 0: RemoveSendStep (from, std::dynamic_pointer_cast<InternalSend> (send)); break;
		case 1: SetAutomated (send->gain_control (), Fraction ()); break;
		case 2: MoveProcessorStep (from, send, send->get_pre_fader () ? NULL : std::shared_ptr<Processor> (from->amp ())); break;
	}
}

static void
EditGroup ()
{
	RoutePtr r = Pick (Routes ());
	if (!r) {
		return;
	}
	std::vector<PBD::ID> groups (1, PBD::ID (0)); // none
	for (auto const& g : TheSession ()->route_groups ()) {
		groups.push_back (g->id ());
	}
	if (groups.size () < 3 || Chance (10)) {
		AddGroup (r->id ());
	} else {
		PutIn (r->id (), Pick (groups));
	}
}

static void
Check (bool ok, std::string const& what)
{
	if (!ok) {
		fprintf (stderr, "STRESS ERROR: %s, change %d\n", what.c_str (), change.load ());
		++errors;
	}
}

/* no region reaches past the end of its file */
static void
RegionsFit ()
{
	for (RoutePtr const& r : Routes ([] (RoutePtr t) { return t->is_track () && !IsMidi (t); })) {
		std::shared_ptr<Playlist> pl = std::dynamic_pointer_cast<Track> (r)->playlist ();
		if (!pl || TheSession ()->actively_recording ()) {
			continue;
		}
		std::shared_ptr<RegionList> regions = pl->region_list ();
		for (auto const& reg : *regions) {
			const samplecnt_t end = reg->start_sample () + reg->length_samples (), there = reg->source_length (0).samples ();
			Check (end <= there, "region " + reg->name () + " needs " + std::to_string (end) + " samples of " + std::to_string (there));
		}
	}
}

/* A track's mute automation stays as it is when it follows a muted VCA, leaves it, and when
 * that is undone. */
static void
MuteWithVca (RoutePtr r, std::shared_ptr<VCA> v)
{
	std::shared_ptr<AutomationList> list   = r->mute_control ()->alist ();
	auto                            points = [&list] {
		std::string out;
		for (auto const* e : *list) {
			out += std::to_string (e->when.samples ()) + " " + std::to_string (e->value) + ", ";
		}
		return out;
	};
	if (TheSession ()->actively_recording () || TheSession ()->capture_pending ()) {
		return; // no undo now
	}
	if (r->slaved_to (v) || list->writing ()) {
		return;
	}
	if (list->empty ()) {
		list->fast_simple_add (timepos_t (samplepos_t (0)), 0);
		list->fast_simple_add (timepos_t (samplepos_t (48000)), 1);
		list->fast_simple_add (timepos_t (samplepos_t (96000)), 0);
	}
	const std::string was = points ();
	std::shared_ptr<AutomationControl> gain = r->gain_control ();
	const bool manual = gain->automation_state () == Off && gain->alist ()->empty ();
	v->mute_control ()->set_value (1, PBD::Controllable::NoGroup);
	AssignVcaStep (r, v, true);
	if (manual) {
		gain->alist ()->editor_add (timepos_t (samplepos_t (0)), gain->get_value (), false); // as the lane's menu does
		gain->set_automation_state (Play);
	}
	Check (points () == was, "assigning a VCA changed mute automation");
	AssignVcaStep (r, v, false);
	Check (points () == was, "leaving a VCA changed mute automation");
	TheSession ()->undo (1);
	Check (TheSession ()->next_undo () == "assign to " + v->name (), "leaving a VCA made another step: " + TheSession ()->next_undo ());
	Check (points () == was, "undoing that changed mute automation");
	TheSession ()->undo (1);
	Check (!r->slaved_to (v), "undo didn't take the VCA away");
	Check (points () == was, "undoing the VCA changed mute automation from " + was + "to " + points ());
	Check (!manual || gain->automation_state () == Off || !gain->alist ()->empty (), "undoing the VCA left a level that plays no points");
	v->mute_control ()->set_value (0, PBD::Controllable::NoGroup);
}

static std::string
PointsOf (std::shared_ptr<AutomationList> list)
{
	std::string out = enum_2_string (list->automation_state ());
	for (auto const* e : *list) {
		out += ", " + std::to_string (e->when.samples ()) + " " + std::to_string (e->value);
	}
	return out;
}

/* Taking out a VCA that another one follows, as Ardour can set up, is one step too. */
static void
VcaOfVca (std::shared_ptr<VCA> v, std::shared_ptr<VCA> of)
{
	Session* s = TheSession ();
	if (s->actively_recording () || s->capture_pending () || v->assigned_to (&s->vca_manager (), of) || of->assigned_to (&s->vca_manager (), v)) {
		return;
	}
	std::shared_ptr<AutomationList> list = v->gain_control ()->alist ();
	if (list->empty ()) {
		list->fast_simple_add (timepos_t (samplepos_t (0)), 0.5);
		list->fast_simple_add (timepos_t (samplepos_t (48000)), 0.7);
	}
	of->gain_control ()->set_value (0.5, PBD::Controllable::NoGroup);
	v->assign (of);
	const std::string was = PointsOf (list);
	RemoveVcaStep (of);
	Check (s->next_undo () == "remove " + of->name (), "removing a VCA made the step " + s->next_undo ());
	s->undo (1);
	Check (v->slaved_to (of), "undo didn't put the VCA back over the other");
	Check (PointsOf (list) == was, "undoing the removal of a VCA left " + PointsOf (list) + " of " + was);
}

static void
EditVca ()
{
	const VCAList                      all = TheSession ()->vca_manager ().vcas ();
	std::vector<std::shared_ptr<VCA> > vcas (all.begin (), all.end ());
	std::shared_ptr<VCA> v = Pick (vcas);
	if (!v || (Chance (10) && TheSession ()->vca_manager ().n_vcas () < 6)) {
		AddVcaStep (TheSession ());
	} else if (vcas.size () > 1 && Chance (15)) {
		VcaOfVca (v, v == vcas[0] ? vcas[1] : vcas[0]);
	} else if (Chance (8)) {
		RemoveVcaStep (v);
	} else if (Chance (30)) {
		SetAutomated (v->gain_control (), Fraction ());
	} else if (Chance (20)) {
		SetAutomated (Chance (50) ? std::shared_ptr<AutomationControl> (v->mute_control ()) : v->solo_control (), Random (2));
	} else if (RoutePtr r = Pick (Routes ())) {
		if (Chance (30)) {
			MuteWithVca (r, v);
		} else {
			AssignVcaStep (r, v, Chance (60));
		}
	}
}

static void
AddPlugin ()
{
	RoutePtr                    r       = Pick (Routes ());
	std::shared_ptr<PluginInfo> info    = Pick (KnownPlugins (false));
	Session*                    session = TheSession ();
	std::shared_ptr<Plugin>     plugin  = r && info ? info->load (*session) : NULL;
	if (!plugin) {
		return;
	}
	std::shared_ptr<PluginInsert> insert (new PluginInsert (*session, *r, plugin));
	if (AddPluginStep (r, insert) == 0 && Chance (30)) {
		OpenPluginWindow (r, insert);
	}
}

/* a copy of one of the regions, on some track of its type */
static void
SetSideChainOfSome ()
{
	std::vector<std::pair<RoutePtr, std::shared_ptr<PluginInsert> > > all;
	for (RoutePtr const& r : Routes ()) {
		r->foreach_processor ([&] (std::weak_ptr<Processor> w) {
			auto insert = std::dynamic_pointer_cast<PluginInsert> (w.lock ());
			if (insert && insert->sidechain_input_pins ().n_audio () > 0) {
				all.push_back (std::make_pair (r, insert));
			}
		});
	}
	if (all.empty ()) { // few plugins have one
		RoutePtr r = Pick (Routes ());
		for (auto const& info : KnownPlugins (false)) {
			if (r && info->name == "ACE Compressor") {
				AddPluginStep (r, std::make_shared<PluginInsert> (*TheSession (), *r, info->load (*TheSession ())));
				return;
			}
		}
		return;
	}
	auto to = Pick (all);
	SideChainStep (to.first, to.second, Chance (20) ? NULL : Pick (SideChainSources (to.first, to.second)));
}

static void
CopyRegion ()
{
	TrackPtr                from;
	std::shared_ptr<Region> region;
	if (!PickRegion (from, region)) {
		return;
	}
	TrackPtr  to      = std::dynamic_pointer_cast<Track> (Pick (Routes ([from] (RoutePtr r) { return r->is_track () && IsMidi (r) == IsMidi (from); })));
	Session*  session = TheSession ();
	auto      pl      = to->playlist ();
	timepos_t at (samplepos_t (Fraction () * 4 * session->nominal_sample_rate ()));
	EditPlaylists (session, "copy region", { pl }, [=] { pl->add_region (RegionFactory::create (region, true, false), at); });
}

static void
EditRegion ()
{
	TrackPtr                track;
	std::shared_ptr<Region> region;
	if (!PickRegion (track, region)) {
		return;
	}
	Session*          session = TheSession ();
	const samplecnt_t length  = region->length_samples ();
	const samplepos_t start   = region->position_sample ();
	EditPlaylists (session, "edit region", { track->playlist () }, [=] {
		switch (Random (3)) {
			case 0:
				region->set_position (timepos_t (samplepos_t (Fraction () * 4 * session->nominal_sample_rate ())));
				RaiseIfHidden (region);
				break;
			case 1:
				region->trim_front (timepos_t (samplepos_t (start + length * Fraction () / 3)));
				FixNegativeStart (session, region);
				break;
			case 2: region->trim_end (timepos_t (samplepos_t (start + length * (1 - Fraction () / 3)))); break;
		}
	});
}

/* several regions by the same time, sometimes to other tracks */
static void
MoveSome ()
{
	RegionSelection       regions = PickRegions ();
	std::vector<TrackPtr> to;
	for (auto const& r : regions) {
		to.push_back (Chance (60) ? r.track : std::dynamic_pointer_cast<Track> (Pick (Routes ([&r] (RoutePtr t) {
			return t->is_track () && IsMidi (t) == IsMidi (r.track);
		}))));
	}
	if (!regions.empty ()) {
		const size_t                  n       = Random (regions.size ());
		const std::shared_ptr<Region> dragged = regions[n].region;
		const samplepos_t             by      = std::max<samplepos_t> (-FirstPosition (regions), (Fraction () - .5) * 4 * TheSession ()->nominal_sample_rate ());
		const samplepos_t             at      = dragged->position_sample () + by;
		const bool                    stays   = to[n] == regions[n].track;
		MoveRegions (TheSession (), regions, to, dragged, by, BMessenger (Window<EditorWindow> ()), 'Esel');
		Check (!stays || llabs (dragged->position_sample () - at) < 200, "a region was dragged to another place"); // a tick or two
	}
}

static void
EditFade ()
{
	TrackPtr                track;
	std::shared_ptr<Region> region;
	if (PickRegion (track, region)) {
		const FadeEnd end = Chance (50) ? FadeIn : FadeOut;
		SetFadeLength (TheSession (), region, end, FadeLimit (region, end, region->length_samples () * Fraction ()));
	}
}

static void
AddNotes ()
{
	TrackPtr                track;
	std::shared_ptr<Region> region;
	if (!PickRegion (track, region, true)) {
		return;
	}
	std::shared_ptr<MidiRegion> midi    = std::dynamic_pointer_cast<MidiRegion> (region);
	Session*                    session = TheSession ();
	MidiModel::NoteDiffCommand* cmd     = midi->model ()->new_note_diff_command ("add notes");
	std::vector<NoteItem>       notes   = RegionNotes (midi);
	for (int i = 0; i < 4; ++i) {
		cmd->add (NotePtr (new Evoral::Note<Beats> (0, midi->start ().beats () + Beats::from_double (Fraction () * 8), Beats (0, 480), 40 + Random (30), 60)));
	}
	if (!notes.empty () && Chance (50)) {
		cmd->remove (Pick (notes).note);
	}
	session->begin_reversible_command ("add notes");
	midi->model ()->apply_diff_command_as_subcommand (*session, cmd);
	session->commit_reversible_command ();
}

static void
EditAutomation ()
{
	std::shared_ptr<AutomationControl> c = PickControl ();
	if (!c || !c->alist () || c->alist ()->in_write_pass ()) {
		return;
	}
	Session*                        session = TheSession ();
	std::shared_ptr<AutomationList> list    = c->alist ();
	XMLNode*                        before  = &list->get_state ();
	if (!list->empty () && Chance (30)) {
		list->erase (list->begin ());
	} else {
		list->editor_add (timepos_t (samplepos_t (Fraction () * 4 * session->nominal_sample_rate ())), Within (c), false);
	}
	session->begin_reversible_command ("edit automation");
	session->add_command (list->memento_command (before, &list->get_state ()));
	session->commit_reversible_command ();
}

/* Two controls held at the same time, as when a plugin's window lets go late: two steps, and
 * each has its own value back. */
static void
HoldTwo ()
{
	std::shared_ptr<AutomationControl> a = PickControl (), b = PickControl ();
	auto manual = [] (std::shared_ptr<AutomationControl> c) { return c && c->alist () && c->automation_state () == Off && !c->desc ().toggled && c->desc ().type != PanAzimuthAutomation; };
	if (!manual (a) || !manual (b) || a.get () == b.get () || TheSession ()->actively_recording () || TheSession ()->capture_pending () || AutomationWatch::instance ().writing ()) {
		return;
	}
	const double was_a = a->get_double (), was_b = b->get_double ();
	StartTouch (a);
	a->set_value (Within (a), PBD::Controllable::NoGroup);
	StartTouch (b);
	b->set_value (Within (b), PBD::Controllable::NoGroup);
	StopTouch (a);
	const double mid = b->get_double ();
	b->set_value (Within (b), PBD::Controllable::NoGroup);
	StopTouch (b);
	if (a->get_double () == was_a || b->get_double () == was_b || mid == was_b) {
		return; // it was set to what it had
	}
	TheSession ()->undo (1);
	Check (fabs (b->get_double () - was_b) < 1e-4 * std::max (1., fabs (was_b)), "undoing the second of two holds left " + std::to_string (b->get_double ()) + " of " + std::to_string (was_b));
	TheSession ()->undo (1);
	Check (fabs (a->get_double () - was_a) < 1e-4 * std::max (1., fabs (was_a)), "undoing the first of two holds left " + std::to_string (a->get_double ()) + " of " + std::to_string (was_a));
}

static void
PlayLoop (bool on)
{
	Session* s = TheSession ();
	if (on && !s->locations ()->auto_loop_location ()) {
		Location* loc = new Location (*s, timepos_t (0), timepos_t (samplepos_t (3 * s->nominal_sample_rate ())), "Loop", Location::IsAutoLoop);
		s->locations ()->add (loc, true);
		s->set_auto_loop_location (loc);
	}
	s->request_play_loop (on, true);
	if (!s->transport_rolling ()) {
		s->request_roll (TRS_UI);
	}
}

static const char* const kFiles = "/tmp/stress-files"; // copies of the session, and MIDI files

static void
SaveCopy ()
{
	static int copies;
	entry_ref  folder;
	get_ref_for_path (kFiles, &folder);
	BMessage to (kMsgSaveAs);
	to.AddRef ("directory", &folder);
	to.AddString ("name", ("copy" + std::to_string (++copies)).c_str ());
	App::Get ()->MessageReceived (&to);
}

/* a region or a whole track, into one of a few files */
static void
ExportMidiFile ()
{
	TrackPtr                track;
	std::shared_ptr<Region> region;
	if (PickRegion (track, region, true)) {
		WriteMidiFile (track, Chance (50) ? region : NULL, std::string (kFiles) + "/" + std::to_string (Random (4)) + ".mid");
	}
}

/* some of those files, onto a track or new ones */
static void
ImportMidiFiles ()
{
	BMessage refs;
	for (int i = 0; i < 4; ++i) {
		entry_ref ref;
		BEntry    entry ((std::string (kFiles) + "/" + std::to_string (i) + ".mid").c_str ());
		if (Chance (50) && entry.Exists () && entry.GetRef (&ref) == B_OK) {
			refs.AddRef ("refs", &ref);
		}
	}
	ImportRefs (TheSession (), &refs, std::dynamic_pointer_cast<Track> (Pick (Routes (IsMidi))), Fraction () * 4 * TheSession ()->nominal_sample_rate ());
}

/* Clean-up must leave every file that a region on a track uses, or a snapshot names, and
 * must move nothing while a snapshot can't be read. */
static void
CleanUp ()
{
	Session*              s = TheSession ();
	std::set<std::string> needed;
	StopTransport (s); // makes regions of what was recorded
	s->playlists ()->foreach ([&] (std::shared_ptr<const Playlist> p) {
		std::shared_ptr<RegionList> regions = const_cast<Playlist&> (*p).region_list ();
		for (auto const& r : *regions) {
			for (auto const& source : r->sources ()) {
				std::shared_ptr<FileSource> f = std::dynamic_pointer_cast<FileSource> (source);
				if (f && Glib::file_test (f->path (), Glib::FILE_TEST_EXISTS)) {
					needed.insert (f->path ());
				}
			}
		}
	});
	auto check = [] (bool ok, std::string const& what) { Check (ok, "clean-up " + what); };
	const std::string damaged = Glib::build_filename (s->path (), std::string ("damaged") + statefile_suffix);
	if (Chance (50)) {
		Glib::file_set_contents (damaged, "<Session version=");
		const int logged = errors;
		CleanupReport report;
		check (!MoveUnusedFiles (s, report) && report.paths.empty (), "went on with a damaged snapshot");
		check (errors > logged, "didn't say why it stopped");
		errors = logged; // that was wanted
		g_unlink (damaged.c_str ());
	}
	CleanupReport report;
	check (MoveUnusedFiles (s, report), "failed");
	for (auto const& path : needed) {
		check (Glib::file_test (path, Glib::FILE_TEST_EXISTS), "moved a file in use: " + path);
	}
	/* or the next take is lost */
	for (RoutePtr const& r : Routes ([] (RoutePtr t) { return t->is_track (); })) {
		std::set<std::shared_ptr<Source> > next;
		std::dynamic_pointer_cast<Track> (r)->collect_write_sources (next);
		for (auto const& source : next) {
			check (s->source_by_id (source->id ()) != NULL, "forgot the next recording's file of " + r->name ());
		}
	}
	s->save_state ("");
}

static void
CloseSomeWindow ()
{
	std::vector<BWindow*> all;
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		BWindow* w = be_app->WindowAt (i);
		if (!dynamic_cast<EditorWindow*> (w) && w->Look () == B_TITLED_WINDOW_LOOK) {
			all.push_back (w);
		}
	}
	if (BWindow* w = Pick (all)) {
		w->PostMessage (B_QUIT_REQUESTED);
	}
}

struct Change {
	const char*            name;
	int                    weight;
	std::function<void ()> make;
	int                    count = 0;
	int                    xruns = 0;
	bigtime_t              total = 0, longest = 0;
};

static size_t least_routes = 8, most_routes = 40;

static std::vector<Change> changes = {
	{ "add audio track", 8, [] { if (Routes ().size () < most_routes) AddTrack (false); } },
	{ "add MIDI track", 6, [] { if (Routes ().size () < most_routes) AddTrack (true); } },
	{ "add bus", 6, [] {
		if (Routes ().size () < most_routes) {
			for (auto const& r : TheSession ()->new_audio_route (1 + Random (2), 2, std::shared_ptr<RouteGroup> (), 1, "B" + std::to_string (Random (10)),
			                                                     PresentationInfo::AudioBus, PresentationInfo::max_order)) {
				r->set_strict_io (Config->get_strict_io ());
			}
		}
	} },
	{ "remove route", 14, [] {
		if (Routes ().size () > least_routes && !TheSession ()->actively_recording ()) { // as in the menu
			std::weak_ptr<Route> r = Pick (Routes ());
			RemoveRoute (*TheSession (), r);
		}
	} },
	{ "duplicate route", 4, [] { if (Routes ().size () < most_routes) if (RoutePtr r = Pick (Routes ())) DuplicateRoute (r); } },
	{ "move route", 6, [] { MoveRoute (TheSession (), Pick (Routes ()), Chance (20) ? NULL : Pick (Routes ())); } },
	{ "narrow strips", 2, [] { if (BWindow* w = Window<MixerWindow> ()) w->PostMessage ('Mnar'); } },
	{ "rename route", 6, [] { if (RoutePtr r = Pick (Routes ())) r->set_name ((r->is_track () ? "T" : "B") + std::to_string (Random (30))); } },
	{ "connect", 8, Connect },
	{ "send", 10, SendTo },
	{ "group", 8, EditGroup },
	{ "VCA", 14, EditVca },
	{ "add plugin", 10, AddPlugin },
	{ "side chain", 8, SetSideChainOfSome },
	{ "list: open plugin", 4, [] { TellPluginList ('Popn'); } },
	{ "list: bypass plugin", 4, [] { TellPluginList ('Pbyp'); } },
	{ "list: move plugin up", 3, [] { TellPluginList ('Pmup'); } },
	{ "list: move plugin down", 3, [] { TellPluginList ('Pmdn'); } },
	{ "list: remove plugin", 4, [] { TellPluginList ('Prem'); } },
	{ "remove plugin", 3, [] { RoutePtr r; auto p = PickPlugin (r); if (p) RemovePluginStep (r, p); } },
	{ "control", 8, [] { auto c = PickControl (); if (c) SetAutomated (c, Within (c)); } },
	{ "solo", 2, [] { if (RoutePtr r = Pick (Routes ())) r->solo_control ()->set_value (Chance (20), PBD::Controllable::NoGroup); } },
	{ "automation lane", 4, [] { TellEditor ('Klan'); } },
	{ "add lane", 4, [] { TellEditor ('Klad'); } },
	{ "hide lane", 2, [] { TellEditor ('Klrm'); } },
	{ "automation point", 8, EditAutomation },
	{ "hold two controls", 6, HoldTwo },
	{ "automation mode", 5, [] {
		auto            c        = PickControl ();
		const AutoState states[] = { Off, Play, Play, Write, Touch };
		if (c && c->alist ()) c->set_automation_state (states[Random (5)]);
	} },
	{ "copy region", 8, CopyRegion },
	{ "edit region", 8, EditRegion },
	{ "cut or copy", 5, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r)) TellEditor (Chance (50) ? 'Ecut' : 'Ecop', r); } },
	{ "paste", 6, [] { TellEditor ('Epst'); } },
	{ "duplicate", 5, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r)) TellEditor ('Edup', r); } },
	{ "area", 10, [] {
		Area area;
		area.start = Fraction () * 3 * TheSession ()->nominal_sample_rate ();
		area.end   = area.start + 1 + Fraction () * TheSession ()->nominal_sample_rate ();
		for (auto const& r : Routes (IsTrack)) {
			if (Chance (40)) {
				area.tracks.push_back (std::dynamic_pointer_cast<Track> (r));
			}
		}
		if (area.IsEmpty ()) {
			return;
		}
		switch (Random (4)) {
			case 0: CopyArea (area); break;
			case 1: CutArea (TheSession (), area); break;
			case 2: DuplicateArea (TheSession (), area, BMessenger (Window<EditorWindow> ()), 'Esel'); break;
			case 3: DeleteArea (TheSession (), area, "delete area"); break;
		}
	} },
	{ "all regions", 5, [] {
		const uint32 what[] = { 'Ecut', 'Ecop', 'Edup', 'Espl', 'Rmut', 'Rmut' };
		if (Chance (40)) { // doubling all of them again and again would never end
			TellEditor ('Esal');
			TellEditor (what[Random (6)]);
			TellEditor ('Eund');
		} else {
			MuteRegions (TheSession (), PickRegions (), Chance (30));
		}
	} },
	{ "move regions", 6, MoveSome },
	{ "region gain", 4, [] { SetRegionGain (TheSession (), PickRegions (), Random (30) - 20); } },
	{ "normalize", 3, [] { NormalizeRegions (TheSession (), PickRegions (), -Random (12)); } },
	{ "reverse", 3, [] { ReverseRegions (TheSession (), PickRegions (), BMessenger (Window<EditorWindow> ()), 'Esel'); } },
	{ "stretch and pitch", 3, [] {
		StretchRegions (TheSession (), PickRegions (Chance (30)), 50 + Random (150), 100, Random (13) - 6, BMessenger (Window<EditorWindow> ()), 'Esel');
	} },
	{ "transpose", 3, [] { TransposeRegions (TheSession (), PickRegions (true), Random (25) - 12); } },
	{ "quantize", 3, [] { QuantizeRegions (TheSession (), PickRegions (true), Pick (std::vector<int> { 1920, 960, 640, 480, 240 })); } },
	{ "tempo", 3, [] { SetTempo (TheSession (), 0, 60 + Random (120), 2 + Random (6), Chance (30) ? 8 : 4); } },
	{ "tempo change", 4, [] {
		std::vector<TempoChange> there = TempoChanges ();
		TempoChange const&       c     = there[Random (there.size ())];
		if (there.size () > 6 || Chance (30)) {
			RemoveTempoChange (TheSession (), c.at);
		} else {
			Beats at = Chance (30) ? c.at : BarAt (Beats::beats (Random (60))).from;
			SetTempoChange (TheSession (), at, 60 + Random (120), 2 + Random (6), Chance (30) ? 8 : 4);
		}
	} },
	{ "marker", 6, [] {
		std::vector<Marker> there = Markers ();
		const samplepos_t   at    = Fraction () * 20 * TheSession ()->nominal_sample_rate ();
		const std::string   id    = there.empty () ? "" : there[Random (there.size ())].id;
		switch (there.empty () ? 0 : Random (4)) {
			case 0: AddMarker (TheSession (), at); break;
			case 1: MoveMarker (TheSession (), id, at); break;
			case 2: RenameMarker (TheSession (), id, "M" + std::to_string (Random (30))); break;
			case 3: DeleteMarker (TheSession (), id); break;
		}
	} },
	{ "go to marker", 2, [] { TellEditor (Chance (50) ? 'Tmkp' : 'Tmkn'); } },
	{ "metronome", 2, [] { TellEditor ('Tmet'); } },
	{ "fade", 6, EditFade },
	{ "take", 8, [] {
		TrackPtr t = std::dynamic_pointer_cast<Track> (Pick (Routes (IsTrack)));
		if (!t) return;
		auto take = Pick (Takes (t));
		switch (Random (5)) {
			case 0: NewTake (t); break;
			case 1: RenameTake (TheSession (), take, "take " + std::to_string (Random (30))); break;
			case 2: if (!take->used ()) DeleteTake (t, take); break;
			default: UseTake (t, take); break;
		}
	} },
	{ "region layer", 4, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r)) SetLayer (TheSession (), r, Chance (50)); } },
	{ "monitoring", 4, [] { if (TrackPtr t = std::dynamic_pointer_cast<Track> (Pick (Routes (IsTrack)))) SetMonitoring (t, MonitorChoice (Random (3))); } },
	{ "punch range", 3, [] { const samplepos_t at = Fraction () * 3 * TheSession ()->nominal_sample_rate (); SetPunchRange (TheSession (), at, at + 24000); } },
	{ "loop range", 3, [] { const samplepos_t at = Fraction () * 3 * TheSession ()->nominal_sample_rate (); SetLoopRange (TheSession (), at, at + 24000); } },
	{ "count-in bars", 1, [] { TheSession ()->config.set_count_in_bars (1 + Random (2)); TheSession ()->config.set_count_in (Chance (50)); } },
	{ "punch, count-in", 3, [] { TellEditor (Chance (50) ? 'Rpun' : 'Rcnt'); } },
	{ "record", 5, [] {
		Session* s = TheSession ();
		if (TrackPtr t = std::dynamic_pointer_cast<Track> (Pick (Routes (IsTrack)))) t->rec_enable_control ()->set_value (Chance (50), PBD::Controllable::NoGroup);
		s->actively_recording () ? s->disable_record (false) : s->maybe_enable_record ();
	} },
	{ "split region", 4, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r)) TellEditor ('Espl', r); } },
	{ "delete region", 3, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r)) TellEditor ('Edel', r); } },
	{ "add MIDI region", 6, [] {
		TrackPtr t = std::dynamic_pointer_cast<Track> (Pick (Routes (IsMidi)));
		if (t) CreateMidiRegion (TheSession (), t, Fraction () * 4 * TheSession ()->nominal_sample_rate ());
	} },
	{ "add notes", 6, AddNotes },
	{ "piano roll", 4, [] { TrackPtr t; std::shared_ptr<Region> r; if (PickRegion (t, r, true)) OpenPianoRoll (TheSession (), t, r); } },
	{ "undo", 10, [] { TellEditor ('Eund'); } },
	{ "redo", 5, [] { TellEditor ('Ered'); } },
	{ "mixer window", 2, [] { BMessage m (kMsgShowMixer); App::Get ()->MessageReceived (&m); } },
	{ "close a window", 6, CloseSomeWindow },
	{ "locate", 3, [] { TheSession ()->request_locate (Fraction () * 3 * TheSession ()->nominal_sample_rate ()); } },
	{ "loop", 3, [] { PlayLoop (Chance (80)); } },
	{ "stop or play", 2, [] { IsRolling (TheSession ()) ? TheSession ()->request_stop () : TheSession ()->request_roll (TRS_UI); } },
	{ "stop engine", 1, [] { // as when the sound card goes: the transport must stop without it
		AudioEngine::instance ()->stop ();
		Check (StopTransport (TheSession ()), "the transport rolls on without an engine");
		Check (!TheSession ()->capture_pending (), "a take is pending after stopping");
		Check (AudioEngine::instance ()->start () == 0, "the engine doesn't start again");
	} },
	{ "save", 1, [] { TheSession ()->save_state (""); } },
	{ "autosave", 3, [] { Autosave (TheSession ()); } },
	{ "save snapshot", 1, [] { TheSession ()->save_state ("snapshot " + std::to_string (Random (3))); } },
	{ "save as", 1, SaveCopy },
	{ "clean up", 2, [] {
		if (!TheSession ()->actively_recording ()) {
			CleanUp ();
		}
	} },
	{ "export MIDI", 4, ExportMidiFile },
	{ "import MIDI", 3, ImportMidiFiles },
};

/* ---- running ------------------------------------------------------------------- */

/* makes the change on the app thread and waits for it */
static bigtime_t
Do (const char* name, std::function<void ()> f)
{
	static sem_id done = create_sem (0, "stress");
	doing              = name;
	bigtime_t took     = 0;
	RunInApp ([&] {
		took = system_time ();
		f ();
		took = system_time () - took;
		release_sem (done);
	});
	if (acquire_sem_etc (done, 1, B_RELATIVE_TIMEOUT, 60000000) != B_OK) {
		fprintf (stderr, "STRESS HANGS in change %d (%s)\n", change.load (), name);
		abort ();
	}
	return took;
}

/* A ride while playing is a step of its own at once, and undoing it takes out just that.
 * Not on the app thread: it's held for a moment. before: take hold of it while stopped. */
static void
RideAutomation (bool before)
{
	std::shared_ptr<AutomationControl> c;
	std::string                        was;
	Do ("automation ride", [&] {
		Session*                           s = TheSession ();
		std::shared_ptr<AutomationControl> p = PickControl ();
		if (!p || !p->alist () || p->desc ().toggled || (!before && !s->transport_rolling ()) || AutomationWatch::instance ().writing ()) {
			return;
		}
		if (before) {
			StopTransport (s);
		}
		p->set_automation_state (Touch);
		if (p->automation_state () != Touch) {
			return;
		}
		c   = p;
		was = PointsOf (c->alist ());
		StartTouch (c);
		c->set_value (Within (c), PBD::Controllable::NoGroup); // the others in a group get a step of their own
	});
	if (!c) {
		return;
	}
	if (before) {
		snooze (50000);
		Do ("play", [] { PlayLoop (true); });
		snooze (300000);
		Do ("ride it", [&] { c->set_value (Within (c), PBD::Controllable::NoGroup); });
	}
	snooze (150000);
	Do ("let go of it", [&] {
		const bool rolls = TheSession ()->transport_rolling (); // it can take a while to start
		StopTouch (c);
		if (PointsOf (c->alist ()) == was) {
			return;
		}
		Check (!rolls || TheSession ()->next_undo () == "record " + c->name () + " automation"
		       || (before && TheSession ()->next_undo () == "change " + c->name () + " automation"), // it has only just begun to roll
		       "a ride made the step " + TheSession ()->next_undo ());
		TheSession ()->undo (1);
		Check (PointsOf (c->alist ()) == was, "undoing a ride left " + PointsOf (c->alist ()) + " of " + was);
	});
}

static void
AddReference ()
{
	Session* s = TheSession ();
	for (auto const& r : SortedRoutes (s, false)) {
		if (r->name () == kReference) {
			return;
		}
	}
	std::shared_ptr<Processor> tone = LuaAPI::new_luaproc (s, "Renku Test Tone");
	if (tone) {
		RoutePtr r = s->new_audio_route (2, 2, std::shared_ptr<RouteGroup> (), 1, kReference, PresentationInfo::AudioBus, PresentationInfo::max_order).front ();
		r->add_processor (tone, PreFader);
		r->solo_isolate_control ()->set_value (1, PBD::Controllable::NoGroup);
	}
}

/* the tone must get to the master, whatever is done to the other tracks */
static void
ToneIsThere ()
{
	static bool there;
	Session*    s   = TheSession ();
	bool        now = false; // connected, with the tone still in it
	for (auto const& r : SortedRoutes (s, false)) {
		if (r->name () == kReference && s->master_out ()) {
			now = r->nth_plugin (0) && r->output ()->connected_to (s->master_out ()->input ()) && !r->muted () && s->master_out ()->output ()->connected ();
		}
	}
	if (there && !now) {
		fprintf (stderr, "STRESS ERROR: the reference tone was cut off by change %d (%s)\n", change.load (), doing.load ());
		++errors;
	}
	there = now;
}

static int32
Drive (void*)
{
	while (!be_app || !App::Get ()->Session ()) {
		snooze (100000);
	}
	CatchCrashes ();
	static StressLog log;
	log.listen_to (PBD::warning);
	log.listen_to (PBD::error);
	log.listen_to (PBD::fatal);
	PBD::ScopedConnection xrun;
	AudioEngine::instance ()->Xrun.connect_same_thread (xrun, [] { ++xruns; });

	const int   seed = Setting ("STRESS_SEED", 1), rounds = Setting ("STRESS_ROUNDS", 1);
	const int   count = Setting ("STRESS_CHANGES", 300), pause = Setting ("STRESS_PAUSE", 60);
	const char* only = getenv ("STRESS_ONLY");
	rng.seed (seed);
	int total = 0;
	for (Change& c : changes) {
		std::istringstream words (only ? only : "");
		bool               wanted = !only;
		for (std::string w; words >> w;) {
			wanted |= strstr (c.name, w.c_str ()) != NULL;
		}
		c.weight = wanted ? c.weight : 0;
		total += c.weight;
	}
	system ((std::string ("rm -rf ") + kFiles).c_str ());
	create_directory (kFiles, 0755);
	bigtime_t         began  = system_time ();
	bigtime_t         slowest_open = 0, slowest_close = 0;

	for (int round = 1; round <= rounds; ++round) {
		Do ("start playing", [] {
			AddReference ();
			while (Routes ().size () < least_routes) {
				AddTrack (Chance (40));
			}
			BMessage m (kMsgShowMixer);
			App::Get ()->MessageReceived (&m);
			PlayLoop (true);
		});
		snooze (1000000);
		xruns = round == 1 ? 0 : xruns.load ();
		for (int i = 0; i < count; ++i) {
			int which = Random (total);
			Change* c = &changes[0];
			while (which >= c->weight) {
				which -= c++->weight;
			}
			++change;
			const int before = xruns;
			if (getenv ("STRESS_VERBOSE")) {
				fprintf (stderr, "STRESS %d %s\n", change.load (), c->name);
			}
			const bigtime_t took = Do (c->name, [c] {
				c->make ();
				RegionsFit ();
				ToneIsThere ();
			});
			snooze (1000 * Random (pause));
			++c->count;
			c->xruns += xruns - before;
			c->total += took;
			c->longest = std::max (c->longest, took);
		}
		while (Importing ()) { // or the session can't be closed
			snooze (50000);
		}
		/* whatever happened, it must still play */
		samplepos_t at = 0;
		Do ("play on", [] {
			TheSession ()->disable_record (false); // no count-in now
			PlayLoop (true);
		});
		snooze (1500000);
		/* a locate can take seconds with 50 tracks: stuck is when it doesn't move for ten */
		bool moves = false;
		for (int i = 0; i < 50 && !moves; ++i) {
			samplepos_t before = at;
			Do ("still playing?", [&] { at = TheSession ()->transport_rolling () ? TheSession ()->audible_sample () : -1; });
			moves = i > 0 && at >= 0 && before >= 0 && at != before;
			snooze (200000);
		}
		if (!moves) {
			fprintf (stderr, "STRESS ERROR: the transport is stuck after change %d\n", change.load ());
			++errors;
		}
		Do ("play without a take", [] {
			StopTransport (TheSession ());
			PlayLoop (true);
		});
		snooze (500000);
		for (int i = 0; i < 20; ++i) {
			RideAutomation (i % 4 == 0);
		}
		const std::string folder = TheSession ()->path (); // Save as moves it
		slowest_close = std::max (slowest_close, Do ("close session", [] {
			StopTransport (TheSession ()); // ends automation passes, or the app asks whether to save them
			TheSession ()->save_state ("");
			BMessage m (kMsgCloseSession);
			m.AddBool ("ask", false); // a plugin can change its own state after the save
			App::Get ()->MessageReceived (&m);
		}));
		if (round == rounds) {
			break;
		}
		slowest_open = std::max (slowest_open, Do ("open session", [folder] {
			BMessage m (kMsgOpenPath);
			m.AddString ("path", folder.c_str ());
			App::Get ()->MessageReceived (&m);
		}));
	}
	for (Change const& c : changes) {
		if (c.count) {
			printf ("%-24s %5d times, mean %7.1f ms, longest %7.1f ms, %d xruns\n", c.name, c.count, c.total / 1000. / c.count, c.longest / 1000., c.xruns);
		}
	}
	printf ("STRESS DONE seed %d, rounds %d, changes %d, errors %d, xruns %d, %.0f s, longest close %.1f s, open %.1f s\n", seed, rounds,
	        change.load (), errors.load (), xruns.load (), (system_time () - began) / 1e6, slowest_close / 1e6, slowest_open / 1e6);
	fflush (stdout);
	be_app->PostMessage (B_QUIT_REQUESTED);
	return 0;
}

/* no hook in the app: this waits for it */
static thread_id driver = [] {
	thread_id t = spawn_thread (Drive, "stress", B_NORMAL_PRIORITY, NULL);
	resume_thread (t);
	return t;
}();
