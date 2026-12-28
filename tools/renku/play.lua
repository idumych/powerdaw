-- Playback test: ardour9-lua tools/renku/play.lua [seconds] [backend]
-- A bus with a 1 kHz sine (Renku Test Tone) plays through the master bus to the
-- backend's system:playback ports; prints the session's xrun count at the end.
io.stdout:setvbuf ("no") -- keep output when a run is killed
local secs = tonumber (arg and arg[1]) or 10
local backend_name = arg and arg[2] or "Media Kit"
assert (AudioEngine:set_backend (backend_name, "", ""), "no backend " .. backend_name)

local dir = "/boot/home/play-session"
PBD.remove_directory (dir)
local s = create_session (dir, "play", 48000)
assert (s, "create_session failed")

local routes = s:new_audio_route (2, 2, ARDOUR.RouteGroup (), 1, "Tone", ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order)
local bus = routes:front ()
local tone = ARDOUR.LuaAPI.new_luaproc (s, "Renku Test Tone")
assert (not tone:isnil (), "no Renku Test Tone script")
assert (bus:add_processor_by_index (tone, 0, nil, true) == 0, "cannot add the tone")

s:reset_xrun_count ()
print (string.format ("PLAY start %d s, rate %d, period %d", secs, s:nominal_sample_rate (), s:get_block_size ()))
ARDOUR.LuaAPI.usleep (secs * 1000000)
print ("PLAY done xruns=" .. s:get_xrun_count ())
close_session ()
