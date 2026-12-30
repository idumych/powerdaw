/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: a plugin's own controls.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * LV2: plugins made for Renku have a user interface whose widget is a BView, not yet
 * in a window (github.com/rations/LV2-renku, ns/ui-haiku.lv2). It runs in our window's
 * thread, and only talks to the plugin through what it is given here.
 *
 * VST3: the view adds its own to one of ours (github.com/rations/VST3-renku). It shares
 * the controller with the engine, which locks our window before it tells it anything.
 */
#include "plugin_editor.h"
#include "app.h"
#include "automation.h"
#include "undo.h"

#include <Messenger.h>
#include <View.h>
#include <Window.h>

#include <dlfcn.h>
#include <lilv/lilv.h>
#include <lv2/ui/ui.h>

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "pbd/error.h"

#include "ardour/automation_control.h"
#include "ardour/lv2_plugin.h"
#include "ardour/plugin_insert.h"
#include "ardour/readonly_control.h"
#include "ardour/session.h"
#include "ardour/uri_map.h"
#ifdef VST3_SUPPORT
#include "ardour/vst3_plugin.h"
#endif

using namespace ARDOUR;

static std::shared_ptr<AutomationControl>
Control (std::shared_ptr<PluginInsert> const& insert, uint32_t parameter)
{
	return insert ? std::dynamic_pointer_cast<AutomationControl> (insert->control (Evoral::Parameter (PluginAutomation, 0, parameter))) : NULL;
}

PluginEditor::~PluginEditor ()
{
	if (_held >= 0) {
		Hold (_held, false);
	}
}

void
PluginEditor::Tick ()
{
	if (_held >= 0 && !_announced && system_time () - _last_set > 500000) {
		Hold (_held, false);
	}
}

void
PluginEditor::Hold (uint32_t parameter, bool held)
{
	if (held == (_held == parameter)) {
		return;
	}
	if (held && _held >= 0) {
		Hold (_held, false);
	}
	_held      = held ? parameter : -1;
	_announced = held;
	std::weak_ptr<PluginInsert> insert = _insert;
	RunInApp ([insert, parameter, held] {
		if (std::shared_ptr<AutomationControl> c = Control (insert.lock (), parameter)) {
			held ? StartTouch (c) : StopTouch (c);
		}
	});
}

void
PluginEditor::Set (uint32_t parameter, float value)
{
	if (_held != parameter) {
		Hold (parameter, true);
		_announced = false;
	}
	_last_set = system_time ();
	std::weak_ptr<PluginInsert> insert = _insert;
	RunInApp ([insert, parameter, value] {
		if (std::shared_ptr<AutomationControl> c = Control (insert.lock (), parameter)) {
			c->set_value (value, PBD::Controllable::NoGroup);
		}
	});
}

class Lv2Editor : public PluginEditor
{
public:
	Lv2Editor (std::shared_ptr<PluginInsert> insert, std::shared_ptr<LV2Plugin> plugin)
		: PluginEditor (insert), _plugin (plugin), _descriptor (NULL), _handle (NULL), _view (NULL), _idle (NULL)
	{
		const LilvUI* ui     = static_cast<const LilvUI*> (plugin->c_ui ());
		char*         binary = lilv_file_uri_parse (lilv_node_as_uri (lilv_ui_get_binary_uri (ui)), NULL);
		char*         bundle = lilv_file_uri_parse (lilv_node_as_uri (lilv_ui_get_bundle_uri (ui)), NULL);
		/* never unloaded: views and messages of it can outlive this */
		void*         image  = binary ? dlopen (binary, RTLD_NOW | RTLD_LOCAL) : NULL;
		if (!image) {
			PBD::error << "The plugin's controls cannot be loaded: " << (binary ? dlerror () : "no file") << endmsg;
		} else if (LV2UI_DescriptorFunction all = (LV2UI_DescriptorFunction)dlsym (image, "lv2ui_descriptor")) {
			for (uint32_t i = 0; const LV2UI_Descriptor* d = all (i); ++i) {
				if (!strcmp (d->URI, lilv_node_as_uri (lilv_ui_get_uri (ui)))) {
					_descriptor = d;
					break;
				}
			}
		}
		if (_descriptor) {
			_touch                 = { this, Touch };
			_touch_feature         = { LV2_UI__touch, &_touch };
			std::vector<const LV2_Feature*> features;
			for (const LV2_Feature* const* f = plugin->features (); *f; ++f) {
				features.push_back (*f);
			}
			features.push_back (&_touch_feature);
			features.push_back (NULL);
			LV2UI_Widget widget = NULL;
			_handle = _descriptor->instantiate (_descriptor, plugin->uri (), bundle ? bundle : "", Write, this, &widget, &features[0]);
			_view   = _handle ? static_cast<BView*> (widget) : NULL;
			if (_handle && _descriptor->extension_data) {
				_idle = static_cast<const LV2UI_Idle_Interface*> (_descriptor->extension_data (LV2_UI__idleInterface));
			}
		}
		lilv_free (binary);
		lilv_free (bundle);
		if (!_view) {
			return;
		}
		for (uint32_t i = 0; i < plugin->num_ports (); ++i) {
			if (plugin->parameter_is_control (i)) {
				_last[i] = NAN; // unlike any value: it's told all at first
			}
		}
		if (plugin->has_message_output ()) {
			plugin->enable_ui_emission ();
			plugin->emit_to_ui (NULL, [] (void*, uint32_t, uint32_t, uint32_t, const void*) {}); // from the last time
		}
	}

