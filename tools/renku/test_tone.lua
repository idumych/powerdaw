ardour {
	["type"]    = "dsp",
	name        = "Renku Test Tone",
	category    = "Utility",
	license     = "GPLv2",
	author      = "Ardour for Renku OS",
	description = [[Replaces its input with a 1 kHz sine at -12 dBFS (backend tests)]]
}

function dsp_ioconfig ()
	return { { audio_in = -1, audio_out = -1 } }
end

function dsp_init (rate)
	step = 2 * math.pi * 1000 / rate
	phase = 0
end

function dsp_run (ins, outs, n_samples)
	local a = {}
	local p = phase
	for s = 1, n_samples do
		a[s] = 0.25 * math.sin (p)
		p = p + step
	end
	phase = p % (2 * math.pi)
	for c = 1, #outs do
		outs[c]:set_table (a, n_samples)
	end
end
