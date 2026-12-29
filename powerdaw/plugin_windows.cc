/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: choosing a plugin, and
 * the window with a plugin's parameters. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "automation.h"
#include "plugin_editor.h"
#include "plugins.h"
#include "scrolled_view.h"
#include "sidechain.h"
#include "undo.h"
#include "windows.h"

#include <Alert.h>
#include <Button.h>
#include <CheckBox.h>
#include <ColumnListView.h>
#include <ColumnTypes.h>
#include <Entry.h>
#include <FilePanel.h>
#include <GridLayout.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <MessageRunner.h>
#include <Path.h>
#include <PopUpMenu.h>
#include <Screen.h>
#include <ScrollBar.h>
#include <ScrollView.h>
#include <SeparatorView.h>
#include <Slider.h>
#include <StringView.h>
#include <TextControl.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>

#include "pbd/strsplit.h"

#include "ardour/automation_control.h"
#include "ardour/plugin.h"
#include "ardour/plugin_insert.h"
#include "ardour/plugin_manager.h"
#include "ardour/readonly_control.h"
#include "ardour/route.h"
#include "ardour/session.h"
#include "ardour/value_as_string.h"

using namespace ARDOUR;

enum {
	kMsgFilter       = 'Lflt',
	kMsgPicked       = 'Lpik',
	kMsgSelected     = 'Lsel',
	kMsgRescan       = 'Lres',
	kMsgRescanned    = 'Lrsd',
	kMsgPluginPulse  = 'Gpls',
	kMsgParameter    = 'Gpar', // "row", and "value" from a menu
	kMsgPluginBypass = 'Gbyp',
	kMsgAll          = 'Gall',
	kMsgChooseFile   = 'Gfil', // "row"
	kMsgFileChosen   = 'Gfch', // "row", "refs"
	kMsgProperty     = 'Gprp', // "key", "text": a file or text the plugin reports
	kMsgPresets      = 'Gpsl', // "uri", "label", "user" for each preset
	kMsgLoadPreset   = 'Gpld', // "uri"
	kMsgSavePreset   = 'Gpsv',
	kMsgDeletePreset = 'Gpdl',
	kMsgSaveNamed    = 'Gpsn', // "name"
	kMsgConfirmed    = 'Gpcf', // "name", "which"
};


/* open windows, only used on the app thread; a plugin's window is found by its insert */
static std::vector<BMessenger>                   other_windows;
static std::map<PluginInsert const*, BMessenger> plugin_windows;

/* ---- the engine's plugins --------------------------------------------------- */

/* The manager's own lists are replaced by a scan, under the windows' threads. */
static std::mutex                               known_lock;
static std::vector<PluginInfoPtr>               known;
static std::map<PluginInfo const*, std::string> known_tags;

void
ScanPlugins ()
{
	PluginManager&                           manager = PluginManager::instance ();
	std::vector<PluginInfoPtr>               out;
	std::map<PluginInfo const*, std::string> tags;
	manager.refresh (false);
	for (PluginInfoList const* list : { &manager.lv2_plugin_info (), &manager.vst3_plugin_info (), &manager.ladspa_plugin_info () }) {
		for (PluginInfoPtr const& p : *list) {
			PluginManager::PluginStatusType status = manager.get_status (p);
			if (p->is_internal () || status == PluginManager::Hidden || status == PluginManager::Concealed) {
				continue;
			}
			out.push_back (p);
			tags[p.get ()] = manager.get_tags_as_string (p);
		}
	}
	std::sort (out.begin (), out.end (), [] (PluginInfoPtr const& a, PluginInfoPtr const& b) {
		return strcasecmp (a->name.c_str (), b->name.c_str ()) < 0;
	});
	std::lock_guard<std::mutex> lock (known_lock);
	known.swap (out);
	known_tags.swap (tags);
}

std::vector<PluginInfoPtr>
KnownPlugins (bool instruments_only)
{
	std::lock_guard<std::mutex> lock (known_lock);
	std::vector<PluginInfoPtr>  out;
	std::copy_if (known.begin (), known.end (), std::back_inserter (out), [=] (PluginInfoPtr const& p) { return !instruments_only || p->is_instrument (); });
	return out;
}

std::string
PluginTags (PluginInfoPtr const& p)
{
	std::lock_guard<std::mutex> lock (known_lock);
	auto                        it = known_tags.find (p.get ());
	return it == known_tags.end () ? "" : it->second;
}

BPopUpMenu*
InstrumentMenu ()
{
	BPopUpMenu* menu = new BPopUpMenu ("instrument");
	menu->AddItem (new BMenuItem ("None", new BMessage ('inst')));
	menu->ItemAt (0)->SetMarked (true);
	for (PluginInfoPtr const& p : KnownPlugins (true)) {
		BMessage* m = new BMessage ('inst');
		m->AddString ("plugin", p->unique_id.c_str ());
		BMenuItem* item = new BMenuItem (p->name.c_str (), m);
		menu->AddItem (item);
		if (p->unique_id == kReasonableSynth) {
			item->SetMarked (true); // sounds without any setup
		}
	}
	return menu;
}

