/*
 * VBMouse - DOS mouse driver resident part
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

#include <stdlib.h>
#include <string.h>
#include <i86.h>

#include "dlog.h"
#include "int15ps2.h"
#include "int10vga.h"
#include "int16kbd.h"
#include "int2fwin.h"
#include "int33.h"
#include "pic.h"
#include "serial.h"
#include "sermouse.h"
#include "vbox.h"
#include "vmware.h"
#include "mousetsr.h"

#define MSB_MASK 0x8000U

TSRDATA data;

static const char version_string[] = "VBADOS";

static const uint16_t default_cursor_graphic[] = {
    0x3FFF, 0x1FFF, 0x0FFF, 0x07FF,
    0x03FF, 0x01FF, 0x00FF, 0x007F,
    0x003F, 0x001F, 0x01FF, 0x00FF,
    0x30FF, 0xF87F, 0xF87F, 0xFCFF,
    0x0000, 0x4000, 0x6000, 0x7000,
    0x7800, 0x7C00, 0x7E00, 0x7F00,
    0x7F80, 0x7C00, 0x6C00, 0x4600,
    0x0600, 0x0300, 0x0300, 0x0000
};

/** Constraint current mouse position to the user-set window. */
static void bound_position_to_window(void)
{
	if (data.pos.x < data.min.x) data.pos.x = data.min.x;
	if (data.pos.x > data.max.x) data.pos.x = data.max.x;
	if (data.pos.y < data.min.y) data.pos.y = data.min.y;
	if (data.pos.y > data.max.y) data.pos.y = data.max.y;
}

/** Apply sensitivity to a raw mouse delta.
 *  @param sens value [5..100] given to set_mouse_sensitivity.
 *  @param x mouse delta in mickeys
 *  @return mouse delta scaled by sensitivity
 *
 *  Note this is not acceleration, we are still multiplying the delta by a
 *  linear factor supposedly derived from the sensivitity [5..100] value.
 *  Every mouse driver seems to use their own formula for computing this factor.
 *  I am going with f(x) = x(x+32)/4096 since it looks round and fits decently,
 *  even with integer math (we don't divide by 4096 until after multiplying by delta).
 *  @see INT33_SET_MOUSE_SENSITIVITY for what the factor should look like. */
int16_t apply_sensitivity(int16_t x, uint8_t sens, int16_t *rem)
{
	uint16_t factor = (sens * (sens + 32));
	// TODO Actually use a shift instead of division
	return scalei_rem(x, 4096, factor, rem);
}

/** Constraints coordinate value to the desired granularity,
 *  which must be a power of two. */
static inline int16_t snap_to_grid(int16_t val, int16_t granularity)
{
	// Build a bitmask that masks away the undesired low-order bits
	return val & (-granularity);
}

static void hide_text_cursor(void)
{
	// Restore the character under the old position of the cursor
	uint16_t __far *ch = get_video_char(&data.video_mode,
	                                    data.cursor_pos.x / (data.screen_scale.x * 8),
	                                    data.cursor_pos.y / (data.screen_scale.y * 8));
	*ch = data.cursor_prev_char;
	data.cursor_visible = false;
}

static void show_text_cursor(void)
{
	uint16_t __far *ch = get_video_char(&data.video_mode,
	                                    data.pos.x / (data.screen_scale.x * 8),
	                                    data.pos.y / (data.screen_scale.y * 8));
	data.cursor_prev_char = *ch;
	data.cursor_pos = data.pos;
	*ch = (*ch & data.cursor_text_and_mask) ^ data.cursor_text_xor_mask;
	data.cursor_visible = true;
}

/** Given the new position of the cursor, compute the both our source
 *  (i.e. the mouse cursor shape) and target clipping areas.
 *  @param cursor_pos cursor position
 *  @param start top left corner of clipping box in screen
 *  @param size size of the clipping box in screen as well as cursor shape
 *  @param offset top left corner of clipping box in mouse cursor shape */
static bool get_graphic_cursor_area(struct point __far *cursor_pos,
                                    struct point __far *start,
                                    struct point __far *size,
                                    struct point __far *offset)
{
	start->x = (cursor_pos->x / data.screen_scale.x) - data.cursor_hotspot.x;
	start->y = (cursor_pos->y / data.screen_scale.y) - data.cursor_hotspot.y;
	size->x = GRAPHIC_CURSOR_WIDTH;
	size->y = GRAPHIC_CURSOR_HEIGHT;
	offset->x = 0;
	offset->y = 0;

	// Start clipping around
	// Cursor is left/top of visible area
	if (start->x <= -size->x) {
		return false;
	} else if (start->x < 0) {
		offset->x += -start->x;
		size->x   -= -start->x;
		start->x = 0;
	}
	if (start->y <= -size->y) {
		return false;
	} else if (start->y < 0) {
		offset->y += -start->y;
		size->y   -= -start->y;
		start->y = 0;
	}
	// Cursor is right/bottom of visible area
	if (start->x > data.video_mode.pixels_width) {
		return false; // Don't render cursor
	} else if (start->x + size->x > data.video_mode.pixels_width) {
		size->x -= (start->x + size->x) - data.video_mode.pixels_width;
	}
	if (start->y > data.video_mode.pixels_height) {
		return false;
	} else if (start->y + size->y > data.video_mode.pixels_height) {
		size->y -= (start->y + size->y) - data.video_mode.pixels_height;
	}

	return true;
}

static inline uint8_t * get_prev_graphic_cursor_scanline(unsigned bytes_per_line,
                                                         unsigned num_lines,
                                                         unsigned plane,
                                                         unsigned y)
{
	return &data.cursor_prev_graphic[((plane * num_lines) + y) * bytes_per_line];
}

static inline uint16_t get_graphic_cursor_and_mask_line(unsigned y)
{
	return data.cursor_graphic[y];
}

static inline uint16_t get_graphic_cursor_xor_mask_line(unsigned y)
{
	return data.cursor_graphic[GRAPHIC_CURSOR_HEIGHT + y];
}

/** Compute the total number of bytes between start and end pixels,
 *  rounding up as necessary to cover all bytes. */
static inline unsigned get_scanline_segment_bytes(unsigned bits_per_pixel, unsigned start, unsigned size)
{
	// Get starting byte (round down)
	unsigned start_byte = (start * bits_per_pixel) / 8;
	// Get end byte (round up)
	unsigned end_byte = (((start + size) * bits_per_pixel) + (8-1)) / 8;

	return end_byte - start_byte;
}

/** Creates a bitmask that extracts the topmost N bits of a byte. */
static inline uint8_t build_pixel_mask(unsigned bits_per_pixel)
{
	if      (bits_per_pixel == 1) return 0x80;
	else if (bits_per_pixel == 2) return 0xC0;
	else if (bits_per_pixel == 4) return 0xF0;
	else                          return 0xFF;
}

/** Hides the graphical mouse cursor, by restoring the contents of
 *  data.cursor_prev_graphic (i.e. what was below the cursor before we drew it)
 *  to video memory. */
static void hide_graphic_cursor(void)
{
	struct modeinfo *info = &data.video_mode;
	struct point start, size, offset;
	unsigned cursor_bytes_per_line;
	unsigned plane, y;

	// Compute the area where the cursor is currently positioned
	if (!get_graphic_cursor_area(&data.cursor_pos, &start, &size, &offset)) {
		return;
	}

	// For each scanline, we will copy this amount of bytes
	cursor_bytes_per_line = get_scanline_segment_bytes(info->bits_per_pixel,
	                                                   start.x, size.x);

	for (plane = 0; plane < info->num_planes; plane++) {
		if (info->num_planes > 1) vga_select_plane(plane);

		for (y = 0; y < size.y; y++) {
			uint8_t __far *line = get_video_scanline(info, start.y + y)
			                      + (start.x * info->bits_per_pixel) / 8;
			uint8_t *prev = get_prev_graphic_cursor_scanline(cursor_bytes_per_line, size.y,
			                                                 plane, y);

			// Restore this scaline from cursor_prev
			_fmemcpy(line, prev, cursor_bytes_per_line);
		}
	}

	data.cursor_visible = false;
}

/** Renders the graphical cursor.
 *  It will also backup whatever pixels are below
 *  the cursor area to cursor_prev_graphic. */
