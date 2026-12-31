-- Solo in sessions from Ardour 5: ardour9-lua tools/renku/old_solo.lua
-- Their solo controls are saved without the RealTime flag; solo must still mute the other tracks.
io.stdout:setvbuf ("no") -- keep output when a run is killed
local UG = PBD.GroupControlDisposition.UseGroup
AudioEngine:set_backend ("None (Dummy)", "", "")

local dir = "/boot/home/old-solo-session"
PBD.remove_directory (dir)
local s = assert (create_session (dir, "old", 48000), "create_session failed")
s:new_audio_track (1, 2, ARDOUR.RouteGroup (), 2, "", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
s:save_state ("")
close_session ()

local f = assert (io.open (dir .. "/old.ardour"))
local xml, n = f:read ("a"):gsub ('(name="solo" id="%d+" flags="Toggle),RealTime"', '%1"')
f:close ()
assert (n >= 2, "no solo controls to change")
f = assert (io.open (dir .. "/old.ardour", "w"))
f:write (xml)
f:close ()

s = assert (load_session (dir, "old"), "load_session failed")
local solo = s:get_tracks ():table ()[1]:solo_control ()
for _, on in ipairs ({ 1, 0 }) do
	solo:set_value (on, UG)
	for _ = 1, 80 do -- the process thread makes the change
		if s:soloing () == (on == 1) then break end
		ARDOUR.LuaAPI.usleep (25000)
	end
	assert (s:soloing () == (on == 1), "solo " .. on .. " had no effect")
end
print ("OLD_SOLO ok")
close_session ()
