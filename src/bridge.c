// phoenix-bridge: shows an Xvfb screen on the muOS framebuffer and drives it with the gamepad.
//
// - Window manager: every normal top-level window fills the screen (minus the on-screen keyboard).
// - Display: copies Xvfb's -fbdir screen file to /dev/fb0 whenever XDamage reports drawing.
// - Input: reads muOS-Keys (muinput's normalised gamepad) and injects pointer, scroll and key
//   events with XTest, including an on-screen keyboard drawn as an override-redirect X window.
//
// Usage: phoenix-bridge --xwd FILE [--fb /dev/fb0] [--input muOS-Keys] [--font XLFD] [--splash TEXT]

#define _GNU_SOURCE
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/keysym.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FRAME_MS 33
#define REPEAT_DELAY_MS 400
#define REPEAT_RATE_MS 70
#define POINTER_SPEED 700.0   // pixels per second at full deflection
#define SCROLL_RATE 18.0      // wheel clicks per second at full deflection
#define DEADZONE 0.18

static Display *dpy;
static Window root;
static int screen_w, screen_h;
static volatile sig_atomic_t quit_signal;

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void on_signal(int sig) {
	(void)sig;
	quit_signal = 1;
}

// ---------------------------------------------------------------------------------------------
// Framebuffer output

static struct {
	int fd;
	uint8_t *mem;
	size_t len;
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
} fb = {.fd = -1};

static struct {
	const uint8_t *pixels;
	int width, height, stride, bpp;
	void *map;
	size_t len;
} xwd;

