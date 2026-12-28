-- Records "in 2" while the session plays: ardour9-lua tools/renku/record_loopback.lua SESSION SNAPSHOT [period] [export]
-- With "export" it exports the session first, once connected.
-- Start tools/renku/loopback.cc's program when it says READY; it has 4 s to connect.
io.stdout:setvbuf ("no")
local backend = AudioEngine:set_backend ("Media Kit", "ardour", "") -- without a name, no port counts as external: latency 0
assert (backend, "no Media Kit backend")
if arg[3] then backend:set_buffer_size (tonumber (arg[3])) end
local s = load_session (arg[1], arg[2])
assert (s, "cannot load " .. arg[1])
for t in s:get_tracks ():iter () do
	t:rec_enable_control ():set_value (0, PBD.GroupControlDisposition.NoGroup)
end
local t = s:new_audio_track (1, 2, ARDOUR.RouteGroup (), 1, "Loop", ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true):front ()
t:output ():disconnect_all () -- no feedback
t:input ():disconnect_all ()
assert (t:input ():audio (0):connect ("system:capture_2") == 0, "cannot connect the input")
t:rec_enable_control ():set_value (1, PBD.GroupControlDisposition.NoGroup)
print ("READY rate " .. s:nominal_sample_rate () .. " period " .. s:get_block_size ())
ARDOUR.LuaAPI.usleep (4000000)
if arg[4] then
	local e = s:simple_export ()
	e:set_name ("before-recording")
	print ("EXPORT " .. tostring (e:run_export ()))
	ARDOUR.LuaAPI.usleep (500000)
end
print (string.format ("worst latencies: output %d, input %d samples; loop track playback %d", s:worst_output_latency (), s:worst_input_latency (), t:playback_latency (false)))
s:goto_start ()
ARDOUR.LuaAPI.usleep (500000)
print ("xruns before recording " .. s:get_xrun_count ()) -- adding a track makes some: it stops the engine for a moment
s:reset_xrun_count ()
s:maybe_enable_record ()
s:request_roll (ARDOUR.TransportRequestSource.TRS_UI)
ARDOUR.LuaAPI.usleep (8000000)
s:request_stop (false, false, ARDOUR.TransportRequestSource.TRS_UI)
repeat ARDOUR.LuaAPI.usleep (100000) until not s:collected_undo_commands ()
for r in t:to_track ():playlist ():region_list ():iter () do
	print (string.format ("REGION %s position %d start %d length %d", r:name (), r:position ():samples (), r:start ():samples (), r:length ():samples ()))
end
print ("xruns while recording " .. s:get_xrun_count ())
s:save_state ("")
close_session ()
