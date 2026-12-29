/*
 * A sound card with many channels, for testing the Media Kit backend without one.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 *   g++ -O2 -o test_card tools/renku/test_card.cc -lmedia -lbe
 *   test_card CHANNELS PER_CONNECTION SECONDS [LAG]
 *
 * It registers a node with CHANNELS inputs, PER_CONNECTION of them on each connection,
 * then each of them again by itself, as Renku's own driver node does, and as many outputs,
 * all on one connection, and makes it the system's audio input and output while it runs. Its output
 * channel n carries a tone of n * 200 Hz. Once something calls itself Ardour or PowerDAW,
 * it connects that node's "out 1-N" to its own input, and at the end
 * prints the tone and level each input channel received. Every other connection, from the
 * first, has time stamps LAG frames too early, as Renku's own node does by whole buffers.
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
#include <vector>

static const float  kRate   = 48000;
static const size_t kFrames = 1024;

class TestCard : public BBufferConsumer, public BBufferProducer, public BMediaEventLooper
{
public:
	TestCard (int channels, int per, int lag)
		: BMediaNode ("Test card"), BBufferConsumer (B_MEDIA_RAW_AUDIO), BBufferProducer (B_MEDIA_RAW_AUDIO)
		, BMediaEventLooper (), _start (0), _frames (0), _lag (lag), _heard (channels)
	{
		AddNodeKind (B_PHYSICAL_INPUT | B_PHYSICAL_OUTPUT);
		const int buses = channels / per;
		for (int i = 0; i < buses + (per > 1 ? channels : 0); ++i) {
			const int count = i < buses ? per : 1;
			_first.push_back (i < buses ? i * per : i - buses);
			media_output o;
			o.source.port = ControlPort ();
			o.source.id   = i;
			o.destination = media_destination::null;
			o.format      = Format (count);
			sprintf (o.name, i < buses ? "input %d" : "capture %d", i < buses ? i : i - buses + 1);
			_outs.push_back (o);
			_groups.push_back (new BBufferGroup (kFrames * count * sizeof (float), 8));
		}
		_in.destination.port = ControlPort ();
		_in.destination.id   = 0;
		_in.source           = media_source::null;
		_in.format           = Format (channels);
		strcpy (_in.name, "outputs");
	}
	~TestCard () { FreeBuffers (); }
	void FreeBuffers () // ends the node's thread
	{
		Quit ();
		for (size_t i = 0; i < _groups.size (); ++i) {
			delete _groups[i];
		}
		_groups.clear ();
	}

	static media_format Format (int channels)
	{
		media_format f;
		f.type = B_MEDIA_RAW_AUDIO;
		f.u.raw_audio = media_raw_audio_format::wildcard;
		f.u.raw_audio.format        = media_raw_audio_format::B_AUDIO_FLOAT;
		f.u.raw_audio.byte_order    = B_MEDIA_HOST_ENDIAN;
		f.u.raw_audio.channel_count = channels;
		f.u.raw_audio.frame_rate    = kRate;
		f.u.raw_audio.buffer_size   = kFrames * channels * sizeof (float);
		return f;
	}

	/* the strongest of the tones in what each channel got, in the second that ended two
	 * seconds before the last sample: the session is closing after that */
	void Report () const
	{
		for (size_t c = 0; c < _heard.size (); ++c) {
			std::vector<float> const& h = _heard[c];
			const size_t end = h.size () > 3 * kRate ? h.size () - 2 * (size_t) kRate : h.size ();
			const size_t n = std::min (end, (size_t) kRate);
			int    best = 0;
			double level = 0, all = 0;
			for (size_t t = 1; t <= _heard.size () && n; ++t) {
				double re = 0, im = 0;
				for (size_t s = 0; s < n; ++s) {
					const double p = 2 * M_PI * 200 * t * s / kRate;
					re += h[end - n + s] * cos (p);
					im += h[end - n + s] * sin (p);
				}
				const double a = 2 * sqrt (re * re + im * im) / n;
				all += a;
				if (a > level) {
					level = a;
					best  = t;
				}
			}
			printf ("output channel %zu: %zu samples, tone of input %d at %.4f, others %.4f\n", c + 1, h.size (), best, level, all - level);
		}
	}

	BMediaAddOn* AddOn (int32*) const { return NULL; }