static uint32_t be32(const uint8_t *p) {
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static int open_xwd(const char *path) {
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0 || st.st_size < 100) return -1;
	xwd.len = st.st_size;
	xwd.map = mmap(NULL, xwd.len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (xwd.map == MAP_FAILED) return -1;
	const uint8_t *h = xwd.map;
	uint32_t header = be32(h), ncolors = be32(h + 76);
	xwd.width = be32(h + 16);
	xwd.height = be32(h + 20);
	xwd.bpp = be32(h + 44);
	xwd.stride = be32(h + 48);
	size_t offset = header + (size_t)ncolors * 12;
	if (xwd.bpp != 32 || offset + (size_t)xwd.stride * xwd.height > xwd.len) {
		fprintf(stderr, "phoenix-bridge: unsupported Xvfb screen file %s\n", path);
		return -1;
	}
	xwd.pixels = h + offset;
	return 0;
}

static int open_fb(const char *path) {
	fb.fd = open(path, O_RDWR);
	if (fb.fd < 0 || ioctl(fb.fd, FBIOGET_VSCREENINFO, &fb.var) < 0 || ioctl(fb.fd, FBIOGET_FSCREENINFO, &fb.fix) < 0) {
		perror(path);
		return -1;
	}
	if (fb.var.bits_per_pixel != 32 && fb.var.bits_per_pixel != 16) {
		fprintf(stderr, "phoenix-bridge: unsupported framebuffer depth %u\n", fb.var.bits_per_pixel);
		return -1;
	}
	fb.len = fb.fix.smem_len;
	fb.mem = mmap(NULL, fb.len, PROT_READ | PROT_WRITE, MAP_SHARED, fb.fd, 0);
	if (fb.mem == MAP_FAILED) {
		perror("mmap framebuffer");
		return -1;
	}
	return 0;
}

// Rows of the X screen that changed since the last blit.
static int dirty_from, dirty_to;

static void mark_dirty(int y0, int y1) {
	if (y0 < dirty_from) dirty_from = y0;
	if (y1 > dirty_to) dirty_to = y1;
}

// Xvfb leaves the pointer out of its screen file, so the bridge draws one over the blit.
static const char *const cursor_art[] = {
    "X",           "XX",          "X.X",        "X..X",        "X...X",      "X....X",
    "X.....X",     "X......X",    "X.......X",  "X........X",  "X.........X", "X......XXXXX",
    "X...X..X",    "X..XX..X",    "X.X  X..X",  "XX   X..X",   "X     X..X",  "      X..X",
    "       XX",
};
#define CURSOR_H (int)(sizeof cursor_art / sizeof *cursor_art)
static int cursor_x = -100, cursor_y = -100;

static void draw_cursor(uint8_t *page, int y0, int y1, int fw, int fh, uint32_t alpha) {
	int cx = cursor_x * fw / xwd.width, cy = cursor_y * fh / xwd.height;
	for (int row = 0; row < CURSOR_H; row++) {
		int y = cy + row;
		if (y < y0 || y >= y1 || y >= fh) continue;
		uint8_t *line = page + (size_t)y * fb.fix.line_length;
		for (int col = 0; cursor_art[row][col]; col++) {
			char c = cursor_art[row][col];
			int x = cx + col;
			if (c == ' ' || x < 0 || x >= fw) continue;
			uint32_t v = c == 'X' ? 0 : 255;
			if (fb.var.bits_per_pixel == 32)
				((uint32_t *)line)[x] = v << fb.var.red.offset | v << fb.var.green.offset | v << fb.var.blue.offset | alpha;
			else
				((uint16_t *)line)[x] = v ? 0xffff : 0;
		}
	}
}

// Copies rows [y0, y1) of the X screen to the visible framebuffer page, scaling to fit.
static void blit(int y0, int y1) {
	ioctl(fb.fd, FBIOGET_VSCREENINFO, &fb.var);  // muOS may pan between pages
	int fw = fb.var.xres, fh = fb.var.yres;
	uint8_t *page = fb.mem + (size_t)fb.var.yoffset * fb.fix.line_length + (size_t)fb.var.xoffset * fb.var.bits_per_pixel / 8;
	if ((size_t)(page - fb.mem) + (size_t)fh * fb.fix.line_length > fb.len) page = fb.mem;
	int same = fw == xwd.width && fh == xwd.height;
	int dy0 = same ? y0 : y0 * fh / xwd.height, dy1 = same ? y1 : (y1 * fh + xwd.height - 1) / xwd.height;
	if (dy1 > fh) dy1 = fh;
	uint32_t alpha = fb.var.transp.length ? 0xffu << fb.var.transp.offset : 0;
	for (int y = dy0; y < dy1; y++) {
		const uint32_t *src = (const uint32_t *)(xwd.pixels + (size_t)(same ? y : y * xwd.height / fh) * xwd.stride);
		uint8_t *row = page + (size_t)y * fb.fix.line_length;
		if (fb.var.bits_per_pixel == 32) {
			uint32_t *dst = (uint32_t *)row;
			if (same && fb.var.red.offset == 16 && fb.var.blue.offset == 0) {
				for (int x = 0; x < fw; x++) dst[x] = src[x] | alpha;
			} else {
				for (int x = 0; x < fw; x++) {
					uint32_t p = src[same ? x : x * xwd.width / fw];
					uint32_t r = p >> 16 & 255, g = p >> 8 & 255, b = p & 255;
					dst[x] = r << fb.var.red.offset | g << fb.var.green.offset | b << fb.var.blue.offset | alpha;
				}
			}
		} else {
			uint16_t *dst = (uint16_t *)row;
			for (int x = 0; x < fw; x++) {
				uint32_t p = src[same ? x : x * xwd.width / fw];
				dst[x] = (p >> 8 & 0xf800) | (p >> 5 & 0x07e0) | (p >> 3 & 0x001f);
			}
		}
	}
	draw_cursor(page, dy0, dy1, fw, fh, alpha);
}

// Asks the server where the pointer is and repaints the rows the cursor left and entered.
static void update_cursor(void) {
	Window r, child;
	int x, y, wx, wy;
	unsigned int mask;
	if (!XQueryPointer(dpy, root, &r, &child, &x, &y, &wx, &wy, &mask) || (x == cursor_x && y == cursor_y)) return;
	mark_dirty(cursor_y, cursor_y + CURSOR_H);
	cursor_x = x;
	cursor_y = y;
	mark_dirty(cursor_y, cursor_y + CURSOR_H);
}

// ---------------------------------------------------------------------------------------------
// Window manager

#define MAX_CLIENTS 32
static Window clients[MAX_CLIENTS];
static int client_count, ever_managed;
static int app_height;  // screen height minus the keyboard when it is shown
static Atom wm_state, wm_fullscreen, net_supported, net_check, net_active;

static void client_geometry(Window w) {
	XMoveResizeWindow(dpy, w, 0, 0, screen_w, app_height);
}

static void focus_top(void) {
	if (!client_count) return;
	Window top = clients[client_count - 1];
	XRaiseWindow(dpy, top);
	XSetInputFocus(dpy, top, RevertToPointerRoot, CurrentTime);
	XChangeProperty(dpy, root, net_active, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&top, 1);
}

static void forget(Window w) {
	for (int i = 0; i < client_count; i++) {
		if (clients[i] == w) {
			memmove(clients + i, clients + i + 1, (client_count - i - 1) * sizeof *clients);
			client_count--;
			focus_top();
			return;
		}
	}
}

static void splash_close(void);

static void manage(Window w) {
	XWindowAttributes a;
	if (!XGetWindowAttributes(dpy, w, &a) || a.override_redirect) return;
	forget(w);
	if (client_count == MAX_CLIENTS) return;
	clients[client_count++] = w;
	ever_managed = 1;
	splash_close();
	// Full screen hides GPUI's client-side title bar.
	XChangeProperty(dpy, w, wm_state, XA_ATOM, 32, PropModeReplace, (unsigned char *)&wm_fullscreen, 1);
	XSelectInput(dpy, w, StructureNotifyMask);
	client_geometry(w);
	XMapWindow(dpy, w);
	focus_top();
}

static void relayout(void) {
	for (int i = 0; i < client_count; i++) client_geometry(clients[i]);
}

static int ignore_x_errors(Display *d, XErrorEvent *e) {
	(void)d;
	(void)e;
	return 0;  // windows vanish between events; nothing to do about it
}

static void become_wm(void) {
	XSelectInput(dpy, root, SubstructureRedirectMask | SubstructureNotifyMask);
	XSync(dpy, False);
	wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
	wm_fullscreen = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
	net_supported = XInternAtom(dpy, "_NET_SUPPORTED", False);
	net_check = XInternAtom(dpy, "_NET_SUPPORTING_WM_CHECK", False);
	net_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
	Atom supported[] = {wm_state, wm_fullscreen, net_check, net_active};
	XChangeProperty(dpy, root, net_supported, XA_ATOM, 32, PropModeReplace, (unsigned char *)supported, 4);
	Window check = XCreateSimpleWindow(dpy, root, -1, -1, 1, 1, 0, 0, 0);
	XChangeProperty(dpy, root, net_check, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&check, 1);
	XChangeProperty(dpy, check, net_check, XA_WINDOW, 32, PropModeReplace, (unsigned char *)&check, 1);
	XChangeProperty(dpy, check, XInternAtom(dpy, "_NET_WM_NAME", False), XInternAtom(dpy, "UTF8_STRING", False), 8,
	                PropModeReplace, (unsigned char *)"phoenix-bridge", 14);

	Window parent, *children;
	unsigned int count;
	if (XQueryTree(dpy, root, &root, &parent, &children, &count)) {
		for (unsigned int i = 0; i < count; i++) {
			XWindowAttributes a;
			if (XGetWindowAttributes(dpy, children[i], &a) && a.map_state == IsViewable) manage(children[i]);
		}
		XFree(children);
	}
}

// ---------------------------------------------------------------------------------------------
// On-screen keyboard

enum { ACT_CHAR, ACT_KEY, ACT_SHIFT, ACT_LAYER, ACT_HIDE };

typedef struct {
	const char *label;
	int action;
	KeySym key;  // ACT_KEY
	int width;   // in tenths of the row
} Key;

#define ROWS 5
static const char *char_rows[2][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl'", "zxcvbnm,.?"},
    {"!@#$%^&*()", "-_=+[]{}\\|", ";:\"<>/~`'@", "#&*-+=,.!?"},
};
static const Key bottom_row[] = {
    {"Shift", ACT_SHIFT, 0, 2}, {"?123", ACT_LAYER, 0, 1}, {"Space", ACT_KEY, XK_space, 3},
    {"Del", ACT_KEY, XK_BackSpace, 1}, {"Enter", ACT_KEY, XK_Return, 2}, {"Hide", ACT_HIDE, 0, 1},
};
#define BOTTOM_KEYS (int)(sizeof bottom_row / sizeof *bottom_row)

static struct {
	Window win;
	Pixmap buf;
	GC gc;
	XFontStruct *font;
	int shown, row, col, shift, layer, height;
	unsigned long bg, key_bg, sel_bg, fg, sel_fg, dim;
} osk;

static int row_keys(int row) {
	return row < 4 ? 10 : BOTTOM_KEYS;
}

// Horizontal span of a key in pixels.
static void key_span(int row, int col, int *x0, int *x1) {
	int start = 0;
	if (row < 4) {
		start = col;
		*x0 = start * screen_w / 10;
		*x1 = (start + 1) * screen_w / 10;
		return;
	}
	for (int i = 0; i < col; i++) start += bottom_row[i].width;
	*x0 = start * screen_w / 10;
	*x1 = (start + bottom_row[col].width) * screen_w / 10;
}

static void key_label(int row, int col, char *out, size_t size) {
	if (row < 4) {
		char c = char_rows[osk.layer][row][col];
		if (osk.shift && c >= 'a' && c <= 'z') c -= 32;
		snprintf(out, size, "%c", c);
	} else if (bottom_row[col].action == ACT_LAYER) {
		snprintf(out, size, "%s", osk.layer ? "abc" : "?123");
	} else {
		snprintf(out, size, "%s", bottom_row[col].label);
	}
}

static unsigned long color(const char *spec) {
	XColor c;
	XParseColor(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), spec, &c);
	XAllocColor(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), &c);
	return c.pixel;
}

