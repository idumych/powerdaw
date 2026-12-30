/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: the plugin list in a
 * mixer strip. GPL-2.0-or-later, like the rest of Ardour.
 */
#include "app.h"
#include "look.h"
#include "plugins.h"
#include "routing.h"
#include "sidechain.h"
#include "undo.h"

#include <Button.h>
#include <LayoutBuilder.h>
#include <MenuItem.h>
#include <PopUpMenu.h>
#include <ScrollView.h>
#include <Window.h>

#include <algorithm>

#include "ardour/amp.h"
#include "ardour/audioengine.h"
#include "ardour/internal_send.h"
#include "ardour/plugin_insert.h"
#include "ardour/route.h"
#include "ardour/session.h"

using namespace ARDOUR;

enum {
	kMsgAddPlugin   = 'Padd',
	kMsgOpen        = 'Popn',
	kMsgBypass      = 'Pbyp',
	kMsgMoveUp      = 'Pmup',
	kMsgMoveDown    = 'Pmdn',
	kMsgRemove      = 'Prem',
	kMsgDragged     = 'Pdrg', // "list": the ProcessorListView, "index"
};

typedef std::shared_ptr<Processor> ProcessorPtr;
typedef std::weak_ptr<Processor>   WeakProcessor;
typedef std::weak_ptr<Route>       WeakRoute;

/* puts what in front of before, or last if before is gone */
static void
Move (WeakRoute wr, WeakProcessor what, WeakProcessor before)
{
	RunInApp ([=] {
		std::shared_ptr<Route> route = wr.lock ();
		ProcessorPtr           p     = what.lock ();
		if (!route || !p) {
			return;
		}
		if (!MoveProcessorStep (route, p, before.lock ())) {
			Warn ("The plugin can't be moved there: its inputs and outputs don't fit its new neighbours.");
		}
	});
}

static void
SetBypass (WeakProcessor what, bool bypass)
{
	RunInApp ([=] {
		ProcessorPtr p = what.lock ();
		if (p) {
			BypassStep (p, bypass);
		}
	});
}

/* ---- the outputs of a plugin with more than the track takes ----------------- */

typedef std::shared_ptr<PluginInsert> InsertPtr;

/* how many outputs the track hears; 0 for a plugin run more than once */
static uint32_t
Heard (InsertPtr insert)
{
	return insert && insert->get_count () == 1 ? insert->output_streams ().n_audio () : 0;
}

static bool
HasMoreOutputs (InsertPtr insert)
{
	return Heard (insert) > 0 && insert->natural_output_streams ().n_audio () > Heard (insert);
}

static ChanMapping
OutputsFrom (InsertPtr insert, uint32_t first)
{
	ChanMapping map = insert->output_map (0);
	for (uint32_t o = 0; o < insert->natural_output_streams ().n_audio (); ++o) {
		map.unset (DataType::AUDIO, o);
	}
	for (uint32_t c = 0; c < Heard (insert); ++c) {
		map.set (DataType::AUDIO, first + c, c);
	}
	return map;
}

static void
SetOutputs (InsertPtr insert, ChanMapping const& map)
{
	PBD::Mutex::Lock lm (AudioEngine::instance ()->process_lock ());
	insert->set_output_map (0, map); // saved with the session
}

static void
OutputsStep (std::shared_ptr<Route> route, InsertPtr insert, uint32_t first)
{
	const ChanMapping before = insert->output_map (0);
	const ChanMapping after  = OutputsFrom (insert, first);
	if (before == after) {
		return;
	}
	SetOutputs (insert, after);
	WeakRoute     wr  = route;
	const PBD::ID id  = insert->id ();
	auto          set = [wr, id] (ChanMapping const& map) {
		std::shared_ptr<Route> route  = wr.lock ();
		InsertPtr              insert = route ? std::dynamic_pointer_cast<PluginInsert> (route->processor_by_id (id)) : NULL;
		if (HasMoreOutputs (insert)) {
			SetOutputs (insert, map);
		}
	};
	AddStep ({ route }, "outputs", [set, before] { set (before); }, [set, after] { set (after); });
}

