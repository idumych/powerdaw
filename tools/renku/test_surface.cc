/*
 * A MIDI controller for tests, without the hardware: publishes "Test controller" as a Midi
 * Kit producer and consumer, prints what it is sent, and sends what is typed as hex bytes
 * per line ("b0 07 40": the first fader of many maps to the middle).
 * g++ -o test_surface tools/renku/test_surface.cc -lbe -lmidi2
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#include <Application.h>
#include <MidiConsumer.h>
#include <MidiProducer.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

class Receiver : public BMidiLocalConsumer
{
public:
	Receiver () : BMidiLocalConsumer ("Test controller") {}
	void Data (uchar* data, size_t length, bool, bigtime_t) override
	{
		printf ("got");
		for (size_t i = 0; i < length; ++i) {
			printf (" %02x", data[i]);
		}
		printf ("\n");
	}
};

int
main ()
{
	BApplication app ("application/x-vnd.PowerDAW-test-surface");
	setvbuf (stdout, NULL, _IOLBF, 0);
	BMidiLocalProducer* out = new BMidiLocalProducer ("Test controller");
	Receiver*           in  = new Receiver;
	out->Register ();
	in->Register ();
	char line[1024];
	while (fgets (line, sizeof (line), stdin)) {
		uchar  data[256];
		size_t n = 0;
		for (char* t = strtok (line, " \n"); t && n < sizeof (data); t = strtok (NULL, " \n")) {
			data[n++] = strtoul (t, NULL, 16);
		}
		if (n > 0) {
			out->SprayData (data, n, true, 0);
		}
	}
	out->Release ();
	in->Release ();
	return 0;
}