static void osk_create(const char *font_name) {
	osk.height = screen_h * 2 / 5;
	// No background: the server would clear the window to it before each redraw.
	XSetWindowAttributes a = {.override_redirect = True, .background_pixmap = None};
	osk.win = XCreateWindow(dpy, root, 0, screen_h - osk.height, screen_w, osk.height, 0, CopyFromParent, InputOutput,
	                        CopyFromParent, CWOverrideRedirect | CWBackPixmap, &a);
	XSelectInput(dpy, osk.win, ExposureMask);
	osk.gc = XCreateGC(dpy, osk.win, 0, NULL);
	osk.buf = XCreatePixmap(dpy, osk.win, screen_w, osk.height, DefaultDepth(dpy, DefaultScreen(dpy)));
	osk.font = font_name ? XLoadQueryFont(dpy, font_name) : NULL;
	if (!osk.font) osk.font = XLoadQueryFont(dpy, "fixed");
	if (osk.font) XSetFont(dpy, osk.gc, osk.font->fid);
	osk.bg = color("#1e1f22");
	osk.key_bg = color("#383a40");
	osk.sel_bg = color("#5865f2");
	osk.fg = color("#dbdee1");
	osk.sel_fg = color("#ffffff");
	osk.dim = color("#4e5058");
	osk.row = 1;
}