/* "3–4 (Out L 2, Out R 2)": the numbers, and the name of their port group or their ports */
static std::string
OutputsLabel (InsertPtr insert, uint32_t first)
{
	const uint32_t n     = Heard (insert);
	const uint32_t all   = insert->natural_output_streams ().n_audio ();
	auto           group = [&] (uint32_t o) { return insert->plugin ()->describe_io_port (DataType::AUDIO, false, o).group_name; };
	std::string    name  = group (first);
	for (uint32_t o = 0; o < all && !name.empty (); o += n) {
		if (o != first && group (o) == name) {
			name.clear (); // the same for all, as Calf's "Output"
		}
	}
	if (name.empty ()) { // the port names
		for (uint32_t c = 0; c < n; ++c) {
			std::string port = insert->plugin ()->describe_io_port (DataType::AUDIO, false, first + c).name;
			name += port == "?" ? "" : (name.empty () ? "" : ", ") + port;
		}
	}
	std::string label = std::to_string (first + 1) + (n > 1 ? "–" + std::to_string (first + n) : "");
	return name.empty () ? label : label + " (" + name + ")";
}

static BMenu*
OutputsMenu (WeakRoute wr, InsertPtr insert)
{
	BMenu*                     menu = new BMenu ("Outputs");
	std::weak_ptr<PluginInsert> wi  = insert;
	const uint32_t             n    = Heard (insert);
	for (uint32_t first = 0; first + n <= insert->natural_output_streams ().n_audio (); first += n) {
		BMenuItem* item = new CallItem (OutputsLabel (insert, first).c_str (), [wr, wi, first] {
			RunInApp ([wr, wi, first] {
				std::shared_ptr<Route> route  = wr.lock ();
				InsertPtr              insert = wi.lock ();
				if (route && HasMoreOutputs (insert) && route->processor_by_id (insert->id ())) {
					OutputsStep (route, insert, first);
				}
			});
		});
		item->SetMarked (OutputsFrom (insert, first) == insert->output_map (0));
		menu->AddItem (item);
	}
	return menu;
}

/* ---- the list ------------------------------------------------------------ */

class ProcessorItem : public BStringItem
{
public:
	ProcessorItem (ProcessorPtr p)
		: BStringItem (Label (p).c_str ())
		, processor (p)
		, key (p.get ())
		, fader (std::dynamic_pointer_cast<Amp> (p) != NULL)
		, plugin (std::dynamic_pointer_cast<PluginInsert> (p) != NULL)
		, enabled (p->enabled ())
	{}

	/* the lamp at the left: lit while the processor runs, a click switches it */
	static BRect Lamp (BRect frame)
	{
		float size = floorf (std::min (frame.Height () - 4, 9.f));
		float top  = floorf (frame.top + (frame.Height () - size) / 2);
		const float left = frame.left + (look::Modern () ? 6 : 3);
		return BRect (left, top, left + size, top + size);
	}

	void Update (BView* owner, const BFont* font) override
	{
		BStringItem::Update (owner, font);
		if (look::Modern ()) {
			SetHeight (Height () + 6); // room around the rounded row
		}
	}

	void DrawItem (BView* owner, BRect frame, bool) override
	{
		if (look::Modern ()) {
			DrawModern (owner, frame);
			return;
		}
		rgb_color back = ui_color (IsSelected () ? B_LIST_SELECTED_BACKGROUND_COLOR : B_LIST_BACKGROUND_COLOR);
		rgb_color text = ui_color (IsSelected () ? B_LIST_SELECTED_ITEM_TEXT_COLOR : B_LIST_ITEM_TEXT_COLOR);
		owner->SetHighColor (back);
		owner->FillRect (frame);
		if (!enabled) {
			text = mix_color (text, back, 128);
		}
		BRect lamp = Lamp (frame);
		if (!fader) {
			owner->SetHighColor (enabled ? make_color (70, 190, 80) : back);
			owner->FillRect (lamp);
			owner->SetHighColor (text);
			owner->StrokeRect (lamp);
		}
		font_height fh;
		owner->GetFontHeight (&fh);
		BString label (Text ());
		float   x = lamp.right + 5;
		owner->TruncateString (&label, B_TRUNCATE_END, frame.right - x - 2);
		owner->SetHighColor (text);
		owner->SetLowColor (back);
		owner->DrawString (label, BPoint (x, floorf (frame.top + (frame.Height () + fh.ascent - fh.descent) / 2)));
	}

