/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the start window and
 * the small dialogs. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "plugins.h"
#include "windows.h"

#include <Button.h>
#include <FindDirectory.h>
#include <LayoutBuilder.h>
#include <ListView.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Path.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <StringView.h>
#include <TextControl.h>

#include <cstdlib>

#include "ardour/audio_backend.h"
#include "ardour/audio_track.h"
#include "ardour/audioengine.h"
#include "ardour/chan_count.h"
#include "ardour/data_type.h"
#include "ardour/plugin.h"
#include "ardour/rc_configuration.h"
#include "ardour/route_group.h"
#include "ardour/session.h"

using namespace ARDOUR;

enum {
	kMsgRecentSelected = 'Rsel',
	kMsgRecentInvoked  = 'Rinv',
	kMsgCreate         = 'Dcrt',
	kMsgAdd            = 'Dadd',
	kMsgPickBackend    = 'Dbkn',
};

static void
DigitsOnly (BTextControl* control)
{
	BTextView* text = control->TextView ();
	for (uint32 c = 0; c < 256; ++c) {
		if (c < '0' || c > '9') {
			text->DisallowChar (c);
		}
	}
}

/* ---- settings ---------------------------------------------------------- */

SettingsWindow::SettingsWindow ()
	: BWindow (BRect (0, 0, 360, 120), "Settings", B_TITLED_WINDOW,
	           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
{
	std::string current = App::Get ()->BackendName ();
	BPopUpMenu* menu    = new BPopUpMenu ("backend");
	for (AudioBackendInfo const* info : AudioEngine::instance ()->available_backends ()) {
		BMessage* m = new BMessage (kMsgPickBackend);
		m->AddString ("name", info->name);
		BMenuItem* item = new BMenuItem (info->name, m);
		item->SetMarked (current == info->name);
		menu->AddItem (item);
	}
	BMenuField* backend = new BMenuField ("backend", "Audio backend:", menu);
	BButton*    close   = new BButton ("close", "Close", new BMessage (B_QUIT_REQUESTED));
	close->MakeDefault (true);

	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.Add (backend)
		.Add (new BStringView ("note", "A new backend is used from the next session you open."))
		.AddGroup (B_HORIZONTAL)
			.AddGlue ()
			.Add (close)
		.End ();
	CenterOnScreen ();
}

void
SettingsWindow::MessageReceived (BMessage* msg)
{
	if (msg->what == kMsgPickBackend) {
		msg->what = kMsgSetBackend;
		be_app->PostMessage (msg);
		return;
	}
	BWindow::MessageReceived (msg);
}

/* ---- start window ----------------------------------------------------- */

namespace {
class RecentItem : public BStringItem
{
public:
	RecentItem (const std::string& folder)
		: BStringItem (SessionDisplayName (folder).c_str ()), path (folder) {}
	std::string path;
};
}

StartWindow::StartWindow ()
	: BWindow (BRect (0, 0, 420, 300), "PowerDAW", B_TITLED_WINDOW,
	           B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS)
{
	_recent = new BListView ("recent");
	_recent->SetSelectionMessage (new BMessage (kMsgRecentSelected));
	_recent->SetInvocationMessage (new BMessage (kMsgRecentInvoked));
	for (auto const& r : App::Get ()->Recent ()) {
		_recent->AddItem (new RecentItem (r));
	}
	BScrollView* scroll = new BScrollView ("recent_scroll", _recent, 0, false, true);
	scroll->SetExplicitMinSize (BSize (360, 160));

	_open_recent = new BButton ("open_recent", "Open", new BMessage (kMsgRecentInvoked));
	_open_recent->SetEnabled (false);

	BButton* create   = new BButton ("new", "New session…", new BMessage (kMsgNewSession));
	BButton* open     = new BButton ("open", "Open session…", new BMessage (kMsgOpenSession));
	BButton* settings = new BButton ("settings", "Settings…", new BMessage (kMsgShowSettings));
	create->SetTarget (be_app);
	open->SetTarget (be_app);
	settings->SetTarget (be_app);

	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.Add (new BStringView ("recent_label", "Recent sessions:"))
		.Add (scroll)
		.AddGroup (B_HORIZONTAL)
			.Add (create)
			.Add (open)
			.Add (settings)
			.AddGlue ()
			.Add (_open_recent)
		.End ();

	/* Cmd+N and Cmd+O work here too; shortcuts must target this window, which forwards them */
	AddShortcut ('N', B_COMMAND_KEY, new BMessage (kMsgNewSession));
	AddShortcut ('O', B_COMMAND_KEY, new BMessage (kMsgOpenSession));

	if (_recent->CountItems () > 0) {
		_recent->Select (0);
		_open_recent->MakeDefault (true);
	} else {
		create->MakeDefault (true);
	}
	CenterOnScreen ();
}

void
StartWindow::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgNewSession:
		case kMsgOpenSession:
			be_app->PostMessage (msg->what);
			break;
		case kMsgRecentSelected:
			_open_recent->SetEnabled (_recent->CurrentSelection () >= 0);
			break;
		case kMsgRecentInvoked: {
			RecentItem* item = dynamic_cast<RecentItem*> (_recent->ItemAt (_recent->CurrentSelection ()));
			if (item) {
				BMessage open (kMsgOpenPath);
				open.AddString ("path", item->path.c_str ());
				be_app->PostMessage (&open);
			}
			break;
		}
		default:
			BWindow::MessageReceived (msg);
	}
}