static void show_graphic_cursor(void)
{
	const struct modeinfo *info = &data.video_mode;
	struct point start, size, offset;
	unsigned cursor_bytes_per_line;
	const uint8_t msb_pixel_mask = build_pixel_mask(info->bits_per_pixel);
	unsigned plane, y;

	// Compute the area where the cursor is supposed to be drawn
	if (!get_graphic_cursor_area(&data.pos, &start, &size, &offset)) {
		return;
	}

	// For each scanline, we will copy this amount of bytes
	cursor_bytes_per_line = get_scanline_segment_bytes(info->bits_per_pixel,
	                                                   start.x, size.x);

	for (plane = 0; plane < info->num_planes; plane++) {
		if (info->num_planes > 1) vga_select_plane(plane);

		for (y = 0; y < size.y; y++) {
			uint8_t __far *line = get_video_scanline(info, start.y + y)
			                      + (start.x * info->bits_per_pixel) / 8;
			uint8_t *prev = get_prev_graphic_cursor_scanline(cursor_bytes_per_line, size.y,
			                                                 plane, y);
			uint16_t cursor_and_mask = get_graphic_cursor_and_mask_line(offset.y + y)
			                           << offset.x;
			uint16_t cursor_xor_mask = get_graphic_cursor_xor_mask_line(offset.y + y)
			                           << offset.x;
			unsigned x;

			// First, backup this scanline to prev before any changes
			_fmemcpy(prev, line, cursor_bytes_per_line);

			if (info->bits_per_pixel < 8) {
				uint8_t pixel_mask = msb_pixel_mask;
				uint8_t pixel = *line;

				// when start.x is not pixel aligned,
				// scaline points the previous multiple of pixels_per_byte;
				// and the initial pixel will not be at the MSB of it.
				// advance the pixel_mask accordingly
				pixel_mask >>= (start.x * info->bits_per_pixel) % 8;

				for (x = 0; x < size.x; x++) {
					// The MSBs of each mask correspond to the current pixel
					if (!(cursor_and_mask & MSB_MASK)) {
						pixel &= ~pixel_mask;
					}
					if (cursor_xor_mask & MSB_MASK) {
						pixel ^= pixel_mask;
					}

					// Advance to the next pixel
					pixel_mask >>= info->bits_per_pixel;
					if (!pixel_mask) {
						// Time to advance to the next byte
						*line = pixel; // Save current byte first
						pixel = *(++line);
						pixel_mask = msb_pixel_mask;
					}

					// Advance to the next bit in the cursor mask
					cursor_and_mask <<= 1;
					cursor_xor_mask <<= 1;
				}

				if (pixel_mask != msb_pixel_mask) {
					// We ended up in the middle of a byte, save it
					*line = pixel;
				}
			} else if (info->bits_per_pixel == 8) {
				// Simplified version for byte-aligned pixels
				for (x = 0; x < size.x; x++) {
					uint8_t pixel = 0;

					if (cursor_and_mask & MSB_MASK) {
						pixel = *line;
					}
					if (cursor_xor_mask & MSB_MASK) {
						pixel ^= 0x0F; // Use 0x0F as "white pixel"
					}

					// Advance to the next pixel
					*line = pixel;
					++line;

					// Advance to the next bit in the cursor mask
					cursor_and_mask <<= 1;
					cursor_xor_mask <<= 1;
				}
			}
		}
	}

	data.cursor_pos = data.pos;
	data.cursor_visible = true;
}

/** Refreshes cursor position and visibility. */
static void refresh_cursor(void)
{
	bool should_show = data.hidden_count == 0;
	bool pos_changed, needs_refresh;

#if USE_WIN386
	// Windows 386 is already rendering the cursor for us.
	// Hide our own.
	if (data.w386cursor) should_show = false;
#endif

#if USE_VIRTUALBOX
	if (data.vbavail && data.vbwantcursor) {
		// We want to use the VirtualBox host cursor.
		// See if we have to update its visibility.
		int err = 0;
		if (should_show != data.cursor_visible) {
			err = vbox_set_pointer_visible(&data.vb, should_show);
			if (err == 0 && data.vbhaveabs) {
				data.cursor_visible = should_show;
			}
		}
		if (err == 0 && data.vbhaveabs) {
			// No need to refresh the cursor; VirtualBox is already showing it for us.
			return;
		}
	}
#endif

	pos_changed = data.cursor_pos.x != data.pos.x || data.cursor_pos.y != data.pos.y;
	needs_refresh = should_show && pos_changed || should_show != data.cursor_visible;

	if (!needs_refresh) {
		// Nothing to do
		return;
	}

	if (data.video_mode.type == VIDEO_TEXT) {
		// Text video mode
		if (data.cursor_visible) {
			// Hide the cursor at the old position if any
			hide_text_cursor();
		}
		if (should_show) {
			// Show the cursor at the new position
			show_text_cursor();
		}
	} else if (data.video_mode.type != VIDEO_UNKNOWN) {
		// Graphic video modes

		bool video_planar = data.video_mode.num_planes > 1;
		struct videoregs regs;
		// If current video mode is planar,
		// we will have to play with the VGA registers
		// so let's save and restore them.
		if (video_planar) {
			vga_save_registers(&regs);
			vga_set_graphics_mode(&regs, 0, 0);
		}

		if (data.cursor_visible) {
			hide_graphic_cursor();
		}
		if (should_show) {
			show_graphic_cursor();
		}

		if (video_planar) {
			vga_restore_register(&regs);
		}
	} else {
		// Unknown video mode, don't render cursor.
	}
}

/** Forcefully hides the mouse cursor if shown. */
static void hide_cursor(void)
{
#if USE_VIRTUALBOX
	if (data.vbavail && data.vbwantcursor) {
		vbox_set_pointer_visible(&data.vb, false);
		if (data.vbhaveabs) {
			data.cursor_visible = false;
		}
	}
#endif

	if (data.cursor_visible) {
		if (data.video_mode.type == VIDEO_TEXT) {
			hide_text_cursor();
		} else if (data.video_mode.type != VIDEO_UNKNOWN) {
			hide_graphic_cursor();
		}
	}
}

/** Loads the current graphic cursor,
 *  which in this case means uploading it to the host. */
static void load_cursor(void)
{
#if USE_VIRTUALBOX
	if (data.vbavail && data.vbwantcursor) {
		VMMDevReqMousePointer *req = (VMMDevReqMousePointer *) data.vb.buf;
		const unsigned width = GRAPHIC_CURSOR_WIDTH, height = GRAPHIC_CURSOR_HEIGHT;
		uint8_t  *output = req->pointerData;
		unsigned int y, x;

		memset(req, 0, sizeof(VMMDevReqMousePointer));

		req->header.size = vbox_req_mouse_pointer_size(width, height);
		req->header.version = VMMDEV_REQUEST_HEADER_VERSION;
		req->header.requestType = VMMDevReq_SetPointerShape;
		req->header.rc = -1;

		req->fFlags = VBOX_MOUSE_POINTER_SHAPE;
		req->xHot = BOUND(data.cursor_hotspot.x, 0, width);
		req->yHot = BOUND(data.cursor_hotspot.y, 0, height);
		req->width = width;
		req->height = height;

		// AND mask
		// int33 format is 1-bit per pixel packed into 16-bit LE values,
		// while VirtualBox wants 1-bit per pixel packed into 8-bit.
		// All we have to do is byteswap 16-bit values.
		for (y = 0; y < height; ++y) {
			uint16_t cursor_line = get_graphic_cursor_and_mask_line(y);
			output[0] = (cursor_line >> 8) & 0xFF;
			output[1] = cursor_line & 0xFF;
			output += GRAPHIC_CURSOR_SCANLINE_LEN;
		}

		// XOR mask
		// int33 format is again 1-bit per pixel packed into 16-bit LE values,
		// however VirtualBox wants 4-byte per pixel packed "RGBA".
		for (y = 0; y < height; ++y) {
			uint16_t cursor_line = get_graphic_cursor_xor_mask_line(y);

			for (x = 0; x < width; ++x) {
				// MSB of line is current mask bit, we shift it on each iteration
				uint8_t val = (cursor_line & MSB_MASK) ? 0xFF : 0;

				output[0] = val;
				output[1] = val;
				output[2] = val;
				output[3] = 0;

				cursor_line <<= 1;
				output += 4;
			}
		}

		dputs("Loading cursor to VBox");

		vbox_send_request(data.vb.iobase, data.vb.dds.physicalAddress);

		if (req->header.rc != 0) {
			dputs("Could not send cursor to VirtualBox");
			return;
		}

		// After we send this message, it looks like VirtualBox shows the cursor
		// even if we didn't actually want it to be visible at this point.
		vbox_set_pointer_visible(&data.vb, false);
	}
#endif
}