// A full-screen message shown until Phoenix maps its first window.
static Window splash;
static const char *splash_message;

static void splash_draw(void) {
	if (!splash || !osk.font) return;
	int tw = XTextWidth(osk.font, splash_message, strlen(splash_message));
	XSetForeground(dpy, osk.gc, osk.fg);
	XDrawString(dpy, splash, osk.gc, (screen_w - tw) / 2, screen_h / 2, splash_message, strlen(splash_message));
	XFlush(dpy);
}

static void splash_create(const char *text) {
	if (!text) return;
	splash_message = text;
	XSetWindowAttributes a = {.override_redirect = True, .background_pixel = color("#313338")};
	splash = XCreateWindow(dpy, root, 0, 0, screen_w, screen_h, 0, CopyFromParent, InputOutput, CopyFromParent,
	                       CWOverrideRedirect | CWBackPixel, &a);
	XSelectInput(dpy, splash, ExposureMask);
	XMapRaised(dpy, splash);
}

static void splash_close(void) {
	if (!splash) return;
	XDestroyWindow(dpy, splash);
	splash = 0;
}

// Draws into a pixmap and copies it in one request: drawn straight onto the window, the bridge
// could copy the screen between the background fill and the keys, which flickers on the device.
static void osk_draw(void) {
	if (!osk.shown) return;
	int row_h = osk.height / ROWS, pad = 3;
	XSetForeground(dpy, osk.gc, osk.bg);
	XFillRectangle(dpy, osk.buf, osk.gc, 0, 0, screen_w, osk.height);
	for (int r = 0; r < ROWS; r++) {
		for (int c = 0; c < row_keys(r); c++) {
			int x0, x1;
			key_span(r, c, &x0, &x1);
			int selected = r == osk.row && c == osk.col;
			int active = r == 4 && ((bottom_row[c].action == ACT_SHIFT && osk.shift) || (bottom_row[c].action == ACT_LAYER && osk.layer));
			XSetForeground(dpy, osk.gc, selected ? osk.sel_bg : active ? osk.dim : osk.key_bg);
			XFillRectangle(dpy, osk.buf, osk.gc, x0 + pad, r * row_h + pad, x1 - x0 - 2 * pad, row_h - 2 * pad);
			char label[16];
			key_label(r, c, label, sizeof label);
			if (osk.font) {
				int tw = XTextWidth(osk.font, label, strlen(label));
				int ty = r * row_h + (row_h + osk.font->ascent - osk.font->descent) / 2;
				XSetForeground(dpy, osk.gc, selected ? osk.sel_fg : osk.fg);
				XDrawString(dpy, osk.buf, osk.gc, (x0 + x1 - tw) / 2, ty, label, strlen(label));
			}
		}
	}
	XCopyArea(dpy, osk.buf, osk.win, osk.gc, 0, 0, screen_w, osk.height, 0, 0);
	XFlush(dpy);
}

