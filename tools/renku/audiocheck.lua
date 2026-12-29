-- A short test of this computer's sound card through the Media Kit backend; powerdaw-diagnose runs it:
--   ardour9-lua audiocheck.lua FOLDER_FOR_A_TEMPORARY_SESSION
-- Records the inputs for a few seconds, then plays four chirps and records them back: with a
-- cable from output to input, or a microphone beside the speaker, it tells how far recorded
-- audio lands from where it was heard. Prints levels, latencies and xruns, not audio.
io.stdout:setvbuf ("no") -- keep output when a run is killed
local function say (text) print ("CHECK " .. text) end -- apart from what the engine prints
local dir = assert (arg[1], "no folder")
local secs = 7
local max_inputs = 8 -- shortcut: the first 8 are tested; raise it when a bigger card has to be tested

local function sleep (s) ARDOUR.LuaAPI.usleep (math.floor (s * 1000000)) end
local function db (x) return x > 0 and string.format ("%.1f dBFS", 20 * math.log (x, 10)) or "digital silence" end

local backend = AudioEngine:set_backend ("Media Kit", "ardour", "") -- without a name, no port counts as external: latency 0
if not backend or backend:isnil () then say ("PROBLEM: there is no Media Kit backend") os.exit (1) end
backend:set_sample_rate (48000) -- as in a new session; the Media Kit converts
local s = create_session (dir, "check", 48000)
if not s then say ("PROBLEM: the audio engine did not start") os.exit (1) end
local rate = s:nominal_sample_rate ()
local function ms (samples) return string.format ("%d samples (%.1f ms)", samples, 1000 * samples / rate) end