/** Reloads the information about the current video mode. */
static void reload_video_info(void)
{
	get_current_video_mode_info(&data.video_mode);

	data.screen_max.x = data.video_mode.pixels_width - 1;
	data.screen_max.y = data.video_mode.pixels_height - 1;
	data.screen_scale.x = 1;
	data.screen_scale.y = 1;
	data.screen_granularity.x = 1;
	data.screen_granularity.y = 1;

	// The actual range of coordinates expected by int33 clients
	// is, for some reason, different than real resolution in some modes.
	// For example, 320x... modes are mapped to 640x... pixels.
	if (data.video_mode.pixels_width == 320) {
		data.screen_max.x = 640 - 1;
		data.screen_scale.x = 640 / 320;
	}

	// In text modes, we are supposed to always round the mouse cursor
	// to character boundaries.
	if (data.video_mode.type == VIDEO_TEXT) {
		// Always assume 8x8 character size irregardless of true font
		data.screen_granularity.x = 8;
		data.screen_granularity.y = 8;
	}

	dprintf("Current video mode=%x screen_max=%d,%d\n",
	        data.video_mode.mode, data.screen_max.x, data.screen_max.y);
}

/** True if the current video is different from what we have stored
 *  and we probably need to recompute video mode info. */
static inline bool video_mode_changed(void)
{
	uint8_t cur_mode = bda_get_video_mode() & ~0x80;

	if (cur_mode != data.video_mode.mode)
		return true;

	if (data.video_mode.type == VIDEO_TEXT) {
		// Also check to see if the font size was changed..
		return data.video_mode.pixels_height != (bda_get_last_row()+1) * 8;
	} else {
		return false;
	}
}

/** Checks if the video mode has changed and if so
 *  refreshes the information about the current video mode.  */
static void refresh_video_info(void)
{
	if (video_mode_changed()) {
		if (data.cursor_visible) {
			// Assume cursor is lost with no way to restore prev contents
			data.cursor_visible = false;
		}

		reload_video_info();

		// This is one of these compatibility-delicate things
		// TODO: Investigate correct behavior here
		if (data.video_mode.type != VIDEO_UNKNOWN) {
			// If we know the screen size for this mode, then reset the window to it
			data.min.x = 0;
			data.min.y = 0;
			data.max.x = data.screen_max.x;
			data.max.y = data.screen_max.y;
		}
	}
}

/** Obtains INT33_EVENT_MASK bitmask corresponding to btn. */
static uint16_t button_event_mask(int btn, bool released)
{
	unsigned int idx;
	if (btn >= 3) {
		idx = INT33_EVENT_MASK_4TH_BUTTON_PRESSED_INDEX;
		btn -= 3;
	} else {
		idx = INT33_EVENT_MASK_LEFT_BUTTON_PRESSED_INDEX;
	}
	idx += (btn * 2);
	if (released) idx++;
	return 1 << idx;
}

/** Calls the application-registered event handler. */
static void call_event_handler(uint16_t events, uint16_t buttons,
                               int16_t x, int16_t y,
                               int16_t delta_x, int16_t delta_y,
                               void (__far *handler)());
#pragma aux call_event_handler = \
	"push bp" \
	"mov bp, sp" \
	"push ds" \
	"call dword ptr 0x2[bp]" \
	"pop ds" \
	"pop bp" \
	__parm __caller [ax] [bx] [cx] [dx] [si] [di] [] \
	__modify [es fs gs]

/** Process a mouse event internally.
 *  @param buttons currently pressed buttons as a bitfield
 *  @param absolute whether mouse coordinates are an absolute value
 *  @param x y if absolute, then absolute coordinates in screen pixels
 *             if relative, then relative coordinates in mickeys
 *  @param wheeln wheel number (0 = vertical, 1 = horizontal)
 *  @param z delta movement reported for that wheel (or 0)
 */
static void handle_mouse_event(uint16_t buttons, bool absolute, int x, int y, char wheeln, int z)
{
	uint16_t events = 0;
	int i;

#if TRACE_EVENTS
	dprintf("handle mouse event %s buttons=0x%hx x=%d y=%d z%d=%d\n",
	        absolute ? "absolute" : "relative", buttons, x, y, wheeln, z);
#endif

	if (absolute) {
		// Absolute movement: x,y are in screen pixels units
		events |= INT33_EVENT_MASK_ABSOLUTE;

		if (x != data.pos.x || y != data.pos.y) {
			events |= INT33_EVENT_MASK_MOVEMENT;

			// Simulate a fake relative movement in mickeys
			// This is almost certainly broken.
			// Programs that expect relative movement data
			// will almost never set a mickeyPerPixel value.
			// So all we can do is guess.
			if (data.abs_pos.x >= 0 && data.abs_pos.y >= 0) {
				data.delta.x += (x - data.abs_pos.x) * 8;
				data.delta.y += (y - data.abs_pos.y) * 8;
			}
			data.abs_pos.x = x;
			data.abs_pos.y = y;

			// Set the new absolute position
			data.pos.x = x;
			data.pos.y = y;
			data.pos_pixel_frac.x = 0;
			data.pos_pixel_frac.y = 0;
			data.pos_sens_frac.x = 0;
			data.pos_sens_frac.y = 0;
		}
	} else if (x || y) {
		// Relative movement: x,y are in mickeys
		uint16_t cur_ticks = bda_get_tick_count_lo();
		unsigned ax = abs(x), ay = abs(y);

		events |= INT33_EVENT_MASK_MOVEMENT;

		// Check if a tick has passed, if so update speed
		if (data.last_motion_ticks != cur_ticks) {
			uint16_t elapsed_ticks = cur_ticks - data.last_motion_ticks;
			data.cur_speed = (data.total_motion / elapsed_ticks) * 18; // Extrapolate speed from movement in this tick
#if TRACE_EVENTS
			dprintf("mouse speed = %u / threshold = %u  total_motion in last %u ticks = %u\n", data.cur_speed, data.double_speed_threshold * data.double_speed_threshold, elapsed_ticks, data.total_motion);
#endif
			data.total_motion = 0;
			data.last_motion_ticks = cur_ticks;
		}
		data.total_motion += ax * ax + ay * ay;

		// Apply sensitivity now, since unlike acceleration/speed, it affects the raw mickey counters
		x = apply_sensitivity(x, data.sensitivity_x, &data.pos_sens_frac.x);
		y = apply_sensitivity(y, data.sensitivity_y, &data.pos_sens_frac.y);

		// Update the raw mickey counters
		data.delta.x += x;
		data.delta.y += y;

		// Invalidate last abs position
		data.abs_pos.x = -1;
		data.abs_pos.y = -1;

		// Convert mickeys into pixels, applying speed and acceleration

		// If more than the double speed threshold has been moved in the last second,
		// double the speed
		if (data.cur_speed > data.double_speed_threshold * data.double_speed_threshold) {
			x *= 2;
			y *= 2;
		}

		// Apply mickeysPerLine. Keep the fractional part for the next movement!
		data.pos.x += scalei_rem(x, data.mickeysPerLine.x, 8, &data.pos_pixel_frac.x);
		data.pos.y += scalei_rem(y, data.mickeysPerLine.y, 8, &data.pos_pixel_frac.y);
	}

	bound_position_to_window();

#if USE_WHEEL
	if (data.num_wheels && z) {
		if (!data.usewheelapi && (data.wheel_key[wheeln][WHEEL_DIR_UP] || data.wheel_key[wheeln][WHEEL_DIR_DOWN])) {
			// Emulate keystrokes on wheel movement
			if (z < 0 && data.wheel_key[wheeln][WHEEL_DIR_UP]) {
				for (; z < 0; z++) {
					int16_store_keystroke(data.wheel_key[wheeln][WHEEL_DIR_UP], 0);
				}
			} else if (z > 0 && data.wheel_key[wheeln][WHEEL_DIR_DOWN]) {
				for (; z > 0; z--) {
					int16_store_keystroke(data.wheel_key[wheeln][WHEEL_DIR_DOWN], 0);
				}
			}
		} else {
			if (wheeln == 1) events |= INT33_EVENT_MASK_HORIZ_WHEEL_MOVEMENT;
			else             events |= INT33_EVENT_MASK_WHEEL_MOVEMENT;
			// Higher byte of buttons contains wheel movement
			buttons |= (z & 0xFF) << 8;
			// Accumulate delta wheel movement
			data.wheel[wheeln].delta += z;
			data.wheel[wheeln].last.x = data.pos.x;
			data.wheel[wheeln].last.y = data.pos.y;
		}
	}
#endif

	// Update button status
	for (i = 0; i < data.num_buttons; ++i) {
		uint8_t btn = 1 << i;
		uint16_t evt = 0;
		if ((buttons & btn) && !(data.buttons & btn)) {
			// Button pressed
			evt = button_event_mask(i, false);
			data.button[i].pressed.count++;
			data.button[i].pressed.last.x = data.pos.x;
			data.button[i].pressed.last.y = data.pos.y;
		} else if (!(buttons & btn) && (data.buttons & btn)) {
			// Button released
			evt = button_event_mask(i, true);
			data.button[i].released.count++;
			data.button[i].released.last.x = data.pos.x;
			data.button[i].released.last.y = data.pos.y;
		}
		events |= evt;
	}
	data.buttons = buttons;

	refresh_video_info();
	refresh_cursor();

	if (!data.event_handler) {
		// No event handler
		return;
	}

	events &= data.event_mask;
	if (!(events & ~INT33_EVENT_MASK_ABSOLUTE)) {
		// No event passes the mask
		return;
	}

	x = snap_to_grid(data.pos.x, data.screen_granularity.x);
	y = snap_to_grid(data.pos.y, data.screen_granularity.y);

#if TRACE_EVENTS
	dprintf("calling user event handler events=0x%x buttons=0x%x x=%d y=%d dx=%d dy=%d\n",
	        events, buttons, x, y, data.delta.x, data.delta.y);
#endif

	call_event_handler(events, buttons, x, y, data.delta.x, data.delta.y,
	                   data.event_handler);

#if TRACE_EVENTS
	dputs("return from user event handler");
#endif
}

