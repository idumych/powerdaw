/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: Window ▸ Video.
 * GPL-2.0-or-later, like the rest of Ardour.
 *
 * The Media Kit decodes in the window's thread, which looks at the playhead 60 times a
 * second. The session keeps the file's path and where in the session it starts.
 */
#include "video.h"
#include "app.h"
#include "plugins.h"
#include "routing.h"
#include "windows.h"

#include <Bitmap.h>
#include <Entry.h>
#include <FilePanel.h>
#include <LayoutBuilder.h>
#include <MediaFile.h>
#include <MediaTrack.h>
#include <MenuBar.h>
#include <MenuItem.h>
#include <MessageQueue.h>
#include <MessageRunner.h>
#include <Path.h>
#include <Region.h>

#include <algorithm>
#include <memory>

#include "ardour/session.h"

using namespace ARDOUR;

enum {
	kMsgTick     = 'Vtic',
	kMsgOpen     = 'Vopn',
	kMsgPlayhead = 'Vplh',
	kMsgStart    = 'Vsta',
};

static const char* const kNode = "PowerDAWVideo"; // in the session's extra XML

/* ---- the file -------------------------------------------------------------------- */

class Movie
{
public:
	Movie (entry_ref const& ref) : _file (&ref), _track (NULL), _aspect (0), _time (-1)
	{
		for (int32 i = 0; _file.InitCheck () == B_OK && !_track && i < _file.CountTracks (); ++i) {
			BMediaTrack* track  = _file.TrackAt (i);
			media_format format = {};
			if (track && track->EncodedFormat (&format) == B_OK
			    && (format.type == B_MEDIA_ENCODED_VIDEO || format.type == B_MEDIA_RAW_VIDEO) && Start (track, format)) {
				_track = track;
			} else if (track) {
				_file.ReleaseTrack (track);
			}
		}
	}
	~Movie ()
	{
		if (_track) {
			_file.ReleaseTrack (_track);
		}
	}

	bool     Valid () const { return _track; }
	float    Aspect () const { return _aspect; } // width : height
	BBitmap* Picture () const { return _time >= 0 ? _bitmap.get () : NULL; }

	/* true if the picture changed */
	bool ShowAt (bigtime_t t)
	{
		if (t < 0 || t >= _track->Duration ()) {
			const bool had = _time >= 0;
			_time = -1;
			return had;
		}
		if (_time >= 0 && t >= _time && t < _time + _frame) {
			return false;
		}
		/* decoding on is quicker than looking for a key frame, if that's not ahead */
		bigtime_t key = t;
		if (_time < 0 || t < _time
		    || (t > _time + 500000 && _track->FindKeyFrameForTime (&key, B_MEDIA_SEEK_CLOSEST_BACKWARD) == B_OK && key > _time)) {
			key = t;
			if (_track->SeekToTime (&key, B_MEDIA_SEEK_CLOSEST_BACKWARD) != B_OK) {
				return false;
			}
		}
		/* not for too long at once: the window stays usable, the rest follows at the next tick */
		const bigtime_t until   = system_time () + 100000;
		bool            changed = false;
		do {
			int64        count  = 1;
			media_header header = {};
			if (_track->ReadFrames (_bitmap->Bits (), &count, &header) != B_OK || count < 1) {
				break; // the last picture stays
			}
			_time   = std::max ((bigtime_t)0, header.start_time);
			changed = true;
		} while (_time + _frame <= t && system_time () < until);
		return changed;
	}

private:
	bool Start (BMediaTrack* track, media_format const& encoded)
	{
		media_raw_video_format const& of = encoded.type == B_MEDIA_RAW_VIDEO ? encoded.u.raw_video : encoded.u.encoded_video.output;
		const int32 width  = of.display.line_width;
		const int32 height = of.display.line_count;
		if (width < 1 || height < 1 || width > 16384 || height > 16384) {
			return false;
		}
		_bitmap.reset (new BBitmap (BRect (0, 0, width - 1, height - 1), B_RGB32));
		media_format format = {};
		format.type                                  = B_MEDIA_RAW_VIDEO;
		format.u.raw_video                           = media_raw_video_format::wildcard;
		format.u.raw_video.display.format            = B_RGB32;
		format.u.raw_video.display.line_width        = width;
		format.u.raw_video.display.line_count        = height;
		format.u.raw_video.display.bytes_per_row     = _bitmap->BytesPerRow ();
		if (_bitmap->InitCheck () != B_OK || track->DecodedFormat (&format) != B_OK
		    || format.u.raw_video.display.format != B_RGB32
		    || format.u.raw_video.display.bytes_per_row != (uint32)_bitmap->BytesPerRow ()
		    || format.u.raw_video.display.line_count > (uint32)height) {
			return false; // it would write past the bitmap
		}
		/* the decoder means the whole picture's proportions by the pixel's */
		_aspect = of.pixel_width_aspect && of.pixel_height_aspect ? (float)of.pixel_width_aspect / of.pixel_height_aspect : (float)width / height;
		const float rate = format.u.raw_video.field_rate;
		_frame = 1000000 / (rate >= 1 && rate <= 1000 ? rate : 25);
		return true;
	}