	/* a small rounded row, a dot for the lamp */
	void DrawModern (BView* owner, BRect frame)
	{
		owner->SetHighColor (look::kPanel);
		owner->FillRect (frame);
		owner->PushState ();
		owner->SetDrawingMode (B_OP_ALPHA);
		BRect row (frame.left, frame.top + 2, frame.right, frame.bottom - 2);
		look::FillRound (owner, row, 5, IsSelected () ? look::kAccentDim : look::kLine);
		if (IsSelected ()) {
			look::StrokeRound (owner, row, 5, look::kAccentLine);
		}
		BRect lamp = Lamp (frame);
		if (!fader) {
			owner->SetHighColor (enabled ? make_color (61, 220, 151) : look::kBorder);
			owner->FillEllipse (lamp.InsetByCopy (1, 1));
		}
		font_height fh;
		owner->GetFontHeight (&fh);
		BString label (Text ());
		float   x = lamp.right + 5;
		owner->TruncateString (&label, B_TRUNCATE_END, row.right - x - 4);
		owner->SetDrawingMode (B_OP_OVER);
		owner->SetHighColor (!enabled ? look::kMuted : fader ? look::kSoft : look::kText);
		owner->DrawString (label, BPoint (x, floorf (frame.top + (frame.Height () + fh.ascent - fh.descent) / 2)));
		owner->PopState ();
	}

	static std::string Label (ProcessorPtr p)
	{
		auto to = SideChainTarget (p);
		return to.second ? "Side chain of " + to.second->display_name () + " on " + to.first->name () : p->display_name ();
	}

	WeakProcessor processor;
	void const*   key; // tells processors apart, never dereferenced
	bool          fader;
	bool          plugin;
	bool          enabled;
};

class ProcessorListView : public BListView
{
public:
	ProcessorListView (WeakRoute route)
		: BListView ("processors"), _route (route), _drop (-1)
	{
		SetInvocationMessage (new BMessage (kMsgOpen));
	}

	ProcessorItem* Item (int32 i) const { return static_cast<ProcessorItem*> (ItemAt (i)); }

	void Sync ()
	{
		std::shared_ptr<Route> route = _route.lock ();
		if (!route) {
			return;
		}
		std::vector<ProcessorPtr> now = VisibleProcessors (route);
		bool same = (int32)now.size () == CountItems ();
		for (int32 i = 0; same && i < CountItems (); ++i) {
			same = Item (i)->key == now[i].get ();
		}
		if (!same) {
			void const* selected = CurrentSelection () >= 0 ? Item (CurrentSelection ())->key : NULL;
			MakeItemsEmpty ();
			for (auto const& p : now) {
				AddItem (new ProcessorItem (p));
				if (p.get () == selected) {
					Select (CountItems () - 1);
				}
			}
			return;
		}
		const bool names = ++_syncs % 25 == 0; // now and then: finding a side chain's name takes longer
		for (int32 i = 0; i < CountItems (); ++i) {
			if (Item (i)->enabled != now[i]->enabled ()) {
				Item (i)->enabled = !Item (i)->enabled;
				InvalidateItem (i);
			}
			if (names) {
				const std::string label = ProcessorItem::Label (now[i]);
				if (label != Item (i)->Text ()) {
					Item (i)->SetText (label.c_str ());
					InvalidateItem (i);
				}
			}
		}
	}

	void MakeItemsEmpty ()
	{
		while (BListItem* i = RemoveItem ((int32)0)) {
			delete i;
		}
	}

	~ProcessorListView () { MakeItemsEmpty (); }

	void MouseDown (BPoint where) override
	{
		int32 buttons = 0;
		Window ()->CurrentMessage ()->FindInt32 ("buttons", &buttons);
		int32 index = IndexOf (where);
		if (index >= 0 && (buttons & B_SECONDARY_MOUSE_BUTTON)) {
			Select (index);
			ShowMenu (where);
			return;
		}
		if (index >= 0 && !Item (index)->fader && where.x <= ProcessorItem::Lamp (ItemFrame (index)).right + 2) {
			SetBypass (Item (index)->processor, Item (index)->enabled);
			return;
		}
		BListView::MouseDown (where);
	}