static void handle_ps2_packet(void)
{
	unsigned status = data.cur_packet[0];

	// Decode basic PS/2 packet
	unsigned buttons = status & (PS2M_STATUS_BUTTON_1 | PS2M_STATUS_BUTTON_2 | PS2M_STATUS_BUTTON_3);
	int x = data.cur_packet[1], y = data.cur_packet[2];

	// For the extended byte...
	bool abs = false;
	int z = 0;
	char wheeln = 0;

	// Sign-extend X, Y as per the status byte
	x =   status & PS2M_STATUS_X_NEG ? 0xFF00 | x : x;
	y = -(status & PS2M_STATUS_Y_NEG ? 0xFF00 | y : y);

	// Decode extended byte
#if USE_WHEEL
	switch (data.device_id) {
	case PS2M_DEVICE_ID_IMPS2:
		// ImPS/2. The fourth packet is the (vertical) wheel movement.
		z  = (int8_t) data.cur_packet[3];
		break;
#if USE_IMEX
	case PS2M_DEVICE_ID_IMEX:
	case PS2M_DEVICE_ID_IMEX_HORZ:
		// IntelliMouse Explorer. It can report either:
		if (data.cur_packet[3] & PS2M_IMEX_VERTICAL_SCROLL) {
			// Vertical scrolling, with 6 bits of precision.
			z = sign_extend(data.cur_packet[3], 6);
			// Assume 4th/5th buttons are still pressed if they were
			buttons |= data.buttons & (INT33_BUTTON_MASK_4TH|INT33_BUTTON_MASK_5TH);
		} else if (data.cur_packet[3] & PS2M_IMEX_HORIZONTAL_SCROLL) {
			// Horizontal scrolling, with 6 bits of precision.
			z = sign_extend(data.cur_packet[3], 6);
			wheeln = 1;
			buttons |= data.buttons & (INT33_BUTTON_MASK_4TH|INT33_BUTTON_MASK_5TH);
		} else {
			// Or 2 extra buttons (4, 5)
			if (data.cur_packet[3] & PS2M_IMEX_BUTTON_4) {
				buttons |= INT33_BUTTON_MASK_4TH;
			}
			if (data.cur_packet[3] & PS2M_IMEX_BUTTON_5) {
				buttons |= INT33_BUTTON_MASK_5TH;
			}
			// Plus (vertical) scrolling with 4 bits of precision.
			z = sign_extend(data.cur_packet[3], 4);
		}
		break;
#endif /* USE_IMEX */
	}
#endif /* USE_WHEEL */

#if TRACE_PROTO
	dprintf("ps2 decoded packet buttons=%x x=%d y=%d z%d=%d\n", buttons, x, y, wheeln, z);
#endif /* TRACE_PROTO */

#if USE_VIRTUALBOX
	if (data.vbavail) {
		uint16_t vbx, vby;
		if ((vbox_get_mouse(&data.vb, &abs, &vbx, &vby) == 0) && abs) {
			// VirtualBox gives unsigned coordinates from 0...0xFFFFU,
			// scale to 0..screen_size (in pixels).
			refresh_video_info();
			// If the user is using a window larger than the screen, use it.
			x = scaleu(vbx, 0xFFFFU, MAX(data.max.x, data.screen_max.x));
			y = scaleu(vby, 0xFFFFU, MAX(data.max.y, data.screen_max.y));
			data.vbhaveabs = true;
		} else {
			// VirtualBox does not support absolute coordinates,
			// or user has disabled them.
			data.vbhaveabs = false;
			// Rely on PS/2 relative coordinates.
		}
	}
#endif /* USE_VIRTUALBOX */

#if USE_VMWARE
	if (data.vmwavail) {
		uint32_t vmwstatus = vmware_abspointer_status();
		uint16_t data_avail = vmwstatus & VMWARE_ABSPOINTER_STATUS_MASK_DATA;

#if TRACE_EVENTS
		dprintf("vmware status=0x%lx\n", vmwstatus);
#endif

		if (data_avail >= VMWARE_ABSPOINTER_DATA_PACKET_SIZE) {
			struct vmware_abspointer_data vmw;
			vmware_abspointer_data(VMWARE_ABSPOINTER_DATA_PACKET_SIZE, &vmw);

#if TRACE_EVENTS
			dprintf("vmware pstatus=0x%x x=%d y=%d z=%d\n",
			        status, vmw.x, vmw.y, (int) (uint8_t) vmw.z);
#endif

			if (vmw.status & VMWARE_ABSPOINTER_STATUS_RELATIVE) {
				x = (int16_t) vmw.x;
				y = (int16_t) vmw.y;
				z = (uint8_t) vmw.z;
			} else {
				abs = true;
				// Scale to screen coordinates
				refresh_video_info();
				x = scaleu(vmw.x & 0xFFFFU, 0xFFFFU,
				           MAX(data.max.x, data.screen_max.x));
				y = scaleu(vmw.y & 0xFFFFU, 0xFFFFU,
				           MAX(data.max.y, data.screen_max.y));
				z = (uint8_t) vmw.z;
				wheeln = 0; // VMware only supports wheel 0
			}

			if (vmw.status & VMWARE_ABSPOINTER_STATUS_BUTTON_LEFT) {
				buttons |= INT33_BUTTON_MASK_LEFT;
			}
			if (vmw.status & VMWARE_ABSPOINTER_STATUS_BUTTON_RIGHT) {
				buttons |= INT33_BUTTON_MASK_RIGHT;
			}
			if (vmw.status & VMWARE_ABSPOINTER_STATUS_BUTTON_MIDDLE) {
				buttons |= INT33_BUTTON_MASK_CENTER;
			}
		} else {
			return; // Ignore the PS/2 packet otherwise, it is likely garbage
		}
	}
#endif /* USE_VMWARE */

	handle_mouse_event(buttons, abs, x, y, wheeln, z);
}

/** PS/2 BIOS calls this routine to notify mouse events.
 *  In our case, each time we receive a byte from the mouse. */
static void ps2_mouse_handler(uint16_t word0, uint16_t word1, uint16_t word2, uint16_t word3)
{
#pragma aux ps2_mouse_handler "*" parm caller [ax] [bx] [cx] [dx] modify [ax bx cx dx si di es fs gs]

	uint16_t ticks = bda_get_tick_count_lo();

	// Are we using the BIOS in 3-packet mode directly?
	if (data.bios_packet_size == PS2M_PACKET_SIZE_STD) {
		// Just forward it to the full packet handler.
		data.cur_packet[0] = word0;
		data.cur_packet[1] = word1;
		data.cur_packet[2] = word2;
		(void) word3;
		handle_ps2_packet();
		return;
	}

	// Otherwise we are using the BIOS in 1-packet size mode,
	// receiving one byte at a time.
	// We have to compute synchronization ourselves.

	if (data.cur_packet_bytes &&
	        ticks >= data.cur_packet_ticks + MAX_PACKET_DELAY) {
		// Assume the start of a new packet
		dprintf("dropping packet! cur_bytes=%u prev_ticks=%u new_ticks=%u\n",
		        data.cur_packet_bytes, data.cur_packet_ticks, ticks);
		data.cur_packet_bytes = 0;
	}
	if (data.cur_packet_bytes == 0) {
		data.cur_packet_ticks = ticks;
	}

#if TRACE_PROTO
	dprintf("ps2 callback byte %d/%d = %hx\n",
	        1 + data.cur_packet_bytes, data.packet_size, word0 & 0xFF);
#endif /* TRACE_PROTO */

	data.cur_packet[data.cur_packet_bytes] = word0;
	data.cur_packet_bytes++;

	if (data.cur_packet_bytes >= data.packet_size) {
		handle_ps2_packet();
		data.cur_packet_bytes = 0;
	}
}

