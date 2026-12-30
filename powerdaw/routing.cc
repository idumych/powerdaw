/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: where tracks and buses
 * get their signal from and send it to; adding buses, renaming and removing.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "routing.h"
#include "look.h"
#include "takes.h"
#include "app.h"
#include "automation.h"
#include "groups.h"
#include "plugins.h"
#include "undo.h"
#include "clipboard.h"
#include "vca.h"
#include "windows.h"

#include <Alert.h>
#include <Button.h>
#include <CheckBox.h>
#include <GridLayout.h>
#include <GroupView.h>
#include <Invoker.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <PopUpMenu.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>

#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

#include "ardour/amp.h"
#include "ardour/audioengine.h"
#include "ardour/bundle.h"
#include "ardour/internal_send.h"
#include "ardour/io.h"
#include "ardour/playlist.h"
#include "ardour/port.h"
#include "ardour/rc_configuration.h"
#include "ardour/region.h"
#include "ardour/route.h"
#include "ardour/route_group.h"
#include "ardour/session.h"
#include "ardour/track.h"
#include "ardour/utils.h"

using namespace ARDOUR;

enum {
	kMsgShowSends = 'Rsnd',
	kMsgSendOn    = 'Rson', // "index"
	kMsgSendLevel = 'Rslv', // "index"
	kMsgSendPre   = 'Rspr', // "index"
	kMsgRename    = 'Rren',
	kMsgAddBus    = 'Rbus',
	kMsgRemove    = 'Rrmv',
};

typedef std::shared_ptr<Route>       RoutePtr;
typedef std::function<void (RoutePtr)> RouteCall;

/* Run f on the app thread, unless the route has gone by then. */
static void
WithRoute (std::weak_ptr<Route> weak, RouteCall f)
{
	RunInApp ([weak, f] {
		RoutePtr r = weak.lock ();
		if (r) {
			f (r);
		}
	});
}

/* ---- connections ----------------------------------------------------------- */

typedef std::set<std::string> PortNames;

static std::string
Relative (std::string const& port)
{
	return AudioEngine::instance ()->make_port_name_relative (port);
}

/* what the ports belong to: "Master", "Input 1", "Output 1+2", "None" or "Several" */
static std::string
Describe (PortNames const& ports, bool input)
{
	std::set<std::string> owners;
	std::string           hardware;
	for (auto const& p : ports) {
		size_t slash = p.rfind ('/');
		if (p.compare (0, 7, "system:") != 0) {
			owners.insert (p.substr (0, slash));
			continue;
		}
		std::string name   = AudioEngine::instance ()->get_pretty_name_by_name (p);
		size_t      number = p.find_last_not_of ("0123456789") + 1;
		if (name.empty ()) {
			name = p.substr (number < p.size () ? number : 7);
		}
		if (hardware.empty ()) {
			bool midi = p.find ("midi") != std::string::npos;
			hardware  = midi ? (input ? "MIDI input " : "MIDI output ") : (input ? "Input " : "Output ");
		} else {
			hardware += "+";
		}
		hardware += name;
	}
	if (!hardware.empty ()) {
		owners.insert (hardware);
	}
	return owners.empty () ? "None" : owners.size () == 1 ? *owners.begin () : "Several";
}

static PortNames
Connected (std::shared_ptr<IO> io)
{
	PortNames out;
	auto ports = io->ports (); // held: another thread can replace the list
	for (auto const& p : *ports) {
		std::vector<std::string> names;
		p->get_connections (names);
		for (auto const& n : names) {
			out.insert (Relative (n));
		}
	}
	return out;
}

static PortNames
BundlePorts (std::shared_ptr<Bundle> b)
{
	PortNames out;
	for (uint32_t c = 0; c < b->n_total (); ++c) {
		for (auto const& p : b->channel_ports (c)) {
			out.insert (Relative (p));
		}
	}
	return out;
}

/* The routes that the signal reaches from r (downstream), or that reach r, r included.
 * From the connections, not Route::feeds (): that reads the session's graph, which
 * isn't locked against the thread that sorts it. */
static std::set<RoutePtr>
Reach (RoutePtr r, bool downstream)
{
	std::set<RoutePtr>               seen { r };
	RouteVector                      todo { r };
	std::shared_ptr<RouteList const> routes = r->session ().get_routes ();
	while (!todo.empty ()) {
		RoutePtr at = todo.back ();
		todo.pop_back ();
		for (auto const& other : *routes) {
			if (seen.count (other)) {
				continue;
			}
			if (downstream ? at->direct_feeds_according_to_reality (other) : other->direct_feeds_according_to_reality (at)) {
				seen.insert (other);
				todo.push_back (other);
			}
		}
	}
	return seen;
}