static void osk_show(int show) {
	osk.shown = show;
	app_height = show ? screen_h - osk.height : screen_h;
	relayout();
	if (show) {
		XMapRaised(dpy, osk.win);
		osk_draw();
	} else {
		XUnmapWindow(dpy, osk.win);
	}
	XFlush(dpy);
}

static void osk_move(int dx, int dy) {
	if (dy) {
		int x0, x1;
		key_span(osk.row, osk.col, &x0, &x1);
		int center = (x0 + x1) / 2;
		osk.row = (osk.row + dy + ROWS) % ROWS;
		osk.col = 0;
		for (int c = 0; c < row_keys(osk.row); c++) {
			key_span(osk.row, c, &x0, &x1);
			if (center >= x0 && center < x1) osk.col = c;
		}
	}
	if (dx) osk.col = (osk.col + dx + row_keys(osk.row)) % row_keys(osk.row);
	osk_draw();
}

// ---------------------------------------------------------------------------------------------
// Injected input

static void tap_keycode(KeyCode code, int shift) {
	KeyCode shift_code = XKeysymToKeycode(dpy, XK_Shift_L);
	if (shift) XTestFakeKeyEvent(dpy, shift_code, True, CurrentTime);
	XTestFakeKeyEvent(dpy, code, True, CurrentTime);
	XTestFakeKeyEvent(dpy, code, False, CurrentTime);
	if (shift) XTestFakeKeyEvent(dpy, shift_code, False, CurrentTime);
	XFlush(dpy);
}

// Types a keysym, pressing Shift when the keymap has it on the shifted level.
static void tap_keysym(KeySym sym, unsigned int modifiers) {
	KeyCode code = XKeysymToKeycode(dpy, sym);
	if (!code) return;
	int shift = XkbKeycodeToKeysym(dpy, code, 0, 0) != sym && XkbKeycodeToKeysym(dpy, code, 0, 1) == sym;
	KeyCode ctrl = XKeysymToKeycode(dpy, XK_Control_L), alt = XKeysymToKeycode(dpy, XK_Alt_L);
	if (modifiers & ControlMask) XTestFakeKeyEvent(dpy, ctrl, True, CurrentTime);
	if (modifiers & Mod1Mask) XTestFakeKeyEvent(dpy, alt, True, CurrentTime);
	tap_keycode(code, shift || (modifiers & ShiftMask));
	if (modifiers & Mod1Mask) XTestFakeKeyEvent(dpy, alt, False, CurrentTime);
	if (modifiers & ControlMask) XTestFakeKeyEvent(dpy, ctrl, False, CurrentTime);
	XFlush(dpy);
}

static KeySym char_keysym(char c) {
	char name[2] = {c, 0};
	switch (c) {
		case ' ': return XK_space;
		case '\'': return XK_apostrophe;
		default: break;
	}
	KeySym sym = XStringToKeysym(name);
	return sym != NoSymbol ? sym : (KeySym)(unsigned char)c;  // Latin-1 keysyms equal their code points
}

static void osk_press(void) {
	if (osk.row < 4) {
		char c = char_rows[osk.layer][osk.row][osk.col];
		if (osk.shift && c >= 'a' && c <= 'z') c -= 32;
		tap_keysym(char_keysym(c), 0);
		if (osk.shift == 1) osk.shift = 0;  // one-shot shift
		osk_draw();
		return;
	}
	const Key *k = &bottom_row[osk.col];
	switch (k->action) {
		case ACT_KEY: tap_keysym(k->key, 0); break;
		case ACT_SHIFT: osk.shift = (osk.shift + 1) % 3; break;  // off, once, locked
		case ACT_LAYER: osk.layer ^= 1; break;
		case ACT_HIDE: osk_show(0); return;
	}
	osk_draw();
}

static void button(unsigned int which, int down) {
	XTestFakeButtonEvent(dpy, which, down, CurrentTime);
	XFlush(dpy);
}

// ---------------------------------------------------------------------------------------------
// Gamepad

enum { PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT, PAD_COUNT };

static struct {
	int fd;
	double lx, ly, rx, ry;          // normalised sticks
	int abs_min[ABS_CNT], abs_max[ABS_CNT];
	int held[PAD_COUNT];            // d-pad directions
	long long repeat_at[PAD_COUNT];
	double pointer_x, pointer_y, scroll_x, scroll_y;
	int slow, menu_down, menu_clean, select_down, start_down;
} pad = {.fd = -1};

