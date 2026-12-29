/*
 * Mackie Control's settings in builds without the GTK front end.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "control_protocol/native_settings.h"

#include "device_info.h"
#include "device_profile.h"
#include "mackie_control_protocol.h"
#include "surface.h"
#include "surface_port.h"

using namespace ArdourSurface;
using namespace ArdourSurface::MACKIE_NAMESPACE;

void*
MackieControlProtocol::get_gui () const
{
	MackieControlProtocol* self = const_cast<MackieControlProtocol*> (this);
	self->tear_down_gui ();
	NativeSettings* s = new NativeSettings;
	if (!_device_info.uses_ipmidi ()) {
		const uint32_t units = 1 + _device_info.extenders ();
		for (uint32_t n = 0; n < units; ++n) {
			std::shared_ptr<Surface> surface = nth_surface (n);
			if (!surface) {
				continue;
			}
			const std::string unit = units > 1 ? "Unit " + std::to_string (n + 1) + ": " : "";
			for (bool input : { true, false }) {
				NativeSetting port = native_port_setting (
				        unit.empty () ? (input ? "Receives from:" : "Sends to:") : unit + (input ? "receives from:" : "sends to:"),
				        input ? surface->port ().input () : surface->port ().output (), input);
				/* keeps the surface, and with it the port */
				port.set = [surface, set = port.set] (std::string const& v) { set (v); };
				s->push_back (port);
			}
		}
	}
	NativeSetting profile;
	profile.label = "Function keys:";
	profile.value = _device_profile.name ();
	for (auto const& p : DeviceProfile::device_profiles) {
		profile.choices.push_back (p.first);
	}
	profile.set = [self] (std::string const& v) { self->set_profile (v); };
	if (!profile.choices.empty ()) {
		s->push_back (profile);
	}
	self->_gui = s;
	return s;
}

void
MackieControlProtocol::tear_down_gui ()
{
	delete static_cast<NativeSettings*> (_gui);
	_gui = 0;
}