bool
MakesLoop (RoutePtr from, RoutePtr to)
{
	return Reach (from, false).count (to) > 0;
}

static bool
IsBus (RoutePtr r)
{
	return !r->is_track () && !r->is_singleton () && !r->is_auditioner () && !r->is_foldbackbus ();
}

/* The choices for a route's input or output, as Ardour's strips offer them: the
 * hardware and the other routes with as many channels, without feedback loops. */
static void
FillConnections (BMenu* menu, std::weak_ptr<Route> weak, bool input)
{
	RoutePtr route = weak.lock ();
	if (!route) {
		return;
	}
	std::shared_ptr<IO> io      = input ? route->input () : route->output ();
	PortNames           current = Connected (io);
	DataType            type    = route->n_outputs ().n_audio () > 0 ? DataType::AUDIO : DataType::MIDI;

	CallItem* none = new CallItem ("None", [weak, input] {
		WithRoute (weak, [input] (RoutePtr r) { (input ? r->input () : r->output ())->disconnect (); });
	});
	none->SetMarked (current.empty ());
	menu->AddItem (none);

	auto add = [&] (std::shared_ptr<Bundle> b) {
		if (b->ports_are_inputs () == input) {
			return;
		}
		if (input ? b->nchannels () != route->n_inputs () : b->nchannels ().n (type) != route->n_outputs ().n (type)) {
			return;
		}
		PortNames ports = BundlePorts (b);
		if (ports.empty () || ports.begin ()->find ("x-virtual-keyboard") != std::string::npos) {
			return; // PowerDAW has no virtual keyboard
		}
		CallItem* item = new CallItem (Describe (ports, input).c_str (), [weak, input, b] {
			WithRoute (weak, [input, b] (RoutePtr r) {
				if (input) {
					r->input ()->connect_ports_to_bundle (b, true);
				} else {
					r->output ()->connect_ports_to_bundle (b, true, true);
				}
			});
		});
		item->SetMarked (ports == current);
		menu->AddItem (item);
	};

	menu->AddSeparatorItem ();
	std::shared_ptr<BundleList const> hardware = route->session ().bundles ();
	for (auto const& b : *hardware) {
		add (b);
	}
	menu->AddSeparatorItem ();
	std::set<RoutePtr> loops = Reach (route, input);
	for (auto const& r : SortedRoutes (&route->session (), true)) {
		if (!loops.count (r)) {
			add ((input ? r->output () : r->input ())->bundle ());
		}
	}
	/* no separators without anything to separate */
	for (int32 i = menu->CountItems () - 1; i > 0; --i) {
		BMenuItem* next = menu->ItemAt (i + 1);
		if (dynamic_cast<BSeparatorItem*> (menu->ItemAt (i)) && (!next || dynamic_cast<BSeparatorItem*> (next))) {
			delete menu->RemoveItem (i);
		}
	}
}

/* ---- sends ------------------------------------------------------------------ */

static uint32
CountSends (RoutePtr r)
{
	uint32 n = 0;
	r->foreach_processor ([&n] (std::weak_ptr<Processor> w) {
		std::shared_ptr<InternalSend> s = std::dynamic_pointer_cast<InternalSend> (w.lock ());
		n += s && s->role () == Delivery::Aux;
	});
	return n;
}

/* One row per bus: a checkbox that adds or removes the send, one that puts it in front of
 * the fader, and its level. */
class SendsView : public BGroupView
{
public:
	SendsView (RoutePtr route)
		: BGroupView (B_VERTICAL)
		, _route (route)
		, _rows (NULL)
	{
		SetFlags (Flags () | B_PULSE_NEEDED);
		GroupLayout ()->SetInsets (B_USE_WINDOW_INSETS);
	}

	void AttachedToWindow () override
	{
		BGroupView::AttachedToWindow ();
		Pulse ();
	}