void __declspec(naked) __far ps2_mouse_callback()
{
	__asm {
		pusha
		push ds
		push es
		push fs
		push gs

		; 8 + 4 saved registers, 24 bytes
		; plus 4 bytes for retf address
		; = 28 bytes of stack before callback args
		; The BIOS always pushes 4 words, so first BIOS parameter is at bp + 28 + 6

		mov bp, sp
		push cs
		pop ds

		mov ax,[bp+28+6]	; Status
		mov bx,[bp+28+4]	; X
		mov cx,[bp+28+2]	; Y
		mov dx,[bp+28+0]	; Z

		call ps2_mouse_handler

		pop gs
		pop fs
		pop es
		pop ds
		popa

		retf
	}
}

#if USE_INTEGRATION
static void set_absolute(bool enable)
{
#if USE_VIRTUALBOX
	data.vbhaveabs = false;
	if (data.vbavail) {
		int err = vbox_set_mouse(&data.vb, enable, false);
		if (enable && !err) {
			dputs("VBox absolute mouse enabled");
			data.vbhaveabs = true;
		} else if (!enable) {
			dputs("VBox absolute mouse disabled");
		}
	}
#endif /* USE_VIRTUALBOX */
#if USE_VMWARE
	if (data.vmwavail) {
		if (enable) {
			uint16_t data_avail;
			// It looks like a reset of the PS/2 mouse completely disables
			// the vmware interface, so we have to reenable it from scratch.
			vmware_abspointer_cmd(VMWARE_ABSPOINTER_CMD_ENABLE);
			vmware_abspointer_data_clear();
			vmware_abspointer_cmd(VMWARE_ABSPOINTER_CMD_REQUEST_ABSOLUTE);

			dputs("VMware absolute mouse enabled");
		} else {
			vmware_abspointer_cmd(VMWARE_ABSPOINTER_CMD_REQUEST_RELATIVE);
			vmware_abspointer_cmd(VMWARE_ABSPOINTER_CMD_DISABLE);

			dputs("VMware absolute mouse disabled");
		}
	}
#endif /* USE_VMWARE */
}
#endif /* USE_INTEGRATION */

static bool reset_ps2_mouse()
{
	int err;

	// Stop receiving bytes...
	ps2m_enable(false);

	data.port = 0;
	data.bios_packet_size = PS2M_PACKET_SIZE_STREAMING; // Default to use the BIOS in streaming mode
	data.packet_size = PS2M_PACKET_SIZE_STD;
	data.cur_packet_bytes = 0;
	data.cur_packet_ticks = 0;
	data.num_buttons = MIN(3, MAX_BUTTONS);
#if USE_WHEEL
	data.num_wheels = 0;
	data.usewheelapi = 0;
#endif

	err = ps2m_get_device_id(&data.device_id);
	if (err) data.device_id = PS2M_DEVICE_ID_STD;

#if USE_WIN386
	if (data.haswin386) {
		uint8_t device_id;
		// Normally, win386 does not support anything except standard mouse type
		// and standard packet size. We should not try setting up the BIOS
		// in streaming mode as some versions of Windows will silently fail to do so.

		// However, our special wheelvkd will allow us to use streaming mode.
		// wheelvkd signals it is running by using a the imex device IDs even
		// before the knocking sequence:
		if (data.device_id == PS2M_DEVICE_ID_STD) {
			// Our special driver is NOT running...
			dputs("Windows running, using standard packet size");
			data.bios_packet_size = PS2M_PACKET_SIZE_STD;
		}
	}
#endif /* USE_WIN386 */

	// Try to init PS/2 BIOS with desired packet size / streaming mode
	err = ps2m_init(data.bios_packet_size);

	if (err && data.bios_packet_size != PS2M_PACKET_SIZE_STD) {
		// However, if there is an error, drop down to std packet size
		// Emulators like DOSBox don't support anything but plain packet size
		dputs("BIOS doesn't support streaming mode, using standard packet size");
		data.bios_packet_size = PS2M_PACKET_SIZE_STD;
		err = ps2m_init(data.bios_packet_size);
	}
	if (err) {
		dputs("error on ps2m_init during reset");
		return false;
	}

#if USE_WHEEL
	if (data.usewheel
	        && data.bios_packet_size == PS2M_PACKET_SIZE_STREAMING
	        && ps2m_detect_imps2()) {
		dputs("ImPS/2 detected");
		data.packet_size = PS2M_PACKET_SIZE_EXT;

		data.num_wheels = MIN(1, MAX_WHEELS);
		ps2m_get_device_id(&data.device_id);

#if USE_IMEX
		// Try to go a bit further
		if (data.device_id == PS2M_DEVICE_ID_IMPS2) {
			ps2m_send_imex_sequence();

			ps2m_get_device_id(&data.device_id);
			if (data.device_id == PS2M_DEVICE_ID_IMEX) {
				ps2m_send_imex_horz_sequence();

				ps2m_get_device_id(&data.device_id);
				// According to VirtualBox device ID will not change after this
				// sequence. We don't need to check for it anyway as our code to
				// handle both protocols is the same.
			}
		}

		if (data.device_id == PS2M_DEVICE_ID_IMEX
		        || data.device_id == PS2M_DEVICE_ID_IMEX_HORZ) {
			data.num_wheels = MIN(2, MAX_WHEELS);
			data.num_buttons = MIN(5, MAX_BUTTONS);
		}
#endif /* USE_IMEX */

		dprintf("found mouse device id = 0x%hx num buttons=%d num wheels=%d\n",
		        data.device_id, data.num_buttons, data.num_wheels);
	} else {
		if (data.usewheel) dputs("PS/2 wheel NOT detected");
	}
#if USE_VMWARE
	// With the VMware backdoor, we can get the wheel information even if
	// we couldn't configure the PS/2 mouse at all.
	if (data.vmwavail && data.usewheel) {
		data.num_wheels = 1;
	}
#endif /* USE_VMWARE */
#endif /* USE_WHEEL */

	ps2m_set_resolution(PS2M_RESOLUTION_200);
	ps2m_set_sample_rate(PS2M_SAMPLE_RATE_80);
	ps2m_set_scaling_factor(1); // 1 = 1:1 scaling

	ps2m_set_callback(get_cs():>ps2_mouse_callback);

#if USE_INTEGRATION
	// By default, enable absolute mouse
	set_absolute(true);
	// Reload hardware cursor
	load_cursor();
#endif

	ps2m_enable(true);
	return true;
}

#if USE_SERIAL
static bool reset_serial_mouse()
{
	// TODO: Currently this is not power-cycling nor redetecting the mouse
	unsigned iobase = data.port_io;

	data.cur_packet_bytes = 0;
	data.cur_packet_ticks = 0;

	while (serial_data_ready(iobase)) {
		uint8_t byte = serial_read_data(iobase);
		dprintf("got byte from serial %hx '%c'\n", byte, byte);
	}

	// First, reconfigure the serial port to our liking
	serial_configure_line(iobase, SERIAL_DIVISOR_1200, SERIAL_LCR_WL_7|SERIAL_LCR_PAR_NONE);
	// Keep the mouse powered on
	serial_set_modem_control(iobase, SERIAL_MCR_DTR | SERIAL_MCR_RTS);
	// Reset and enable the FIFO
	serial_set_fifo_control(iobase, SERIAL_FCR_FIFO_ENABLE|SERIAL_FCR_FIFO_RESET);
	// And finally enable interrupts
	serial_configure_interrupts(iobase, SERIAL_IER_ERBFI);
	pic_unmask_irq(data.port_irq);

	dputs("Serial mouse reset done");

	return true;
}
#endif