	~Lv2Editor ()
	{
		if (_handle && _descriptor->cleanup) {
			_descriptor->cleanup (_handle);
		}
	}

	BView* View () override { return _view; }

	void Tick () override
	{
		PluginEditor::Tick ();
		std::shared_ptr<PluginInsert> insert = _insert.lock ();
		std::shared_ptr<LV2Plugin>    plugin = _plugin.lock ();
		if (!insert || !plugin) {
			return;
		}
		if (_descriptor->port_event) {
			for (auto& [port, last] : _last) {
				float value;
				if (plugin->parameter_is_input (port)) {
					std::shared_ptr<AutomationControl> c = Control (insert, port);
					if (!c || Held (port)) {
						continue;
					}
					value = c->get_value ();
				} else if (std::shared_ptr<ReadOnlyControl> out = insert->control_output (port)) {
					value = out->get_parameter ();
				} else {
					continue;
				}
				if (value != last) {
					last = value;
					_descriptor->port_event (_handle, port, sizeof (value), 0, &value);
				}
			}
			plugin->emit_to_ui (this, [] (void* self, uint32_t port, uint32_t size, uint32_t format, const void* data) {
				Lv2Editor* e = static_cast<Lv2Editor*> (self);
				e->_descriptor->port_event (e->_handle, port, size, format, data);
			});
		}
		if (_idle && _idle->idle) {
			_idle->idle (_handle);
		}
	}

private:
	/* the view changed something */
	static void Write (LV2UI_Controller self, uint32_t port, uint32_t size, uint32_t format, const void* data)
	{
		Lv2Editor*                  e      = static_cast<Lv2Editor*> (self);
		std::weak_ptr<PluginInsert> insert = e->_insert;
		if (format == 0 && size == sizeof (float)) {
			auto last = e->_last.find (port);
			if (last == e->_last.end ()) {
				return;
			}
			const float value = *static_cast<const float*> (data);
			last->second      = value; // it knows
			e->Set (port, value);
		} else if (format == URIMap::instance ().urids.atom_eventTransfer) {
			const std::vector<uint8_t> message (static_cast<const uint8_t*> (data), static_cast<const uint8_t*> (data) + size);
			RunInApp ([insert, port, format, message] {
				std::shared_ptr<PluginInsert> pi = insert.lock ();
				for (uint32_t i = 0; pi && i < pi->get_count (); ++i) {
					std::dynamic_pointer_cast<LV2Plugin> (pi->plugin (i))->write_from_ui (port, format, message.size (), &message[0]);
				}
			});
		}
	}

	static void Touch (LV2UI_Feature_Handle self, uint32_t port, bool grabbed)
	{
		static_cast<Lv2Editor*> (self)->Hold (port, grabbed);
	}

	std::weak_ptr<LV2Plugin>    _plugin;
	const LV2UI_Descriptor*     _descriptor;
	LV2UI_Handle                _handle;
	BView*                      _view;
	const LV2UI_Idle_Interface* _idle;
	LV2UI_Touch                 _touch;
	LV2_Feature                 _touch_feature;
	std::map<uint32_t, float>   _last; // what the view knows of each control port
};