	void Pulse () override
	{
		RouteVector all = SortedRoutes (&_route->session (), false);
		if (std::find (all.begin (), all.end (), _route) == all.end ()) {
			Window ()->PostMessage (B_QUIT_REQUESTED); // the track was removed
			return;
		}
		RouteVector buses;
		std::string names;
		for (auto const& r : all) {
			if (IsBus (r) && r != _route) {
				buses.push_back (r);
				names += r->name () + "/";
			}
		}
		if (buses != _buses || names != _names || !_rows) {
			_buses = buses;
			_names = names;
			Rebuild ();
		}
		BString title;
		title.SetToFormat ("Sends from %s", _route->name ().c_str ());
		if (title != Window ()->Title ()) {
			Window ()->SetTitle (title);
		}

		std::set<RoutePtr> loops;
		if (!_buses.empty ()) {
			loops = Reach (_route, false);
		}
		for (size_t i = 0; i < _buses.size (); ++i) {
			Row& row = _row[i];
			if (system_time () - row.changed < 500000) {
				continue; // let the engine apply the user's change first
			}
			std::shared_ptr<Send> send = _route->internal_send_for (_buses[i]);
			row.on->SetEnabled (send || !loops.count (_buses[i]));
			row.on->SetValue (send ? B_CONTROL_ON : B_CONTROL_OFF);
			row.pre->SetEnabled (send != NULL);
			row.pre->SetValue (send && send->get_pre_fader () ? B_CONTROL_ON : B_CONTROL_OFF);
			row.level->SetEnabled (send != NULL);
			row.level->SetControl (send ? send->gain_control () : std::shared_ptr<AutomationControl> ());
			if (send) {
				int32 pos = lrint (1000 * gain_to_slider_position_with_max (send->gain_control ()->get_value (), 2.0));
				if (pos != row.level->Value ()) {
					row.level->SetValue (pos);
				}
			}
			ShowLevel (row);
		}
	}

	void MessageReceived (BMessage* msg) override
	{
		int32 i = -1;
		if ((msg->what != kMsgSendOn && msg->what != kMsgSendLevel && msg->what != kMsgSendPre) || msg->FindInt32 ("index", &i) != B_OK
		    || i < 0 || i >= (int32)_row.size ()) {
			BGroupView::MessageReceived (msg);
			return;
		}
		Row&                 row  = _row[i];
		std::weak_ptr<Route> to   = _buses[i];
		bool                 on   = row.on->Value () == B_CONTROL_ON;
		double               gain = slider_position_to_gain_with_max (row.level->Value () / 1000.0, 2.0);
		row.changed               = system_time ();
		if (msg->what == kMsgSendPre) {
			const bool pre = row.pre->Value () == B_CONTROL_ON;
			WithRoute (_route, [to, pre] (RoutePtr from) {
				RoutePtr              bus  = to.lock ();
				std::shared_ptr<Send> send = bus ? from->internal_send_for (bus) : NULL;
				if (send && send->get_pre_fader () != pre) {
					MoveProcessorStep (from, send, pre ? std::shared_ptr<Processor> (from->amp ()) : NULL);
				}
			});
			return;
		}
		if (msg->what == kMsgSendOn) {
			row.level->SetEnabled (on);
		}
		ShowLevel (row);
		const bool level = msg->what == kMsgSendLevel;
		WithRoute (_route, [to, on, gain, level] (RoutePtr from) {
			RoutePtr bus = to.lock ();
			if (!bus) {
				return;
			}
			std::shared_ptr<Send> send = from->internal_send_for (bus);
			if (level) {
				if (send) {
					send->gain_control ()->set_value (gain, PBD::Controllable::NoGroup);
				}
			} else if (on) {
				AddSendStep (from, bus, gain);
			} else if (send && RemoveSendStep (from, std::dynamic_pointer_cast<InternalSend> (send)) != 0) {
				Warn ("The send couldn't be removed. Stop recording first.");
			}
		});
	}

private:
	struct Row {
		BCheckBox*   on;
		BCheckBox*   pre;
		TouchSlider* level;
		BStringView* db;
		bigtime_t    changed;
	};

	static void ShowLevel (Row& row)
	{
		double  gain = slider_position_to_gain_with_max (row.level->Value () / 1000.0, 2.0);
		BString text ("-inf dB");
		if (gain > 0) {
			text.SetToFormat ("%.1f dB", 20 * log10 (gain));
		}
		if (text != row.db->Text ()) {
			row.db->SetText (text);
		}
	}