/* on the app thread */
static void
AddPlugin (std::weak_ptr<Route> wr, PluginInfoPtr info)
{
	std::shared_ptr<Route> route   = wr.lock ();
	Session*               session = App::Get ()->Session ();
	if (!route || !session) {
		return;
	}
	PluginPtr plugin = info->load (*session);
	if (!plugin) {
		Warn (("The plugin \"" + info->name + "\" could not be loaded.").c_str ());
		return;
	}
	std::shared_ptr<PluginInsert> insert (new PluginInsert (*session, *route, plugin));
	int rv = AddPluginStep (route, insert);
	if (rv == -1 && session->actively_recording ()) {
		Warn ("Plugins can't be added while recording.");
		return;
	}
	if (rv != 0) {
		Warn (("The plugin \"" + info->name + "\" can't be used here: its inputs and outputs don't fit \"" + route->name () + "\".").c_str ());
		return;
	}
	OpenPluginWindow (route, insert);
}

/* ---- Add plugin ----------------------------------------------------------- */

namespace {
class PluginRow : public BRow
{
public:
	PluginRow (PluginInfoPtr p) : info (p) {}
	PluginInfoPtr info;
};
}

/* LV2 classes are called "Filter Plugin", LADSPA plugins often have none */
static std::string
Category (PluginInfoPtr const& p)
{
	std::string c = p->category;
	if (c == "Plugin" || c == "Unknown") {
		return "Other";
	}
	const std::string suffix = " Plugin";
	if (c.size () > suffix.size () && c.compare (c.size () - suffix.size (), std::string::npos, suffix) == 0) {
		c.resize (c.size () - suffix.size ());
	}
	return c;
}

class AddPluginWindow : public BWindow
{
public:
	AddPluginWindow (BWindow* parent, std::shared_ptr<Route> route)
		: BWindow (BRect (0, 0, 560, 380), ("Add plugin to " + route->name ()).c_str (), B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS | B_CLOSE_ON_ESCAPE)
		, _route (route)
		, _plugins (KnownPlugins (false))
	{
		SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
		AddToSubset (parent);

		_search = new BTextControl ("search", "Search:", "", NULL);
		_search->SetModificationMessage (new BMessage (kMsgFilter));

		_list = new BColumnListView ("plugins", 0, B_FANCY_BORDER);
		_list->AddColumn (new BStringColumn ("Name", 230, 50, 600, B_TRUNCATE_END), 0);
		_list->AddColumn (new BStringColumn ("Maker", 130, 50, 400, B_TRUNCATE_END), 1);
		_list->AddColumn (new BStringColumn ("Category", 90, 50, 300, B_TRUNCATE_END), 2);
		_list->AddColumn (new BStringColumn ("Type", 60, 40, 100, B_TRUNCATE_END), 3);
		_list->SetSelectionMode (B_SINGLE_SELECTION_LIST);
		_list->SetSortColumn (_list->ColumnAt (0), false, true);
		_list->SetInvocationMessage (new BMessage (kMsgPicked));
		_list->SetSelectionMessage (new BMessage (kMsgSelected));
		_list->SetExplicitMinSize (BSize (420, 220));

		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		_add            = new BButton ("add", "Add", new BMessage (kMsgPicked));
		_rescan         = new BButton ("rescan", "Rescan", new BMessage (kMsgRescan));
		_rescan->SetToolTip ("Look for plugins installed since PowerDAW was started");
		_add->MakeDefault (true);

		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_search)
			.Add (_list)
			.AddGroup (B_HORIZONTAL)
				.Add (_rescan)
				.AddGlue ()
				.Add (cancel)
				.Add (_add)
			.End ();
		Filter ();
		_search->MakeFocus (true);
		CenterIn (parent->Frame ());
	}

	void MessageReceived (BMessage* msg) override
	{
		switch (msg->what) {
			case kMsgFilter:
				Filter ();
				break;
			case kMsgRescan: {
				_rescan->SetEnabled (false);
				BMessenger me (this);
				RunInApp ([me] {
					PluginManager::instance ().clear_vst3_blacklist (); // those that failed get another try
					ScanPlugins ();
					me.SendMessage (kMsgRescanned);
				});
				break;
			}
			case kMsgRescanned:
				_plugins = KnownPlugins (false);
				_rescan->SetEnabled (true);
				Filter ();
				break;
			case kMsgSelected:
				_add->SetEnabled (_list->CurrentSelection () != NULL);
				break;
			case kMsgPicked: {
				PluginRow* row = static_cast<PluginRow*> (_list->CurrentSelection ());
				if (row) {
					std::weak_ptr<Route> route = _route;
					PluginInfoPtr        info  = row->info;
					RunInApp ([=] { AddPlugin (route, info); });
					Quit ();
				}
				break;
			}
			default:
				BWindow::MessageReceived (msg);
		}
	}

