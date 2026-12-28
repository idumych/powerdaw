/*
 * Media Kit loopback, to measure where the Media Kit backend puts recorded audio.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 *   g++ -O2 -o loopback tools/renku/loopback.cc -lmedia -lbe
 *   loopback NODE RATE FRAMES SECONDS [early | DELAY]
 *
 * It takes "out 1" of the node called NODE and gives it back to "in 2", like a cable
 * from a sound card's output to its input: a sample that is played at performance time
 * t comes back stamped t, in buffers of FRAMES at RATE Hz, each sent when its last
 * sample has been "captured". With "early" they are sent as soon as they are known,
 * ahead of time, as software producers do; with DELAY that many milliseconds later
 * than a sound card would, as a source that is slower than it says.
 */
#include <Application.h>
#include <Buffer.h>
#include <BufferConsumer.h>
#include <BufferGroup.h>
#include <BufferProducer.h>
#include <MediaEventLooper.h>
#include <MediaRoster.h>
#include <TimeSource.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

class Loopback : public BBufferConsumer, public BBufferProducer, public BMediaEventLooper
{
public:
	Loopback (float rate, size_t frames, bool early, bigtime_t delay)
		: BMediaNode ("Loopback test"), BBufferConsumer (B_MEDIA_RAW_AUDIO), BBufferProducer (B_MEDIA_RAW_AUDIO)
		, BMediaEventLooper (), _rate (rate), _frames (frames), _early (early), _delay (delay), _group (NULL)
		, _in_rate (0), _t0 (0), _first (0), _next_out (0), _anchored (false)
	{
		_in.destination.port = ControlPort ();
		_in.destination.id   = 0;
		_in.source           = media_source::null;
		_in.format           = Format (0, 0);
		strcpy (_in.name, "in");
		_out.source.port = ControlPort ();
		_out.source.id   = 0;
		_out.destination = media_destination::null;
		_out.format      = Format (rate, frames);
		strcpy (_out.name, "out");
	}
	~Loopback () { FreeBuffers (); }

	static media_format Format (float rate, size_t frames)
	{
		media_format f;
		f.type = B_MEDIA_RAW_AUDIO;
		f.u.raw_audio = media_raw_audio_format::wildcard;
		f.u.raw_audio.format        = media_raw_audio_format::B_AUDIO_FLOAT;
		f.u.raw_audio.byte_order    = B_MEDIA_HOST_ENDIAN;
		f.u.raw_audio.channel_count = 1;
		f.u.raw_audio.frame_rate    = rate;
		f.u.raw_audio.buffer_size   = frames * sizeof (float);
		return f;
	}

	BMediaAddOn* AddOn (int32*) const { return NULL; }

	void FreeBuffers () { Quit (); delete _group; _group = NULL; } // ends the node's thread

protected:
	void NodeRegistered ()
	{
		_in.node = _out.node = Node ();
		SetPriority (B_REAL_TIME_PRIORITY);
		SetEventLatency (500);
		Run ();
	}
	status_t HandleMessage (int32 m, const void* d, size_t s)
	{
		if (BBufferConsumer::HandleMessage (m, d, s) == B_OK || BBufferProducer::HandleMessage (m, d, s) == B_OK
		    || BMediaNode::HandleMessage (m, d, s) == B_OK) {
			return B_OK;
		}
		return B_ERROR;
	}

	void HandleEvent (const media_timed_event* e, bigtime_t, bool)
	{
		if (e->type != BTimedEventQueue::B_HANDLE_BUFFER) {
			return;
		}
		BBuffer* b = (BBuffer*) e->pointer;
		if (_out.destination == media_destination::null || SendBuffer (b, _out.source, _out.destination) != B_OK) {
			b->Recycle ();
		}
	}

	/* windowed sinc at input position x (in samples since _t0) */
	float At (double x)
	{
		const int64 c = (int64) floor (x);
		double      v = 0;
		for (int64 i = c - 31; i <= c + 32; ++i) {
			const double d = x - i;
			const double w = 0.5 + 0.5 * cos (M_PI * d / 33.);
			const double s = fabs (d) < 1e-9 ? 1. : sin (M_PI * d) / (M_PI * d);
			if (i >= _first && i - _first < (int64) _q.size ()) {
				v += _q[i - _first] * s * w;
			}
		}
		return v;
	}