protected:
	void NodeRegistered ()
	{
		for (size_t i = 0; i < _outs.size (); ++i) {
			_outs[i].node = Node ();
		}
		_in.node = Node ();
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
	bigtime_t At (int64 frames) const { return _start + (bigtime_t) (frames * 1e6 / kRate); }

	void HandleEvent (const media_timed_event* e, bigtime_t, bool)
	{
		if (e->type == BTimedEventQueue::B_START) {
			_start = e->event_time;
		} else if (e->type != BTimedEventQueue::B_HANDLE_BUFFER) {
			return;
		} else {
			for (size_t i = 0; i < _outs.size (); ++i) {
				BBuffer* b = _outs[i].destination == media_destination::null ? NULL
				             : _groups[i]->RequestBuffer (_outs[i].format.u.raw_audio.buffer_size, 0);
				if (!b) {
					continue;
				}
				float* d = (float*) b->Data ();
				const int count = _outs[i].format.u.raw_audio.channel_count;
				for (size_t s = 0; s < kFrames; ++s) {
					for (int c = 0; c < count; ++c) {
						*d++ = 0.25 * sin (2 * M_PI * 200 * (_first[i] + c + 1) * ((_frames + s) % (int64) kRate) / kRate);
					}
				}
				b->Header ()->type        = B_MEDIA_RAW_AUDIO;
				b->Header ()->size_used   = _outs[i].format.u.raw_audio.buffer_size;
				b->Header ()->time_source = TimeSource ()->ID ();
				b->Header ()->start_time  = At (_frames - (i % 2 == 0 ? _lag : 0));
				if (SendBuffer (b, _outs[i].source, _outs[i].destination) != B_OK) {
					b->Recycle ();
				}
			}
			_frames += kFrames;
		}
		/* when the buffer's last sample has been "captured" */
		EventQueue ()->AddEvent (media_timed_event (At (_frames + kFrames), BTimedEventQueue::B_HANDLE_BUFFER));
	}

	void BufferReceived (BBuffer* b)
	{
		const float* d     = (const float*) b->Data ();
		for (size_t s = 0; s < b->SizeUsed () / sizeof (float); ++s) {
			_heard[s % _heard.size ()].push_back (d[s]);
		}
		b->Recycle ();
	}
	status_t AcceptFormat (const media_destination&, media_format* f)
	{
		return f->type == B_MEDIA_RAW_AUDIO && f->u.raw_audio.channel_count == _heard.size () ? B_OK : B_MEDIA_BAD_FORMAT;
	}
	status_t GetNextInput (int32* c, media_input* i)
	{
		if ((*c)++) return B_BAD_INDEX;
		*i = _in;
		return B_OK;
	}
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
		*i = _in;
		return B_OK;
	}
	void     Disconnected (const media_source&, const media_destination&) { _in.source = media_source::null; }
	status_t FormatChanged (const media_source&, const media_destination&, int32, const media_format&) { return B_ERROR; }

	status_t FormatSuggestionRequested (media_type, int32, media_format* f) { *f = _outs[0].format; return B_OK; }
	status_t FormatProposal (const media_source& s, media_format* f) { *f = _outs[s.id].format; return B_OK; }
	status_t FormatChangeRequested (const media_source&, const media_destination&, media_format*, int32*) { return B_ERROR; }
	status_t GetNextOutput (int32* c, media_output* o)
	{
		if (*c >= (int32) _outs.size ()) return B_BAD_INDEX;
		*o = _outs[(*c)++];
		return B_OK;
	}
	status_t DisposeOutputCookie (int32) { return B_OK; }
	status_t SetBufferGroup (const media_source&, BBufferGroup*) { return B_ERROR; }
	status_t PrepareToConnect (const media_source& w, const media_destination& d, media_format* f, media_source* s, char* name)
	{
		*f                     = _outs[w.id].format;
		_outs[w.id].destination = d;
		*s                     = _outs[w.id].source;
		strcpy (name, _outs[w.id].name);
		return B_OK;
	}
	void Connect (status_t e, const media_source& s, const media_destination& d, const media_format&, char*)
	{
		_outs[s.id].destination = e == B_OK ? d : media_destination::null;
	}
	void Disconnect (const media_source& s, const media_destination&) { _outs[s.id].destination = media_destination::null; }
	void LateNoticeReceived (const media_source&, bigtime_t, bigtime_t) {}
	void EnableOutput (const media_source&, bool, int32*) {}

