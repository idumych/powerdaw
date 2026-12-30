/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: track groups (the engine's
 * RouteGroup). GPL-2.0-or-later, like the rest of Ardour.
 */
#include "groups.h"
#include "app.h"
#include "routing.h"
#include "scrolled_view.h"
#include "undo.h"
#include "vca.h"
#include "windows.h"

#include <Button.h>
#include <CheckBox.h>
#include <GridView.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <ListView.h>
#include <MenuField.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <StringView.h>
#include <TextControl.h>

#include <algorithm>
#include <atomic>
#include <mutex>

#include "pbd/strsplit.h"

#include "ardour/route.h"
#include "ardour/route_group.h"
#include "ardour/session.h"

using namespace ARDOUR;

typedef std::shared_ptr<Route>      RoutePtr;
typedef std::shared_ptr<RouteGroup> GroupPtr;

enum {
	kMsgSelect = 'Gsel',
	kMsgAdd    = 'Gadd',
	kMsgRemove = 'Grem',
	kMsgName   = 'Gnam',
	kMsgColor  = 'Gcol', // "rgba"
	kMsgOption = 'Gopt', // "property"
	kMsgMember = 'Gmem', // "id"
};

/* red, green, blue and 255, as the engine keeps them */
static const struct {
	uint32      rgba;
	const char* name;
} kColors[] = { { 0xd9443aff, "Red" }, { 0xe8892bff, "Orange" }, { 0xe3c52fff, "Yellow" }, { 0x58a84bff, "Green" },
                { 0x35a7a0ff, "Teal" }, { 0x3f7fd0ff, "Blue" }, { 0x9159c4ff, "Purple" }, { 0x808080ff, "Grey" } };

static const struct {
	const char* property;
	const char* label;
	const char* help;
} kOptions[] = {
	{ "active", "On", "Off: the tracks stay in the group, but share nothing" },
	{ "gain", "Faders", "Moving one track's fader moves the others by as much" },
	{ "mute", "Mute", NULL },
	{ "solo", "Solo", NULL },
	{ "recenable", "Record", "The Record buttons of the tracks" },
};

static rgb_color
ToColor (uint32 rgba)
{
	return make_color (rgba >> 24, rgba >> 16, rgba >> 8);
}

/* ---- what the windows show --------------------------------------------------- */

namespace {
struct Group {
	PBD::ID              id;
	std::string          name;
	uint32               rgba;
	std::vector<bool>    options; // as in kOptions
	std::vector<PBD::ID> members;

	bool Has (PBD::ID const& route) const { return std::find (members.begin (), members.end (), route) != members.end (); }
	bool operator== (Group const& o) const
	{
		return id == o.id && name == o.name && rgba == o.rgba && options == o.options && members == o.members;
	}
};
}

/* The engine's list of groups isn't locked: the app thread, which changes it, copies it here. */
static std::mutex         lock;
static std::vector<Group> known;

static void
Refresh ()
{
	std::vector<Group> now;
	if (Session* session = App::Get ()->Session ()) {
		for (GroupPtr const& g : session->route_groups ()) {
			Group out = { g->id (), g->name (), g->rgba (), { g->is_active (), g->is_gain (), g->is_mute (), g->is_solo (), g->is_recenable () }, {} };
			for (RoutePtr const& r : *g->route_list ()) {
				out.members.push_back (r->id ());
			}
			now.push_back (out);
		}
	}
	std::lock_guard<std::mutex> lm (lock);
	known.swap (now);
}

/* as they were a moment ago */
static std::vector<Group>
Groups ()
{
	/* every strip asks, several times a second: one answer does for all */
	static std::atomic<bigtime_t> asked (0);
	bigtime_t                     last = asked, now = system_time ();
	if (now - last > 100000 && asked.compare_exchange_strong (last, now)) {
		RunInApp (Refresh);
	}
	std::lock_guard<std::mutex> lm (lock);
	return known;
}

/* ---- changing them ------------------------------------------------------------ */

/* Every group as the engine saves it. One edit changes a copy of that, and undo sets the
 * old one again: a group that lost its last track, which the engine then deletes, comes
 * back too. */
typedef std::vector<XMLNode> State;

