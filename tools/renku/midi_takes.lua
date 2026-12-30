-- MIDI takes that are recorded in parts while the transport rolls: ardour9-lua tools/renku/midi_takes.lua
local backend = AudioEngine:set_backend ("None (Dummy)", "ardour", "") -- without a name it ignores the latency of hardware
backend:set_device_name ("Silence")
backend:set_midi_option ("1 in, 1 out, Silence")
backend:set_buffer_size (2048)
local dir = "/boot/home/miditake-session"
PBD.remove_directory (dir)
local s = create_session (dir, "takes", 48000)
assert (s, "create_session failed")
s:locations ():add_range (Temporal.timepos_t (0), Temporal.timepos_t (48000 * 2))
local midi = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
local t = s:new_midi_track (midi, midi, true, ARDOUR.PluginInfo (), nil, ARDOUR.RouteGroup (), 1, "",
	ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, false):front ()
-- silent, but it has the latency of real hardware, 32 ms here
assert (t:input ():connect (t:input ():midi (0), "system:midi_capture_dummy_1", nil) == 0, "no MIDI input")
s:save_state ("", false, false, false, false, false)
close_session ()
-- there is no function here to make a range the loop
local f = io.open (dir .. "/takes.ardour")
local state = f:read ("a"):gsub ("IsRangeMarker", "IsAutoLoop", 1)
f:close ()
f = io.open (dir .. "/takes.ardour", "w")
f:write (state)
f:close ()
s = load_session (dir, "takes")
s:cfg ():set_count_in (false)

local t = s:route_by_name ("MIDI 1"):to_track ()
local _, ports = AudioEngine:get_ports (ARDOUR.DataType ("midi"), ARDOUR.PortList ())
local keys
for p in ports[2]:iter () do
	if p:name ():find ("x-virtual-keyboard", 1, true) then
		keys = p
	end
end
assert (keys, "no virtual keyboard")
t:input ():connect (t:input ():midi (0), keys:name (), nil)
ARDOUR.LuaAPI.usleep (500000)
assert (s:worst_input_latency () > 0, "the MIDI input has no latency")
keys = keys:to_asyncmidiport ()

local function wait (secs) ARDOUR.LuaAPI.usleep (math.floor (secs * 1000000)) end
local function key (status, note)
	local parser = ARDOUR.RawMidiParser ()
	for _, b in ipairs ({ status, note, 100 }) do
		if parser:process_byte (b) then keys:write (parser:midi_buffer (), parser:buffer_size (), 0) end
	end
end
local function on (note) key (0x90, note) end
local function off (note) key (0x80, note) end
local function arm (yes) t:rec_enable_control ():set_value (yes and 1 or 0, PBD.GroupControlDisposition.NoGroup) end

local function save () return s:save_state ("", false, false, false, false, false) == 0 end
local UI = ARDOUR.TransportRequestSource.TRS_UI

-- records on a cleared track what play () plays, and compares the notes in the source, in seconds
local bad = 0
local function take (name, regions, want, play, loop)
	for r in t:playlist ():region_list ():iter () do t:playlist ():remove_region (r) end
	arm (true)
	s:goto_start ()
	wait (0.5)
	s:maybe_enable_record ()
	if loop then s:request_play_loop (true, true) else s:request_roll (UI) end
	play ()
	s:request_stop (false, false, UI)
	wait (1.5)
	assert (save (), name .. ": not saved after stopping")
	local n, notes = 0, {}
	for r in t:playlist ():region_list ():iter () do
		n = n + 1
		if n == 1 then
			for note in ARDOUR.LuaAPI.note_list (r:to_midiregion ():model ()):iter () do
				notes[#notes + 1] = { note:note (), note:time ():to_ticks () / 3840, note:length ():to_ticks () / 3840 } -- 120 BPM, 1920 ticks a beat
			end
		end
	end
	table.sort (notes, function (a, b) return a[2] < b[2] end)
	local wrong = (n == regions and #notes == #want) and 0 or 1
	for i, note in ipairs (notes) do
		local w = want[i]
		print (string.format ("  note %d at %.2f s for %.2f s", note[1], note[2], note[3]))
		if not w or note[1] ~= w[1] or math.abs (note[2] - w[2]) > 0.3 or math.abs (note[3] - w[3]) > 0.3 then wrong = wrong + 1 end
	end
	print (string.format ("%s: regions=%d notes=%d wrong=%d", name, n, #notes, wrong))
	bad = bad + wrong
end

take ("two takes", 2, { { 60, 1, 1 }, { 60, 5.5, 0.5 }, { 64, 6.5, 1 } }, function ()
	wait (1) on (60)
	wait (0.5) assert (not save (), "saved while recording")
	wait (0.5) arm (false)
	wait (0.5) off (60)
	wait (2.5) arm (true)
	wait (0.5) on (60)
	wait (0.5) off (60)
	wait (0.5) on (64)
	wait (1)
end)

-- a click in the timeline before the take is in a region
take ("locate", 1, { { 60, 0.5, 0.5 } }, function ()
	wait (0.5) on (60)
	wait (0.5) off (60)
	wait (0.5) arm (false)
	wait (0.5) s:request_locate (48000 * 5, false, ARDOUR.LocateTransportDisposition.RollIfAppropriate, UI)
	wait (1)
end)

assert (s:locations ():auto_loop_location (), "no loop")
-- a 2 s loop: a round, part of one, armed again in the third, then the loop is switched off
take ("loop", 3, { { 60, 0.4, 0.3 }, { 62, 2.4, 0.3 }, { 64, 4.3, 0.3 }, { 65, 5.9, 0.6 } }, function ()
	wait (0.5) on (60) wait (0.3) off (60)
	wait (1.7) on (62) wait (0.3) off (62)
	wait (0.7) arm (false)
	wait (1) arm (true)
	wait (0.5) on (64) wait (0.3) off (64)
	wait (0.3) s:request_play_loop (false, false)
	wait (1) on (65)
	wait (0.6)
end, true)

-- notes across the end of the loop: none may be lost while the recording's latency passes.
-- Each is longer than a period: events in the same one get the same time here, and offs come first.
local many = {}
for i = 1, 12 do many[i] = { 60 + i, 1.4 + i * 0.1, 0.05 } end
take ("loop end", 2, many, function ()
	wait (1.45)
	for i = 1, 12 do on (60 + i) wait (0.05) off (60 + i) wait (0.05) end
	wait (0.6)
end, true)

print ("MIDI TAKES wrong=" .. bad)
assert (bad == 0)
close_session ()