static int open_input(const char *name) {
	DIR *dir = opendir("/dev/input");
	struct dirent *e;
	while (dir && (e = readdir(dir))) {
		if (strncmp(e->d_name, "event", 5)) continue;
		char path[300], found[128] = "";
		snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		if (ioctl(fd, EVIOCGNAME(sizeof found), found) >= 0 && !strcmp(found, name)) {
			closedir(dir);
			for (int code = 0; code < ABS_CNT; code++) {
				struct input_absinfo info;
				pad.abs_min[code] = -32767;
				pad.abs_max[code] = 32767;
				if (ioctl(fd, EVIOCGABS(code), &info) >= 0 && info.maximum > info.minimum) {
					pad.abs_min[code] = info.minimum;
					pad.abs_max[code] = info.maximum;
				}
			}
			return fd;
		}
		close(fd);
	}
	if (dir) closedir(dir);
	fprintf(stderr, "phoenix-bridge: no input device named %s\n", name);
	return -1;
}

static double normalise(int code, int value) {
	double mid = (pad.abs_min[code] + pad.abs_max[code]) / 2.0, half = (pad.abs_max[code] - pad.abs_min[code]) / 2.0;
	double v = (value - mid) / half;
	double magnitude = fabs(v);
	if (magnitude < DEADZONE) return 0;
	magnitude = (magnitude - DEADZONE) / (1 - DEADZONE);
	if (magnitude > 1) magnitude = 1;
	return copysign(magnitude * magnitude, v);  // squared for fine control near the centre
}

static void direction(int dir, int down) {
	static const KeySym keys[PAD_COUNT] = {XK_Up, XK_Down, XK_Left, XK_Right};
	static const int dx[PAD_COUNT] = {0, 0, -1, 1}, dy[PAD_COUNT] = {-1, 1, 0, 0};
	if (down && !pad.held[dir]) {
		if (osk.shown) osk_move(dx[dir], dy[dir]);
		else tap_keysym(keys[dir], 0);
		pad.repeat_at[dir] = now_ms() + REPEAT_DELAY_MS;
	}
	pad.held[dir] = down;
}

static void request_quit(void) {
	quit_signal = 1;
}

static void handle_key(int code, int down) {
	if (code != BTN_MODE && down) pad.menu_clean = 0;
	switch (code) {
		case BTN_SOUTH:  // A
			if (osk.shown) {
				if (down) osk_press();
			} else {
				button(1, down);
			}
			break;
		case BTN_EAST:  // B
			if (down) tap_keysym(osk.shown ? XK_BackSpace : XK_Escape, 0);
			break;
		// muOS-Keys reports X as BTN_NORTH and Y as BTN_WEST on every device (see board/sdl_map).
		case BTN_WEST:  // Y
			if (osk.shown) {
				if (down) tap_keysym(XK_space, 0);
			} else {
				button(3, down);
			}
			break;
		case BTN_NORTH:  // X
			if (down) osk_show(!osk.shown);
			break;
		case BTN_TL:  // L1
			if (down) {
				if (osk.shown) {
					osk.shift = osk.shift ? 0 : 1;
					osk_draw();
				} else {
					tap_keysym(XK_Prior, 0);
				}
			}
			break;
		case BTN_TR:  // R1
			if (down) {
				if (osk.shown) {
					osk.layer ^= 1;
					osk_draw();
				} else {
					tap_keysym(XK_Next, 0);
				}
			}
			break;
		case BTN_TL2:  // L2: previous channel
			if (down) tap_keysym(XK_Up, Mod1Mask);
			break;
		case BTN_TR2:  // R2: next channel
			if (down) tap_keysym(XK_Down, Mod1Mask);
			break;
		case BTN_SELECT:
			pad.select_down = down;
			if (down && pad.start_down) request_quit();
			else if (down) tap_keysym(XK_k, ControlMask);  // quick switcher
			break;
		case BTN_START:
			pad.start_down = down;
			if (down && pad.select_down) request_quit();
			else if (down) tap_keysym(XK_Return, 0);
			break;
		case BTN_THUMBL:
			pad.slow = down;
			break;
		case BTN_THUMBR:
			button(2, down);
			break;
		case BTN_MODE:
			if (down) {
				pad.menu_down = 1;
				pad.menu_clean = 1;
			} else {
				if (pad.menu_down && pad.menu_clean) request_quit();
				pad.menu_down = 0;
			}
			break;
		default: break;
	}
}