	void KeyDown (const char* bytes, int32 count) override
	{
		if (count == 1 && (bytes[0] == B_DELETE || bytes[0] == B_BACKSPACE)) {
			Looper ()->PostMessage (kMsgRemove, this);
			return;
		}
		BListView::KeyDown (bytes, count);
	}

	bool InitiateDrag (BPoint, int32 index, bool) override
	{
		if (index < 0) {
			return false;
		}
		BMessage drag (kMsgDragged);
		drag.AddPointer ("list", this);
		drag.AddInt32 ("index", index);
		DragMessage (&drag, ItemFrame (index), this);
		return true;
	}

	void MouseMoved (BPoint where, uint32 transit, const BMessage* drag) override
	{
		void* from = NULL;
		int32 drop = -1;
		if (drag && drag->what == kMsgDragged && drag->FindPointer ("list", &from) == B_OK && from == this
		    && transit != B_EXITED_VIEW) {
			drop = DropIndex (where);
		}
		if (drop != _drop) {
			_drop = drop;
			Invalidate ();
		}
		BListView::MouseMoved (where, transit, drag);
	}

	void Draw (BRect update) override
	{
		if (look::Modern ()) { // the rows are raised, not the list
			SetHighColor (look::kPanel);
			FillRect (update);
		}
		BListView::Draw (update);
		if (_drop >= 0) {
			BRect b = Bounds ();
			float y = _drop < CountItems () ? ItemFrame (_drop).top : ItemFrame (CountItems () - 1).bottom;
			SetHighUIColor (B_CONTROL_HIGHLIGHT_COLOR);
			FillRect (BRect (b.left, y - 1, b.right, y + 1));
		}
	}

	bool GetToolTipAt (BPoint where, BToolTip** tip) override
	{
		int32 index = IndexOf (where);
		if (index < 0) {
			return false;
		}
		/* names are cut off in a narrow strip */
		SetToolTip (Item (index)->Text ());
		*tip = ToolTip ();
		return true;
	}

	void MessageReceived (BMessage* msg) override
	{
		int32 index = CurrentSelection ();
		if (msg->what == kMsgDragged) {
			void* from = NULL;
			_drop = -1;
			Invalidate ();
			if (msg->FindPointer ("list", &from) == B_OK && from == this && msg->FindInt32 ("index", &index) == B_OK
			    && index < CountItems ()) {
				int32 to = DropIndex (ConvertFromScreen (msg->DropPoint ()));
				if (to != index && to != index + 1) {
					MoveTo (index, to);
				}
			}
			return;
		}
		if (index < 0) {
			BListView::MessageReceived (msg);
			return;
		}
		ProcessorItem* item = Item (index);
		switch (msg->what) {
			case kMsgOpen:
				if (item->plugin) {
					WeakRoute     route = _route;
					WeakProcessor p     = item->processor;
					RunInApp ([=] { OpenPluginWindow (route, std::dynamic_pointer_cast<PluginInsert> (p.lock ())); });
				}
				break;
			case kMsgBypass:
				SetBypass (item->processor, item->enabled);
				break;
			case kMsgMoveUp:
				MoveTo (index, index - 1);
				break;
			case kMsgMoveDown:
				MoveTo (index, index + 2);
				break;
			case kMsgRemove:
				if (!item->fader) {
					WeakRoute     wr = _route;
					WeakProcessor wp = item->processor;
					RunInApp ([=] {
						std::shared_ptr<Route> route = wr.lock ();
						ProcessorPtr           p     = wp.lock ();
						if (!route || !p) {
							return;
						}
						std::shared_ptr<PluginInsert> insert = std::dynamic_pointer_cast<PluginInsert> (p);
						std::shared_ptr<InternalSend> send   = std::dynamic_pointer_cast<InternalSend> (p);
						auto                          chain  = SideChainTarget (p);
						if (chain.second) {
							if (!SideChainStep (chain.first, chain.second, NULL)) {
								Warn ("The side chain couldn't be removed. Stop recording first.");
							}
							return;
						}
						if ((insert ? RemovePluginStep (route, insert) : send ? RemoveSendStep (route, send) : route->remove_processor (p)) != 0) {
							Warn (insert ? "The plugin couldn't be removed. Stop recording first." : "The send couldn't be removed. Stop recording first.");
						}
					});
				}
				break;
			default:
				BListView::MessageReceived (msg);
		}
	}

private:
	int32 DropIndex (BPoint where)
	{
		for (int32 i = 0; i < CountItems (); ++i) {
			BRect f = ItemFrame (i);
			if (where.y < (f.top + f.bottom) / 2) {
				return i;
			}
		}
		return CountItems ();
	}