private:
	/* plugins with every word of the search in their name, maker, category or tags */
	void Filter ()
	{
		std::vector<std::string> words;
		split (_search->Text (), words, ' ');
		_list->Clear ();
		for (auto const& p : _plugins) {
			BString type = PluginManager::plugin_type_name (p->type, false).c_str ();
			BString text;
			text << p->name.c_str () << " " << p->creator.c_str () << " " << Category (p).c_str () << " " << type << " "
			     << PluginTags (p).c_str ();
			bool match = true;
			for (auto const& w : words) {
				match &= text.IFindFirst (w.c_str ()) >= 0;
			}
			if (!match) {
				continue;
			}
			PluginRow* row = new PluginRow (p);
			row->SetField (new BStringField (p->name.c_str ()), 0);
			row->SetField (new BStringField (p->creator.c_str ()), 1);
			row->SetField (new BStringField (Category (p).c_str ()), 2);
			row->SetField (new BStringField (type), 3);
			_list->AddRow (row);
		}
		if (_list->CountRows () > 0) {
			_list->SetFocusRow ((int32)0, true); // Enter adds the first match
		}
		_add->SetEnabled (_list->CountRows () > 0);
	}

	std::weak_ptr<Route>       _route;
	std::vector<PluginInfoPtr> _plugins;
	BTextControl*              _search;
	BColumnListView*           _list;
	BButton*                   _add;
	BButton*                   _rescan;
};

/* ---- a plugin's parameters ------------------------------------------------- */

namespace {

const int32 kSliderSteps = 1000;

struct ParameterRow {
	ParameterRow () : slider (NULL), check (NULL), menu (NULL), text (NULL), value (NULL), key (0), output (-1), changed (0) {}

	/* where a value sits on the slider: whole steps for integers, else the engine's
	 * scale (logarithmic when the plugin says so) */
	int32 ToSlider (AutomationControl& c, double v) const
	{
		return Whole () ? lrint (v - desc.lower) : lrint (kSliderSteps * c.internal_to_interface (v));
	}
	double FromSlider (AutomationControl& c, int32 pos) const
	{
		return Whole () ? desc.lower + pos : c.interface_to_internal (pos / (double)kSliderSteps);
	}
	bool Whole () const { return desc.integer_step && !desc.logarithmic; }

	std::weak_ptr<AutomationControl> control;
	ParameterDescriptor              desc;
	TouchSlider*  slider;
	BCheckBox*    check;
	BMenuField*   menu;
	BTextControl* text;    // a text property
	BStringView*  value;   // the value as the plugin shows it, or a file's name
	uint32        key;     // of a file or text property
	int32         output;  // port that the plugin writes, or -1
	bigtime_t     changed; // by the user: leave the control alone until the engine has the value
};

} // namespace

static BMessage*
RowMessage (uint32 what, int32 row)
{
	BMessage* m = new BMessage (what);
	m->AddInt32 ("row", row);
	return m;
}

/* on the app thread: the preset list as a message */
static BMessage
PresetMessage (PluginPtr plugin)
{
	BMessage msg (kMsgPresets);
	for (Plugin::PresetRecord const& p : plugin->get_presets ()) {
		msg.AddString ("uri", p.uri.c_str ());
		msg.AddString ("label", p.label.c_str ());
		msg.AddBool ("user", p.user);
	}
	return msg;
}