static void handle_abs(int code, int value) {
	switch (code) {
		case ABS_X: pad.lx = normalise(code, value); break;
		case ABS_Y: pad.ly = normalise(code, value); break;
		case ABS_RX: pad.rx = normalise(code, value); break;
		case ABS_RY: pad.ry = normalise(code, value); break;
		case ABS_HAT0X:
			if (value) pad.menu_clean = 0;
			direction(PAD_LEFT, value < 0);
			direction(PAD_RIGHT, value > 0);
			break;
		case ABS_HAT0Y:
			if (value) pad.menu_clean = 0;
			direction(PAD_UP, value < 0);
			direction(PAD_DOWN, value > 0);
			break;
		default: break;
	}
}

static void read_pad(void) {
	struct input_event events[64];
	ssize_t n;
	while ((n = read(pad.fd, events, sizeof events)) > 0) {
		for (size_t i = 0; i < (size_t)n / sizeof *events; i++) {
			if (events[i].type == EV_KEY && events[i].value != 2) handle_key(events[i].code, events[i].value);
			else if (events[i].type == EV_ABS) handle_abs(events[i].code, events[i].value);
		}
	}
}

static int analog_active(void) {
	return pad.lx || pad.ly || pad.rx || pad.ry || pad.held[0] || pad.held[1] || pad.held[2] || pad.held[3];
}

// Advances pointer, scroll and d-pad repeat by elapsed milliseconds.
static void tick(long long elapsed) {
	double seconds = elapsed / 1000.0;
	if (pad.lx || pad.ly) {
		double speed = POINTER_SPEED * (pad.slow ? 0.25 : 1);
		pad.pointer_x += pad.lx * speed * seconds;
		pad.pointer_y += pad.ly * speed * seconds;
		int dx = (int)pad.pointer_x, dy = (int)pad.pointer_y;
		if (dx || dy) {
			XTestFakeRelativeMotionEvent(dpy, dx, dy, CurrentTime);
			pad.pointer_x -= dx;
			pad.pointer_y -= dy;
			update_cursor();
		}
	}
	pad.scroll_x += pad.rx * SCROLL_RATE * seconds;
	pad.scroll_y += pad.ry * SCROLL_RATE * seconds;
	while (pad.scroll_y >= 1 || pad.scroll_y <= -1) {
		unsigned int b = pad.scroll_y > 0 ? 5 : 4;
		button(b, 1);
		button(b, 0);
		pad.scroll_y -= pad.scroll_y > 0 ? 1 : -1;
	}
	while (pad.scroll_x >= 1 || pad.scroll_x <= -1) {
		unsigned int b = pad.scroll_x > 0 ? 7 : 6;
		button(b, 1);
		button(b, 0);
		pad.scroll_x -= pad.scroll_x > 0 ? 1 : -1;
	}
	if (!pad.rx) pad.scroll_x = 0;
	if (!pad.ry) pad.scroll_y = 0;

	long long now = now_ms();
	for (int dir = 0; dir < PAD_COUNT; dir++) {
		if (pad.held[dir] && now >= pad.repeat_at[dir]) {
			pad.held[dir] = 0;
			direction(dir, 1);
			pad.repeat_at[dir] = now + REPEAT_RATE_MS;
		}
	}
	XFlush(dpy);
}

// ---------------------------------------------------------------------------------------------

static void handle_x_event(XEvent *e, int damage_event) {
	if (e->type == damage_event + XDamageNotify) {
		XDamageNotifyEvent *d = (XDamageNotifyEvent *)e;
		mark_dirty(d->area.y, d->area.y + d->area.height);
		return;
	}
	switch (e->type) {
		case MapRequest: manage(e->xmaprequest.window); break;
		case ConfigureRequest: {
			XConfigureRequestEvent *r = &e->xconfigurerequest;
			for (int i = 0; i < client_count; i++) {
				if (clients[i] == r->window) {
					client_geometry(r->window);
					return;
				}
			}
			XWindowChanges c = {r->x, r->y, r->width, r->height, r->border_width, r->above, r->detail};
			XConfigureWindow(dpy, r->window, r->value_mask, &c);
			break;
		}
		case UnmapNotify: forget(e->xunmap.window); break;
		case DestroyNotify: forget(e->xdestroywindow.window); break;
		case MapNotify:
			// Keep the keyboard above popups that Phoenix maps.
			if (osk.shown && e->xmap.window != osk.win) XRaiseWindow(dpy, osk.win);
			break;
		case Expose:
			if (e->xexpose.window == osk.win && !e->xexpose.count) osk_draw();
			if (e->xexpose.window == splash && !e->xexpose.count) splash_draw();
			break;
		default: break;
	}
}