bool
StartWindow::QuitRequested ()
{
	BMessage closed (kMsgWindowClosed);
	closed.AddInt32 ("which", 'strt');
	be_app->PostMessage (&closed);
	/* closing the start window with no session open quits */
	if (!App::Get ()->Session ()) {
		be_app->PostMessage (B_QUIT_REQUESTED);
	}
	return true;
}

/* ---- new session ---------------------------------------------------------- */

NewSessionWindow::NewSessionWindow ()
	: BWindow (BRect (0, 0, 400, 160), "New session", B_TITLED_WINDOW,
	           B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
{
	BPath home;
	find_directory (B_USER_DIRECTORY, &home);
	home.Append ("PowerDAW sessions");

	_name   = new BTextControl ("name", "Name:", "Untitled", NULL);
	_folder = new BTextControl ("folder", "Folder:", home.Path (), NULL);
	_name->TextView ()->DisallowChar ('/');

	BPopUpMenu* rates = new BPopUpMenu ("rate");
	const int32 values[] = { 44100, 48000, 88200, 96000 };
	for (int32 r : values) {
		BMessage* m = new BMessage ('rate');
		m->AddInt32 ("rate", r);
		BString label;
		label.SetToFormat ("%g kHz", r / 1000.0);
		BMenuItem* item = new BMenuItem (label, m);
		item->SetMarked (r == 48000);
		rates->AddItem (item);
	}
	_rate = new BMenuField ("rate", "Sample rate:", rates);

	BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
	BButton* create = new BButton ("create", "Create", new BMessage (kMsgCreate));
	create->MakeDefault (true);

	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.AddGrid ()
			.AddTextControl (_name, 0, 0)
			.AddTextControl (_folder, 0, 1)
			.AddMenuField (_rate, 0, 2)
		.End ()
		.AddGroup (B_HORIZONTAL)
			.AddGlue ()
			.Add (cancel)
			.Add (create)
		.End ();

	_name->MakeFocus (true);
	_name->TextView ()->SelectAll ();
	CenterOnScreen ();
}

void
NewSessionWindow::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgCreate: {
			if (_name->Text ()[0] == '\0' || _folder->Text ()[0] == '\0') {
				break;
			}
			int32      rate = 48000;
			BMenuItem* item = _rate->Menu ()->FindMarked ();
			if (item) {
				item->Message ()->FindInt32 ("rate", &rate);
			}
			BMessage create (kMsgCreateSession);
			create.AddString ("name", _name->Text ());
			create.AddString ("folder", _folder->Text ());
			create.AddInt32 ("rate", rate);
			be_app->PostMessage (&create);
			Quit ();
			break;
		}
		default:
			BWindow::MessageReceived (msg);
	}
}