local _, found = s:engine ():get_backend_ports ("", ARDOUR.DataType ("audio"), ARDOUR.PortFlags.IsOutput | ARDOUR.PortFlags.IsPhysical, C.StringVector ())
local ports = {}
for p in found[4]:iter () do ports[#ports + 1] = p end
say (string.format ("engine: %d Hz, buffers of %s, %d inputs", rate, ms (s:get_block_size ()), #ports))

local none = PBD.GroupControlDisposition.NoGroup
local lists = {} -- front () refers into its list, so the list has to stay
local function new_track (name)
	local list = s:new_audio_track (1, 2, ARDOUR.RouteGroup (), 1, name, ARDOUR.PresentationInfo.max_order, ARDOUR.TrackMode.Normal, true)
	lists[#lists + 1] = list
	local t = list:front ()
	sleep (0.3) -- the engine connects new tracks in a thread of its own
	t:input ():disconnect_all ()
	return t
end
local signal = new_track ("Signal")
local tracks = {}
for i = 1, math.min (#ports, max_inputs) do
	local t = new_track ("In " .. i)
	t:output ():disconnect_all () -- what comes in is never played: no feedback
	t:input ():audio (0):connect (ports[i])
	tracks[i] = t
end

local function arm (t, on) t:rec_enable_control ():set_value (on and 1 or 0, none) end
local function record () -- returns the xruns
	sleep (0.5)
	s:goto_start ()
	sleep (0.5)
	s:reset_xrun_count () -- adding tracks and locating may make some
	s:maybe_enable_record ()
	s:request_roll (ARDOUR.TransportRequestSource.TRS_UI)
	sleep (secs)
	local xruns = s:get_xrun_count ()
	s:request_stop (false, false, ARDOUR.TransportRequestSource.TRS_UI)
	for _ = 1, 100 do
		sleep (0.1)
		if not s:collected_undo_commands () then break end
	end
	return xruns
end
local function newest (t) -- the last region recorded on t
	local last
	for r in t:to_track ():playlist ():region_list ():iter () do
		if not last or r:to_stateful ():id ():to_s () + 0 > last:to_stateful ():id ():to_s () + 0 then last = r end
	end
	return last
end
local function samples (r) -- a table of its audio, and its place on the timeline
	local n = r:length ():samples ()
	local shm = ARDOUR.DSP.DspShm (n)
	r:to_audioregion ():to_readable ():read (shm:to_float (0), 0, n, 0)
	return shm:to_float (0):get_table (n), r:position ():samples ()
end

-- 1. what comes in while nothing plays
arm (signal, true)
for _, t in ipairs (tracks) do arm (t, true) end
local xruns = record ()
say (string.format ("recorded %d s with nothing playing: %d xruns", secs, xruns))
for i, t in ipairs (tracks) do
	local r = newest (t)
	if not r then
		say (string.format ("input %d: PROBLEM: nothing was recorded", i))
	else
		local a = samples (r)
		local peak, sum, dc = 0, 0, 0
		for _, x in ipairs (a) do
			peak = math.max (peak, math.abs (x))
			sum = sum + x * x
			dc = dc + x
		end
		say (string.format ("input %d: loudest %s, average %s, offset %.4f%s", i, db (peak), db (math.sqrt (sum / #a)), dc / #a,
			peak >= 0.999 and ": PROBLEM: it clips, turn the input down" or ""))
	end
end

-- 2. put four chirps into the file the first track recorded, and play them
local r = newest (signal)
if not r then say ("PROBLEM: no test signal, as nothing was recorded") close_session () os.exit (1) end
local chirp = {}
local n = math.floor (rate * 0.03)
for i = 1, n do
	local t = (i - 1) / rate
	chirp[i] = 0.25 * math.sin (2 * math.pi * (500 + 5500 / 0.06 * t) * t) * math.sin (math.pi * (i - 1) / (n - 1)) ^ 2 -- 500 to 6000 Hz
end
local starts = {}
for i = 1, 4 do starts[i] = math.floor (rate * (0.6 + 1.3 * i)) end
local f = assert (io.open (r:source (0):to_filesource ():path (), "r+b"))
local head = f:read (4096)
local data = assert (head:find ("data", 1, true), "no data in the file") + 7 -- 0-based offset of the samples
assert (string.unpack ("<I2", head, head:find ("fmt ", 1, true) + 32) == 3 or string.unpack ("<I2", head, head:find ("fmt ", 1, true) + 22) == 32, "not a float file")
f:seek ("set", data)
f:write (string.rep ("\0", 4 * r:length ():samples ()))
for _, at in ipairs (starts) do
	f:seek ("set", data + 4 * (at - r:position ():samples ()))
	for _, x in ipairs (chirp) do f:write (string.pack ("<f", x)) end
end
f:close ()
arm (signal, false)
s:request_locate (rate * 3600, false, ARDOUR.LocateTransportDisposition.MustStop, ARDOUR.TransportRequestSource.TRS_UI) -- so that it reads the file again
sleep (1)
xruns = record ()
say (string.format ("played four chirps and recorded: %d xruns", xruns))
say ("latency the engine allows for: output " .. ms (s:worst_output_latency ()) .. ", input " .. ms (s:worst_input_latency ()))

-- 3. look for them in what came back
local heard = false
local energy = 0
for _, x in ipairs (chirp) do energy = energy + x * x end
local from, to = -math.floor (rate * 0.3), math.floor (rate * 0.6)
for i, t in ipairs (tracks) do
	local r = newest (t)
	if r then
		local a, position = samples (r)
		local list, good, level, sure = {}, {}, 0, 0
		for k, at in ipairs (starts) do
			local best, where, sq = 0, 0, 0
			for lag = from, to do
				-- every third sample first, the exact place after that
				if lag % 3 == 0 then
					local o, c = at + lag - position, 0
					for j = 1, n, 3 do c = c + (a[o + j] or 0) * chirp[j] end
					if math.abs (c) > math.abs (best) then best, where = c, lag end
				end
			end
			local coarse = where
			best = 0
			for lag = coarse - 3, coarse + 3 do
				local o, c = at + lag - position, 0
				for j = 1, n do c = c + (a[o + j] or 0) * chirp[j] end
				if math.abs (c) > math.abs (best) then best, where = c, lag end
			end
			for j = 1, n do local x = a[at + where - position + j] or 0 sq = sq + x * x end
			local match = sq > 0 and math.abs (best) / math.sqrt (sq * energy) or 0 -- 1: the very same sound
			list[k] = string.format ("%+d (%.0f%% alike)", where, 100 * match)
			if match > 0.3 then -- noise alone stayed under 0.2 in a simulation; a room's echo lowers it
				sure = sure + (match > 0.6 and 1 or 0)
				good[#good + 1] = where
				level = math.max (level, math.abs (best) / energy)
			end
		end
		table.sort (good)
		local spread = #good > 0 and good[#good] - good[1] or 0
		if #good >= 3 and (sure >= 3 or spread < rate * 0.005) then
			heard = true
			say (string.format ("input %d: heard the chirps %s from where they were played, at %s", i, ms (good[(#good + 1) // 2]), db (level * 0.25)))
			if spread > rate * 0.002 then
				say (string.format ("input %d: PROBLEM: not all by the same distance, they are up to %s apart", i, ms (spread)))
			end
		else
			say (string.format ("input %d: didn't hear the chirps", i))
		end
		say ("         each one: " .. table.concat (list, ", "))
	end
end
say (heard and "loopback: yes" or "loopback: none found (no cable or microphone in reach, or the input is off)")
close_session ()
say ("audio check finished")