static State
Current (Session* session)
{
	State out;
	for (GroupPtr const& g : session->route_groups ()) {
		std::unique_ptr<XMLNode> node (&g->get_state ());
		out.push_back (*node);
	}
	return out;
}

static std::vector<PBD::ID>
Members (XMLNode const& node)
{
	std::vector<PBD::ID>     out;
	std::vector<std::string> ids;
	std::string              routes;
	node.get_property ("routes", routes);
	split (routes, ids, ' ');
	for (std::string const& id : ids) {
		if (!id.empty ()) {
			out.push_back (PBD::ID (id));
		}
	}
	return out;
}

static void
SetMembers (XMLNode& node, std::vector<PBD::ID> const& members)
{
	std::string routes;
	for (PBD::ID const& id : members) {
		routes += id.to_s () + " ";
	}
	node.set_property ("routes", routes);
}

static PBD::ID
IdOf (XMLNode const& node)
{
	std::string id ("0");
	node.get_property ("id", id);
	return PBD::ID (id);
}

static void
Set (State const& state)
{
	Session* session = App::Get ()->Session ();
	auto     group   = [session] (PBD::ID const& id) {
		for (GroupPtr const& g : session->route_groups ()) {
			if (g->id () == id) {
				return g;
			}
		}
		return GroupPtr ();
	};
	/* first take out what goes: the engine deletes a group with its last track */
	for (GroupPtr const& g : std::list<GroupPtr> (session->route_groups ())) {
		auto                       node = std::find_if (state.begin (), state.end (), [&g] (XMLNode const& n) { return IdOf (n) == g->id (); });
		const std::vector<PBD::ID> stay = node != state.end () ? Members (*node) : std::vector<PBD::ID> ();
		for (RoutePtr const& r : RouteList (*g->route_list ())) {
			if (std::find (stay.begin (), stay.end (), r->id ()) == stay.end ()) {
				KeepVcas (r, [&] { g->remove (r); }); // a group that Ardour gave a VCA takes it from the track
			}
		}
	}
	RouteGroupList order;
	for (XMLNode const& node : state) {
		const PBD::ID id = IdOf (node);
		GroupPtr      g  = group (id);
		if (!g) {
			g = session->new_route_group (id.to_s ()); // a name that no other one has, or it returns that
			session->add_route_group (g);
		}
		g->set_state (node, PBD::Stateful::current_state_version);
		order.push_back (g);
	}
	session->reorder_route_groups (order); // and this removes those that had no tracks
	Refresh ();
}

/* on any thread: one step to undo */
static void
Change (std::string const& name, std::function<void (State&)> change)
{
	RunInApp ([name, change] {
		Session* session = App::Get ()->Session ();
		if (!session) {
			return;
		}
		const State before = Current (session);
		State       after  = before;
		change (after);
		if (after == before) {
			return;
		}
		Set (after);
		AddStep ({}, name, [before] { Set (before); }, [after] { Set (after); });
	});
}

template <typename T> static void
SetProperty (PBD::ID const& id, const char* property, T const& value)
{
	Change ("change group", [=] (State& state) {
		for (XMLNode& node : state) {
			if (IdOf (node) == id) {
				node.set_property (property, value);
			}
		}
	});
}

void
PutIn (PBD::ID const& route, PBD::ID const& group)
{
	Change (group == PBD::ID (0) ? "leave group" : "join group", [=] (State& state) {
		for (XMLNode& node : state) {
			std::vector<PBD::ID> members = Members (node);
			const bool           in      = std::find (members.begin (), members.end (), route) != members.end ();
			const bool           be_in   = IdOf (node) == group;
			if (in && !be_in) {
				members.erase (std::find (members.begin (), members.end (), route));
			} else if (be_in && !in) {
				members.push_back (route);
			} else {
				continue;
			}
			SetMembers (node, members);
		}
	});
}