	void Rebuild ()
	{
		if (_rows) {
			_rows->RemoveSelf ();
			delete _rows;
		}
		_row.clear ();
		_rows = new BView ("rows", 0);
		_rows->SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		BGridLayout* grid = new BGridLayout (B_USE_DEFAULT_SPACING, B_USE_SMALL_SPACING);
		_rows->SetLayout (grid);
		if (_buses.empty ()) {
			grid->AddView (new BStringView ("none", "There is no other bus to send to. Add one with Track ▸ Add bus…"), 0, 0);
		}
		for (size_t i = 0; i < _buses.size (); ++i) {
			BMessage on (kMsgSendOn);
			on.AddInt32 ("index", i);
			BMessage level (kMsgSendLevel);
			level.AddInt32 ("index", i);
			Row row;
			row.on    = new BCheckBox ("on", _buses[i]->name ().c_str (), new BMessage (on));
			BMessage pre (kMsgSendPre);
			pre.AddInt32 ("index", i);
			row.pre = new BCheckBox ("pre", "Pre-fader", new BMessage (pre));
			row.pre->SetToolTip ("Taken before the track's fader, which then doesn't change it");
			row.level = new TouchSlider ("level", NULL, new BMessage (level), 0, 1000, B_HORIZONTAL, B_TRIANGLE_THUMB);
			row.level->SetModificationMessage (new BMessage (level));
			row.level->SetLimitLabels ("-inf", "+6 dB");
			row.level->SetExplicitMinSize (BSize (220, B_SIZE_UNSET));
			row.db = new BStringView ("db", "-inf dB");
			row.db->SetExplicitMinSize (BSize (be_plain_font->StringWidth ("-000.0 dB"), B_SIZE_UNSET));
			row.changed = 0;
			grid->AddView (row.on, 0, i);
			grid->AddView (row.pre, 1, i);
			grid->AddView (row.level, 2, i);
			grid->AddView (row.db, 3, i);
			_row.push_back (row);
		}
		AddChild (_rows);
		for (Row& row : _row) {
			row.on->SetTarget (this);
			row.pre->SetTarget (this);
			row.level->SetTarget (this);
		}
	}

	RoutePtr         _route;
	RouteVector      _buses;
	std::string      _names;
	BView*           _rows;
	std::vector<Row> _row;
};

class SendsWindow : public BWindow, public SessionWindow
{
public:
	SendsWindow (RoutePtr r)
		: BWindow (BRect (0, 0, 400, 100), "Sends", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS | B_CLOSE_ON_ESCAPE)
		, route (r.get ())
	{
		SetPulseRate (200000);
		BLayoutBuilder::Group<> (this, B_VERTICAL, 0).Add (new SendsView (r));
		CenterOnScreen ();
	}

	void DispatchMessage (BMessage* msg, BHandler* handler) override
	{
		if (!EditorShortcut (msg)) {
			BWindow::DispatchMessage (msg, handler);
		}
	}

	Route* const route; // only compared
};

static void
ShowSends (RoutePtr r)
{
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		SendsWindow* w = dynamic_cast<SendsWindow*> (be_app->WindowAt (i));
		if (w && w->route == r.get () && w->Lock ()) {
			w->Activate ();
			w->Unlock ();
			return;
		}
	}
	(new SendsWindow (r))->Show ();
}

/* ---- the strip's block ------------------------------------------------------- */

class RoutingView : public BGroupView
{
public:
	RoutingView (RoutePtr route)
		: BGroupView (B_VERTICAL, 2)
		, _route (route)
	{
		SetFlags (Flags () | B_PULSE_NEEDED);
		_input  = Field ("input", "Input:", true);
		_output = Field ("output", "Output:", false);
		_sends  = new look::Button ("sends", "Sends…", new BMessage (kMsgShowSends));
		BLayoutBuilder::Grid<> grid (B_USE_SMALL_SPACING, 2);
		grid.Add (_input->CreateLabelLayoutItem (), 0, 0)
			.Add (_input->CreateMenuBarLayoutItem (), 1, 0)
			.Add (_output->CreateLabelLayoutItem (), 0, 1)
			.Add (_output->CreateMenuBarLayoutItem (), 1, 1);
		GroupLayout ()->AddItem (grid);
		AddChild (_sends);
		Pulse ();
	}

	void AttachedToWindow () override
	{
		BGroupView::AttachedToWindow ();
		_sends->SetTarget (this);
	}

	void Pulse () override
	{
		/* the engine won't let go of the input of a track that is recording */
		std::shared_ptr<Track> t    = std::dynamic_pointer_cast<Track> (_route);
		bool                   busy = t && t->rec_enable_control ()->get_value () > 0 && _route->session ().actively_recording ();
		Show (_input, _route->input (), true, !busy && !_route->is_master ());
		Show (_output, _route->output (), false, !busy);

		uint32  n = CountSends (_route);
		BString label ("Sends…");
		if (n > 0) {
			label.SetToFormat ("Sends (%" B_PRIu32 ")…", n);
		}
		if (label != _sends->Label ()) {
			_sends->SetLabel (label);
		}
		_sends->SetEnabled (!_route->is_singleton () && _route->n_outputs ().n_audio () > 0);
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what == kMsgShowSends) {
			ShowSends (_route);
		} else {
			BGroupView::MessageReceived (msg);
		}
	}