	void BufferReceived (BBuffer* b)
	{
		const bigtime_t start = b->Header ()->start_time;
		const float*    d     = (const float*) b->Data ();
		const size_t    n     = b->SizeUsed () / sizeof (float);
		const double    end   = _first + _q.size ();
		if (!_anchored || fabs ((start - _t0) * _in_rate / 1e6 - end) > 1.5) { // new stream or a gap
			if (_anchored) {
				printf ("loopback: gap of %.0f samples\n", (start - _t0) * _in_rate / 1e6 - end);
			}
			_anchored = true;
			_t0       = start;
			_first = _next_out = 0;
			_q.clear ();
		}
		_q.insert (_q.end (), d, d + n);
		b->Recycle ();

		const double step = _in_rate / _rate;
		while ((_next_out + _frames) * step + 34 < _first + _q.size ()) {
			BBuffer* o = _group ? _group->RequestBuffer (_frames * sizeof (float), 0) : NULL;
			if (o) {
				float* s = (float*) o->Data ();
				for (size_t i = 0; i < _frames; ++i) {
					s[i] = At ((_next_out + i) * step);
				}
				media_header* h = o->Header ();
				h->type        = B_MEDIA_RAW_AUDIO;
				h->size_used   = _frames * sizeof (float);
				h->time_source = TimeSource ()->ID ();
				h->start_time  = _t0 + (bigtime_t) rint (1e6 * _next_out / _rate);
				if (_early) {
					if (SendBuffer (o, _out.source, _out.destination) != B_OK) {
						o->Recycle ();
					}
				} else {
					media_timed_event e (h->start_time + (bigtime_t) (1e6 * _frames / _rate) + EventLatency () + _delay,
					                     BTimedEventQueue::B_HANDLE_BUFFER, o, BTimedEventQueue::B_RECYCLE_BUFFER);
					EventQueue ()->AddEvent (e);
				}
			} else {
				printf ("loopback: no buffer\n");
			}
			_next_out += _frames;
		}
		while (_first < _next_out * step - 40 && !_q.empty ()) {
			_q.pop_front ();
			++_first;
		}
	}

	status_t AcceptFormat (const media_destination&, media_format* f)
	{
		return f->type == B_MEDIA_RAW_AUDIO && f->u.raw_audio.channel_count == 1 ? B_OK : B_MEDIA_BAD_FORMAT;
	}
	status_t GetNextInput (int32* c, media_input* i) { if (*c) return B_BAD_INDEX; *i = _in; ++*c; return B_OK; }
	void     DisposeInputCookie (int32) {}
	void     ProducerDataStatus (const media_destination&, int32, bigtime_t) {}
	status_t GetLatencyFor (const media_destination&, bigtime_t* l, media_node_id* ts)
	{
		*l  = 1000;
		*ts = TimeSource ()->ID ();
		return B_OK;
	}
	status_t Connected (const media_source& s, const media_destination&, const media_format& f, media_input* i)
	{
		_in.source = s;
		_in.format = f;
		_in_rate   = f.u.raw_audio.frame_rate;
		*i         = _in;
		return B_OK;
	}
	void     Disconnected (const media_source&, const media_destination&) { _in.source = media_source::null; }
	status_t FormatChanged (const media_source&, const media_destination&, int32, const media_format&) { return B_ERROR; }

	status_t FormatSuggestionRequested (media_type, int32, media_format* f) { *f = _out.format; return B_OK; }
	status_t FormatProposal (const media_source&, media_format* f) { *f = _out.format; return B_OK; }
	status_t FormatChangeRequested (const media_source&, const media_destination&, media_format*, int32*) { return B_ERROR; }
	status_t GetNextOutput (int32* c, media_output* o) { if (*c) return B_BAD_INDEX; *o = _out; ++*c; return B_OK; }
	status_t DisposeOutputCookie (int32) { return B_OK; }
	status_t SetBufferGroup (const media_source&, BBufferGroup*) { return B_ERROR; }
	status_t PrepareToConnect (const media_source&, const media_destination& d, media_format* f, media_source* s, char* name)
	{
		*f               = _out.format;
		_out.destination = d;
		*s               = _out.source;
		strcpy (name, _out.name);
		return B_OK;
	}
	void Connect (status_t e, const media_source&, const media_destination& d, const media_format&, char*)
	{
		_out.destination = e == B_OK ? d : media_destination::null;
		if (e == B_OK && !_group) {
			_group = new BBufferGroup (_frames * sizeof (float), 32 + (int32) (_rate / _frames));
		}
	}
	void Disconnect (const media_source&, const media_destination&) { _out.destination = media_destination::null; }
	void LateNoticeReceived (const media_source&, bigtime_t, bigtime_t) {}
	void EnableOutput (const media_source&, bool, int32*) {}

private:
	float         _rate;
	size_t        _frames;
	bool          _early;
	bigtime_t     _delay;
	media_input   _in;
	media_output  _out;
	BBufferGroup* _group;
	double        _in_rate;
	bigtime_t     _t0;       // performance time of input sample 0
	int64         _first;    // input sample at the front of _q
	int64         _next_out; // output sample the next buffer starts with
	bool          _anchored;
	std::deque<float> _q;
};