#ifdef VST3_SUPPORT
class Vst3Editor : public PluginEditor
{
	class Parent : public BView
	{
	public:
		Parent (std::shared_ptr<VST3Plugin> plugin)
			: BView ("editor", 0), _plugin (plugin)
		{
			SetViewUIColor (B_PANEL_BACKGROUND_COLOR);
			Steinberg::ViewRect r;
			if (plugin->view () && plugin->view ()->getSize (&r) == Steinberg::kResultOk) {
				Fit (r.getWidth (), r.getHeight ());
			}
		}

		void Fit (int w, int h) { SetExplicitSize (BSize (w - 1, h - 1)); }

		void AttachedToWindow () override
		{
			BMessenger window (Window ());
			_plugin->set_view_lock ([window] () -> std::shared_ptr<void> {
				BLooper* looper = NULL;
				window.Target (&looper);
				if (!window.LockTarget ()) {
					return NULL; // it's gone, and the view with it
				}
				return std::shared_ptr<void> (looper, [] (void* l) { static_cast<BLooper*> (l)->Unlock (); });
			});
			if (_plugin->view ()->attached (this, Steinberg::kPlatformTypeHaikuBView) != Steinberg::kResultOk) {
				PBD::error << "The plugin's controls cannot be shown: " << _plugin->name () << endmsg;
			}
		}

	private:
		std::shared_ptr<VST3Plugin> _plugin;
	};

public:
	Vst3Editor (std::shared_ptr<PluginInsert> insert, std::shared_ptr<VST3Plugin> plugin)
		: PluginEditor (insert), _plugin (plugin), _parent (new Parent (plugin))
	{
		/* these come in the window's thread, from the view. The engine itself knows of
		 * the values and holds; the steps to undo are ours.
		 * shortcut: a hold in Touch mode while stopped adds a point that can't be undone,
		 * see StartTouch in automation.cc */
		plugin->OnResizeView.connect_same_thread (_connections, [this] (int w, int h) {
			_parent->Fit (w, h);
			if (_parent->Window ()) {
				_parent->Window ()->PostMessage (kMsgEditorResized);
			}
		});
		plugin->StartTouch.connect_same_thread (_connections, [this] (uint32_t parameter) {
			if (std::shared_ptr<AutomationControl> c = Control (_insert.lock (), parameter)) {
				_steps[parameter] = std::make_shared<ControlStep> (c);
			}
		});
		plugin->EndTouch.connect_same_thread (_connections, [this] (uint32_t parameter) {
			if (std::shared_ptr<ControlStep> step = _steps[parameter]) {
				_steps.erase (parameter);
				std::shared_ptr<AutomationControl> c = Control (_insert.lock (), parameter);
				if (c) { // if the engine hasn't yet; not later, when it can be held again
					c->stop_touch (Temporal::timepos_t (c->session ().transport_sample ()));
				}
				std::weak_ptr<AutomationControl> held = c;
				RunInApp ([step, held] {
					if (App::Get ()->Session ()) {
						step->Done ();
						EndPass (held.lock ());
					}
				});
			}
		});
	}

	~Vst3Editor ()
	{
		_connections.drop_connections ();
		_plugin->close_view ();
	}

	BView* View () override { return _parent; }
	void   Tick () override { _plugin->update_contoller_param (); }

private:
	std::shared_ptr<VST3Plugin>                      _plugin; // it can't go before its view
	Parent*                                          _parent;
	std::map<uint32_t, std::shared_ptr<ControlStep>> _steps;  // of the parameters held
	PBD::ScopedConnectionList                        _connections;
};
#endif

std::unique_ptr<PluginEditor>
PluginEditor::New (std::shared_ptr<PluginInsert> insert)
{
	std::unique_ptr<PluginEditor> editor;
	std::shared_ptr<LV2Plugin>    lv2 = std::dynamic_pointer_cast<LV2Plugin> (insert->plugin ());
	if (lv2 && lv2->has_editor () && !lv2->is_external_ui ()) {
		editor.reset (new Lv2Editor (insert, lv2));
	}
#ifdef VST3_SUPPORT
	std::shared_ptr<VST3Plugin> vst3 = std::dynamic_pointer_cast<VST3Plugin> (insert->plugin ());
	if (vst3 && vst3->has_editor ()) {
		editor.reset (new Vst3Editor (insert, vst3));
	}
#endif
	if (editor && !editor->View ()) {
		editor.reset ();
	}
	return editor;
}
