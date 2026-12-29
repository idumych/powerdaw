/*
 * Native BeAPI front end for Ardour on Renku OS / Haiku: a plugin's own controls.
 * GPL-2.0-or-later, like the rest of Ardour.
 */
#pragma once

#include <OS.h>

#include <memory>

namespace ARDOUR { class PluginInsert; }

class BView;

const uint32_t kMsgEditorResized = 'Gsiz'; // to the window: the view has another size

/* Delete it with the window locked that has its view, before that view goes. */
class PluginEditor
{
public:
	/* on the app thread; none if the plugin has no controls that are a BView */
	static std::unique_ptr<PluginEditor> New (std::shared_ptr<ARDOUR::PluginInsert>);

	virtual ~PluginEditor ();
	virtual BView* View () = 0;
	virtual void   Tick (); // in the view's window, 30 times a second

protected:
	PluginEditor (std::shared_ptr<ARDOUR::PluginInsert> insert) : _insert (insert) {}

	/* The view changed a parameter, or the user took hold of it or let go. All changes
	 * in one hold are one step to undo; half a second of rest ends one that wasn't announced. */
	void Set (uint32_t parameter, float value);
	void Hold (uint32_t parameter, bool held);

	/* don't tell the view this one's value: a newer one is on its way from it */
	bool Held (uint32_t parameter) const { return _held == parameter; }

	std::weak_ptr<ARDOUR::PluginInsert> _insert;

private:
	int64_t   _held      = -1; // the parameter
	bool      _announced = false;
	bigtime_t _last_set  = 0;
};
