/*
 * Wayland touch handling
 *
 * Copyright 2026 Etaash Mathamsetty
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include "waylanddrv.h"
#include "wine/debug.h"

#include <stdlib.h>

WINE_DEFAULT_DEBUG_CHANNEL(cursor);

static int normalize_coordinate(double pos, int start, int end)
{
    double pixel;

    if (end <= start) return 0;
    pixel = floor(pos);
    if (pixel < start) return 0;
    if (pixel >= end) pixel = end - 1;

    /* queue_pointer_message truncates when converting back to pixels.
     * Send the first normalized value inside the touched pixel. */
    return ceil((pixel - start) * 65535.0 / ((double)end - start));
}

static LPARAM map_point_vscreen(double x, double y)
{
    RECT rect = NtUserGetVirtualScreenRect(MDT_RAW_DPI);

    return MAKELPARAM(normalize_coordinate(x, rect.left, rect.right),
                      normalize_coordinate(y, rect.top, rect.bottom));
}

/* Wayland contact IDs are signed 32-bit values. Wine uses 0 for an empty
 * touch slot and 1 for the mouse. Start from the down serial so a recycled
 * contact ID need not immediately reuse the same Win32 pointer. */
static WORD allocate_pointer_id(struct wayland_touch *touch, uint32_t serial)
{
    struct wayland_touch_point *point;
    WORD id = LOWORD(serial);
    unsigned int i;

    for (i = 0; i < UINT16_MAX - 1; ++i, ++id)
    {
        if (id < 2) id = 2;
        wl_list_for_each(point, &touch->touch_points, link)
            if (point->pointer_id == id) break;
        if (&point->link == &touch->touch_points) return id;
    }
    return 0;
}

static void touch_handle_down(void *private, struct wl_touch *wl_touch,
		                      uint32_t serial, uint32_t time,
					          struct wl_surface *wl_surface, int32_t id,
					          wl_fixed_t x, wl_fixed_t y)
{
    struct wayland_touch *touch = &process_wayland.touch;
    struct wayland_touch_point *point = NULL;
    struct wayland_win_data *data = NULL;
    struct wayland_surface *surface;
    RECT input_rect;
    POINT screen;
    double touch_x, touch_y;
    INPUT input = {0};
    HWND hwnd;

    if (!wl_surface) return;

    InterlockedExchange(&process_wayland.input_serial, serial);

    if (!(hwnd = wl_surface_get_user_data(wl_surface))) goto err;
    wayland_activation_set_serial(WAYLAND_ACTIVATION_SERIAL_INPUT, hwnd, serial);
    if (!(point = calloc(1, sizeof(*point)))) goto err;

    if ((data = wayland_win_data_get(hwnd)))
    {
        if (!(surface = data->wayland_surface)) goto err;
        wayland_surface_coords_to_screen(surface, data, wl_fixed_to_double(x),
                                         wl_fixed_to_double(y), &touch_x, &touch_y);
        wayland_win_data_release(data);
        data = NULL;
    }
    else
    {
        if (!wayland_hwnd_dmabuf_surface_coords_to_screen(
                    wl_surface, wl_fixed_to_double(x), wl_fixed_to_double(y),
                    &screen, &input_rect, TRUE))
            goto err;
        touch_x = screen.x;
        touch_y = screen.y;
    }

    point->id = id;
    if (!(point->pointer_id = allocate_pointer_id(touch, serial))) goto err;
    point->focused_hwnd = hwnd;
    point->focused_wl_surface = wl_surface;
    wl_list_init(&point->link);
    point->xy = map_point_vscreen(touch_x, touch_y);

    TRACE("hwnd=%p id=%d pos=(%lf,%lf)\n", hwnd, id, touch_x, touch_y);

    input.type = INPUT_HARDWARE;
    input.hi.uMsg = WM_POINTERDOWN;
    input.hi.wParamL = point->pointer_id;
    input.hi.wParamH = POINTER_MESSAGE_FLAG_INRANGE |
                       POINTER_MESSAGE_FLAG_INCONTACT |
                       POINTER_MESSAGE_FLAG_NEW;

    NtUserSendHardwareInput(hwnd, 0, &input, point->xy);
    wl_list_insert(&touch->touch_points, &point->link);

    return;
err:
    if (data) wayland_win_data_release(data);
    free(point);
}

static struct wayland_touch_point *find_touch_point(int32_t id)
{
    struct wayland_touch *touch = &process_wayland.touch;
    struct wayland_touch_point *point;

    wl_list_for_each(point, &touch->touch_points, link)
        if (point->id == id) return point;

    return NULL;
}