/* "Save preset": asks for a name */
class PresetNameWindow : public BWindow
{
public:
	PresetNameWindow (BWindow* parent, const char* name)
		: BWindow (BRect (0, 0, 300, 90), "Save preset", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
		, _target (parent)
	{
		SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
		AddToSubset (parent);
		_name           = new BTextControl ("name", "Name:", name, NULL);
		BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
		BButton* save   = new BButton ("save", "Save", new BMessage (kMsgSaveNamed));
		save->MakeDefault (true);
		_name->SetExplicitMinSize (BSize (260, B_SIZE_UNSET));
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (_name)
			.AddGroup (B_HORIZONTAL)
				.AddGlue ()
				.Add (cancel)
				.Add (save)
			.End ();
		_name->MakeFocus (true);
		_name->TextView ()->SelectAll ();
		CenterIn (parent->Frame ());
	}

	void MessageReceived (BMessage* msg) override
	{
		if (msg->what != kMsgSaveNamed) {
			BWindow::MessageReceived (msg);
			return;
		}
		if (_name->Text ()[0]) {
			msg->RemoveName ("name");
			msg->AddString ("name", _name->Text ());
			_target.SendMessage (msg);
			Quit ();
		}
	}

private:
	BMessenger    _target;
	BTextControl* _name;
};

class PluginWindow : public BWindow
{
public:
	/* made on the app thread */
	PluginWindow (std::shared_ptr<Route> route, std::shared_ptr<PluginInsert> insert)
		: BWindow (BRect (100, 100, 500, 300), (route->name () + ": " + insert->plugin ()->name ()).c_str (), B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS)
		, _route (route)
		, _insert (insert)
		, _editor (PluginEditor::New (insert))
		, _all (NULL)
		, _runner (NULL)
		, _file_panel (NULL)
	{
		_preset_menu = new BPopUpMenu ("presets", true, false);
		_presets     = new BMenuField ("presets", "Preset:", _preset_menu);
		_presets->SetExplicitSize (BSize (210, B_SIZE_UNSET)); // or the buttons move with each name
		_save        = new BButton ("save_preset", "Save…", new BMessage (kMsgSavePreset));
		_delete      = new BButton ("delete_preset", "Delete", new BMessage (kMsgDeletePreset));
		_bypass      = new BCheckBox ("bypass", "Bypass", new BMessage (kMsgPluginBypass));

		BView* grid_view = new BView ("parameters", 0);
		grid_view->SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
		_grid = new BGridLayout (B_USE_DEFAULT_SPACING, B_USE_SMALL_SPACING);
		_grid->SetInsets (B_USE_WINDOW_INSETS);
		grid_view->SetLayout (_grid);
		AddParameters (insert);
		if (_rows.empty ()) {
			_grid->AddView (new BStringView ("none", "This plugin has no parameters."), 0, 0);
		}
		_grid->SetColumnWeight (1, 3);

		_scroll = new BScrollView ("scroll", new ScrolledView (grid_view), 0, false, true, B_NO_BORDER);
		BSize        want   = grid_view->PreferredSize ();
		float        room   = BScreen (this).Frame ().Height () * 0.7;

		BLayoutBuilder::Group<> (this, B_VERTICAL, 0)
			.AddGroup (B_HORIZONTAL)
				.SetInsets (B_USE_WINDOW_INSETS, B_USE_SMALL_INSETS, B_USE_WINDOW_INSETS, B_USE_SMALL_INSETS)
				.Add (_presets)
				.Add (_save)
				.Add (_delete)
				.AddGlue ()
				.Add (_bypass)
			.End ()
			.Add (new BSeparatorView (B_HORIZONTAL))
			.Add (_scroll);
		if (BView* side_chain = NewSideChainView (route, insert)) {
			BGroupView* row = new BGroupView (B_HORIZONTAL);
			row->GroupLayout ()->SetInsets (B_USE_WINDOW_INSETS, 0, B_USE_WINDOW_INSETS, B_USE_SMALL_INSETS);
			row->AddChild (side_chain);
			GetLayout ()->AddView (1, row); // under the presets
		}
		if (_editor) {
			BView* own = _editor->View ();
			if (!(own->Flags () & B_SUPPORTS_LAYOUT) && !own->GetLayout ()) {
				own->SetExplicitSize (own->Bounds ().Size ()); // it doesn't expect another
			}
			GetLayout ()->AddView (GetLayout ()->IndexOfView (_scroll), own);
			_all = new BCheckBox ("all", "Show all parameters", new BMessage (kMsgAll));
			BGroupView* row = new BGroupView (B_HORIZONTAL);
			row->GroupLayout ()->SetInsets (B_USE_WINDOW_INSETS, B_USE_SMALL_INSETS);
			row->AddChild (_all);
			GetLayout ()->AddView (GetLayout ()->IndexOfView (_scroll), row);
			_scroll->Hide ();
		}
		/* the scroll view asks for its least height only */
		_list_size = BSize (want.width + B_V_SCROLL_BAR_WIDTH, std::max (0.f, std::min (want.height, room) - kLeastHeight));
		FitSize ();

		BMessage presets = PresetMessage (insert->plugin ());
		SetPresets (&presets);
		Pulse ();

		/* files and texts have no control to read: the plugin reports them */
		BMessenger me (this);
		insert->plugin ()->PropertyChanged.connect (
			_connections, MISSING_INVALIDATOR,
			[me] (uint32_t key, Variant value) {
				if (value.type () == Variant::PATH || value.type () == Variant::STRING) {
					BMessage msg (kMsgProperty);
					msg.AddUInt32 ("key", key);
					msg.AddString ("text", value.type () == Variant::PATH ? value.get_path ().c_str () : value.get_string ().c_str ());
					me.SendMessage (&msg);
				}
			},
			App::Get ()->EventLoop ());
		insert->plugin ()->announce_property_values ();

		BMessage pulse (kMsgPluginPulse);
		_runner = new BMessageRunner (me, &pulse, _editor ? 33333 : 100000); // 30 or 10 Hz
	}

	~PluginWindow ()
	{
		_editor.reset (); // while its view is here
		delete _runner;
		delete _file_panel;
	}