/* ---- add tracks ----------------------------------------------------------- */

AddTrackWindow::AddTrackWindow (BWindow* parent, ARDOUR::Session* session, bool midi)
	: BWindow (BRect (0, 0, 320, 140), midi ? "Add MIDI track" : "Add audio track",
	           B_TITLED_WINDOW, B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE)
	, _session (session)
	, _midi (midi)
	, _channels (NULL)
	, _instrument (NULL)
{
	SetFeel (B_MODAL_SUBSET_WINDOW_FEEL);
	AddToSubset (parent);

	_name  = new BTextControl ("name", "Name:", midi ? "MIDI" : "Audio", NULL);
	_count = new BTextControl ("count", "Number of tracks:", "1", NULL);
	DigitsOnly (_count);

	BButton* cancel = new BButton ("cancel", "Cancel", new BMessage (B_QUIT_REQUESTED));
	BButton* add    = new BButton ("add", "Add", new BMessage (kMsgAdd));
	add->MakeDefault (true);

	BGridLayout* grid;
	BLayoutBuilder::Group<> (this, B_VERTICAL)
		.SetInsets (B_USE_WINDOW_INSETS)
		.AddGrid ()
			.GetLayout (&grid)
			.AddTextControl (_name, 0, 0)
			.AddTextControl (_count, 0, 1)
		.End ()
		.AddGroup (B_HORIZONTAL)
			.AddGlue ()
			.Add (cancel)
			.Add (add)
		.End ();

	if (!midi) {
		BPopUpMenu* menu = new BPopUpMenu ("channels");
		BMenuItem*  mono = new BMenuItem ("Mono", new BMessage ('mono'));
		mono->SetMarked (true);
		menu->AddItem (mono);
		menu->AddItem (new BMenuItem ("Stereo", new BMessage ('ster')));
		_channels = new BMenuField ("channels", "Input:", menu);
		grid->AddItem (_channels->CreateLabelLayoutItem (), 0, 2);
		grid->AddItem (_channels->CreateMenuBarLayoutItem (), 1, 2);
	} else {
		_instrument = new BMenuField ("instrument", "Instrument:", InstrumentMenu ());
		grid->AddItem (_instrument->CreateLabelLayoutItem (), 0, 2);
		grid->AddItem (_instrument->CreateMenuBarLayoutItem (), 1, 2);
	}

	_name->MakeFocus (true);
	_name->TextView ()->SelectAll ();
	CenterIn (parent->Frame ());
}

void
AddTrackWindow::MessageReceived (BMessage* msg)
{
	switch (msg->what) {
		case kMsgAdd: {
			int count = atoi (_count->Text ());
			if (count < 1 || count > 256) {
				_count->MakeFocus (true);
				break;
			}
			std::string name    = _name->Text ();
			int         inputs  = (_channels && _channels->Menu ()->IndexOf (_channels->Menu ()->FindMarked ()) == 1) ? 2 : 1;
			Session*    session = _session;
			if (_midi) {
				const std::string chosen = _instrument->Menu ()->FindMarked ()->Message ()->GetString ("plugin", "");
				PluginInfoPtr     instrument; // none: MIDI out only
				for (PluginInfoPtr const& p : KnownPlugins (true)) {
					if (p->unique_id == chosen) {
						instrument = p;
					}
				}
				RunInApp ([=] {
					session->new_midi_track (ChanCount (DataType::MIDI, 1), ChanCount (DataType::MIDI, 1), Config->get_strict_io (),
					                         instrument, NULL, std::shared_ptr<RouteGroup> (),
					                         count, name, PresentationInfo::max_order, Normal, true);
				});
			} else {
				RunInApp ([=] {
					for (auto const& t : session->new_audio_track (inputs, 2, std::shared_ptr<RouteGroup> (), count, name,
					                                               PresentationInfo::max_order, Normal, true)) {
						t->set_strict_io (Config->get_strict_io ()); // as Ardour's Add Track dialog
					}
				});
			}
			Quit ();
			break;
		}
		default:
			BWindow::MessageReceived (msg);
	}
}