void
AddGroup (PBD::ID const& route)
{
	Change ("add group", [route] (State& state) {
		Session*    session = App::Get ()->Session ();
		std::string name;
		for (int n = state.size () + 1; name.empty () || session->route_group_by_name (name); ++n) {
			name = "Group " + std::to_string (n);
		}
		GroupPtr                 g = session->new_route_group (name); // only for its state
		std::unique_ptr<XMLNode> node (&g->get_state ());
		node->set_property ("rgba", kColors[state.size () % B_COUNT_OF (kColors)].rgba);
		node->set_property ("monitoring", false); // nothing here shows that it would be shared
		if (route != PBD::ID (0)) {
			for (XMLNode& other : state) {
				std::vector<PBD::ID> members = Members (other);
				members.erase (std::remove (members.begin (), members.end (), route), members.end ());
				SetMembers (other, members);
			}
			SetMembers (*node, { route });
		}
		state.push_back (*node);
	});
}

/* ---- the window ----------------------------------------------------------------- */

namespace {
class ColorItem : public BMenuItem
{
public:
	ColorItem (const char* label, uint32 rgba) : BMenuItem (label, NULL), _color (ToColor (rgba))
	{
		BMessage* msg = new BMessage (kMsgColor);
		msg->AddUInt32 ("rgba", rgba);
		SetMessage (msg);
	}

	void GetContentSize (float* width, float* height) override
	{
		BMenuItem::GetContentSize (width, height);
		*width += *height + 4;
	}

	void DrawContent () override
	{
		const BPoint at = ContentLocation ();
		float        width, height;
		BMenuItem::GetContentSize (&width, &height);
		const rgb_color text = Menu ()->HighColor ();
		Menu ()->SetHighColor (_color);
		Menu ()->FillRect (BRect (at.x, at.y + 2, at.x + height - 4, at.y + height - 3));
		Menu ()->SetHighColor (text);
		Menu ()->MovePenTo (at.x + height + 4, at.y);
		BMenuItem::DrawContent ();
	}

private:
	rgb_color _color;
};

class GroupItem : public BStringItem
{
public:
	GroupItem (Group const& g) : BStringItem (g.name.c_str ()), id (g.id) {}
	const PBD::ID id;
};
}