	void DispatchMessage (BMessage* msg, BHandler* handler) override
	{
		/* Space, Home and the session window's shortcuts (Undo) work here too, except in a text field */
		if (dynamic_cast<BTextView*> (CurrentFocus ()) == NULL && _insert.lock () && App::Get ()->Session ()
		    && (TransportKey (App::Get ()->Session (), msg) || EditorShortcut (msg))) {
			return;
		}
		BWindow::DispatchMessage (msg, handler);
	}

	void MessageReceived (BMessage* msg) override
	{
		std::weak_ptr<PluginInsert> insert = _insert;
		BMessenger                  me (this);
		int32                       index = -1;
		msg->FindInt32 ("row", &index);
		ParameterRow* row = index >= 0 && index < (int32)_rows.size () ? &_rows[index] : NULL;

		switch (msg->what) {
			case kMsgPluginPulse:
				if (_editor) {
					_editor->Tick ();
				}
				Pulse ();
				break;

			case kMsgParameter:
				if (row) {
					SetParameter (*row, msg);
				}
				break;

			case kMsgEditorResized:
				FitSize ();
				break;

			case kMsgAll:
				if (_all->Value () == B_CONTROL_ON) {
					_scroll->Show ();
				} else {
					_scroll->Hide ();
				}
				FitSize ();
				break;

			case kMsgPluginBypass: {
				bool bypass = _bypass->Value () == B_CONTROL_ON;
				_bypass_changed = system_time ();
				RunInApp ([=] {
					std::shared_ptr<PluginInsert> pi = insert.lock ();
					if (pi) {
						BypassStep (pi, bypass);
					}
				});
				break;
			}

			case kMsgChooseFile:
				if (row) {
					if (!_file_panel) {
						_file_panel = new BFilePanel (B_OPEN_PANEL, &me, NULL, B_FILE_NODE, false);
						_file_panel->SetButtonLabel (B_DEFAULT_BUTTON, "Choose");
					}
					BMessage chosen (kMsgFileChosen);
					chosen.AddInt32 ("row", index);
					_file_panel->SetMessage (&chosen);
					_file_panel->Window ()->SetTitle ((std::string ("PowerDAW: ") + row->desc.label).c_str ());
					_file_panel->Show ();
				}
				break;

			case kMsgFileChosen: {
				entry_ref ref;
				if (row && msg->FindRef ("refs", &ref) == B_OK) {
					SetProperty (row->key, Variant (Variant::PATH, BPath (&ref).Path ()));
				}
				break;
			}

			case kMsgProperty: {
				uint32      key;
				const char* text;
				if (msg->FindUInt32 ("key", &key) != B_OK || msg->FindString ("text", &text) != B_OK) {
					break;
				}
				for (ParameterRow& r : _rows) {
					if (r.key != key) {
						continue;
					}
					if (r.text) {
						if (!r.text->TextView ()->IsFocus ()) {
							r.text->SetText (text);
						}
					} else if (r.value) {
						r.value->SetText (*text ? BPath (text).Leaf () : "(none)");
						r.value->SetToolTip (text);
					}
				}
				break;
			}

			case kMsgPresets:
				SetPresets (msg);
				break;

			case kMsgLoadPreset: {
				std::string uri = msg->GetString ("uri", "");
				RunInApp ([=] {
					std::shared_ptr<PluginInsert> pi = insert.lock ();
					if (pi && !LoadPresetStep (pi, uri)) {
						Warn ("The preset could not be loaded.");
					}
				});
				break;
			}

			case kMsgSavePreset:
				(new PresetNameWindow (this, _user_preset ? _preset.c_str () : ""))->Show ();
				break;

			case kMsgSaveNamed: {
				const char* name = msg->GetString ("name", "");
				for (int32 i = 0; i < _preset_menu->CountItems (); ++i) {
					BMenuItem* item = _preset_menu->ItemAt (i);
					if (item->Message () && strcmp (item->Label (), name) == 0) {
						if (!item->Message ()->GetBool ("user", false)) {
							Warn ("The plugin comes with a preset of that name. Choose another name.");
							return;
						}
						std::string text = std::string ("There is already a preset called \"") + name + "\". Replace it?";
						BAlert*     alert = new BAlert ("PowerDAW", text.c_str (), "Cancel", "Replace", NULL,
						                                B_WIDTH_AS_USUAL, B_WARNING_ALERT);
						alert->SetShortcut (0, B_ESCAPE);
						BMessage confirmed (kMsgConfirmed);
						confirmed.AddString ("name", name);
						alert->Go (new BInvoker (new BMessage (confirmed), this));
						return;
					}
				}
				SavePreset (name);
				break;
			}

			case kMsgConfirmed:
				if (msg->GetInt32 ("which", 0) == 1) {
					SavePreset (msg->GetString ("name", ""));
				}
				break;

			case kMsgDeletePreset: {
				std::string name = _preset;
				RunInApp ([=] {
					std::shared_ptr<PluginInsert> pi = insert.lock ();
					if (pi) {
						pi->plugin ()->remove_preset (name);
						BMessage presets = PresetMessage (pi->plugin ());
						me.SendMessage (&presets);
					}
				});
				break;
			}

			default:
				BWindow::MessageReceived (msg);
		}
	}

private:
	void FitSize ()
	{
		const BSize least = GetLayout ()->MinSize ();
		if (_scroll->IsHidden (_scroll)) {
			ResizeTo (std::max (least.width, 440.f), least.height);
		} else {
			ResizeTo (std::max (_list_size.width, std::max (least.width, 440.f)), least.height + _list_size.height);
		}
	}

