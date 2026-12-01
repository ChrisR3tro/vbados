/*
 * VBMouse - win16 mouse driver entry points
 * Copyright (C) 2022 Javier S. Pedro
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.

 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#include <string.h>
#include <stdlib.h>
#include <windows.h>

#include "utils.h"
#include "int33.h"
#include "int21dos.h"
#include "int2fwin.h"
#include "mousew16.h"

/** Whether to enable wheel mouse handling. */
#define USE_WHEEL 1
/** Also send the native win32 messages (aka MSH_MOUSEWHEEL) for wheel. */
#define USE_WHEEL32 0
/** If win386 is available, hook int2f to detect DOS/Windows screen switches
 *  and reconfigure the int33 driver. */
#define USE_WIN386 1
/** Verbosely log events as they happen. */
#define TRACE_EVENTS 0
/** Verbosely trace scroll wheel code. */
#define TRACE_WHEEL 0
/** Number of lines to scroll per (vertical) wheel event. */
#define WHEEL_SCROLL_LINES 2

/** Max number of mouse buttons supported. */
#define MOUSE_MAX_BUTTONS 3

/** Prefix for debug messages. */
#define DPREFIX "mousew16: "

/** The routine Windows gave us which we should use to report events. */
static LPFN_MOUSEEVENT eventproc;
/** Current status of the driver. */
static struct {
	/** Whether the driver is currently enabled. */
	bool enabled : 1;
#if USE_WHEEL
	/** Whether a mouse wheel was detected. */
	bool wheel : 1;
#endif
#if USE_WIN386
	/** Whether we are running under windows 386. */
	bool has_win386 : 1;
#endif
} flags;
/** Current mouse number of buttons. */
static unsigned short num_buttons;
/** Previous deltaX, deltaY from the int33 mouse callback (for relative motion) */
static short prev_delta_x, prev_delta_y;
/** Maximum X and Y coordinates expected from the int33 driver. */
static unsigned short max_x, max_y;
#if USE_WHEEL
#	if USE_WHEEL32
	/** Win95's 32-bit MSG struct, exposed via *32 functions in USER(16). */
	typedef struct MSG32 {
		MSG;
		WORD wParamHigh;
	} MSG32;
	/** "Native" wheel mouse message, either MSH_MOUSEWHEEL or WM_MOUSEWHEEL */
	static UINT wheel_msg_ms;
	/** "Native" horizontal wheel message, usually WM_MOUSEHWHEEL */
	static UINT wheel_msg_ms_horz;
#	endif
/** Some delay-loaded functions from USER.EXE to provide wheel mouse events. */
static struct {
	/** Handle to the USER module itself. */
	HINSTANCE hUser;
	BOOL WINAPI (*EnumChildWindows)( HWND, WNDENUMPROC, LPARAM );
	LRESULT WINAPI (*DefHookProc)( int, WPARAM, LPARAM, HOOKPROC FAR * );
	HWND WINAPI (*GetActiveWindow)( void );
	int WINAPI  (*GetClassName)( HWND, LPSTR, int );
	HWND WINAPI (*GetParent)( HWND );
	LONG WINAPI (*GetWindowLong)( HWND, int );
	int WINAPI  (*GetWindowText)( HWND, LPSTR, int );
	BOOL WINAPI (*IsWindowEnabled)( HWND );
	BOOL WINAPI (*PostMessage)( HWND, UINT, WPARAM, LPARAM );
	UINT WINAPI (*RegisterWindowMessage)( LPCSTR );
	HOOKPROC WINAPI (*SetWindowsHook)( int, HOOKPROC );
	BOOL WINAPI (*UnhookWindowsHook)( int, HOOKPROC );
	HWND WINAPI (*WindowFromPoint)( POINT );
#	if USE_WHEEL32
	LONG WINAPI (*DispatchMessage32)( MSG32 FAR *, BOOL );
#	endif
} userapi;
/** This is the private message that we send on wheel movement and is
 *  going to be intercepted by the hook, which will translate into scroll msgs. */
