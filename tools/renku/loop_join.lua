-- Audio recording that joins a long loop late (more than the capture buffer holds): ardour9-lua tools/renku/loop_join.lua
local backend = AudioEngine:set_backend ("None (Dummy)", "ardour", "") -- without a name it ignores the latency of hardware
backend:set_device_name ("Uniform White Noise")
local dir = "/boot/home/loopjoin-session"
PBD.remove_directory (dir)
local s = create_session (dir, "join", 48000)
assert (s, "create_session failed")
s:locations ():add_range (Temporal.timepos_t (0), Temporal.timepos_t (48000 * 16))
s:save_state ("", false, false, false, false, false)
close_session ()
-- there is no function here to make a range the loop
local f = io.open (dir .. "/join.ardour")
local state = f:read ("a"):gsub ("IsRangeMarker", "IsAutoLoop", 1)
f:close ()
f = io.open (dir .. "/join.ardour", "w")
f:write (state)
f:close ()
s = load_session (dir, "join")
s:cfg ():set_count_in (false)
assert (s:locations ():auto_loop_location (), "no loop")

local t = s:new_audio_track (1, 1, ARDOUR.RouteGroup (), 1, "", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true, false):front ()
local UI = ARDOUR.TransportRequestSource.TRS_UI
local function wait (secs) ARDOUR.LuaAPI.usleep (math.floor (secs * 1000000)) end
local function arm (yes) t:rec_enable_control ():set_value (yes and 1 or 0, PBD.GroupControlDisposition.NoGroup) end

s:goto_start ()
wait (0.5)
s:maybe_enable_record ()
s:request_play_loop (true, true)
wait (12)
arm (true)
wait (6)
s:request_stop (false, false, UI)
wait (2)

-- what was recorded: from 12 s to the loop's end, then from its start; each region goes on in the file where the last ended
local want = { { 12, 4 }, { 0, 2 } }
local regions, wrong, file = {}, 0, 0
for r in t:playlist ():region_list ():iter () do regions[#regions + 1] = r end
table.sort (regions, function (a, b) return a:start ():samples () < b:start ():samples () end)
for i, r in ipairs (regions) do
	local pos, len, start = r:position ():samples (), r:length ():samples (), r:start ():samples ()
	print (string.format ("  region at %.2f s for %.2f s, from %.2f s in the file", pos / 48000, len / 48000, start / 48000))
	local w = want[i]
	if not w or math.abs (pos / 48000 - w[1]) > 0.4 or math.abs (len / 48000 - w[2]) > 0.4 or start ~= file then wrong = wrong + 1 end
	file = file + len
end
if #regions ~= #want then wrong = wrong + 1 end
local have = #regions > 0 and regions[1]:source (0):length ():samples () or 0
print (string.format ("LOOP JOIN regions=%d recorded=%d in file=%d wrong=%d", #regions, file, have, wrong))
assert (wrong == 0 and have == file)
close_session ()