static void release_touch_point(struct wayland_touch_point *point, BOOL canceled)
{
    INPUT input = {0};

    wl_list_remove(&point->link);
    input.type = INPUT_HARDWARE;
    input.hi.uMsg = WM_POINTERUP;
    input.hi.wParamL = point->pointer_id;
    if (canceled) input.hi.wParamH = POINTER_MESSAGE_FLAG_CANCELED;

    TRACE("hwnd=%p id=%d canceled=%d\n", point->focused_hwnd, point->id, canceled);
    NtUserSendHardwareInput(point->focused_hwnd, 0, &input, point->xy);
    free(point);
}

static void touch_handle_up(void *private, struct wl_touch *wl_touch,
                            uint32_t serial, uint32_t time, int32_t id)
{
    struct wayland_touch_point *point;

    InterlockedExchange(&process_wayland.input_serial, serial);
    if ((point = find_touch_point(id))) release_touch_point(point, FALSE);
    else ERR("Invalid or stale id=%d\n", id);
}

static void touch_handle_motion(void *private, struct wl_touch *wl_touch,
                                uint32_t time, int32_t id,
                                wl_fixed_t x, wl_fixed_t y)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    struct wayland_touch_point *point;
    RECT input_rect;
    POINT screen;
    double touch_x, touch_y;
    LPARAM old_xy;
    INPUT input = {0};

    if (!(point = find_touch_point(id)))
    {
        ERR("Invalid or stale id=%d\n", id);
        return;
    }

    old_xy = point->xy;

    if ((data = wayland_win_data_get(point->focused_hwnd)))
    {
        if (!(surface = data->wayland_surface))
        {
            wayland_win_data_release(data);
            return;
        }
        wayland_surface_coords_to_screen(surface, data, wl_fixed_to_double(x),
                                         wl_fixed_to_double(y), &touch_x, &touch_y);
        wayland_win_data_release(data);
    }
    else
    {
        if (!wayland_hwnd_dmabuf_surface_coords_to_screen(
                    point->focused_wl_surface, wl_fixed_to_double(x),
                    wl_fixed_to_double(y), &screen, &input_rect, TRUE))
            return;
        touch_x = screen.x;
        touch_y = screen.y;
    }
    point->xy = map_point_vscreen(touch_x, touch_y);

    if (old_xy == point->xy) return;

    TRACE("hwnd=%p pos=(%lf,%lf)\n", point->focused_hwnd, touch_x, touch_y);

    input.type = INPUT_HARDWARE;
    input.hi.uMsg = WM_POINTERUPDATE;
    input.hi.wParamL = point->pointer_id;
    input.hi.wParamH = POINTER_MESSAGE_FLAG_INRANGE |
                       POINTER_MESSAGE_FLAG_INCONTACT;

    NtUserSendHardwareInput(point->focused_hwnd, 0, &input, point->xy);
}

static void touch_handle_frame(void *private, struct wl_touch *wl_touch) { }

static void touch_handle_cancel(void *private, struct wl_touch *wl_touch)
{
    struct wayland_touch *touch = &process_wayland.touch;
    struct wayland_touch_point *point, *next;

    wl_list_for_each_safe(point, next, &touch->touch_points, link)
        release_touch_point(point, TRUE);
}

#ifdef WL_TOUCH_SHAPE_SINCE_VERSION
/* Seat v6 adds optional contact geometry. Win32 currently receives the point only. */
static void touch_handle_shape(void *data, struct wl_touch *touch, int32_t id,
                               wl_fixed_t major, wl_fixed_t minor) { }

static void touch_handle_orientation(void *data, struct wl_touch *touch, int32_t id,
                                     wl_fixed_t orientation) { }
#endif

static const struct wl_touch_listener wl_touch_listener = {
    touch_handle_down,
    touch_handle_up,
    touch_handle_motion,
    touch_handle_frame,
    touch_handle_cancel,
#ifdef WL_TOUCH_SHAPE_SINCE_VERSION
    touch_handle_shape,
    touch_handle_orientation,
#endif
};

void wayland_touch_init(struct wl_touch *wl_touch)
{
    struct wayland_touch *touch = &process_wayland.touch;

    touch->wl_touch = wl_touch;
    wl_list_init(&touch->touch_points);
    wl_touch_add_listener(touch->wl_touch, &wl_touch_listener, NULL);
}

void wayland_touch_deinit(void)
{
    struct wayland_touch *touch = &process_wayland.touch;

    touch_handle_cancel(NULL, touch->wl_touch);
    wl_touch_release(touch->wl_touch);
    touch->wl_touch = NULL;
}