private:
	BMenuField* Field (const char* name, const char* label, bool input)
	{
		std::weak_ptr<Route> weak = _route;
		BPopUpMenu* menu = new FilledMenu<BPopUpMenu> (name, [weak, input] (BMenu* m) { FillConnections (m, weak, input); });
		menu->SetRadioMode (false);
		menu->SetLabelFromMarked (false);
		return new look::MenuField (name, label, menu);
	}

	static void Show (BMenuField* field, std::shared_ptr<IO> io, bool input, bool enabled)
	{
		BString label (Describe (Connected (io), input).c_str ());
		be_plain_font->TruncateString (&label, B_TRUNCATE_END, 90); // a long bus name would widen the strip
		if (label != field->MenuItem ()->Label ()) {
			field->MenuItem ()->SetLabel (label.String ());
		}
		if (enabled != field->IsEnabled ()) {
			field->SetEnabled (enabled);
		}
	}

	RoutePtr    _route;
	BMenuField* _input;
	BMenuField* _output;
	BButton*    _sends;
};

BView*
NewRoutingView (std::shared_ptr<Route> r)
{
	return new RoutingView (r);
}

/* ---- rename, remove, add ------------------------------------------------------ */

static BGroupLayout*
Buttons (BWindow* window, const char* label, uint32 what)
{
	BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
	BButton* ok     = new BButton ("ok", label, new BMessage (what));
	window->SetDefaultButton (ok);
	return BLayoutBuilder::Group<> (B_HORIZONTAL).AddGlue ().Add (cancel).Add (ok);
}

class RenameWindow : public BWindow, public SessionWindow
{
public:
	RenameWindow (std::shared_ptr<Stripable> r, const char* title)
		: BWindow (BRect (0, 0, 320, 80), title, B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _route (r)
	{
		_name = new BTextControl ("name", "Name:", r->name ().c_str (), NULL);
		_name->SetExplicitMinSize (BSize (260, B_SIZE_UNSET));
		/* the engine replaces these (they can't be in file names) */
		for (const char* c = "<>:\"/\\|?*"; *c; ++c) {
			_name->TextView ()->DisallowChar (*c);
		}
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_name)
			.Add (Buttons (this, "Rename", kMsgRename));
		_name->MakeFocus (true);
		_name->TextView ()->SelectAll ();
		CenterOnScreen ();
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgRename) {
			BWindow::MessageReceived (msg);
			return;
		}
		std::string name = _name->Text ();
		if (name.find_first_not_of (" .") == std::string::npos) {
			_name->MakeFocus (true);
			return;
		}
		/* a name that's taken gets a number from the engine */
		std::weak_ptr<Stripable> weak = _route;
		RunInApp ([weak, name] {
			std::shared_ptr<Stripable> r = weak.lock ();
			if (r) {
				r->set_name (name);
				r->session ().set_dirty ();
			}
		});
		Quit ();
	}

private:
	std::weak_ptr<Stripable> _route;
	BTextControl*            _name;
};

void
AskForName (std::shared_ptr<Stripable> r, const char* title)
{
	(new RenameWindow (r, title))->Show ();
}

/* Removed tracks and buses that the engine isn't done with yet: destroying them right
 * away crashes the audio thread, which reports new and dropped connections to them at the
 * end of its cycles. Only used on the app thread. */
struct RemovedRoute {
	RoutePtr    route;
	samplecnt_t since; // in processed samples, when it was last disconnected
	bool        again; // disconnected a second time
};
static std::vector<RemovedRoute> removed;

static void
LetGoOfRemoved ()
{
	AudioEngine* engine = AudioEngine::instance ();
	for (auto i = removed.begin (); i != removed.end ();) {
		samplecnt_t gone = engine->processed_samples () - i->since;
		if (engine->running () && gone >= 0 && gone < 3 * (samplecnt_t)engine->samples_per_cycle ()) {
			++i; // it can still be reporting connections, or have some queued to report
		} else if (!i->again) {
			/* the auto-connect thread may have connected a new track after the removal */
			i->route->input ()->disconnect ();
			i->route->output ()->disconnect ();
			i->since = engine->processed_samples ();
			i->again = true;
			++i;
		} else if (i->route.use_count () > 1) {
			++i; // the windows let go of it at their next pulse
		} else {
			i = removed.erase (i);
		}
	}
	if (App::Get ()->Session ()) {
		App::Get ()->Session ()->auto_connect_thread_wakeup (); // it deletes the ports
	}
}

class Remover : public BHandler
{
public:
	Remover () : BHandler ("remover") { be_app->AddHandler (this); }

	void Start ()
	{
		BMessage step (kMsgRemove);
		BMessageRunner::StartSending (BMessenger (this), &step, 50000, 1);
	}