	void AddParameters (std::shared_ptr<PluginInsert> insert)
	{
		PluginPtr plugin = insert->plugin ();
		for (uint32_t i = 0; i < plugin->parameter_count (); ++i) {
			const Evoral::Parameter param (PluginAutomation, 0, i);
			std::string             label = plugin->describe_parameter (param);
			/* the bypass port is the Bypass box */
			if (!plugin->parameter_is_control (i) || label == "latency" || label == "hidden"
			    || i == plugin->designated_bypass_port ()) {
				continue;
			}
			ParameterRow row;
			plugin->get_parameter_descriptor (i, row.desc);
			if (plugin->parameter_is_input (i)) {
				std::shared_ptr<AutomationControl> c = std::dynamic_pointer_cast<AutomationControl> (insert->control (param));
				if (!c || (c->flags () & PBD::Controllable::HiddenControl)) {
					continue;
				}
				row.control = std::shared_ptr<AutomationControl> (insert, c.get ()); // who holds it holds its plugin too
			} else {
				row.output = i;
			}
			AddRow (row, plugin->get_parameter_docs (i));
		}
		for (auto const& d : plugin->get_supported_properties ()) {
			if (d.second.label == "hidden") {
				continue;
			}
			ParameterRow row;
			row.desc = d.second;
			if (row.desc.datatype == Variant::PATH || row.desc.datatype == Variant::STRING) {
				row.key = row.desc.key;
			} else {
				std::shared_ptr<AutomationControl> c = std::dynamic_pointer_cast<AutomationControl> (
					insert->control (Evoral::Parameter (PluginPropertyAutomation, 0, row.desc.key)));
				if (!c) {
					continue;
				}
				row.control = std::shared_ptr<AutomationControl> (insert, c.get ());
			}
			AddRow (row, "");
		}
	}