static bool reset_mouse_hardware()
{
	dputs("Reset mouse hardware");

	// I don't want to search for mouse again.
	// So this won't switch from serial to PS/2.
	// For that, reload the mouse driver.

	if (data.port == 0) {
		return reset_ps2_mouse();
	} else {
#if USE_SERIAL
		return reset_serial_mouse();
#else
		return false;
#endif
	}
}

/** Reset "software" mouse settings, i.e. those configurable by the client program. */
static void reset_mouse_settings()
{
	data.event_mask = 0;
	data.event_handler = 0;

	data.mickeysPerLine.x = 8;
	data.mickeysPerLine.y = 16;
	data.double_speed_threshold = 64;
	data.min.x = 0;
	data.max.x = data.screen_max.x;
	data.min.y = 0;
	data.max.y = data.screen_max.y;
	data.hidden_count = 1;
	data.cursor_text_type = 0;
	data.cursor_text_and_mask = 0xFFFFU;
	data.cursor_text_xor_mask = 0x7700U;
	data.cursor_hotspot.x = 0;
	data.cursor_hotspot.y = 0;
	memcpy(data.cursor_graphic, default_cursor_graphic, sizeof(data.cursor_graphic));

	// Sensitivity is persisted through resets, but ensure we init it with 50 if 0.
	if (data.sensitivity_x == 0) data.sensitivity_x = 50;
	if (data.sensitivity_y == 0) data.sensitivity_y = 50;

	refresh_cursor(); // This will hide the cursor and update data.cursor_visible
}

/** Reset the current mouse state and throw away past events. */
static void reset_mouse_state()
{
	int i;
	data.pos.x = data.min.x + (data.max.x - data.min.x) / 2;
	data.pos.y = data.min.y + (data.max.y - data.min.y) / 2;
	data.pos_pixel_frac.x = 0;
	data.pos_pixel_frac.y = 0;
	data.pos_sens_frac.x = 0;
	data.pos_sens_frac.y = 0;
	data.delta.x = 0;
	data.delta.y = 0;
	data.abs_pos.x = -1;
	data.abs_pos.y = -1;
	data.buttons = 0;
	data.cur_speed = 0;
	data.total_motion = 0;
	data.last_motion_ticks = bda_get_tick_count_lo();
	for (i = 0; i < MAX_BUTTONS; i++) {
		data.button[i].pressed.count = 0;
		data.button[i].pressed.last.x = 0;
		data.button[i].pressed.last.y = 0;
		data.button[i].released.count = 0;
		data.button[i].released.last.x = 0;
		data.button[i].released.last.y = 0;
	}
#if USE_WHEEL
	for (i = 0; i < MAX_WHEELS; i++) {
		data.wheel[i].delta = 0;
		data.wheel[i].last.x = 0;
		data.wheel[i].last.y = 0;
	}
#endif
	data.cursor_visible = false;
	data.cursor_pos.x = 0;
	data.cursor_pos.y = 0;
	data.cursor_prev_char = 0;
	memset(data.cursor_prev_graphic, 0, sizeof(data.cursor_prev_graphic));
}

#if USE_WHEEL
/** Return (in the appropiate registers) the wheel movement counter and afterwards reset it. */
static void return_clear_wheel_counter(union INTPACK __far *r, struct wheelcounter *c)
{
	r->w.cx = snap_to_grid(c->last.x, data.screen_granularity.x);
	r->w.dx = snap_to_grid(c->last.y, data.screen_granularity.y);
	r->w.bx = c->delta;
	c->delta = 0;
}
#endif

/** Return (in the appropiate registers) the desired button press counter and afterwards reset it. */
static void return_clear_button_counter(union INTPACK __far *r, struct buttoncounter *c)
{
	r->w.cx = snap_to_grid(c->last.x, data.screen_granularity.x);
	r->w.dx = snap_to_grid(c->last.y, data.screen_granularity.y);
	r->w.bx = c->count;
	c->count = 0;
}

/** Get the size of the initial part of TSRDATA that should be saved/restored
 *  by programs who want to preserve the mouse driver status. */
static unsigned int get_mouse_status_size()
{
#if USE_VIRTUALBOX
	// Programs don't have to preserve the contents of the VirtualBox buffer.
	// It only needs to be preserved if we are going to be preempted in the middle
	// of a VirtualBox call, and that may only happen under Windows 386.
	return sizeof(data) - VBOX_BUFFER_SIZE;
#else
	return sizeof(data);
#endif
}

