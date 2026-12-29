/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: control surfaces, the engine's
 * Generic MIDI and Mackie Control drivers. GPL-2.0-or-later, like the rest of Ardour.
 *
 * The window never touches a driver: the app thread sends it the state as a message,
 * after each change and once a second, and it is only built anew if that differs.
 */
#include "surfaces.h"
#include "app.h"
#include "plugins.h"
#include "routing.h"
#include "windows.h"

#include <Box.h>
#include <Button.h>
#include <CheckBox.h>
#include <GridLayoutBuilder.h>
#include <GroupView.h>
#include <LayoutBuilder.h>
#include <MenuField.h>
#include <MessageRunner.h>
#include <PopUpMenu.h>
#include <StringView.h>

#include <algorithm>
#include <map>

#include "ardour/control_protocol_manager.h"
#include "ardour/session.h"
#include "control_protocol/basic_ui.h"
#include "control_protocol/control_protocol.h"
#include "control_protocol/native_settings.h"

using namespace ARDOUR;

enum {
	kMsgState  = 'Csta', // to the window: "surface" messages
	kMsgPulse  = 'Cpls',
	kMsgAdd    = 'Cadd', // "protocol", "maker", "device"
	kMsgRemove = 'Crem', // the same
	kMsgSet    = 'Cset', // the same, and "setting", "to" (else a check box's state)
};

static CPDeviceIdentifier
Device (BMessage const& msg)
{
	return CPDeviceIdentifier (msg.GetString ("protocol", ""), msg.GetString ("maker", ""), msg.GetString ("device", ""));
}

static BMessage*
DeviceMessage (uint32 what, CPDeviceIdentifier const& d)
{
	BMessage* msg = new BMessage (what);
	msg->AddString ("protocol", d.protocol_name.c_str ());
	msg->AddString ("maker", d.manufacturer.c_str ());
	msg->AddString ("device", d.device_name.c_str ());
	return msg;
}

/* ---- on the app thread ----------------------------------------------------------- */

static std::vector<ControlProtocol*>
ActiveSurfaces ()
{
	std::vector<ControlProtocol*> out;
	for (ControlProtocolInfo* info : ControlProtocolManager::instance ().control_protocol_infos ()) {
		for (CPDeviceIdentifier const& d : info->active_devices ()) {
			if (ControlProtocol* cp = info->get_instance (d)) {
				out.push_back (cp);
			}
		}
	}
	return out;
}

static NativeSettings*
SettingsOf (ControlProtocol* cp)
{
	return static_cast<NativeSettings*> (cp->get_gui ());
}

static void
SendState (BMessenger to)
{
	if (!App::Get ()->Session ()) {
		return;
	}
	BMessage state (kMsgState);
	for (ControlProtocol* cp : ActiveSurfaces ()) {
		BMessage surface (*std::unique_ptr<BMessage> (DeviceMessage (kMsgState, cp->device_identifier ())));
		for (NativeSetting const& s : *SettingsOf (cp)) {
			BMessage setting;
			setting.AddString ("label", s.label.c_str ());
			setting.AddString ("value", s.value.c_str ());
			for (std::string const& c : s.choices) {
				setting.AddString ("choice", c.c_str ());
			}
			surface.AddMessage ("setting", &setting);
		}
		state.AddMessage ("surface", &surface);
	}
	to.SendMessage (&state);
}

static void
SetSetting (CPDeviceIdentifier const& device, std::string const& label, std::string const& value)
{
	for (ControlProtocol* cp : ActiveSurfaces ()) {
		if (!(cp->device_identifier () == device)) {
			continue;
		}
		for (NativeSetting const& s : *SettingsOf (cp)) {
			if (s.label == label) {
				s.set (value);
				App::Get ()->Session ()->set_dirty ();
				return;
			}
		}
	}
}

/* ---- the window ------------------------------------------------------------------ */