	void MessageReceived (BMessage*) override
	{
		LetGoOfRemoved ();
		if (!removed.empty ()) {
			Start ();
		}
	}
};

void
RemoveRoute (ARDOUR::Session& session, std::weak_ptr<Route> weak)
{
	static Remover* remover = new Remover;
	RoutePtr        route   = weak.lock ();

	/* a bus being processed asks its sends for their track, which the removal clears */
	std::vector<std::shared_ptr<Processor>> sends;
	route->foreach_processor ([&sends] (std::weak_ptr<Processor> p) {
		if (std::shared_ptr<InternalSend> send = std::dynamic_pointer_cast<InternalSend> (p.lock ())) {
			sends.push_back (send);
		}
	});
	for (auto& send : sends) {
		route->remove_processor (send);
	}
	sends.clear ();
	session.remove_route (route);

	/* a new track may take its name now, and needs ports of that name. Then the audio thread
	 * mustn't tell it about its connections any more; renaming connects that again. */
	const std::string name = "removed " + route->id ().to_s ();
	for (auto const& io : { route->input (), route->output () }) {
		io->set_name (name);
		io->drop_connections ();
	}
	if (removed.empty ()) {
		remover->Start ();
	}
	removed.push_back ({ route, AudioEngine::instance ()->processed_samples (), false });
}

void
CloseSessionWindows ()
{
	for (int32 i = be_app->CountWindows () - 1; i >= 0; --i) {
		BWindow* w = be_app->WindowAt (i);
		if (dynamic_cast<SessionWindow*> (w) && w->Lock ()) {
			w->Quit ();
		}
	}
}

void
CloseRoutingWindows ()
{
	CloseSessionWindows ();
	/* removed tracks can't outlive the session. At most 2 s, in case something else holds one */
	for (int i = 0; !removed.empty () && i < 400; ++i) {
		LetGoOfRemoved ();
		snooze (5000);
	}
	removed.clear ();
	LetGoOfVcas ();
}

class RemoveAlert : public BAlert, public SessionWindow
{
public:
	RemoveAlert (RoutePtr r)
		: BAlert ("Remove", Text (r).c_str (), "Cancel", "Remove", NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT)
		, _invoker (r)
	{
		SetShortcut (0, B_ESCAPE);
		SetDefaultButton (ButtonAt (0));
	}

	void Ask () { Go (&_invoker); }

private:
	static std::string Text (RoutePtr r)
	{
		return std::string ("Remove the ") + (r->is_track () ? "track" : "bus") + " \"" + r->name () + "\"? "
		       + (r->is_track () ? "Its regions, settings and sends go with it; recorded files stay in the session's folder."
		                         : "Its settings and every send to it go with it.")
		       + " This can't be undone.";
	}

	/* called on the alert's thread */
	class Invoker : public BInvoker
	{
	public:
		Invoker (RoutePtr r) : BInvoker (new BMessage (kMsgRemove), NULL), _route (r) {}
		status_t Invoke (BMessage*) override
		{
			if (Message ()->GetInt32 ("which", 0) == 1) {
				std::weak_ptr<Route> weak = _route;
				RunInApp ([weak] {
					ARDOUR::Session* session = App::Get ()->Session ();
					if (session && !weak.expired () && !session->actively_recording ()) {
						RemoveRoute (*session, weak);
					}
				});
			}
			return B_OK;
		}

	private:
		std::weak_ptr<Route> _route;
	};

	Invoker _invoker;
};

class AddBusWindow : public BWindow, public SessionWindow
{
public:
	AddBusWindow (ARDOUR::Session* session)
		: BWindow (BRect (0, 0, 320, 110), "Add bus", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _session (session)
	{
		_name = new BTextControl ("name", "Name:", "Bus", NULL);
		BPopUpMenu* menu = new BPopUpMenu ("channels");
		menu->AddItem (new BMenuItem ("Mono", NULL));
		menu->AddItem (new BMenuItem ("Stereo", NULL));
		menu->ItemAt (1)->SetMarked (true);
		_channels = new BMenuField ("channels", "Input:", menu);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.AddGrid ()
				.AddTextControl (_name, 0, 0)
				.AddMenuField (_channels, 0, 1)
			.End ()
			.Add (Buttons (this, "Add", kMsgAddBus));
		_name->MakeFocus (true);
		_name->TextView ()->SelectAll ();
		CenterOnScreen ();
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgAddBus) {
			BWindow::MessageReceived (msg);
			return;
		}
		ARDOUR::Session* session  = _session;
		std::string      name     = _name->Text ();
		int              channels = _channels->Menu ()->FindMarkedIndex () == 0 ? 1 : 2;
		RunInApp ([session, name, channels] {
			if (App::Get ()->Session () == session) {
				for (auto const& r : session->new_audio_route (channels, 2, std::shared_ptr<RouteGroup> (), 1, name,
				                                               PresentationInfo::AudioBus, PresentationInfo::max_order)) {
					r->set_strict_io (Config->get_strict_io ());
				}
			}
		});
		Quit ();
	}

private:
	ARDOUR::Session* _session;
	BTextControl*    _name;
	BMenuField*      _channels;
};