static UINT wheel_msg_private;
/** The hook that comes after ours. */
static HOOKPROC wheel_hook_proc_next;
#endif /* USE_WHEEL */
#if USE_WIN386
/** Previous int2f handler. */
static LPFN prev_int2f_handler;
#endif

/* This is how events are delivered to Windows */

static void post_event(unsigned short Status, short deltaX, short deltaY, short ButtonCount, short extra1, short extra2);
#pragma aux (MOUSEEVENTPROC) post_event = \
	"call dword ptr [eventproc]"

/* Our "CALLBACKS" segment which is fixed and non-relocatable. */

#pragma code_seg ( "CALLBACKS" )

#include "dlog.h"

#if USE_WHEEL
typedef struct {
	/** Input param: select scrollbars of either SBS_VERT or SBS_HORZ. */
	WORD style;
	/** Output param: found scrollbar handle, or 0 if none found. */
	HWND scrollbar;
} FINDSCROLLBARDATA, FAR * LPFINDSCROLLBARDATA;

#define ENUM_CHILD_WINDOW_CONTINUE TRUE
#define ENUM_CHILD_WINDOW_STOP     FALSE

#if TRACE_WHEEL
static void print_window_name(HWND hWnd)
{
	char buffer[32];
	if (userapi.GetWindowText(hWnd, buffer, sizeof(buffer)) > 0) {
		dprintf(DPREFIX "hWnd=0x%x name=%s\n", hWnd, buffer);
	}
}
#endif

/** Helper function to traverse a window hierarchy and find a candidate scrollbar. */
static BOOL CALLBACK __loadds find_scrollbar_enum_proc(HWND hWnd, LPARAM lParam)
{
	LPFINDSCROLLBARDATA data = (LPFINDSCROLLBARDATA) lParam;
	char buffer[16];

#if TRACE_WHEEL
	print_window_name(hWnd);
#endif

	if (!userapi.IsWindowEnabled(hWnd)) {
		return ENUM_CHILD_WINDOW_CONTINUE;
	}

	if (userapi.GetClassName(hWnd, buffer, sizeof(buffer)) == 0) {
		return ENUM_CHILD_WINDOW_CONTINUE;
	}

	if (_fstrcmp(buffer, "ScrollBar") == 0) {
		LONG style = userapi.GetWindowLong(hWnd, GWL_STYLE);

#if TRACE_WHEEL
		dprintf(DPREFIX "hWnd=0x%x is ScrollBar style=0x%lx\n", hWnd, style);
#endif

		if (data->style == (style & (SBS_HORZ|SBS_VERT))) {
			data->scrollbar = hWnd;
			return ENUM_CHILD_WINDOW_STOP;
		}
	}

	return ENUM_CHILD_WINDOW_CONTINUE;
}

/** Finds a scrollbar in the given window with the given style.
 *  @param style either SBS_HORZ or SBS_VERT. */
static HWND find_scrollbar(HWND hWnd, WORD style)
{
	FINDSCROLLBARDATA data;
	data.style = style;
	data.scrollbar = 0;

#if TRACE_WHEEL
	dprintf(DPREFIX "find scrollbar on hWnd=0x%x with style=0x%x...\n", hWnd, style);
#endif

	userapi.EnumChildWindows(hWnd, find_scrollbar_enum_proc, (LONG) (LPVOID) &data);

#if TRACE_WHEEL
	dprintf(DPREFIX " found scrollbar 0x%x\n", data.scrollbar);
#endif

	return data.scrollbar;
}

/** Send scrolling messages to given window.
 *  @param hWnd window to scroll.
 *  @param msg either WM_HSCROLL or WM_VSCROLL
 *  @param horizontal true if horizontal, false if vertical movement.
 *  @param z number of lines to scroll.
 *  @param hScrollBar corresponding scrollbar handle.
 */