class SurfacesWindow : public BWindow, public SessionWindow
{
public:
	SurfacesWindow (std::vector<CPDeviceIdentifier> const& known)
		: BWindow (BRect (0, 0, 420, 120), "Control surfaces", B_TITLED_WINDOW,
		           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
	{
		/* by maker, and those without one by driver */
		auto before = [] (std::string const& a, std::string const& b) { return strcasecmp (a.c_str (), b.c_str ()) < 0; };
		std::map<std::string, std::vector<CPDeviceIdentifier>, decltype (before)> makers (before);
		for (CPDeviceIdentifier const& d : known) {
			makers[d.manufacturer.empty () ? d.protocol_name : d.manufacturer].push_back (d);
		}
		BPopUpMenu* add = new BPopUpMenu ("Add", false, false);
		for (auto& m : makers) {
			std::sort (m.second.begin (), m.second.end (), [&] (CPDeviceIdentifier const& a, CPDeviceIdentifier const& b) { return before (a.device_name, b.device_name); });
			BMenu* models = new BMenu (m.first.c_str ());
			for (CPDeviceIdentifier const& d : m.second) {
				models->AddItem (new BMenuItem (d.device_name.c_str (), DeviceMessage (kMsgAdd, d)));
			}
			models->SetTargetForItems (this);
			add->AddItem (models);
		}
		_list = new BGroupView (B_VERTICAL);
		BLayoutBuilder::Group<> (this, B_VERTICAL)
			.SetInsets (B_USE_WINDOW_INSETS)
			.Add (new BMenuField ("add", NULL, add))
			.Add (_list)
			.AddGlue ();
		Show (BMessage (kMsgState));
		CenterOnScreen ();
		BMessage pulse (kMsgPulse);
		_runner = new BMessageRunner (BMessenger (this), &pulse, 1000000);
		PostMessage (kMsgPulse);
	}
	~SurfacesWindow () { delete _runner; }

	using BWindow::Show;

	void MessageReceived (BMessage* msg) override
	{
		BMessenger               me (this);
		const CPDeviceIdentifier device = Device (*msg);
		switch (msg->what) {
			case kMsgPulse:
				_old.Delete ();
				RunInApp ([me] { SendState (me); });
				break;
			case kMsgState:
				if (!msg->HasSameData (_state)) {
					Show (*msg);
				}
				break;
			case kMsgAdd:
				RunInApp ([me, device] {
					if (App::Get ()->Session () && ControlProtocolManager::instance ().user_activate (device) != 0) {
						Warn (("\"" + device.device_name + "\" could not be started.").c_str ());
					} else if (App::Get ()->Session ()) {
						App::Get ()->Session ()->set_dirty (); // the session keeps it
					}
					SendState (me);
				});
				break;
			case kMsgRemove:
				RunInApp ([me, device] {
					if (App::Get ()->Session ()) {
						ControlProtocolManager::instance ().user_deactivate (device);
						App::Get ()->Session ()->set_dirty ();
					}
					SendState (me);
				});
				break;
			case kMsgSet: {
				const std::string setting = msg->GetString ("setting", "");
				const std::string to      = msg->GetString ("to", msg->GetInt32 ("be:value", 0) == B_CONTROL_ON ? "1" : "0");
				RunInApp ([me, device, setting, to] {
					if (App::Get ()->Session ()) {
						SetSetting (device, setting, to);
					}
					SendState (me);
				});
				break;
			}
			default:
				BWindow::MessageReceived (msg);
		}
	}

private:
	void Show (BMessage const& state)
	{
		_state = state;
		while (BView* v = _list->ChildAt (0)) {
			_old.Add (v);
		}
		BMessage surface;
		for (int32 i = 0; state.FindMessage ("surface", i, &surface) == B_OK; ++i) {
			_list->AddChild (NewBox (surface));
		}
		if (!state.HasMessage ("surface")) {
			_list->AddChild (new BStringView ("none", "No control surface is in use. Choose yours under Add."));
		}
		ResizeToPreferred ();
	}

	BView* NewBox (BMessage const& surface)
	{
		const CPDeviceIdentifier device = Device (surface);
		BGridView*               grid   = new BGridView ();
		BGridLayout*             layout = grid->GridLayout ();
		layout->SetInsets (B_USE_SMALL_SPACING);
		BMessage setting;
		int32    row = 0;
		for (; surface.FindMessage ("setting", row, &setting) == B_OK; ++row) {
			const char* label = setting.GetString ("label", "");
			const char* value = setting.GetString ("value", "");
			BMessage*   set   = DeviceMessage (kMsgSet, device);
			set->AddString ("setting", label);
			if (!setting.HasString ("choice")) {
				BCheckBox* box = new BCheckBox (label, label, set);
				box->SetValue (value[0] == '1' ? B_CONTROL_ON : B_CONTROL_OFF);
				box->SetTarget (this);
				layout->AddView (box, 0, row, 2);
				continue;
			}
			BPopUpMenu* menu = new BPopUpMenu (value[0] ? value : "None");
			const char* choice;
			for (int32 c = 0; setting.FindString ("choice", c, &choice) == B_OK; ++c) {
				BMessage* msg = new BMessage (*set);
				msg->AddString ("to", choice);
				BMenuItem* item = new BMenuItem (choice, msg);
				item->SetMarked (strcmp (choice, value) == 0);
				menu->AddItem (item);
			}
			delete set;
			menu->SetTargetForItems (this);
			BMenuField* field = new BMenuField (label, label, menu);
			layout->AddItem (field->CreateLabelLayoutItem (), 0, row);
			layout->AddItem (field->CreateMenuBarLayoutItem (), 1, row);
		}
		BButton* remove = new BButton ("remove", "Remove", DeviceMessage (kMsgRemove, device));
		remove->SetTarget (this);
		layout->AddView (remove, 1, row);
		remove->SetExplicitAlignment (BAlignment (B_ALIGN_RIGHT, B_ALIGN_TOP));
		BBox* box = new BBox ("surface");
		box->SetLabel (device.device_name.c_str ());
		box->AddChild (grid);
		return box;
	}

	OldViews        _old;
	BGroupView*     _list;
	BMessageRunner* _runner;
	BMessage        _state;
};

void
ShowSurfaces (Session*)
{
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		if (SurfacesWindow* w = dynamic_cast<SurfacesWindow*> (be_app->WindowAt (i))) {
			w->Activate ();
			return;
		}
	}
	std::vector<CPDeviceIdentifier> known;
	for (ControlProtocolInfo* info : ControlProtocolManager::instance ().control_protocol_infos ()) {
		std::vector<CPDeviceIdentifier> const models = info->enumerate_device_models ();
		known.insert (known.end (), models.begin (), models.end ());
	}
	SurfacesWindow* w = new SurfacesWindow (known);
	static_cast<BWindow*> (w)->Show ();
}

/* ---- buttons --------------------------------------------------------------------- */

void
ConnectSurfaceActions ()
{
	/* what the drivers ask Ardour's own front end for, and the editor window's message for it */
	static const std::map<std::string, uint32> actions = {
		{ "EditorEditing/undo", 'Eund' },
		{ "EditorEditing/redo", 'Ered' },
		{ "Common/jump-backward-to-mark", 'Tmkp' },
		{ "Common/jump-forward-to-mark", 'Tmkn' },
		{ "Editing/temporal-zoom-in", 'Vzin' },
		{ "Editing/temporal-zoom-out", 'Vzou' },
	};
	static PBD::ScopedConnection connection;
	BasicUI::AccessAction.connect_same_thread (connection, [] (std::string const& group, std::string const& item) {
		auto a = actions.find (group + "/" + item);
		if (a != actions.end ()) {
			const uint32 what = a->second;
			RunInApp ([what] {
				for (int32 i = 0; i < be_app->CountWindows (); ++i) {
					if (EditorWindow* w = dynamic_cast<EditorWindow*> (be_app->WindowAt (i))) {
						w->PostMessage (what);
					}
				}
			});
		}
	});
}