/* adds the item that renames (or removes) r, disabled while the engine would refuse */
static void
AddRouteItem (BMenu* menu, const char* label, RoutePtr r, bool rename)
{
	std::weak_ptr<Route> weak = r;
	CallItem*            item = new CallItem (label, [weak, rename] {
		RoutePtr r = weak.lock ();
		if (r && rename) {
			AskForName (r, r->is_track () ? "Rename track" : "Rename bus");
		} else if (r) {
			(new RemoveAlert (r))->Ask ();
		}
	});
	std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r);
	item->SetEnabled (rename ? !t || t->rec_enable_control ()->get_value () == 0 : !r->session ().actively_recording ());
	menu->AddItem (item);
}

typedef std::vector<std::weak_ptr<Route> > RouteOrder;

/* gives the routes the places that they have now, in this order */
static void
SetOrder (RouteOrder const& order)
{
	std::vector<RoutePtr>                  routes;
	std::vector<PresentationInfo::order_t> places;
	for (auto const& weak : order) {
		if (RoutePtr r = weak.lock ()) {
			routes.push_back (r);
			places.push_back (r->presentation_info ().order ());
		}
	}
	std::sort (places.begin (), places.end ());
	PresentationInfo::ChangeSuspender one_signal;
	for (size_t i = 0; i < routes.size (); ++i) {
		if (i > 0 && places[i] <= places[i - 1]) {
			places[i] = places[i - 1] + 1;
		}
		routes[i]->set_presentation_order (places[i]);
	}
	if (!routes.empty ()) {
		routes[0]->session ().set_dirty ();
	}
}

void
MoveRoute (ARDOUR::Session* session, RoutePtr r, RoutePtr before)
{
	RouteVector was = SortedRoutes (session, false);
	RouteVector now = was;
	auto        it  = std::find (now.begin (), now.end (), r);
	if (r == before || it == now.end ()) {
		return;
	}
	now.erase (it);
	now.insert (std::find (now.begin (), now.end (), before), r);
	if (now == was) {
		return;
	}
	const RouteOrder old_order (was.begin (), was.end ()), new_order (now.begin (), now.end ());
	SetOrder (new_order);
	AddStep ({ r }, "move track", [old_order] { SetOrder (old_order); }, [new_order] { SetOrder (new_order); });
}

void
DuplicateRoute (RoutePtr r)
{
	ARDOUR::Session&         session = r->session ();
	std::unique_ptr<XMLNode> state (&r->get_state ());
	RouteList                made = session.new_route_from_template (1, r->presentation_info ().order () + 1, *state, std::string (), CopyPlaylist);
	if (made.empty ()) {
		(new BAlert ("Duplicate", "The track could not be duplicated.", "OK", NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT))->Go (NULL);
		return;
	}
	bool missing = false;
	for (auto const& route : made) {
		std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (route);
		if (!t) {
			continue;
		}
		t->rec_enable_control ()->set_value (0, PBD::Controllable::NoGroup); // not two recordings of one input
		if (t->data_type () != DataType::MIDI || !t->playlist ()) {
			continue;
		}
		/* notes of their own, or an edit in one track would change the other */
		RegionList regions (*t->playlist ()->region_list ());
		regions.sort ([] (std::shared_ptr<Region> const& a, std::shared_ptr<Region> const& b) { return a->layer () < b->layer (); });
		for (auto const& reg : regions) {
			std::shared_ptr<Region> copy = CopyOf (reg);
			if (copy) {
				t->playlist ()->add_region (copy, reg->position ());
			} else {
				missing = true;
			}
			t->playlist ()->remove_region (reg);
		}
	}
	session.set_dirty ();
	if (missing) {
		Warn ("Some of the track's MIDI regions could not be copied. The disk may be full.");
	}
}

static void
AddDuplicateItem (BMenu* menu, const char* label, RoutePtr r)
{
	std::weak_ptr<Route> weak = r;
	CallItem*            item = new CallItem (label, [weak] {
		RunInApp ([weak] {
			if (RoutePtr r = weak.lock ()) {
				DuplicateRoute (r);
			}
		});
	});
	item->SetEnabled (!r->session ().actively_recording ());
	menu->AddItem (item);
}

