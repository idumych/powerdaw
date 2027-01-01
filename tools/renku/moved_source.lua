-- Files that a session has with a full path: ardour9-lua tools/renku/moved_source.lua
-- Gone from there, but in the session's audiofiles folder: that one is used. Still there: it stays external.
io.stdout:setvbuf ("no") -- keep output when a run is killed
AudioEngine:set_backend ("None (Dummy)", "", "")
local dir, outside = "/boot/home/moved-source-session", "/boot/home/moved-source-files"
PBD.remove_directory (dir)
os.execute ("mkdir -p " .. outside)
assert (create_session (dir, "moved", 48000), "create_session failed"):save_state ("")
close_session ()

local function wav (path)
	local data = string.rep ("\0\1", 4800)
	local f = assert (io.open (path, "wb"))
	f:write (string.pack ("<c4I4c4c4I4I2I2I4I4I2I2c4I4", "RIFF", 36 + #data, "WAVE", "fmt ", 16, 1, 1, 48000, 96000, 2, 16, "data", #data), data)
	f:close ()
end
local inside = dir .. "/interchange/moved-source-session/audiofiles/"
os.remove (outside .. "/gone.wav")
wav (inside .. "gone.wav")
wav (inside .. "kept.wav")
wav (outside .. "/kept.wav")

local f = assert (io.open (dir .. "/moved.ardour"))
local xml = f:read ("a")
f:close ()
local sources = "<Sources>"
for id, name in pairs ({ [900001] = "gone.wav", [900002] = "kept.wav" }) do
	sources = sources .. string.format ('<Source name="%s" type="audio" flags="" id="%d" channel="0" origin="%s/%s" gain="1"/>', name, id, outside, name)
end
local n
xml, n = xml:gsub ("<Sources/>", sources .. "</Sources>")
assert (n == 1, "no empty list of sources to fill")
f = assert (io.open (dir .. "/moved.ardour", "w"))
f:write (xml)
f:close ()

local function check (s, id, path, origin)
	local file = s:source_by_id (PBD.ID (id)):to_filesource ()
	assert (not file:isnil (), "source " .. id .. " is missing")
	assert (file:path () == path and file:origin () == origin, file:path () .. ", origin " .. file:origin ())
end
for _ = 1, 2 do -- and again as it was saved
	local s = assert (load_session (dir, "moved"), "load_session failed")
	check (s, "900001", inside .. "gone.wav", "gone.wav")
	check (s, "900002", outside .. "/kept.wav", outside .. "/kept.wav")
	s:save_state ("")
	close_session ()
end
print ("MOVED_SOURCE ok")