int main(int argc, char **argv) {
	const char *xwd_path = NULL, *fb_path = "/dev/fb0", *input_name = "muOS-Keys", *font = NULL, *splash_text = NULL;
	for (int i = 1; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--xwd")) xwd_path = argv[i + 1];
		else if (!strcmp(argv[i], "--fb")) fb_path = argv[i + 1];
		else if (!strcmp(argv[i], "--input")) input_name = argv[i + 1];
		else if (!strcmp(argv[i], "--splash")) splash_text = argv[i + 1];
		else if (!strcmp(argv[i], "--font")) font = argv[i + 1];
		else {
			fprintf(stderr, "phoenix-bridge: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (!xwd_path) {
		fprintf(stderr, "usage: %s --xwd FILE [--fb DEV] [--input NAME] [--font XLFD] [--splash TEXT]\n", argv[0]);
		return 2;
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	signal(SIGHUP, on_signal);

	if (!(dpy = XOpenDisplay(NULL))) {
		fprintf(stderr, "phoenix-bridge: cannot open display\n");
		return 1;
	}
	XSetErrorHandler(ignore_x_errors);
	root = DefaultRootWindow(dpy);
	screen_w = DisplayWidth(dpy, DefaultScreen(dpy));
	screen_h = DisplayHeight(dpy, DefaultScreen(dpy));
	app_height = screen_h;
	int damage_event, damage_error, xtest_event, xtest_error, major, minor;
	if (!XDamageQueryExtension(dpy, &damage_event, &damage_error) ||
	    !XTestQueryExtension(dpy, &xtest_event, &xtest_error, &major, &minor)) {
		fprintf(stderr, "phoenix-bridge: the X server lacks DAMAGE or XTEST\n");
		return 1;
	}
	if (open_xwd(xwd_path) < 0 || open_fb(fb_path) < 0) return 1;
	pad.fd = open_input(input_name);  // the bridge still shows the screen without a pad

	osk_create(font);
	splash_create(splash_text);
	become_wm();
	XDamageCreate(dpy, root, XDamageReportRawRectangles);
	XWarpPointer(dpy, None, root, 0, 0, 0, 0, screen_w / 2, screen_h / 2);
	mark_dirty(0, screen_h);
	XFlush(dpy);

	update_cursor();
	long long last_tick = now_ms(), last_blit = 0, empty_since = 0;
	struct pollfd fds[2] = {{ConnectionNumber(dpy), POLLIN, 0}, {pad.fd, POLLIN, 0}};
	while (!quit_signal) {
		long long now = now_ms();
		int timeout = 1000;
		if (analog_active()) timeout = 10;
		if (dirty_to > dirty_from) {
			long long wait = last_blit + FRAME_MS - now;
			if (wait < timeout) timeout = wait > 0 ? (int)wait : 0;
		}
		if (!XPending(dpy) && poll(fds, pad.fd >= 0 ? 2 : 1, timeout) < 0 && errno != EINTR) break;
		while (XPending(dpy)) {
			XEvent e;
			XNextEvent(dpy, &e);
			handle_x_event(&e, damage_event);
		}
		if (pad.fd >= 0 && (fds[1].revents & POLLIN)) read_pad();
		if (pad.fd >= 0 && (fds[1].revents & (POLLERR | POLLHUP))) {
			close(pad.fd);
			pad.fd = -1;
		}

		now = now_ms();
		// The loop sleeps up to a second when idle; that time must not count as stick travel.
		tick(now - last_tick < 50 ? now - last_tick : 50);
		last_tick = now;
		if (dirty_to > dirty_from && now - last_blit >= FRAME_MS) {
			if (dirty_from < 0) dirty_from = 0;
			if (dirty_to > xwd.height) dirty_to = xwd.height;
			blit(dirty_from, dirty_to);
			dirty_from = screen_h;
			dirty_to = 0;
			last_blit = now;
		}
		// Phoenix keeps running in the tray when its last window closes; treat that as quitting. The
		// grace period covers Phoenix swapping its boot window for the main one.
		if (!ever_managed || client_count) empty_since = 0;
		else if (!empty_since) empty_since = now;
		else if (now - empty_since > 3000) break;
	}
	XCloseDisplay(dpy);
	return 0;
}