static void post_scroll_msg(HWND hWnd, UINT msg, int z, HWND hScrollBar)
{
	WPARAM wParam = z < 0 ? SB_LINEUP : SB_LINEDOWN; // Same value as z < 0 ? SB_LINELEFT : SB_LINERIGHT
	LPARAM lParam = MAKELPARAM(0, hScrollBar);
	UINT i, lines = abs(z);

	// Only vertical scroll gets multipled by speed factor
	if (msg == WM_VSCROLL) lines *= WHEEL_SCROLL_LINES;

#if TRACE_WHEEL
	dprintf(DPREFIX "sending scroll msg 0x%x to hWnd=0x%x from=0x%x dir=%u lines=%u\n", msg, hWnd, hScrollBar, wParam, lines);
#endif

	for (i = 0; i < lines; i++) {
		userapi.PostMessage(hWnd, msg, wParam, lParam);
	}
	userapi.PostMessage(hWnd, msg, SB_ENDSCROLL, lParam);
}

/** Send wheel scrolling events to the most likely candidate window.
  @param cursor the cursor position at the time the wheel event occured */
static void post_simulated_scroll_msgs(POINT cursor, int z, BOOL horizontal)
{
	HWND hWnd;

#if TRACE_WHEEL
	dprintf(DPREFIX "%s @%d,%d z=%d %s\n",
	        __func__, cursor.x, cursor.y,
	        z, horizontal ? "horiz" : "vert");
#endif

	// Find current window below the mouse cursor
	hWnd = userapi.WindowFromPoint(cursor);

#if TRACE_WHEEL
	dprintf(DPREFIX "initial hWnd=0x%x\n", hWnd);
#endif

	while (hWnd) {
		LONG style = userapi.GetWindowLong(hWnd, GWL_STYLE);

#if TRACE_WHEEL
		print_window_name(hWnd);
		dprintf(DPREFIX "hWnd=0x%x style=0x%lx\n", hWnd, style);
#endif

		if (!horizontal) {
			// Check if this window is vertically scrollable...
			if (style & WS_VSCROLL) {
				post_scroll_msg(hWnd, WM_VSCROLL, z, 0);
				break;
			} else if (style & WS_HSCROLL) {
				post_scroll_msg(hWnd, WM_HSCROLL, z, 0);
				break;
			} else {
				// Otherwise, let's see if we can find a vertical scroll bar in this window..
				HWND scrollbar = find_scrollbar(hWnd, SBS_VERT);
				if (scrollbar) {
					post_scroll_msg(hWnd, WM_VSCROLL, z, scrollbar);
					break;
				}

				// If no vertical scrollbar... try a horizontal scrollbar second
				scrollbar = find_scrollbar(hWnd, SBS_HORZ);
				if (scrollbar) {
					post_scroll_msg(hWnd, WM_HSCROLL, z, scrollbar);
					break;
				}

				// Otherwise, continue search on the parent window
				if (style & WS_CHILD) {
					hWnd = userapi.GetParent(hWnd);
				} else {
					// This was already a topmost window
					break;
				}
			}
		} else {
			// Similar to above except we try only horizontal scrollbars
			if (style & WS_HSCROLL) {
				post_scroll_msg(hWnd, WM_HSCROLL, z, 0);
				break;
			} else {
				HWND scrollbar = find_scrollbar(hWnd, SBS_HORZ);
				if (scrollbar) {
					post_scroll_msg(hWnd, WM_HSCROLL, z, scrollbar);
					break;
				}

				if (style & WS_CHILD) {
					hWnd = userapi.GetParent(hWnd);
				} else {
					// This was already a topmost window
					break;
				}
			}
		}
	}

#if TRACE_WHEEL
	dprintf(DPREFIX "%s end\n", __func__);
#endif
}