private:
	bigtime_t _start;
	int64     _frames;
	int       _lag;
	std::vector<media_output>  _outs;
	std::vector<int>           _first; // channel on each of them
	media_input                _in;
	std::vector<BBufferGroup*> _groups;
	std::vector<std::vector<float> > _heard;
};

int
main (int argc, char** argv)
{
	if (argc < 4 || atoi (argv[2]) < 1 || atoi (argv[1]) < atoi (argv[2])) {
		fprintf (stderr, "usage: test_card CHANNELS PER_CONNECTION SECONDS [LAG]\n");
		return 1;
	}
	setvbuf (stdout, NULL, _IONBF, 0);
	BApplication  app ("application/x-vnd.renku-test-card");
	BMediaRoster* r    = BMediaRoster::Roster ();
	TestCard*     card = new TestCard (atoi (argv[1]), atoi (argv[2]), argc > 4 ? atoi (argv[4]) : 0);
	r->RegisterNode (card);
	media_node ts, old_in, old_out;
	r->GetTimeSource (&ts);
	r->SetTimeSourceFor (card->Node ().node, ts.node);
	const bool had_in  = r->GetAudioInput (&old_in) == B_OK;
	const bool had_out = r->GetAudioOutput (&old_out) == B_OK;
	status_t   in = r->SetAudioInput (card->Node ()), out = r->SetAudioOutput (card->Node ());
	printf ("system input: %s, output: %s\n", strerror (in), strerror (out));
	BTimeSource* clock = r->MakeTimeSourceFor (card->Node ());
	r->StartNode (card->Node (), clock->Now () + 50000);

	bool connected = false;
	for (int i = 0; i < 10 * atoi (argv[3]); ++i) {
		snooze (100000);
		live_node_info info;
		int32          n = 1;
		if (connected || ((r->GetLiveNodes (&info, &n, NULL, NULL, "Ardour*") != B_OK || n < 1)
		                  && (n = 1, r->GetLiveNodes (&info, &n, NULL, NULL, "PowerDAW*") != B_OK || n < 1))) {
			continue;
		}
		connected = true;
		media_output outs[80], o;
		media_input  mine, got;
		int32        c = 0;
		n = 0;
		r->GetFreeInputsFor (card->Node (), &mine, 1, &c);
		r->GetFreeOutputsFor (info.node, outs, 80, &n);
		for (int32 k = 0; k < n; ++k) {
			if (strncmp (outs[k].name, "out 1-", 6) == 0) {
				media_format f = outs[k].format;
				printf ("\"%s\" -> card: %s\n", outs[k].name, strerror (r->Connect (outs[k].source, mine.destination, &f, &o, &got)));
			}
		}
	}
	card->Report ();
	if (had_in) {
		r->SetAudioInput (old_in);
	}
	if (had_out) {
		r->SetAudioOutput (old_out);
	}
	/* the media server drops the node when we exit, but not its buffers */
	r->StopNode (card->Node (), 0, true);
	card->FreeBuffers ();
	_exit (0);
}