	void AddRow (ParameterRow row, std::string const& help)
	{
		const int32                index = _rows.size ();
		ParameterDescriptor const& d     = row.desc;

		BStringView* label = new BStringView ("label", d.label.c_str ());
		if (!help.empty ()) {
			label->SetToolTip (help.c_str ());
		}
		_grid->AddView (label, 0, index);

		row.value = new BStringView ("value", "");
		row.value->SetExplicitMinSize (BSize (be_plain_font->StringWidth ("-00000.00 dBFS"), B_SIZE_UNSET));

		if (row.key && d.datatype == Variant::STRING) {
			row.text = new BTextControl ("text", NULL, "", RowMessage (kMsgParameter, index));
			_grid->AddView (row.text, 1, index, 2);
			delete row.value;
			row.value = NULL;
		} else if (row.key) {
			BButton* choose = new BButton ("choose", "Choose…", RowMessage (kMsgChooseFile, index));
			row.value->SetText ("(none)");
			row.value->SetTruncation (B_TRUNCATE_MIDDLE);
			row.value->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, B_SIZE_UNSET));
			_grid->AddView (row.value, 1, index);
			_grid->AddView (choose, 2, index);
		} else if (row.output >= 0) {
			_grid->AddView (row.value, 1, index, 2);
		} else if (UsesMenu (d)) {
			BPopUpMenu* menu = new BPopUpMenu ("values");
			/* the engine keeps the points by name: show them in the order of their values */
			std::vector<std::pair<float, std::string> > points;
			for (auto const& p : *d.scale_points) {
				points.push_back (std::make_pair (p.second, p.first));
			}
			std::stable_sort (points.begin (), points.end (), [] (auto const& a, auto const& b) { return a.first < b.first; });
			for (auto const& p : points) {
				BMessage* m = RowMessage (kMsgParameter, index);
				m->AddFloat ("value", p.first);
				menu->AddItem (new BMenuItem (p.second.c_str (), m));
			}
			row.menu = new BMenuField ("menu", NULL, menu);
			_grid->AddView (row.menu, 1, index, 2);
			delete row.value;
			row.value = NULL;
		} else if (d.toggled) {
			row.check = new BCheckBox ("check", "", RowMessage (kMsgParameter, index));
			_grid->AddView (row.check, 1, index);
			_grid->AddView (row.value, 2, index);
		} else {
			int32 steps = row.Whole () ? std::max<int32> (1, lrint (d.upper - d.lower)) : kSliderSteps;
			row.slider  = new TouchSlider ("slider", NULL, RowMessage (kMsgParameter, index), 0, steps, B_HORIZONTAL, B_BLOCK_THUMB);
			row.slider->SetModificationMessage (RowMessage (kMsgParameter, index));
			row.slider->SetControl (row.control);
			row.slider->SetKeyIncrementValue (row.Whole () ? 1 : kSliderSteps / 100);
			row.slider->SetExplicitMinSize (BSize (200, B_SIZE_UNSET));
			_grid->AddView (row.slider, 1, index);
			_grid->AddView (row.value, 2, index);
		}
		_rows.push_back (row);
	}

	/* a list of names: an enumeration, or an integer with a name for every value */
	static bool UsesMenu (ParameterDescriptor const& d)
	{
		return d.scale_points && !d.scale_points->empty ()
		       && (d.enumeration || (d.integer_step && lrint (d.upper - d.lower) + 1 == (long)d.scale_points->size ()));
	}

	void SetParameter (ParameterRow& row, BMessage* msg)
	{
		if (row.text) {
			SetProperty (row.key, Variant (Variant::STRING, row.text->Text ()));
			return;
		}
		std::shared_ptr<AutomationControl> c = row.control.lock ();
		if (!c) {
			return;
		}
		double value = 0;
		float  chosen;
		if (row.slider) {
			if (row.slider->Value () == row.ToSlider (*c, c->get_value ())) {
				return; // not moved: it only had a key, and its place is a rounded value
			}
			value = row.FromSlider (*c, row.slider->Value ());
		} else if (row.check) {
			value = row.check->Value () == B_CONTROL_ON ? row.desc.upper : row.desc.lower;
		} else if (msg->FindFloat ("value", &chosen) == B_OK) {
			value = chosen;
		}
		row.changed = system_time ();
		std::weak_ptr<AutomationControl> control = c;
		bool                             slider  = row.slider != NULL; // tells the engine itself when it's held
		RunInApp ([=] {
			std::shared_ptr<AutomationControl> c = control.lock ();
			if (c && !slider) {
				SetAutomated (c, value);
			} else if (c) {
				c->set_value (value, PBD::Controllable::NoGroup);
			}
		});
	}

	void SetProperty (uint32 key, Variant value)
	{
		std::weak_ptr<PluginInsert> insert = _insert;
		RunInApp ([=] {
			std::shared_ptr<PluginInsert> pi = insert.lock ();
			if (pi) {
				SetPropertyStep (pi, key, value);
			}
		});
	}

	void SavePreset (std::string const& name)
	{
		std::weak_ptr<PluginInsert> insert = _insert;
		BMessenger                  me (this);
		RunInApp ([=] {
			std::shared_ptr<PluginInsert> pi = insert.lock ();
			if (!pi) {
				return;
			}
			PluginPtr            plugin = pi->plugin ();
			Plugin::PresetRecord r      = plugin->save_preset (name);
			if (r.uri.empty ()) {
				Warn (("The preset \"" + name + "\" could not be saved.").c_str ());
				return;
			}
			plugin->Plugin::load_preset (r); // it is the current one now; the values are already set
			BMessage presets = PresetMessage (plugin);
			me.SendMessage (&presets);
		});
	}

	/* the plugin's own presets, then the user's */
	void SetPresets (BMessage* msg)
	{
		while (BMenuItem* i = _preset_menu->RemoveItem ((int32)0)) {
			delete i;
		}
		for (bool user : { false, true }) {
			bool first = true;
			for (int32 i = 0; i < 100000 && msg->HasString ("uri", i); ++i) {
				if (msg->GetBool ("user", i, false) != user) {
					continue;
				}
				if (first && _preset_menu->CountItems () > 0) {
					_preset_menu->AddSeparatorItem ();
				}
				first = false;
				BMessage* m = new BMessage (kMsgLoadPreset);
				m->AddString ("uri", msg->GetString ("uri", i, ""));
				m->AddBool ("user", user);
				_preset_menu->AddItem (new BMenuItem (msg->GetString ("label", i, ""), m));
			}
		}
		_preset_menu->SetTargetForItems (this);
		_presets->SetEnabled (_preset_menu->CountItems () > 0);
	}

	/* follow the engine: presets, automation, control surfaces, another window */
	void Pulse ()
	{
		std::shared_ptr<PluginInsert> insert = _insert.lock ();
		std::shared_ptr<Route>        route  = _route.lock ();
		if (!insert || !route || !route->processor_by_id (insert->id ())) {
			PostMessage (B_QUIT_REQUESTED); // removed from the track
			return;
		}
		const bigtime_t now = system_time ();

		for (ParameterRow& row : _rows) {
			std::string text;
			if (row.output >= 0) {
				std::shared_ptr<ReadOnlyControl> out = insert->control_output (row.output);
				if (!out) {
					continue;
				}
				text = value_as_string (out->desc (), out->get_parameter ());
			} else {
				std::shared_ptr<AutomationControl> c = row.control.lock ();
				if (!c) {
					continue;
				}
				double value = c->get_value ();
				text         = c->get_user_string ();
				if (now - row.changed > 500000) {
					if (row.slider && row.slider->Value () != row.ToSlider (*c, value)) {
						row.slider->SetValue (row.ToSlider (*c, value));
					}
					if (row.check && (row.check->Value () == B_CONTROL_ON) != (value > row.desc.lower)) {
						row.check->SetValue (value > row.desc.lower ? B_CONTROL_ON : B_CONTROL_OFF);
					}
					for (int32 i = 0; row.menu && i < row.menu->Menu ()->CountItems (); ++i) {
						BMenuItem* item = row.menu->Menu ()->ItemAt (i);
						bool       on   = item->Message ()->GetFloat ("value", 0) == (float)value;
						if (item->IsMarked () != on) {
							item->SetMarked (on);
						}
					}
					/* presets can set a value that has no name */
					if (row.menu && text != row.menu->Menu ()->Superitem ()->Label ()) {
						row.menu->Menu ()->Superitem ()->SetLabel (text.c_str ());
					}
				}
			}
			if (row.value && text != row.value->Text ()) {
				row.value->SetText (text.c_str ());
			}
		}

		if (now - _bypass_changed > 500000 && (_bypass->Value () == B_CONTROL_ON) == insert->enabled ()) {
			_bypass->SetValue (insert->enabled () ? B_CONTROL_OFF : B_CONTROL_ON);
		}

		Plugin::PresetRecord preset = insert->plugin ()->last_preset ();
		_preset      = preset.uri.empty () ? "" : preset.label;
		_user_preset = !preset.uri.empty () && preset.user;
		std::string shown = _preset.empty () ? "None" : _preset;
		if (!_preset.empty () && insert->plugin ()->parameter_changed_since_last_preset ()) {
			shown += " (changed)";
		}
		if (shown != _preset_menu->Superitem ()->Label ()) {
			_preset_menu->Superitem ()->SetLabel (shown.c_str ());
		}
		if (_delete->IsEnabled () != _user_preset) {
			_delete->SetEnabled (_user_preset);
		}
	}

	std::weak_ptr<Route>        _route;
	std::weak_ptr<PluginInsert> _insert;
	std::vector<ParameterRow>   _rows;
	PBD::ScopedConnectionList   _connections;
	BMessageRunner*             _runner;
	std::unique_ptr<PluginEditor> _editor; // its own controls, if they are native
	BScrollView*                _scroll;
	BSize                       _list_size; // that the parameters ask for
	BCheckBox*                  _all;       // shows them too
	BFilePanel*                 _file_panel;
	BGridLayout*                _grid;
	BPopUpMenu*                 _preset_menu;
	BMenuField*                 _presets;
	BButton*                    _save;
	BButton*                    _delete;
	BCheckBox*                  _bypass;
	bigtime_t                   _bypass_changed = 0;
	std::string                 _preset; // the last one loaded, "" for none
	bool                        _user_preset = false;
};