static BOOL send_native_wheel_msgs(HWND hWnd, DWORD time, POINT cursor, int z, BOOL horizontal)
{
#if USE_WHEEL32
	MSG32 msg;
	LRESULT result;

	// We really need 32-bit DispatchMessage here.
	// Both native wheel messages use the hiword of wParam,
	// but on 16-bit Windows, wParam is 16-bit!
	// Using undocumented USER16's DispatchMessage32 allows us to specify
	// the high part of wParam without having to thunk into USER32

	if (!userapi.DispatchMessage32) {
#if TRACE_WHEEL
		dprintf(DPREFIX "%s: no win32\n", __func__);
#endif
		return FALSE;
	}

	// Use corresponding message type
	msg.hwnd = hWnd;
	msg.message = horizontal ? wheel_msg_ms_horz : wheel_msg_ms;

	if (!msg.message) {
#if TRACE_WHEEL
		dprintf(DPREFIX "%s: no native msg for %s wheel\n", __func__, horizontal ? "horz" : "ver");
#endif
		return FALSE;
	}

	// Put the sign-extended z argument in wParam
	z = -120 * z; // aka WHEEL_DELTA
	msg.wParam = z;
	msg.wParamHigh = z < 0 ? -1 : 0; // don't think we need full 32-bit arithmetic here

	// And fill in the rest of the MSG as normal
	msg.lParam = MAKELPARAM(cursor.x, cursor.y);
	msg.time = time;
	msg.pt = cursor;

	result = userapi.DispatchMessage32(&msg, TRUE /* we want 32-bit MSG */);

#if TRACE_WHEEL
	if (result) {
		dprintf(DPREFIX "%s: replied to native msg with %d, skip scrolling\n", __func__, result);
	} else {
		dprintf(DPREFIX "%s: didn't reply to native msg\n", __func__);
	}
#endif

	return result;
#else
	// No native messages in win16
	(void) hWnd; (void) time; (void) cursor; (void) z; (void) horizontal;
	return FALSE;
#endif /* USE_WHEEL32 */
}

/** GetMsgProc hook, called for every message before being returned by GetMessage. */
LRESULT CALLBACK __loadds WheelHookProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code >= 0) {
		// TODO Unclear if on win9x PeekMessage will also call this hook
		MSG FAR *msg = (MSG FAR *)lParam;
		if (msg->message == wheel_msg_private) {
			// This is our private `wheel_msg`
			BOOL horizontal = msg->wParam;
			int z = msg->lParam;

			// Try to send the native messages first
			if (!send_native_wheel_msgs(msg->hwnd, msg->time, msg->pt, z, horizontal)) {
				// But if they're not intercepted, do the simulated scrolling
				post_simulated_scroll_msgs(msg->pt, z, horizontal);
			}

			// Prevent us from intercepting this message if fwd'd
			msg->message = WM_NULL;
		}
	}

	return userapi.DefHookProc(code, wParam, lParam, &wheel_hook_proc_next);
}

/** Post a wheel_msg_private to the active window.
 *  The idea here is this function may be called during interrupt time,
 *  and very few winapi functions are safely callable at this point.
 *  So, we post a message, which will be captured by our WheelHookProc,
 *  at which point we will simulate all the necessary scrolling events. */
static void post_wheel_msg(int z, BOOL horizontal)
{
	HWND hWnd;
	POINT cursorpos;

	hWnd = userapi.GetActiveWindow();
	if (!hWnd) return;

#if TRACE_WHEEL
	dprintf(DPREFIX "post wheel_msg=0x%x to hWnd=0x%x : z=%d %s\n",
	        wheel_msg_private, hWnd, z, horizontal ? "horiz" : "vert");
#endif

	userapi.PostMessage(hWnd, wheel_msg_private, horizontal, z);
}
#else
LRESULT CALLBACK WheelHookProc(int code, WPARAM wParam, LPARAM lParam) {
	// Required since we export this symbol, but not use it
	(void)code; (void) wParam; (void) lParam;
	return 0;
}
#endif /* USE_WHEEL */

