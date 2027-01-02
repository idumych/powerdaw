-- Disconnecting ports while the engine announces changes: ardour9-lua tools/renku/connect_race.lua
-- The two threads must not wait for each other's lock (see BackendPort::disconnect_all); then this hangs.
io.stdout:setvbuf ("no") -- keep output when a run is killed
AudioEngine:set_backend ("None (Dummy)", "", "")
local dir = "/boot/home/connect-race-session"
PBD.remove_directory (dir)
local s = assert (create_session (dir, "race", 48000), "create_session failed")
s:new_audio_track (2, 2, ARDOUR.RouteGroup (), 1, "", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
local port = s:get_tracks ():table ()[1]:output ():audio (0)
local master = s:master_out ():input ()
for i = 1, 1000 do
	port:connect (master:audio (0):name ())
	port:connect (master:audio (1):name ())
	port:disconnect_all ()
	if i % 100 == 0 then print ("round " .. i) end -- slow, or stuck?
end
print ("CONNECT_RACE ok")
close_session ()