void
RouteMenu (BView* view, BPoint where, std::shared_ptr<Route> r)
{
	uint32 buttons = 0;
	if (view->Window ()->CurrentMessage ()) {
		view->Window ()->CurrentMessage ()->FindInt32 ("buttons", (int32*)&buttons);
	}
	if (!(buttons & B_SECONDARY_MOUSE_BUTTON) || r->is_singleton ()) {
		return;
	}
	BPopUpMenu* menu = new BPopUpMenu ("route", false, false);
	AddRouteItem (menu, "Rename…", r, true);
	AddDuplicateItem (menu, "Duplicate", r);
	AddRouteItem (menu, "Remove", r, false);
	if (std::shared_ptr<Track> t = std::dynamic_pointer_cast<Track> (r)) {
		menu->AddSeparatorItem ();
		menu->AddItem (NewTakesMenu ("Takes", t));
	}
	menu->SetAsyncAutoDestruct (true);
	menu->Go (view->ConvertToScreen (where), true, true, true);
}

void
AddRoutingItems (BMenu* track, ARDOUR::Session* session)
{
	track->AddItem (new CallItem ("Add bus…", [session] { (new AddBusWindow (session))->Show (); }));
	track->AddItem (new CallItem ("Add VCA fader", AddVca));
	track->AddItem (new CallItem ("Groups…", [] { ShowGroups (); }));
	track->AddSeparatorItem ();
	for (bool rename : { true, false }) {
		track->AddItem (new FilledMenu<BMenu> (rename ? "Rename" : "Remove", [session, rename] (BMenu* menu) {
			for (auto const& r : SortedRoutes (session, false)) {
				AddRouteItem (menu, (r->name () + (rename ? "…" : "")).c_str (), r, rename);
			}
		}));
	}
	track->AddItem (new FilledMenu<BMenu> ("Duplicate", [session] (BMenu* menu) {
		for (auto const& r : SortedRoutes (session, false)) {
			AddDuplicateItem (menu, r->name ().c_str (), r);
		}
	}));
	AddTakesItem (track, session);
}

class RouteName : public BStringView
{
public:
	RouteName (RoutePtr r) : BStringView ("name", r->name ().c_str (), B_WILL_DRAW | B_PULSE_NEEDED), _route (r) {}

	void Pulse () override
	{
		if (_route->name () != Text ()) {
			SetText (_route->name ().c_str ());
		}
	}

	void MouseDown (BPoint where) override
	{
		if (Window ()->CurrentMessage ()->GetInt32 ("buttons", 0) & B_SECONDARY_MOUSE_BUTTON) {
			RouteMenu (this, where, _route);
		} else if (Parent ()) {
			Parent ()->MouseDown (ConvertToParent (where)); // which can be dragged by its name
		}
	}

private:
	RoutePtr _route;
};

BStringView*
NewRouteName (std::shared_ptr<Route> r)
{
	RouteName* name = new RouteName (r);
	name->SetTruncation (B_TRUNCATE_END);
	name->SetExplicitMinSize (BSize (60, B_SIZE_UNSET));
	return name;
}

/* ---- pan ------------------------------------------------------------------------ */

void
PanRoute (std::shared_ptr<Route> r, double azimuth)
{
	std::shared_ptr<AutomationControl> pan   = r->pan_azimuth_control ();
	std::shared_ptr<AutomationControl> width = r->pan_width_control ();
	if (!pan || !pan->writable ()) {
		return; // or it follows its automation
	}
	if (!width || pan->automation_state () != Off) {
		/* one channel, or automated: then the panner itself narrows what doesn't fit */
		pan->set_value (azimuth, PBD::Controllable::NoGroup);
		return;
	}
	/* A stereo signal at full width has no room to move, and the engine refuses it:
	 * narrow it towards the edges and widen it again towards the centre. A width that
	 * leaves room (set in Ardour) stays. */
	auto   room = [] (double p) { return 2 * std::min (p, 1 - p); };
	double w    = width->get_value ();
	bool   full = fabs (w) >= room (pan->get_value ()) - 0.001;
	double to   = full ? room (azimuth) : std::min (fabs (w), room (azimuth));
	width->set_value (copysign (std::min ({ fabs (w), to, room (pan->get_value ()) }), w), PBD::Controllable::NoGroup);
	pan->set_value (azimuth, PBD::Controllable::NoGroup);
	width->set_value (copysign (to, w), PBD::Controllable::NoGroup);
}