/** Entry point for our int33 API. */
static void int33_handler(union INTPACK r)
#pragma aux int33_handler "*" parm caller [] modify [ax bx cx dx si di es fs gs]
{
	switch (r.w.ax) {
	case INT33_RESET_MOUSE:
		dputs("Mouse reset");
		reload_video_info();
		reset_mouse_settings();
		reset_mouse_state();
		if (reset_mouse_hardware()) {
			r.w.ax = INT33_MOUSE_FOUND;
			r.w.bx = data.num_buttons;
		} else {
			r.w.ax = 0;
			r.w.bx = 0;
		}
		break;
	case INT33_SHOW_CURSOR:
		if (data.hidden_count > 0) data.hidden_count--;
#if TRACE_CALLS
		dprintf("Mouse show cursor (hidden count=%u)\n", data.hidden_count);
#endif
		refresh_cursor();
		break;
	case INT33_HIDE_CURSOR:
		if (data.hidden_count < UINT8_MAX) data.hidden_count++;
#if TRACE_CALLS
		dprintf("Mouse hide cursor (hidden count=%u)\n", data.hidden_count);
#endif
		refresh_cursor();
		break;
	case INT33_GET_MOUSE_POSITION:
#if TRACE_CALLS
		dputs("Mouse get position");
#endif
		r.w.cx = snap_to_grid(data.pos.x, data.screen_granularity.x);
		r.w.dx = snap_to_grid(data.pos.y, data.screen_granularity.y);
		r.w.bx = data.buttons;
#if USE_WHEEL
		if (data.num_wheels > 0) {
			r.h.bh = data.wheel[0].delta;
			data.wheel[0].delta = 0;
			if (data.num_wheels > 1) {
				r.h.ah = data.wheel[1].delta;
				data.wheel[1].delta = 0;
			}
		}
#endif
		break;
	case INT33_SET_MOUSE_POSITION:
#if TRACE_CALLS
		dprintf("Mouse set position %d, %d\n", r.w.cx, r.w.dx);
#endif
		data.pos.x = r.w.cx;
		data.pos.y = r.w.dx;
		data.pos_pixel_frac.x = 0;
		data.pos_pixel_frac.y = 0;
		data.pos_sens_frac.x = 0;
		data.pos_sens_frac.y = 0;
		data.delta.x = 0;
		data.delta.y = 0;
		bound_position_to_window();
		break;
	case INT33_GET_BUTTON_PRESSED_COUNTER:
#if TRACE_CALLS
		dputs("Mouse get button pressed counter");
#endif
		r.w.ax = data.buttons;
#if USE_WHEEL
		if (data.num_wheels > 0) {
			int n = -(int16_t)(r.w.bx);
			r.h.ah = data.wheel[0].delta;
			if (n >= 0 && n < MAX_WHEELS) {
				// Asked for wheel information
				return_clear_wheel_counter(&r, &data.wheel[n]);
				break;
			}
		}
#endif
		// Regular button information
		return_clear_button_counter(&r,
			&data.button[MIN(r.w.bx, MAX_BUTTONS - 1)].pressed);
		break;
	case INT33_GET_BUTTON_RELEASED_COUNTER:
#if TRACE_CALLS
		dputs("Mouse get button released counter");
#endif
		r.w.ax = data.buttons;
#if USE_WHEEL
		if (data.num_wheels > 0) {
			int n = -(int16_t)(r.w.bx);
			r.h.ah = data.wheel[0].delta;
			if (n >= 0 && n < MAX_WHEELS) {
				// Asked for wheel information
				return_clear_wheel_counter(&r, &data.wheel[n]);
				break;
			}
		}
#endif
		return_clear_button_counter(&r,
			&data.button[MIN(r.w.bx, MAX_BUTTONS - 1)].released);
		break;
	case INT33_SET_HORIZONTAL_WINDOW:
		dprintf("Mouse set horizontal window [%d,%d]\n", r.w.cx, r.w.dx);
		// Recheck in case someone changed the video mode
		refresh_video_info();
		data.min.x = r.w.cx;
		data.max.x = r.w.dx;
		bound_position_to_window();
		break;
	case INT33_SET_VERTICAL_WINDOW:
		dprintf("Mouse set vertical window [%d,%d]\n", r.w.cx, r.w.dx);
		refresh_video_info();
		data.min.y = r.w.cx;
		data.max.y = r.w.dx;
		bound_position_to_window();
		break;
	case INT33_SET_GRAPHICS_CURSOR:
		dputs("Mouse set graphics cursor");
		hide_cursor();
		data.cursor_hotspot.x = r.w.bx;
		data.cursor_hotspot.y = r.w.cx;
		_fmemcpy(data.cursor_graphic, MK_FP(r.w.es, r.w.dx), sizeof(data.cursor_graphic));
		load_cursor();
		refresh_cursor();
		break;
	case INT33_SET_TEXT_CURSOR:
		dprintf("Mouse set text cursor type=%d\n", r.w.bx);
		hide_cursor();
		data.cursor_text_type = r.w.bx;
		data.cursor_text_and_mask = r.w.cx;
		data.cursor_text_xor_mask = r.w.dx;
		refresh_cursor();
		break;
	case INT33_GET_MOUSE_MOTION:
#if TRACE_CALLS
		dputs("Mouse get motion");
#endif
		r.w.cx = data.delta.x;
		r.w.dx = data.delta.y;
		data.delta.x = 0;
		data.delta.y = 0;
		break;
	case INT33_SET_EVENT_HANDLER:
		dprintf("Mouse set event handler mask=0x%x\n", r.w.cx);
		data.event_mask = r.w.cx;
		data.event_handler = MK_FP(r.w.es, r.w.dx);
		break;
	case INT33_SET_MOUSE_SPEED:
		dprintf("Mouse set speed x=%d y=%d\n", r.w.cx, r.w.dx);
		data.mickeysPerLine.x = r.w.cx;
		data.mickeysPerLine.y = r.w.dx;
		break;
	case INT33_SET_SPEED_DOUBLE_THRESHOLD:
		dprintf("Mouse set speed double threshold=%d\n", r.w.dx);
		data.double_speed_threshold = r.w.dx;
		break;
	case INT33_EXCHANGE_EVENT_HANDLER:
		dputs("Mouse exchange event handler");
		data.event_mask = r.w.cx;
	    {
		    void (__far *prev_event_handler)() = data.event_handler;
			data.event_handler = MK_FP(r.w.es, r.w.dx);
			r.w.es = FP_SEG(prev_event_handler);
			r.w.dx = FP_OFF(prev_event_handler);
	    }
		break;
	case INT33_GET_MOUSE_STATUS_SIZE:
		dprintf("Mouse get status size required=%u\n", get_mouse_status_size());
		r.w.bx = get_mouse_status_size();
		break;
	case INT33_SAVE_MOUSE_STATUS:
		dprintf("Mouse save status size=%u/required=%u\n", r.w.bx, get_mouse_status_size());
		hide_cursor();
		_fmemcpy(MK_FP(r.w.es, r.w.dx), &data, get_mouse_status_size());
		refresh_cursor();
		break;
	case INT33_LOAD_MOUSE_STATUS:
		dprintf("Mouse load status size=%u/required=%u\n", r.w.bx, get_mouse_status_size());
		_fmemcpy(&data, MK_FP(r.w.es, r.w.dx), get_mouse_status_size());
		refresh_video_info();
		load_cursor();
		refresh_cursor();
		break;
	case INT33_SET_MOUSE_SENSITIVITY:
		dprintf("Mouse set sensitivity x=%d y=%d threshold=%d\n",
		        r.w.bx, r.w.cx, r.w.dx);
		data.sensitivity_x = BOUND(r.w.bx, 1, 100);
		data.sensitivity_y = BOUND(r.w.cx, 1, 100);
		data.double_speed_threshold = r.w.dx;
		break;
	case INT33_GET_MOUSE_SENSITIVITY:
		r.w.bx = data.sensitivity_x;
		r.w.cx = data.sensitivity_y;
		r.w.dx = data.double_speed_threshold;
		break;
	case INT33_RESET_SETTINGS:
		dputs("Mouse reset settings");
		reload_video_info();
		reset_mouse_settings();
		reset_mouse_state();
		if (!data.bios_packet_size || !data.packet_size) {
			// Someone is calling this without calling reset first
			if (!reset_mouse_hardware()) {
				r.w.ax = 0;
				break;
			}
		}
		r.w.ax = INT33_MOUSE_FOUND;
		r.w.bx = data.num_buttons;
		break;
	case INT33_GET_LANGUAGE:
		r.w.bx = 0;
		break;
	case INT33_GET_DRIVER_INFO:
		dputs("Mouse get driver info");
		r.h.bh = REPORTED_VERSION_MAJOR;
		r.h.bl = REPORTED_VERSION_MINOR;
		// TODO Seems that windows may use this, albeit only when the following has MSB set?
		r.h.ch = data.port == 0 ? INT33_MOUSE_TYPE_PS2 : INT33_MOUSE_TYPE_SERIAL;
		r.h.cl = data.port_irq;
		r.h.al = data.port;
		break;
	case INT33_GET_MAX_COORDINATES:
		r.w.bx = 0;
		r.w.cx = MAX(data.screen_max.x, data.max.x);
		r.w.dx = MAX(data.screen_max.y, data.max.y);
		break;
	case INT33_GET_WINDOW:
		r.w.ax = data.min.x;
		r.w.bx = data.min.y;
		r.w.cx = data.max.x;
		r.w.dx = data.max.y;
		break;
	case INT33_GET_VERSION_STRING:
		dputs("Mouse get version string");
		r.x.es = FP_SEG(&version_string);
		r.x.di = FP_OFF(&version_string);
		break;
#if USE_WHEEL
	// Wheel API extensions:
	case INT33_GET_CAPABILITIES:
		dputs("Mouse get capabitilies");
		r.w.ax = INT33_WHEEL_API_MAGIC; // Driver supports wheel API
		r.w.bx = 0;
		r.w.cx = 0;
		if (data.num_wheels > 0) {
			r.w.cx |= INT33_CAPABILITY_WHEEL_API;
			if (data.num_wheels > 1) {
				r.w.cx |= INT33_CAPABILITY_WHEEL2_API;
			}
		}
		dprintf(" Returning capabilities=0x%x\n", r.w.cx);
		data.usewheelapi = true; // Someone calling this function wants to use wheel API
		break;
#endif
	// Our internal API extensions:
	case INT33_GET_TSR_DATA:
		dputs("Get TSR data");
		r.w.es = FP_SEG(&data);
		r.w.di = FP_OFF(&data);
		break;
	default:
		dprintf("Unknown mouse function ax=%x\n", r.w.ax);
		break;
	}
}

// Can't use __interrupt, it makes a call to GETDS on the runtime
void __declspec(naked) __far int33_isr(void)
{
	__asm {
		pusha
		push ds
		push es
		push fs
		push gs

		mov bp, sp
		push cs
		pop ds

		call int33_handler

		pop gs
		pop fs
		pop es
		pop ds
		popa
		iret
	}
}

#if USE_SERIAL
static void handle_serial_m_packet()
{
	int x = (int8_t) ((data.cur_packet[1] & SERMOUSE_MS_X_LO_MASK)
		| ((data.cur_packet[0] & SERMOUSE_MS_X_HI_MASK) << SERMOUSE_MS_X_HI_SHIFT));
	int y = (int8_t) ((data.cur_packet[2] & SERMOUSE_MS_Y_LO_MASK)
		| ((data.cur_packet[0] & SERMOUSE_MS_Y_HI_MASK) << SERMOUSE_MS_Y_HI_SHIFT));
	unsigned buttons = 0;
	bool abs = false;
	char wheeln = 0;
	int z = 0;

	if (data.cur_packet[0] & SERMOUSE_MS_BUTTON_LEFT)
		buttons |= INT33_BUTTON_MASK_LEFT;
	if (data.cur_packet[0] & SERMOUSE_MS_BUTTON_RIGHT)
		buttons |= INT33_BUTTON_MASK_RIGHT;
	if (data.num_buttons >= 3 && (data.buttons & INT33_BUTTON_MASK_CENTER))
		buttons |= INT33_BUTTON_MASK_CENTER; // preserve status of mid button for now

#if TRACE_PROTO
	dprintf("serial decoded M packet buttons=%x x=%d y=%d\n", buttons, x, y);
#endif /* TRACE_PROTO */

	handle_mouse_event(buttons, abs, x, y, wheeln, z);
}