class GroupsWindow : public BWindow, public SessionWindow
{
public:
	GroupsWindow ()
		: BWindow (BRect (0, 0, 480, 360), "Groups", B_TITLED_WINDOW, B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS | B_CLOSE_ON_ESCAPE)
	{
		_list = new BListView ("groups");
		_list->SetSelectionMessage (new BMessage (kMsgSelect));
		_list->SetExplicitMinSize (BSize (130, 160));
		_remove = new BButton ("remove", "Remove", new BMessage (kMsgRemove));
		_name   = new BTextControl ("name", "Name:", "", new BMessage (kMsgName));

		_colors = new BPopUpMenu ("color");
		for (auto const& c : kColors) {
			_colors->AddItem (new ColorItem (c.name, c.rgba));
		}
		_color = new BMenuField ("color", "Color:", _colors);

		BGroupView* shared = new BGroupView (B_VERTICAL, 0);
		for (auto const& o : kOptions) {
			BMessage* msg = new BMessage (kMsgOption);
			msg->AddString ("property", o.property);
			BCheckBox* box = new BCheckBox (o.property, o.label, msg);
			if (o.help) {
				box->SetToolTip (o.help);
			}
			if (&o == kOptions) {
				_options.push_back (box);
				continue; // has a place of its own
			}
			shared->AddChild (box);
			_options.push_back (box);
		}

		_tracks = new BGroupView (B_VERTICAL, 0);
		_tracks->GroupLayout ()->SetInsets (B_USE_SMALL_INSETS);
		_tracks->GroupLayout ()->AddItem (BSpaceLayoutItem::CreateGlue ());
		BScrollView* tracks = new BScrollView ("tracks", _scrolled = new ScrolledView (_tracks), 0, false, true);
		tracks->SetExplicitMinSize (BSize (170, 160));

		BLayoutBuilder::Group<> (this, B_HORIZONTAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.AddGroup (B_VERTICAL, B_USE_DEFAULT_SPACING, 1)
				.Add (new BScrollView ("list", _list, 0, false, true))
				.AddGroup (B_HORIZONTAL)
					.Add (new BButton ("add", "Add", new BMessage (kMsgAdd)))
					.Add (_remove)
				.End ()
			.End ()
			.AddGroup (B_VERTICAL, B_USE_DEFAULT_SPACING, 2)
				.AddGrid (B_USE_DEFAULT_SPACING, B_USE_SMALL_SPACING)
					.AddTextControl (_name, 0, 0)
					.AddMenuField (_color, 0, 1)
				.End ()
				.Add (_options[0])
				.AddGroup (B_HORIZONTAL)
					.AddGroup (B_VERTICAL, B_USE_SMALL_SPACING, 0)
						.Add (new BStringView ("shares", "Shared:"))
						.Add (shared)
						.AddGlue ()
					.End ()
					.AddGroup (B_VERTICAL, B_USE_SMALL_SPACING, 1)
						.Add (new BStringView ("members", "Tracks and buses:"))
						.Add (tracks)
					.End ()
				.End ()
			.End ();
		_colors->SetTargetForItems (this);
		SetPulseRate (200000);
		_tracks->SetFlags (_tracks->Flags () | B_PULSE_NEEDED); // or the window gets none
		Sync (true);
		CenterOnScreen ();
	}

	void DispatchMessage (BMessage* msg, BHandler* handler) override
	{
		if (msg->what == B_PULSE && handler == this) {
			Sync (false);
		}
		if (dynamic_cast<BTextView*> (CurrentFocus ()) || !EditorShortcut (msg)) {
			BWindow::DispatchMessage (msg, handler);
		}
	}

	void MessageReceived (BMessage* msg) override
	{
		const Group* g = Shown ();
		switch (msg->what) {
			case kMsgAdd:
				Rename (); // the button doesn't take the focus from a name just typed
				_select_new = true;
				AddGroup (PBD::ID (0));
				break;
			case kMsgSelect: {
				GroupItem* item = dynamic_cast<GroupItem*> (_list->ItemAt (_list->CurrentSelection ()));
				if (item) {
					_shown = item->id;
				}
				Sync (true);
				break;
			}
			case kMsgRemove:
				if (g) {
					const PBD::ID id = g->id;
					Change ("remove group", [id] (State& state) {
						state.erase (std::remove_if (state.begin (), state.end (), [id] (XMLNode const& n) { return IdOf (n) == id; }), state.end ());
					});
				}
				break;
			case kMsgName:
				Rename ();
				break;
			case kMsgColor:
				if (g) {
					SetProperty (g->id, "rgba", msg->GetUInt32 ("rgba", 0));
				}
				break;
			case kMsgOption:
				if (g) {
					SetProperty (g->id, msg->GetString ("property", ""), msg->GetInt32 ("be:value", 0) == B_CONTROL_ON);
				}
				break;
			case kMsgMember:
				if (g) {
					PutIn (PBD::ID (msg->GetString ("id", "0")), msg->GetInt32 ("be:value", 0) == B_CONTROL_ON ? g->id : PBD::ID (0));
				}
				break;
			default:
				BWindow::MessageReceived (msg);
				return;
		}
		_changed = system_time ();
	}

	/* shows the group this track is in */
	void Show (PBD::ID const& route)
	{
		_select_track = route;
	}
	using BWindow::Show;

private:
	const Group* Shown () const
	{
		for (Group const& g : _groups) {
			if (g.id == _shown) {
				return &g;
			}
		}
		return NULL;
	}

	/* the shown group, to what is in the field */
	void Rename ()
	{
		const Group* g = Shown ();
		if (g && _name->Text ()[0] && g->name != _name->Text ()) {
			SetProperty (g->id, "name", std::string (_name->Text ()));
		}
	}

	void Sync (bool now)
	{
		Session* session = App::Get ()->Session ();
		if (!session || (!now && system_time () - _changed < 300000)) {
			return; // let the engine apply the user's change first
		}
		std::vector<Group> groups = Groups ();
		const PBD::ID      before = _shown;
		if (_select_new && groups.size () > _groups.size ()) {
			_shown      = groups.back ().id;
			_select_new = false;
		}
		for (Group const& g : groups) {
			if (_select_track != PBD::ID (0) && g.Has (_select_track)) {
				_shown        = g.id;
				_select_track = PBD::ID (0);
			}
		}
		const bool list = groups.size () != _groups.size ()
		                  || !std::equal (groups.begin (), groups.end (), _groups.begin (), [] (Group const& a, Group const& b) { return a.id == b.id && a.name == b.name; });
		_groups = groups;
		if (!Shown () && !_groups.empty ()) {
			_shown = _groups.front ().id;
		}
		if (list) {
			_list->SetSelectionMessage (NULL);
			while (BListItem* item = _list->RemoveItem ((int32)0)) {
				delete item;
			}
			for (Group const& g : _groups) {
				_list->AddItem (new GroupItem (g));
			}
			_list->SetSelectionMessage (new BMessage (kMsgSelect));
		}
		for (int32 i = 0; i < (int32)_groups.size (); ++i) {
			if (_groups[i].id == _shown && _list->CurrentSelection () != i) {
				_list->Select (i);
			}
		}

		const Group* g = Shown ();
		_remove->SetEnabled (g != NULL);
		_name->SetEnabled (g != NULL);
		_color->SetEnabled (g != NULL);
		if (!_name->TextView ()->IsFocus () || now || !g || _shown != before) {
			const char* name = g ? g->name.c_str () : "";
			if (strcmp (name, _name->Text ()) != 0) {
				_name->SetText (name);
			}
		}
		const char* color = "None";
		for (size_t i = 0; i < B_COUNT_OF (kColors); ++i) {
			const bool on = g && g->rgba == kColors[i].rgba;
			_colors->ItemAt (i)->SetMarked (on);
			if (on) {
				color = kColors[i].name;
			} else if (g && g->rgba != 0 && !strcmp (color, "None")) {
				color = "Other"; // chosen in Ardour
			}
		}
		if (strcmp (color, _color->MenuItem ()->Label ()) != 0) {
			_color->MenuItem ()->SetLabel (color);
		}
		for (size_t i = 0; i < _options.size (); ++i) {
			_options[i]->SetEnabled (g && (i == 0 || g->options[0]));
			_options[i]->SetValue (g && g->options[i] ? B_CONTROL_ON : B_CONTROL_OFF);
		}

		RouteVector routes = SortedRoutes (session, false);
		std::string names;
		for (RoutePtr const& r : routes) {
			names += r->id ().to_s () + "/" + r->name () + "/";
			for (Group const& other : _groups) {
				names += other.id != _shown && other.Has (r->id ()) ? other.name : "";
			}
		}
		if (names != _names) {
			_names = names;
			for (BCheckBox* box : _members) {
				box->RemoveSelf ();
				delete box;
			}
			_members.clear ();
			for (RoutePtr const& r : routes) {
				std::string label = r->name ();
				for (Group const& other : _groups) {
					if (other.id != _shown && other.Has (r->id ())) {
						label += " (in " + other.name + ")";
					}
				}
				BMessage* msg = new BMessage (kMsgMember);
				msg->AddString ("id", r->id ().to_s ().c_str ());
				_members.push_back (new BCheckBox ("member", label.c_str (), msg));
				_tracks->GroupLayout ()->AddView (_members.size () - 1, _members.back ()); // before the glue
			}
			_scrolled->FrameResized (0, 0);
		}
		for (BCheckBox* box : _members) {
			box->SetEnabled (g != NULL);
			box->SetValue (g && g->Has (PBD::ID (box->Message ()->GetString ("id", "0"))) ? B_CONTROL_ON : B_CONTROL_OFF);
		}
	}

	std::vector<Group>      _groups;
	PBD::ID                 _shown        = PBD::ID (0);
	PBD::ID                 _select_track = PBD::ID (0);
	bool                    _select_new   = false;
	bigtime_t               _changed      = 0;
	std::string             _names;
	BListView*              _list;
	BButton*                _remove;
	BTextControl*           _name;
	BPopUpMenu*             _colors;
	BMenuField*             _color;
	std::vector<BCheckBox*> _options;
	std::vector<BCheckBox*> _members;
	BGroupView*             _tracks;
	ScrolledView*           _scrolled;
};

/* with the group of this track, unless that is 0 */
static void
OpenGroups (PBD::ID const& route)
{
	RunInApp ([route] {
		if (!App::Get ()->Session ()) {
			return;
		}
		Refresh ();
		for (int32 i = 0; i < be_app->CountWindows (); ++i) {
			GroupsWindow* w = dynamic_cast<GroupsWindow*> (be_app->WindowAt (i));
			if (w && w->Lock ()) {
				w->Show (route);
				w->Activate ();
				w->Unlock ();
				return;
			}
		}
		GroupsWindow* w = new GroupsWindow;
		w->Show (route);
		w->Show ();
	});
}

void
ShowGroups ()
{
	OpenGroups (PBD::ID (0));
}

/* ---- in the mixer strip ----------------------------------------------------------- */

class GroupsView : public BGroupView
{
public:
	GroupsView (RoutePtr route)
		: BGroupView (B_VERTICAL)
		, _route (route)
		, _color (0)
	{
		SetFlags (Flags () | B_PULSE_NEEDED | B_WILL_DRAW);
		std::weak_ptr<Route> weak = route;
		const PBD::ID        id   = route->id ();
		_group = Field ("Group:", [id] (BMenu* menu) { FillGroupMenu (menu, id); });
		_vca   = Field ("VCA:", [weak] (BMenu* menu) { FillVcaMenu (menu, weak); });
		BLayoutBuilder::Grid<> grid (B_USE_SMALL_SPACING, 2);
		BLayoutItem*           label = _group->CreateLabelLayoutItem ();
		label->SetExplicitMinSize (BSize (label->MinSize ().width + StringWidth ("Output:") - StringWidth ("Group:"), B_SIZE_UNSET)); // as above it
		grid.Add (label, 0, 0)
			.Add (_group->CreateMenuBarLayoutItem (), 1, 0)
			.Add (_vca->CreateLabelLayoutItem (), 0, 1)
			.Add (_vca->CreateMenuBarLayoutItem (), 1, 1);
		GroupLayout ()->AddItem (grid);
		GroupLayout ()->SetInsets (0, 5, 0, 0); // the group's colour
		_group->SetEnabled (!route->is_master ());
		Pulse ();
	}

