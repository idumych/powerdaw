-- Dropouts from changes while playing: ardour9-lua tools/renku/churn.lua [tracks] [rounds]
-- A tone plays through a session of some size while connections, plugins and tracks change.
-- Prints for each kind of change how many cycles the engine skipped (its xruns).
io.stdout:setvbuf ("no") -- keep output when a run is killed
local tracks = tonumber (arg and arg[1]) or 24
local rounds = tonumber (arg and arg[2]) or 100
assert (AudioEngine:set_backend ("Media Kit", "", ""), "no Media Kit backend")

local dir = "/boot/home/churn-session"
PBD.remove_directory (dir)
local s = create_session (dir, "churn", 48000)
assert (s, "create_session failed")

local bus = s:new_audio_route (2, 2, ARDOUR.RouteGroup (), 1, "Tone", ARDOUR.PresentationInfo.Flag.AudioBus, ARDOUR.PresentationInfo.max_order):front ()
assert (bus:add_processor_by_index (ARDOUR.LuaAPI.new_luaproc (s, "Renku Test Tone"), 0, nil, true) == 0, "cannot add the tone")

local function add_tracks (n, name)
	return s:new_audio_track (1, 2, ARDOUR.RouteGroup (), n, name, ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
end
local track = add_tracks (tracks, "Audio"):front ()
s:goto_start ()
s:request_roll (ARDOUR.TransportRequestSource.TRS_UI)
ARDOUR.LuaAPI.usleep (2000000)

local total = 0
local function measure (name, change)
	s:reset_xrun_count ()
	for i = 1, rounds do
		change (i)
		ARDOUR.LuaAPI.usleep (7000 + (i * 3701) % 20000) -- anywhere in a cycle
	end
	print (string.format ("CHURN %-12s rounds=%d xruns=%d", name, rounds, s:get_xrun_count ()))
	total = total + s:get_xrun_count ()
end

measure ("nothing", function () end)
local port = track:output ():audio (0)
local master = s:master_out ():input ():audio (0):name ()
measure ("connections", function (i)
	if i % 2 == 1 then port:disconnect_all () else port:connect (master) end
end)
local plugin
measure ("plugins", function (i)
	if i % 2 == 1 then
		plugin = ARDOUR.LuaAPI.new_luaproc (s, "Renku Test Tone")
		track:add_processor_by_index (plugin, 0, nil, true)
	else
		track:remove_processor (plugin, nil, true)
	end
end)
local added
measure ("tracks", function (i)
	if i % 2 == 1 then
		added = add_tracks (1, "Extra " .. i .. "x"):front () -- its own name: Lua keeps the ports of removed ones for a while
	else
		s:remove_route (added)
		added = nil
		collectgarbage ()
	end
end)
print ("CHURN total xruns=" .. total)
close_session ()
