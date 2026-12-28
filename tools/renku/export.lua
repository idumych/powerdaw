-- Export test: ardour9-lua tools/renku/export.lua SESSION_FOLDER SNAPSHOT [backend]
-- Exports the session range with the shipped presets to SESSION_FOLDER/export and
-- prints how much faster than real time each one was. mp3 needs the package ffmpeg6_tools.
io.stdout:setvbuf ("no") -- keep output when a run is killed
local dir, snap = arg[1], arg[2]
local backend_name = arg[3] or "Media Kit"
assert (AudioEngine:set_backend (backend_name, "ardour", ""), "no backend " .. backend_name)
local s = load_session (dir, snap)
assert (s, "cannot load " .. dir)

local presets = {
	{ "wav",       "75969a1c-3133-4694-864b-a1fa50e43348" },
	{ "cd",        "df340c53-88b5-4342-a1c8-58e0704872ea" },
	{ "flac",      "e379c6d0-9761-413a-86fd-91bf19655dbd" },
	{ "ogg",       "a83019f9-858e-4b69-8cc2-8d0487003d14" },
	{ "ogg+flac",  "1b66de13-b1e6-4636-88ff-78db4672a393" },
	{ "cd+ogg+flac", "46a07add-07b8-449b-ba91-c7e705adb1c4" },
	{ "mp3",       "568b42e6-4436-40d6-b2db-a26dd0029d0f" },
	{ "streaming", "44c931f0-3989-4304-b16d-1984c7e00042" },
}
local range = s:locations ():session_range_location ()
local secs = (range:_end ():samples () - range:start ():samples ()) / s:nominal_sample_rate ()
for _, p in ipairs (presets) do
	local e = s:simple_export ()
	assert (e:set_preset (p[2]), "no preset " .. p[1])
	e:set_name (p[1])
	local t0 = ARDOUR.LuaAPI.monotonic_time ()
	local ok = e:run_export ()
	local t = (ARDOUR.LuaAPI.monotonic_time () - t0) / 1e6
	print (string.format ("EXPORT %-12s %s %.1f s of audio in %.2f s: %.1fx", p[1], tostring (ok), secs, t, secs / t))
end
close_session ()
