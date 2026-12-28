/*
 * Prints what the Media Kit and the Midi Kit have: the system's audio input, output,
 * mixer and clock, every node with its connections, formats and latencies, the sound
 * card's settings as in Media preferences, and the MIDI endpoints. powerdaw-diagnose runs it. It changes nothing.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 *   g++ -O2 -o mediainfo tools/renku/mediainfo.cc -lmedia -lmidi2 -lbe
 */
#include <Application.h>
#include <MediaAddOn.h>
#include <MediaRoster.h>
#include <MidiEndpoint.h>
#include <MidiRoster.h>
#include <ParameterWeb.h>
#include <String.h>
#include <TimeSource.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

static const int32 kMax = 128; // nodes, and connections of a node

static BString
Format (media_format const& f)
{
	BString s;
	if (f.type != B_MEDIA_RAW_AUDIO) {
		s.SetToFormat ("not raw audio (type %d)", (int) f.type);
		return s;
	}
	media_raw_audio_format const& a = f.u.raw_audio;
	const char* sample = "any format";
	switch (a.format) {
		case media_raw_audio_format::B_AUDIO_UCHAR: sample = "uint8"; break;
		case media_raw_audio_format::B_AUDIO_SHORT: sample = "int16"; break;
		case media_raw_audio_format::B_AUDIO_INT:   sample = "int32"; break;
		case media_raw_audio_format::B_AUDIO_FLOAT: sample = "float"; break;
	}
	s.SetToFormat ("%g Hz, %d channels, %s", a.frame_rate, (int) a.channel_count, sample);
	const size_t frame = (a.format & 0xf) * a.channel_count;
	if (a.buffer_size && frame) {
		BString b;
		b.SetToFormat (", buffers of %d frames", (int) (a.buffer_size / frame));
		s << b;
		if (a.frame_rate > 0) {
			b.SetToFormat (" (%.1f ms)", 1000. * (a.buffer_size / frame) / a.frame_rate);
			s << b;
		}
	}
	return s;
}

static void
PrintDefault (const char* what, status_t err, media_node const& node)
{
	live_node_info info;
	if (err != B_OK) {
		printf ("%-13s none (%s)\n", what, strerror (err));
	} else if (BMediaRoster::Roster ()->GetLiveNodeInfo (node, &info) == B_OK) {
		printf ("%-13s %d \"%s\"\n", what, (int) node.node, info.name);
	} else {
		printf ("%-13s %d\n", what, (int) node.node);
	}
}

/* what Media preferences shows for it: volumes, sources, sample rate, buffer size */
static void
PrintSettings (media_node const& n)
{
	BParameterWeb* web = NULL;
	if (BMediaRoster::Roster ()->GetParameterWebFor (n, &web) != B_OK || !web) {
		return;
	}
	for (int32 i = 0; i < web->CountParameters (); ++i) {
		BParameter* p = web->ParameterAt (i);
		if (p->Type () == BParameter::B_NULL_PARAMETER) {
			continue;
		}
		printf ("  setting %s%s%s%s: ", p->Group () && p->Group ()->Name () ? p->Group ()->Name () : "", p->Group () ? ", " : "",
		        p->Name (), p->Flags () & B_ADVANCED_PARAMETER ? " (advanced)" : "");
		char      raw[256];
		bigtime_t when = 0;
		size_t    size = sizeof (raw);
		if (p->GetValue (raw, &size, &when) != B_OK) {
			printf ("can't be read\n");
		} else if (p->Type () == BParameter::B_DISCRETE_PARAMETER) {
			BDiscreteParameter* d     = static_cast<BDiscreteParameter*> (p);
			const int32         value = *(int32*)raw;
			const char*         name  = NULL;
			for (int32 k = 0; k < d->CountItems (); ++k) {
				if (d->ItemValueAt (k) == value) {
					name = d->ItemNameAt (k);
				}
			}
			if (name) {
				printf ("%s\n", name);
			} else {
				printf ("%d\n", (int) value);
			}
		} else if (p->Type () == BParameter::B_CONTINUOUS_PARAMETER) {
			for (size_t k = 0; k < size / sizeof (float); ++k) {
				printf ("%s%g", k ? " / " : "", ((float*)raw)[k]);
			}
			printf (" %s\n", p->Unit () ? p->Unit () : "");
		} else {
			printf ("text\n");
		}
	}
	delete web;
}

