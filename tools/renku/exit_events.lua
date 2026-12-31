-- Quitting with events the engine never got to: ardour9-lua tools/renku/exit_events.lua
-- The main thread's pool still has them at exit; that must not crash (see PerThreadPool::add_to_trash).
-- What counts is the exit code: the crash comes after the last line here.
AudioEngine:set_backend ("None (Dummy)", "", "")
local dir = "/boot/home/exit-events-session"
PBD.remove_directory (dir)
local s = assert (create_session (dir, "exit", 48000), "create_session failed")
AudioEngine:stop (false)
for i = 1, 5 do
	s:master_out ():mute_control ():set_value (i % 2, PBD.GroupControlDisposition.NoGroup)
end
close_session ()