	BMediaFile               _file;
	BMediaTrack*             _track;
	std::unique_ptr<BBitmap> _bitmap;
	float                    _aspect;
	bigtime_t                _frame; // how long one is shown
	bigtime_t                _time;  // of the picture, -1: none
};

class MovieView : public BView
{
public:
	MovieView () : BView ("video", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE)
	{
		SetViewColor (B_TRANSPARENT_COLOR);
		SetExplicitMinSize (BSize (160, 90));
	}
	void Draw (BRect update) override
	{
		SetHighColor (0, 0, 0);
		BBitmap* picture = movie ? movie->Picture () : NULL;
		if (!picture) {
			FillRect (update);
			if (!movie) {
				SetHighColor (200, 200, 200);
				SetLowColor (0, 0, 0);
				const char* text = "Choose a video with File ▸ Open…";
				DrawString (text, BPoint ((Bounds ().Width () - StringWidth (text)) / 2, Bounds ().Height () / 2));
			}
			return;
		}
		/* as large as fits, black beside it */
		BRect       to = Bounds ();
		const float w  = to.Width () + 1;
		const float h  = to.Height () + 1;
		if (w / h > movie->Aspect ()) {
			to.InsetBy (floorf ((w - h * movie->Aspect ()) / 2), 0);
		} else {
			to.InsetBy (0, floorf ((h - w / movie->Aspect ()) / 2));
		}
		DrawBitmap (picture, picture->Bounds (), to, B_FILTER_BITMAP_BILINEAR);
		BRegion beside (Bounds ());
		beside.Exclude (to);
		FillRegion (&beside);
	}

	std::unique_ptr<Movie> movie;
};

/* ---- the window ------------------------------------------------------------------ */

class VideoWindow : public BWindow, public SessionWindow
{
public:
	VideoWindow (Session* session, std::string const& path, samplepos_t start)
		: BWindow (BRect (0, 0, 479, 290), "Video", B_TITLED_WINDOW_LOOK, B_FLOATING_APP_WINDOW_FEEL, B_ASYNCHRONOUS_CONTROLS | B_AUTO_UPDATE_SIZE_LIMITS)
		, _session (session)
		, _start (start)
		, _panel (NULL)
	{
		BMenuBar* bar  = new BMenuBar ("menu");
		BMenu*    file = new BMenu ("File");
		file->AddItem (new BMenuItem ("Open…", new BMessage (kMsgOpen)));
		file->AddSeparatorItem ();
		file->AddItem (new BMenuItem ("Close", new BMessage (B_QUIT_REQUESTED), 'W'));
		BMenu* video = new BMenu ("Video");
		video->AddItem (new BMenuItem ("Start at the playhead", new BMessage (kMsgPlayhead)));
		video->AddItem (new BMenuItem ("Start with the session", new BMessage (kMsgStart)));
		bar->AddItem (file);
		bar->AddItem (video);
		_view = new MovieView ();
		BLayoutBuilder::Group<> (this, B_VERTICAL, 0).Add (bar).Add (_view);

		entry_ref ref;
		if (path.empty () || get_ref_for_path (path.c_str (), &ref) != B_OK || !Open (ref)) {
			if (!path.empty ()) {
				Warn (("The session's video could not be opened:\n" + path).c_str ());
			}
			PostMessage (kMsgOpen);
		}
		CenterOnScreen ();
		BMessage tick (kMsgTick);
		_runner = new BMessageRunner (BMessenger (this), &tick, 1000000 / 60);
	}
	~VideoWindow ()
	{
		delete _runner;
		delete _panel;
	}