/* ---- opening and closing --------------------------------------------------- */

static void
CloseWindow (BMessenger const& m)
{
	BLooper* looper = NULL;
	if (m.LockTarget ()) {
		m.Target (&looper);
		static_cast<BWindow*> (looper)->Quit ();
	}
}

void
OpenAddPluginWindow (BWindow* parent, std::weak_ptr<Route> wr)
{
	std::shared_ptr<Route> route = wr.lock ();
	if (!route) {
		return;
	}
	AddPluginWindow* w = new AddPluginWindow (parent, route);
	BMessenger       m (w);
	w->Show ();
	RunInApp ([m] { other_windows.assign (1, m); }); // modal: one at a time
}

void
OpenPluginWindow (std::weak_ptr<Route> wr, std::weak_ptr<PluginInsert> wi)
{
	std::shared_ptr<Route>        route  = wr.lock ();
	std::shared_ptr<PluginInsert> insert = wi.lock ();
	if (!route || !insert) {
		return;
	}
	BMessenger& open = plugin_windows[insert.get ()];
	if (open.LockTarget ()) {
		BLooper* looper = NULL;
		open.Target (&looper);
		static_cast<BWindow*> (looper)->Activate ();
		looper->Unlock ();
		return;
	}
	PluginWindow* w = new PluginWindow (route, insert);
	open            = BMessenger (w);
	/* a step down and right for each window, so that they don't hide each other */
	float step = 24 * ((plugin_windows.size () - 1) % 8);
	w->CenterOnScreen ();
	w->MoveBy (step - 84, step - 84);
	w->MoveOnScreen ();
	w->Show ();
}

void
ClosePluginWindows ()
{
	for (auto const& m : other_windows) {
		CloseWindow (m);
	}
	for (auto const& w : plugin_windows) {
		CloseWindow (w.second);
	}
	other_windows.clear ();
	plugin_windows.clear ();
}