/** Called by the int33 mouse driver. */
void FAR int33_mouse_callback(uint16_t events, uint16_t buttons, int16_t x, int16_t y, int16_t delta_x, int16_t delta_y)
#pragma aux (INT33_CB) int33_mouse_callback
{
	int status = 0;

#if TRACE_EVENTS
	dprintf(DPREFIX "events=0x%x buttons=0x%x x=%d y=%d dx=%d dy=%d\n",
	        events, buttons, x, y, delta_x, delta_y);
#endif

	if (events & INT33_EVENT_MASK_LEFT_BUTTON_PRESSED)    status |= SF_B1_DOWN;
	if (events & INT33_EVENT_MASK_LEFT_BUTTON_RELEASED)   status |= SF_B1_UP;
	if (events & INT33_EVENT_MASK_RIGHT_BUTTON_PRESSED)   status |= SF_B2_DOWN;
	if (events & INT33_EVENT_MASK_RIGHT_BUTTON_RELEASED)  status |= SF_B2_UP;
	if (events & INT33_EVENT_MASK_CENTER_BUTTON_PRESSED)  status |= SF_B3_DOWN;
	if (events & INT33_EVENT_MASK_CENTER_BUTTON_RELEASED) status |= SF_B3_UP;

	if (events & INT33_EVENT_MASK_MOVEMENT) {
		status |= SF_MOVEMENT;
	}

#if USE_WHEEL
	if (flags.wheel && (events & INT33_EVENT_MASK_ANY_WHEEL_MOVEMENT)) {
		// If wheel API is enabled, higher byte of buttons contains wheel movement
		int8_t z = (buttons & 0xFF00) >> 8;
		BOOL horizontal = !!(events & INT33_EVENT_MASK_HORIZ_WHEEL_MOVEMENT);
		if (z) {
			post_wheel_msg(z, horizontal);
		}
	}
#endif

	if (events & INT33_EVENT_MASK_ABSOLUTE) {
		status |= SF_ABSOLUTE;

		// Clip the coordinates, we don't want any overflow error below...
		if (x < 0) x = 0;
		if (y < 0) y = 0;
		if (x > max_x) x = max_x;
		if (y > max_y) y = max_y;

		x = scaleu(x, max_x, 0xFFFF);
		y = scaleu(y, max_y, 0xFFFF);
	} else {
		// Prefer to use mickeys for relative motion if we don't have absolute data
		x = delta_x - prev_delta_x;
		y = delta_y - prev_delta_y;

		prev_delta_x = delta_x;
		prev_delta_y = delta_y;
	}

	// Unused
	(void) buttons;

	if ((status & ~SF_ABSOLUTE) == 0) {
		return; // Nothing to post
	}

#if TRACE_EVENTS
	dprintf(DPREFIX "post nb=%u status=0x%x ", num_buttons, status);
	if (status & SF_ABSOLUTE) {
		dprintf("x=%u y=%u\n", x, y);
	} else {
		dprintf("x=%d y=%d\n", x, y);
	}
#endif

	post_event(status, x, y, num_buttons, 0, 0);
}

#if USE_WIN386
static void display_switch_handler(int function)
#pragma aux display_switch_handler parm caller [ax] modify [ax bx cx dx si di]
{
	if (!flags.enabled) {
		return;
	}

	switch (function) {
	case INT2F_NOTIFY_BACKGROUND_SWITCH:
		dputs(DPREFIX "windows going background\n");

		break;
	case INT2F_NOTIFY_FOREGROUND_SWITCH:
		dputs(DPREFIX "windows going foreground, reconfiguring int33 driver\n");

		// Normally, we wouldn't need to do anything on a foreground switch
		// since Windows (VMD) would transparently switch to the int33 driver instance
		// corresponding to the Windows VM.
		// i.e. the state of the int33 driver should be transparently restored for us.
		// However, with some display drivers, the BIOS screen mode may not be completely
		// restored when Windows goes fullscreen, and this may confuse the int33 driver
		// into forgetting the window size, even if the int33 driver state was restored.
		// To avoid this, let's re-set the window size each time Windows goes fullscreen.

		// Additionally, the builtin int33 driver of some emulators cannot be instanced
		// by VMD (because these drivers effectively exist outside the emulated machine),
		// in which case the int33 driver is going to be "shared" between DOS and Windows,
		// resulting in loss of mouse function in Windows whenever a DOS VM is focused.
		// For these cases, let's just steal control from the DOS program when coming
		// back into Windows (i.e. let's set the event handler to our own).
		// The DOS program will likely lose mouse functionality at this point, but
		// at least it's better than Windows losing control of the mouse permanently.

		// Reset the window size...
		int33_set_mouse_speed(1, 1);
		int33_set_horizontal_window(0, max_x);
		int33_set_vertical_window(0, max_y);
		// and the event handler, but nothing else.
		int33_set_event_handler(INT33_EVENT_MASK_ALL, int33_mouse_callback);

		break;
	}
}

