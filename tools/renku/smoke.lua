-- Headless smoke test: ardour9-lua tools/renku/smoke.lua [backend] [device]
-- Creates a session, records 3 s on two tracks, saves, and checks what was captured.
local backend_name = arg and arg[1] or "None (Dummy)"
local backend = AudioEngine:set_backend (backend_name, "", "")
assert (backend, "no backend " .. backend_name)
if arg and arg[2] then backend:set_device_name (arg[2]) elseif backend_name == "None (Dummy)" then backend:set_device_name ("Sine Wave") end

local dir = "/boot/home/smoke-session"
PBD.remove_directory (dir)
local s = create_session (dir, "smoke", 48000)
assert (s, "create_session failed")

s:new_audio_track (1, 2, ARDOUR.RouteGroup (), 2, "", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
for t in s:get_tracks ():iter () do
	t:rec_enable_control ():set_value (1, PBD.GroupControlDisposition.UseGroup)
end
ARDOUR.LuaAPI.usleep (200000)
s:goto_start ()
s:maybe_enable_record ()
s:request_roll (ARDOUR.TransportRequestSource.TRS_UI)
ARDOUR.LuaAPI.usleep (3000000)
s:request_stop (false, false, ARDOUR.TransportRequestSource.TRS_UI)
repeat ARDOUR.LuaAPI.usleep (100000) until not s:collected_undo_commands ()

local regions = 0
for t in s:get_tracks ():iter () do
	for r in t:to_track ():playlist ():region_list ():iter () do
		regions = regions + 1
		print (string.format ("region %s: %.2f s", r:name (), r:length ():samples () / 48000))
	end
end
s:save_state ("")
print ("SMOKE regions=" .. regions .. " rate=" .. s:nominal_sample_rate ())
assert (regions == 2, "expected one region per track")
close_session ()
