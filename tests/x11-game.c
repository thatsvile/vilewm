/* XWayland fixture for tests/fullscreen.py. Simulate Wine hiding a rendering
 * child until the WM acknowledges minimization and restores the window. */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <assert.h>

int main(void) {
	Display *d = XOpenDisplay(NULL);
	assert(d);
	Window root = DefaultRootWindow(d);
	Window w = XCreateSimpleWindow(d, root, 0, 233, 1280, 720, 0, 0, 0);
	Window child = XCreateSimpleWindow(d, w, 0, 0, 1280, 720, 0, 0, 0x33bb55);
	Atom fs = XInternAtom(d, "_NET_WM_STATE_FULLSCREEN", False);
	Atom state = XInternAtom(d, "_NET_WM_STATE", False);
	Atom wm = XInternAtom(d, "WM_STATE", False);
	XChangeProperty(d, w, state, XA_ATOM, 32, PropModeReplace, (unsigned char *)&fs, 1);
	XSizeHints hints = {.flags = PMinSize | PMaxSize, .min_width = 1280, .max_width = 1280,
		.min_height = 720, .max_height = 720};
	XSetWMNormalHints(d, w, &hints);
	XSelectInput(d, w, StructureNotifyMask | FocusChangeMask | PropertyChangeMask);
	XMapWindow(d, child);
	XMapWindow(d, w);
	bool iconic = false, started = false;
	for (;;) {
		XEvent e;
		XNextEvent(d, &e);
		if (e.type == FocusIn && !started) {
			started = true;
			XEvent remove = {.xclient = {.type = ClientMessage, .window = w,
				.message_type = state, .format = 32, .data.l = {0, fs}}};
			XSendEvent(d, root, False, SubstructureNotifyMask | SubstructureRedirectMask, &remove);
		}
		if (e.type == FocusOut && started && e.xfocus.detail != NotifyPointer && e.xfocus.mode == NotifyNormal) {
			XUnmapWindow(d, child);
			XIconifyWindow(d, w, DefaultScreen(d));
		}
		if (e.type == PropertyNotify && e.xproperty.atom == wm) {
			Atom type;
			int format;
			unsigned long count, left;
			unsigned char *value = NULL;
			XGetWindowProperty(d, w, wm, 0, 2, False, wm, &type, &format, &count, &left, &value);
			if (value && count && format == 32) {
				long status = *(long *)value;
				if (status == IconicState) iconic = true;
				if (status == NormalState && iconic) {
					XMapWindow(d, child);
					iconic = false;
				}
			}
			XFree(value);
		}
	}
}
