-- Two MIDI recordings in one pass: ardour9-lua tools/renku/midi_takes.lua
-- A key is held while saving and while disarming, and another one when it stops.
local backend = AudioEngine:set_backend ("None (Dummy)", "", "")
backend:set_device_name ("Silence")
local dir = "/boot/home/miditake-session"
PBD.remove_directory (dir)
local s = create_session (dir, "takes", 48000)
assert (s, "create_session failed")

local midi = ARDOUR.ChanCount (ARDOUR.DataType ("midi"), 1)
local t = s:new_midi_track (midi, midi, true, ARDOUR.PluginInfo (), nil, ARDOUR.RouteGroup (), 1, "",
	ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, false):front ()
local _, ports = AudioEngine:get_ports (ARDOUR.DataType ("midi"), ARDOUR.PortList ())
local keys
for p in ports[2]:iter () do
	if p:name ():find ("x-virtual-keyboard", 1, true) then keys = p end
end
assert (keys, "no virtual keyboard")
t:input ():midi (0):connect (keys:name ())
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

arm (true)
wait (0.3)
s:goto_start ()
s:maybe_enable_record ()
s:request_roll (ARDOUR.TransportRequestSource.TRS_UI)
wait (1) on (60)
wait (0.5) assert (s:save_state ("", false, false, false, false, false) ~= 0, "saved while recording")
wait (0.5) arm (false) -- 60 lasts 1 s
wait (0.5) off (60)
wait (2.5) arm (true)
wait (0.5) on (60)
wait (0.5) off (60) -- 0.5 s
wait (0.5) on (64)
wait (1) s:request_stop (false, false, ARDOUR.TransportRequestSource.TRS_UI) -- 64 lasts 1 s
wait (1.5)
assert (s:save_state ("", false, false, false, false, false) == 0, "not saved after stopping")

local regions, notes, bad = 0, {}, 0
for r in t:playlist ():region_list ():iter () do
	regions = regions + 1
	if regions == 1 then
		for n in ARDOUR.LuaAPI.note_list (r:to_midiregion ():model ()):iter () do
			notes[#notes + 1] = { n:note (), n:time ():to_ticks () / 3840, n:length ():to_ticks () / 3840 } -- 120 BPM, 1920 ticks a beat
		end
	end
end
table.sort (notes, function (a, b) return a[2] < b[2] end)
local want = { { 60, 1, 1 }, { 60, 5.5, 0.5 }, { 64, 6.5, 1 } }
for i, n in ipairs (notes) do
	print (string.format ("note %d at %.2f s for %.2f s", n[1], n[2], n[3]))
	local w = want[i]
	if not w or n[1] ~= w[1] or math.abs (n[2] - w[2]) > 0.3 or math.abs (n[3] - w[3]) > 0.3 then bad = bad + 1 end
end
print (string.format ("MIDI TAKES regions=%d notes=%d wrong=%d", regions, #notes, bad))
assert (regions == 2 and #notes == #want and bad == 0)
close_session ()