/** Interrupt 2F handler, which will be called on Windows 386 mode events. */
static void __declspec(naked) __far int2f_handler(void)
{
	_asm {
		; Preserve data segment
		push ds

		; Load our data segment
		push SEG prev_int2f_handler ; Let's hope that Windows relocates segments with interrupts disabled
		pop ds

		; Check functions we are interested in hooking
		cmp ax, 0x4001  ; Notify Background Switch
		je handle_it
		cmp ax, 0x4002  ; Notify Foreground Switch
		je handle_it

		; Otherwise directly jump to next handler
		jmp next_handler

	handle_it:
		pushad ; Save and restore 32-bit registers, we may clobber them from C
		call display_switch_handler
		popad

	next_handler:
		; Store the address of the previous handler
		push dword ptr [prev_int2f_handler]

		; Restore original data segment without touching the stack,
		; since we want to keep the prev handler address at the top
		push bp
		mov bp, sp
		mov ds, [bp + 6]  ; Stack looks like 0: bp, 2: prev_int2f_handler, 6: ds
		pop bp

		retf 2
	}
}

#endif /* USE_WIN386 */

#pragma code_seg ()

/* Driver exported functions. */

/** DLL entry point (or driver initialization routine).
 * The initialization routine should check whether a mouse exists.
 * @return nonzero value indicates a mouse exists.
 */
#pragma off (unreferenced)
BOOL FAR PASCAL LibMain(HINSTANCE hInstance, WORD wDataSegment,
                        WORD wHeapSize, LPSTR lpszCmdLine)
#pragma pop (unreferenced)
{
	uint16_t version = int33_get_driver_version();

	// For now we just check for the presence of any int33 driver version
	if (version == 0) {
		// No one responded to our request, we can assume no driver
		dos_print_string("To use VBMOUSE.DRV you have to run/install VBMOUSE.EXE first\r\n(or at least any other DOS mouse driver).\r\n\n$");
		dos_print_string("Press any key to terminate.$");
		dos_read_character();
		// This will cause a "can't load .drv" message from Windows
		// TODO: This aborts Windows startup, maybe we should still go on
		return 0;
	}

#if USE_WIN386
	if (is_windows_386_enhanced_mode()) {
		flags.has_win386 = true;
	}
#endif

	return 1;
}

/** Called by Windows to retrieve information about the mouse hardware. */
WORD FAR PASCAL Inquire(LPMOUSEINFO lpMouseInfo)
{
	lpMouseInfo->msExist = TRUE;
	lpMouseInfo->msRelative = 0;
	lpMouseInfo->msNumButtons = MOUSE_MAX_BUTTONS;
	lpMouseInfo->msRate = 80;
	return sizeof(MOUSEINFO);
}

/** Called by Windows to enable the mouse driver.
  * @param lpEventProc Callback function to call when a mouse event happens. */