	void Pulse () override
	{
		std::string name  = "None";
		uint32      color = 0;
		for (Group const& g : Groups ()) {
			if (g.Has (_route->id ())) {
				name  = g.options[0] ? g.name : "(" + g.name + ")";
				color = g.rgba;
			}
		}
		if (color != _color) {
			_color = color;
			Invalidate ();
		}
		Show (_group, name);
		Show (_vca, VcaLabel (_route));
	}

	void Draw (BRect) override
	{
		if (_color) {
			SetHighColor (ToColor (_color));
			FillRect (BRect (0, 0, Bounds ().right, 3));
		}
	}

private:
	static BMenuField* Field (const char* label, std::function<void (BMenu*)> fill)
	{
		BPopUpMenu* menu = new FilledMenu<BPopUpMenu> (label, fill);
		menu->SetRadioMode (false);
		menu->SetLabelFromMarked (false);
		return new BMenuField (label, label, menu);
	}

	static void Show (BMenuField* field, std::string const& name)
	{
		BString label (name.c_str ());
		be_plain_font->TruncateString (&label, B_TRUNCATE_END, 90); // a long name would widen the strip
		if (label != field->MenuItem ()->Label ()) {
			field->MenuItem ()->SetLabel (label);
		}
	}

	static void FillGroupMenu (BMenu* menu, PBD::ID const& route)
	{
		const std::vector<Group> groups = Groups ();
		bool                     in     = false;
		menu->AddSeparatorItem ();
		for (Group const& g : groups) {
			const PBD::ID id   = g.id;
			BMenuItem*    item = new CallItem (g.name.c_str (), [route, id] { PutIn (route, id); });
			item->SetMarked (g.Has (route));
			in |= g.Has (route);
			menu->AddItem (item);
		}
		if (!groups.empty ()) {
			menu->AddSeparatorItem ();
		}
		BMenuItem* none = new CallItem ("None", [route] { PutIn (route, PBD::ID (0)); });
		none->SetMarked (!in);
		menu->AddItem (none, 0);
		menu->AddItem (new CallItem ("New group…", [route] {
			AddGroup (route);
			OpenGroups (route);
		}));
		if (in) {
			menu->AddItem (new CallItem ("Edit group…", [route] { OpenGroups (route); }));
		}
	}

	RoutePtr    _route;
	uint32      _color;
	BMenuField* _group;
	BMenuField* _vca;
};

BView*
NewGroupsView (RoutePtr route)
{
	return new GroupsView (route);
}