	void DispatchMessage (BMessage* msg, BHandler* handler) override
	{
		if (!TransportKey (_session, msg) && !EditorShortcut (msg)) {
			BWindow::DispatchMessage (msg, handler);
		}
	}

	void MessageReceived (BMessage* msg) override
	{
		switch (msg->what) {
			case kMsgTick:
				if (_view->movie && !MessageQueue ()->FindMessage (kMsgTick, 0)) { // else it's late
					const samplepos_t at = _session->audible_sample () - _start;
					if (_view->movie->ShowAt (at * 1000000 / _session->nominal_sample_rate ())) {
						_view->Invalidate ();
					}
				}
				break;
			case kMsgOpen:
				if (!_panel) {
					BMessenger me (this);
					_panel = new BFilePanel (B_OPEN_PANEL, &me, NULL, B_FILE_NODE, false);
					_panel->Window ()->SetTitle ("PowerDAW: Open video");
					_panel->Window ()->SetFeel (B_FLOATING_APP_WINDOW_FEEL); // else it's below this one
				}
				_panel->Show ();
				break;
			case B_REFS_RECEIVED:
			case B_SIMPLE_DATA: { // dropped
				entry_ref ref;
				if (msg->FindRef ("refs", &ref) == B_OK) {
					if (Open (ref)) {
						Keep ();
					} else {
						Warn ((std::string ("\"") + ref.name + "\" has no video that can be shown.").c_str ());
					}
				}
				break;
			}
			case kMsgPlayhead:
			case kMsgStart:
				_start = msg->what == kMsgStart ? 0 : _session->transport_sample ();
				Keep ();
				break;
			default:
				BWindow::MessageReceived (msg);
		}
	}

private:
	bool Open (entry_ref const& ref)
	{
		std::unique_ptr<Movie> movie (new Movie (ref));
		if (!movie->Valid ()) {
			return false;
		}
		_path = BPath (&ref).Path ();
		_view->movie.swap (movie);
		_view->Invalidate ();
		SetTitle ((std::string (ref.name) + " - Video").c_str ());
		ResizeTo (Bounds ().Width (), Bounds ().Height () - _view->Bounds ().Height () + _view->Bounds ().Width () / _view->movie->Aspect ());
		return true;
	}

	/* in the session */
	void Keep ()
	{
		const std::string path  = _path;
		const samplepos_t start = _start;
		RunInApp ([path, start] {
			if (Session* s = App::Get ()->Session ()) {
				XMLNode* node = new XMLNode (kNode);
				node->set_property ("file", path);
				node->set_property ("start", start);
				s->add_extra_xml (*node);
				s->set_dirty ();
			}
		});
	}

	Session* const    _session;
	std::string       _path;
	samplepos_t       _start; // of the video, in the session
	MovieView*        _view;
	BFilePanel*       _panel;
	BMessageRunner*   _runner;
};

void
ShowVideo (Session* session)
{
	for (int32 i = 0; i < be_app->CountWindows (); ++i) {
		if (VideoWindow* w = dynamic_cast<VideoWindow*> (be_app->WindowAt (i))) {
			w->Activate ();
			return;
		}
	}
	std::string path;
	samplepos_t start = 0;
	if (XMLNode* node = session->extra_xml (kNode)) {
		node->get_property ("file", path);
		node->get_property ("start", start);
	}
	(new VideoWindow (session, path, start))->Show ();
}