VOID FAR PASCAL Enable(LPFN_MOUSEEVENT lpEventProc)
{
	// Store the windows-given callback
	_disable(); // Write to far pointer may not be atomic, and we could be interrupted mid-write
	eventproc = lpEventProc;
	_enable();

	if (!flags.enabled) {
		int33_reset_get_buttons(&num_buttons);
		num_buttons = BOUND(num_buttons, 2, MOUSE_MAX_BUTTONS);

#if USE_WIN386
		// If we are running under win386, hook int2f now.
		if (flags.has_win386) {
			_disable();
			prev_int2f_handler = _dos_getvect(0x2F);
			_dos_setvect(0x2F, int2f_handler);
			_enable();
		}
#endif

#if USE_WHEEL
		// Detect whether the int33 driver has wheel support
		flags.wheel = int33_get_capabilities() & 1;
		if (flags.wheel) {
			// Initialize functions we need
			userapi.hUser = (HINSTANCE) GetModuleHandle("USER");
			userapi.EnumChildWindows = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(55));
			userapi.DefHookProc = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(235));
			userapi.GetActiveWindow = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(60));
			userapi.GetClassName = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(58));
			userapi.GetParent = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(46));
			userapi.GetWindowLong = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(135));
			userapi.GetWindowText = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(36));
			userapi.IsWindowEnabled = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(35));
			userapi.PostMessage = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(110));
			userapi.RegisterWindowMessage = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(118));
			userapi.SetWindowsHook = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(121));
			userapi.UnhookWindowsHook = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(234));
			userapi.WindowFromPoint = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(30));

			wheel_msg_private = userapi.RegisterWindowMessage("VBMOUSE_WHEEL");

#if USE_WHEEL32
			userapi.DispatchMessage32 = (LPVOID) GetProcAddress(userapi.hUser, MAKEINTRESOURCE(822));
			wheel_msg_ms = userapi.RegisterWindowMessage("MSWHEEL_ROLLMSG");
			wheel_msg_ms_horz = 0; // TODO
#endif

			wheel_hook_proc_next = userapi.SetWindowsHook(WH_GETMESSAGE, (HOOKPROC)WheelHookProc);
		}
#endif

		// Set the speed to 1,1 to enlarge dosemu coordinate range by 8x16 times.
		// In other absolute drivers, this doesn't change coordinates nor actual speed (which is inherited from host)
		// In normal relative drivers, we'll use the raw mickeys anyways, so speed should also have no effect.
		int33_set_mouse_speed(1, 1);

		// Get what the int33 driver thinks the current coordinate range is
		max_x = 0; max_y = 0;
		int33_get_max_coordinates(&max_x, &max_y);
		if (!max_x || !max_y) { max_x = 640; max_y = 200; } // For really bad drivers

		// Multiply that by 8x16 to match dosemu coordinate range
		// (and also in case the driver-provided coordinate range is too small)
		max_x *= 8; max_y *= 16;

		// And use that to define the window size which is what most
		// absolute drivers will use to define the coordinate range
		int33_set_horizontal_window(0, max_x);
		int33_set_vertical_window(0, max_y);

		int33_set_event_handler(INT33_EVENT_MASK_ALL, int33_mouse_callback);

		flags.enabled = true;
	}
}

/** Called by Windows to disable the mouse driver. */
VOID FAR PASCAL Disable(VOID)
{
	if (flags.enabled) {
#if USE_WHEEL
		if (flags.wheel) {
			userapi.UnhookWindowsHook(WH_GETMESSAGE, (HOOKPROC)WheelHookProc);
		}
#endif
#if USE_WIN386
		if (flags.has_win386) {
			// When Windows is shutting down, it's not that important to correctly
			// preserve the interrupt chain since it will end up being restored.
			_dos_setvect(0x2F, prev_int2f_handler);
		}
#endif

		int33_reset(); // This removes our handler and all other settings

		flags.enabled = false;
	}
}

/** Called by Windows to retrieve the interrupt vector number used by this driver, or -1. */
int FAR PASCAL MouseGetIntVect(VOID)
{
	// Unclear if this is actually needed, or whether it needs the hw interrupt
	// rather than the software one.
	return 0x33;
}