int
main (int argc, char** argv)
{
	if (argc < 5) {
		fprintf (stderr, "usage: loopback NODE RATE FRAMES SECONDS [early | DELAY]\n");
		return 1;
	}
	setvbuf (stdout, NULL, _IONBF, 0);
	BApplication   app ("application/x-vnd.renku-loopback-test");
	BMediaRoster*  r = BMediaRoster::Roster ();
	live_node_info info;
	int32          n = 1;
	if (r->GetLiveNodes (&info, &n, NULL, NULL, argv[1]) != B_OK || n < 1) {
		fprintf (stderr, "no node called %s\n", argv[1]);
		return 1;
	}
	media_node daw = info.node;
	Loopback*  node = new Loopback (atof (argv[2]), atoi (argv[3]), argc > 5 && strcmp (argv[5], "early") == 0,
	                                argc > 5 ? atoi (argv[5]) * 1000 : 0);
	r->RegisterNode (node);
	media_node ts;
	r->GetTimeSource (&ts);
	r->SetTimeSourceFor (node->Node ().node, ts.node);

	/* the sound card's input isn't wanted: it fills "in 2" as well */
	media_input in[8];
	n = 0;
	r->GetConnectedInputsFor (daw, in, 8, &n);
	for (int32 i = 0; i < n; ++i) {
		media_node from;
		media_node_id id = r->NodeIDFor (in[i].source.port);
		if (r->GetNodeFor (id, &from) == B_OK) {
			printf ("disconnect the input \"%s\": %s\n", in[i].name, strerror (r->Disconnect (id, in[i].source, daw.node, in[i].destination)));
			r->ReleaseNode (from);
		}
	}

	r->StartNode (node->Node (), 0);
	media_output out[8], o;
	media_input  i;
	media_format f;
	status_t     err = B_NAME_NOT_FOUND;
	n = 0;
	r->GetFreeInputsFor (daw, in, 8, &n);
	for (int32 k = 0; k < n; ++k) {
		if (strcmp (in[k].name, "in 2") == 0) {
			media_output mine;
			int32        c = 0;
			r->GetFreeOutputsFor (node->Node (), &mine, 1, &c);
			f   = mine.format;
			err = r->Connect (mine.source, in[k].destination, &f, &o, &i);
		}
	}
	printf ("loopback -> in 2: %s, %.0f Hz\n", strerror (err), f.u.raw_audio.frame_rate);
	if (err != B_OK) {
		return 1;
	}
	n = 0;
	err = B_NAME_NOT_FOUND;
	r->GetFreeOutputsFor (daw, out, 8, &n);
	for (int32 k = 0; k < n; ++k) {
		if (strcmp (out[k].name, "out 1") == 0) {
			media_input mine;
			int32       c = 0;
			r->GetFreeInputsFor (node->Node (), &mine, 1, &c);
			f   = out[k].format;
			err = r->Connect (out[k].source, mine.destination, &f, &o, &i);
		}
	}
	printf ("out 1 -> loopback: %s\n", strerror (err));
	if (err == B_OK) {
		snooze ((bigtime_t) (atof (argv[4]) * 1e6));
	}
	fflush (stdout);
	/* The media server drops the node when we exit, but not its buffers: the system
	 * has room for about 2,000, and no sound once they are used up. */
	r->StopNode (node->Node (), 0, true);
	node->FreeBuffers ();
	_exit (err == B_OK ? 0 : 1);
}