static void
PrintNode (live_node_info const& info)
{
	BMediaRoster* r = BMediaRoster::Roster ();
	media_node const& n = info.node;
	printf ("\n%d \"%s\"%s%s%s%s\n", (int) n.node, info.name,
	        n.kind & B_BUFFER_PRODUCER ? " producer" : "", n.kind & B_BUFFER_CONSUMER ? " consumer" : "",
	        n.kind & B_TIME_SOURCE ? " clock" : "", n.kind & B_PHYSICAL_INPUT || n.kind & B_PHYSICAL_OUTPUT ? " hardware" : "");

	bigtime_t latency = 0;
	if (n.kind & B_BUFFER_PRODUCER && r->GetLatencyFor (n, &latency) == B_OK) {
		printf ("  latency %.1f ms", latency / 1000.);
		uint32 flags = 0;
		if (r->GetInitialLatencyFor (n, &latency, &flags) == B_OK) {
			printf (", at start %.1f ms", latency / 1000.);
		}
		printf ("\n");
	}
	if (n.kind & B_TIME_SOURCE) {
		BTimeSource* t = r->MakeTimeSourceFor (n);
		if (t) {
			/* how fast it runs beside the computer's own clock, and how evenly: the nodes
			 * wake up by it, so a clock that jumps by more than a buffer makes dropouts */
			const int n = 600;
			double    x[n], y[n], sx = 0, sy = 0, sxx = 0, sxy = 0;
			const bigtime_t start = system_time (), p0 = t->Now ();
			for (int i = 0; i < n; ++i) {
				const bigtime_t before = system_time ();
				const bigtime_t p      = t->Now ();
				x[i] = (before + system_time ()) / 2. - start;
				y[i] = p - p0 - x[i];
				sx += x[i], sy += y[i], sxx += x[i] * x[i], sxy += x[i] * y[i];
				snooze (5000);
			}
			const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx), at0 = (sy - slope * sx) / n;
			double       low = 0, high = 0;
			for (int i = 0; i < n; ++i) {
				low  = std::min (low, y[i] - at0 - slope * x[i]);
				high = std::max (high, y[i] - at0 - slope * x[i]);
			}
			printf ("  clock %s, %.5f s per second, wanders from %.2f to %+.2f ms\n", t->IsRunning () ? "running" : "stopped", 1 + slope, low / 1000, high / 1000);
			if (t->IsRunning () && (slope < -0.01 || slope > 0.01 || high - low > 20000)) {
				printf ("  PROBLEM: this clock doesn't keep time: its sound breaks up or has the wrong speed\n");
			}
			t->Release ();
		}
	}
	if (n.kind & (B_PHYSICAL_INPUT | B_PHYSICAL_OUTPUT)) {
		PrintSettings (n);
	}
	int32 count = 0;
	if (n.kind & B_BUFFER_CONSUMER) {
		static media_input in[kMax];
		if (r->GetAllInputsFor (n, in, kMax, &count) == B_OK) {
			for (int32 i = 0; i < count; ++i) {
				printf ("  input  \"%s\" %s: %s\n", in[i].name, in[i].source == media_source::null ? "free" : "in use", Format (in[i].format).String ());
			}
		}
	}
	if (n.kind & B_BUFFER_PRODUCER) {
		static media_output out[kMax];
		if (r->GetAllOutputsFor (n, out, kMax, &count) == B_OK) {
			for (int32 i = 0; i < count; ++i) {
				printf ("  output \"%s\" %s: %s\n", out[i].name, out[i].destination == media_destination::null ? "free" : "in use", Format (out[i].format).String ());
			}
		}
	}
}

int
main ()
{
	setvbuf (stdout, NULL, _IOLBF, 0); // what was found stays when this is stopped
	BApplication app ("application/x-vnd.renku-powerdaw-mediainfo");

	printf ("MIDI endpoints:\n");
	int32         id = 0;
	BMidiEndpoint* e;
	int           found = 0;
	while ((e = BMidiRoster::NextEndpoint (&id)) != NULL) {
		printf ("  %d \"%s\" %s\n", (int) id, e->Name (), e->IsProducer () ? "sends (a keyboard or program)" : "receives (a synth or program)");
		e->Release ();
		++found;
	}
	if (!found) {
		printf ("  none\n");
	}

	status_t      err = B_OK;
	BMediaRoster* r   = BMediaRoster::Roster (&err);
	if (!r) {
		printf ("\nThe media server isn't running (%s)\n", strerror (err));
		return 1;
	}
	printf ("\nThe system's audio nodes:\n");
	media_node n;
	PrintDefault ("audio input", r->GetAudioInput (&n), n);
	PrintDefault ("audio output", r->GetAudioOutput (&n), n);
	PrintDefault ("mixer", r->GetAudioMixer (&n), n);
	PrintDefault ("clock", r->GetTimeSource (&n), n);

	static live_node_info nodes[kMax];
	int32                 count = kMax;
	err = r->GetLiveNodes (nodes, &count);
	if (err != B_OK) {
		printf ("\nThe nodes can't be listed (%s)\n", strerror (err));
		return 1;
	}
	printf ("\nAll %d nodes:\n", (int) count);
	for (int32 i = 0; i < std::min (count, kMax); ++i) {
		PrintNode (nodes[i]);
	}
	return 0;
}
