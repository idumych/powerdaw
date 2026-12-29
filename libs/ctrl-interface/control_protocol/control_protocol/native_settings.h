/*
 * What a control surface offers to be set, for a front end that isn't GTK: builds without
 * the GTK front end return a NativeSettings from ControlProtocol::get_gui ().
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ardour/audioengine.h"
#include "ardour/port.h"

/* Only use these on the thread that called get_gui (), before the next call of it and
 * before the surface is switched off. */
struct NativeSetting
{
	std::string                             label;
	std::vector<std::string>                choices; // none: a switch, "0" or "1"
	std::string                             value;
	std::function<void (std::string const&)> set;
};

typedef std::vector<NativeSetting> NativeSettings;

/* the device that a surface's port is connected to */
inline NativeSetting
native_port_setting (std::string const& label, ARDOUR::Port& port, bool input)
{
	using namespace ARDOUR;
	static const char* const none   = "None";
	AudioEngine*             engine = AudioEngine::instance ();
	std::vector<std::string> names;
	engine->get_ports ("", DataType::MIDI, PortFlags ((input ? IsOutput : IsInput) | IsPhysical), names);

	auto pretty = [engine] (std::string const& name) {
		std::string p = engine->get_pretty_name_by_name (name);
		return p.empty () ? name : p;
	};
	NativeSetting s;
	s.label   = label;
	s.choices = { none };
	s.value   = none;
	for (std::string const& n : names) {
		s.choices.push_back (pretty (n));
		if (port.connected_to (n)) {
			s.value = pretty (n);
		}
	}
	s.set = [names, pretty, &port] (std::string const& to) {
		port.disconnect_all ();
		for (std::string const& n : names) {
			if (pretty (n) == to) {
				port.connect (n);
				break;
			}
		}
	};
	return s;
}