static void handle_serial_m3_packet()
{
	// No need to send mouse movement as it will have been processed
	// back when we received the 3rd byte.
	// Instead focus on wheel and mid mouse button which come in the 4rd byte.
	int x = 0;
	int y = 0;
	// Preserve old button state for most part
	unsigned buttons = data.buttons & (INT33_BUTTON_MASK_LEFT|INT33_BUTTON_MASK_RIGHT);
	bool abs = false;
	char wheeln = 0; // only one wheel supported for now
	int z = sign_extend(data.cur_packet[3] & SERMOUSE_MS_Z_LO_MASK, 4);

	if (data.cur_packet[3] & SERMOUSE_MS_BUTTON_CENTER) {
		buttons |= INT33_BUTTON_MASK_CENTER;
	}

#if TRACE_PROTO
	dprintf("serial decoded M3 packet buttons=%x z=%d\n", buttons, z);
#endif /* TRACE_PROTO */

	// Only send 2nd event if really necessary
	if (buttons != data.buttons || z) {
		handle_mouse_event(buttons, abs, x, y, wheeln, z);
	}
}

static void handle_serial_data(uint8_t byte)
{
	// TODO: not checking cur_packet_ticks for now, don't think it necessary for serial
	// due to different synchronization
	// Depending on the serial protocol now...
	if (data.device_id == SERMOUSE_DEVICE_ID_MS) {
		// All these protocols use bit #6 (MSB since we use 7 data bits) as Start-of-Frame indicator
		if (byte & (1 << 6)) {
			if (data.buttons & INT33_BUTTON_MASK_CENTER && data.cur_packet_bytes == 3) {
				// Was the previous packet a 3byte one and the middle button is down?
				// Assume the mouse just skipped the 4th byte and release the middle button
				// TODO I am not sure if this hack is required
#if TRACE_PROTO
				dputs("serial releasing mid button");
#endif /* TRACE_PROTO */
				handle_mouse_event(data.buttons & ~INT33_BUTTON_MASK_CENTER, false, 0, 0, 0, 0);
			}

			// Prepare for new packet
			data.cur_packet_bytes = 0;
		}

#if TRACE_PROTO
		dprintf("serial byte %d/%d = %hx\n",
	        1 + data.cur_packet_bytes, data.packet_size, byte);
#endif /* TRACE_PROTO */

		data.cur_packet[data.cur_packet_bytes] = byte;
		data.cur_packet_bytes++;

		// However there is no End-of-Frame indicator.
		// We do not know if this is going to be a 3 byte or 4 byte packet
		//  (apparently 4-byte packet mouses may send up a 3-byte packet
		//  if no wheel or extra buttons are modified)
		// So we will send a "main" mouse event when we receive the 3rd byte
		// and then follow up with a second mouse event if we receive the 4rd.

		if (data.cur_packet_bytes == 3) {
			// send main mouse event now
			handle_serial_m_packet();
		} else if (data.cur_packet_bytes == 4) {
			// handle the 4th byte
			handle_serial_m3_packet();
		}

		if (data.cur_packet_bytes >= data.packet_size) {
			data.cur_packet_bytes = 0;
		}
	}
}

static void irq3_4_handler()
#pragma aux irq3_4_handler "*" parm caller [] modify [ax bx cx dx es]
{
	uint16_t iobase = data.port_io;
	uint8_t intid, byte;

	pic_eoi_irq(data.port_irq);

	while ((intid = serial_read_pending_interrupt(iobase)) != SERIAL_IID_NONE) {
		switch (intid) {
		case SERIAL_IID_ERROR:
			byte = serial_get_line_status(iobase);
			// If there is an error, we should likely clear our packet buffer
			if (byte & SERIAL_LSR_OE | SERIAL_LSR_PE | SERIAL_LSR_FE) {
				dputs("serial rx error");
				data.cur_packet_bytes = 0;
			}
			break;
		case SERIAL_IID_DATA:
		case SERIAL_IID_STALE:
			while (serial_data_ready(iobase)) {
				byte = serial_read_data(iobase);
				handle_serial_data(byte);
			}
			break;
		case SERIAL_IID_MODEM:
			byte = serial_get_modem_status(iobase); // Read but ignore
			break;
		}
	}
}

void __declspec(naked) __far irq3_4_isr(void)
{
	__asm {
		pusha
		push ds
		push es
		push fs
		push gs

		mov bp, sp
		push cs
		pop ds

		call irq3_4_handler

		pop gs
		pop fs
		pop es
		pop ds
		popa

		; We don't chain to the previous handler
		iret
	}
}
#endif

#if USE_WIN386
/** Windows will call this function to notify events when we are inside a DOS box. */
static void windows_mouse_handler(int action, int x, int y, int buttons, int events)
#pragma aux windows_mouse_handler "*" parm [ax] [bx] [cx] [dx] [si] modify [ax bx cx dx es]
{
	switch (action) {
	case VMD_ACTION_MOUSE_EVENT:
		(void) events;
		// Forward event to our internal system
		handle_mouse_event(buttons, true, x, y, 0, 0);
		break;
	case VMD_ACTION_HIDE_CURSOR:
		dputs("VMD_ACTION_HIDE_CURSOR");
		data.w386cursor = true;
		refresh_cursor();
		break;
	case VMD_ACTION_SHOW_CURSOR:
		dputs("VMD_ACTION_SHOW_CURSOR");
		data.w386cursor = false;
		refresh_cursor();
		break;
	}
}

void __declspec(naked) __far windows_mouse_callback()
{
	__asm {
		pusha
		push ds
		push es
		push fs
		push gs

		mov bp, sp
		push cs
		pop ds

		call windows_mouse_handler

		pop gs
		pop fs
		pop es
		pop ds
		popa

		retf
	}
}

static void int2f_handler(union INTPACK r)
#pragma aux int2f_handler "*" parm caller [] modify [ax bx cx dx es]
{
	switch (r.w.ax) {
	case INT2F_NOTIFY_WIN386_STARTUP:
		dprintf("Windows is starting, version=0x%x\n", r.w.di);
		data.w386_startup.version = 3;
		data.w386_startup.next = MK_FP(r.w.es, r.w.bx);
		data.w386_startup.device_driver = 0;
		data.w386_startup.device_driver_data = 0;
		data.w386_startup.instance_data = &data.w386_instance;
		data.w386_instance[0].ptr = &data;
		data.w386_instance[0].size = sizeof(data);
		data.w386_instance[1].ptr = 0;
		data.w386_instance[1].size = 0;
		r.w.es = FP_SEG(&data.w386_startup);
		r.w.bx = FP_OFF(&data.w386_startup);
		data.haswin386 = true;
		break;
	case INT2F_NOTIFY_WIN386_SHUTDOWN:
		dputs("Windows is stopping");
		data.haswin386 = false;
		data.w386cursor = false;
		break;
	case INT2F_NOTIFY_DEVICE_CALLOUT:
		switch (r.w.bx) {
		case VMD_DEVICE_ID:
			switch (r.w.cx) {
			case VMD_CALLOUT_TEST:
				r.w.cx = 1; // Yes, we are here!
				break;
			case VMD_CALLOUT_GET_DOS_MOUSE_API:
				// Windows is asking our mouse driver for the hook function address
				r.w.ds = get_cs();
				r.w.si = FP_OFF(windows_mouse_callback);
				r.w.ax = 0; // Yes, we are here!
				break;
			}
			break;
		}
		break;
	}
}

void __declspec(naked) __far int2f_isr(void)
{
	__asm {
		pusha
		push ds
		push es
		push fs
		push gs

		mov bp, sp
		push cs
		pop ds

		call int2f_handler

		pop gs
		pop fs
		pop es
		pop ds
		popa

		; Jump to the next handler in the chain
		jmp dword ptr cs:[data + (4*2)] ; wasm doesn't support structs, this is data.prev_int2f_handler
	}
}
#endif

static LPTSRDATA int33_get_tsr_data(void);
#pragma aux int33_get_tsr_data = \
	"xor ax, ax" \
	"mov es, ax" \
	"mov di, ax" \
	"mov ax, 0x73" \
	"int 0x33"   \
	__value [es di] \
	__modify [ax]

LPTSRDATA __far get_tsr_data(bool installed)
{
	if (installed) {
		// Check if int33 ISR actually points to something before calling it.
		if (_dos_getvect(0x33)) {
			// Call our magic function, which also returns our data segment
			return int33_get_tsr_data();
		} else {
			return 0;
		}
	} else {
		// Get the TSR data of this instance, not the one currently installed
		// This is as simple as getting the data from this segment
		return MK_FP(get_cs(), FP_OFF(&data));
	}
}

int resident_end;