	/* index and before count in the list as it is now */
	void MoveTo (int32 index, int32 before)
	{
		if (!Item (index) || before < 0) {
			return; // the list changed while the menu was open
		}
		Move (_route, Item (index)->processor,
		      before < CountItems () ? Item (before)->processor : WeakProcessor ());
	}

	void ShowMenu (BPoint where)
	{
		int32          index  = CurrentSelection ();
		ProcessorItem* item   = Item (index);
		BPopUpMenu*    menu   = new BPopUpMenu ("processor", false, false);
		BMenuItem*     open   = new BMenuItem ("Open", new BMessage (kMsgOpen));
		BMenuItem*     bypass = new BMenuItem ("Bypass", new BMessage (kMsgBypass));
		BMenuItem*     up     = new BMenuItem ("Move up", new BMessage (kMsgMoveUp));
		BMenuItem*     down   = new BMenuItem ("Move down", new BMessage (kMsgMoveDown));
		BMenuItem*     remove = new BMenuItem ("Remove", new BMessage (kMsgRemove));
		open->SetEnabled (item->plugin);
		bypass->SetEnabled (!item->fader);
		bypass->SetMarked (!item->enabled);
		up->SetEnabled (index > 0);
		down->SetEnabled (index < CountItems () - 1);
		remove->SetEnabled (!item->fader);
		menu->AddItem (open);
		menu->AddItem (bypass);
		InsertPtr insert = std::dynamic_pointer_cast<PluginInsert> (item->processor.lock ());
		if (HasMoreOutputs (insert)) {
			menu->AddItem (OutputsMenu (_route, insert));
		}
		menu->AddSeparatorItem ();
		menu->AddItem (up);
		menu->AddItem (down);
		menu->AddSeparatorItem ();
		menu->AddItem (remove);
		menu->SetTargetForItems (this);
		menu->SetAsyncAutoDestruct (true);
		menu->Go (ConvertToScreen (where), true, true, true);
	}

	WeakRoute _route;
	uint32    _syncs = 0;
	int32     _drop; // where a dragged item would go, -1: nowhere
};

/* ---- list and button ------------------------------------------------------- */

ProcessorBox::ProcessorBox (std::shared_ptr<Route> route)
	: BView ("processor_box", 0)
	, _route (route)
{
	SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
	_list = new ProcessorListView (route);
	BScrollBar* bar;
	BView*      scroll = look::ScrollArea ("processors_scroll", _list, B_VERTICAL, &bar, B_FANCY_BORDER);
	font_height  fh;
	be_plain_font->GetHeight (&fh);
	scroll->SetExplicitMinSize (BSize (50, 5 * ceilf (fh.ascent + fh.descent + fh.leading + 4)));
	if (look::Modern ()) { // the fader gets the rest
		scroll->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, 4 * ceilf (fh.ascent + fh.descent + fh.leading + 10)));
	}
	_add = new look::Button ("add_plugin", "Add plugin…", new BMessage (kMsgAddPlugin));
	_add->SetExplicitMaxSize (BSize (B_SIZE_UNLIMITED, B_SIZE_UNSET));
	BLayoutBuilder::Group<> (this, B_VERTICAL, B_USE_SMALL_SPACING)
		.Add (scroll)
		.Add (_add);
	Sync ();
}

void
ProcessorBox::AttachedToWindow ()
{
	BView::AttachedToWindow ();
	_add->SetTarget (this);
	_list->SetTarget (_list);
}

void
ProcessorBox::Sync ()
{
	_list->Sync ();
}

void
ProcessorBox::MessageReceived (BMessage* msg)
{
	if (msg->what == kMsgAddPlugin) {
		OpenAddPluginWindow (Window (), _route);
		return;
	}
	BView::MessageReceived (msg);
}
