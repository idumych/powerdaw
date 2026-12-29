/*
 * Generic MIDI's settings in builds without the GTK front end.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include "ardour/async_midi_port.h"
#include "control_protocol/native_settings.h"

#include "generic_midi_control_protocol.h"

void*
GenericMidiControlProtocol::get_gui () const
{
	GenericMidiControlProtocol* self = const_cast<GenericMidiControlProtocol*> (this);
	self->tear_down_gui ();
	NativeSettings* s = new NativeSettings;
	s->push_back (native_port_setting ("Receives from:", *_input_port, true));
	s->push_back (native_port_setting ("Sends to:", *_output_port, false));
	s->push_back ({ "Send changes back to the controller", {}, get_feedback () ? "1" : "0",
	                [self] (std::string const& v) { self->set_feedback (v == "1"); } });
	s->push_back ({ "It has motorised faders", {}, motorised () ? "1" : "0",
	                [self] (std::string const& v) { self->set_motorised (v == "1"); } });
	self->gui = s;
	return s;
}

void
GenericMidiControlProtocol::tear_down_gui ()
{
	delete static_cast<NativeSettings*> (gui);
	gui = 0;
}
