/*
 * Wayland surfaces
 *
 * Copyright 2020 Alexandros Frantzis for Collabora Ltd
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

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "wayland_surface.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);

static LONG wayland_surface_serial_counter;
static BOOL slicing_enabled = TRUE;
static pthread_once_t slicing_once = PTHREAD_ONCE_INIT;

static void wayland_surface_restore_gdi_shm_contents(struct wayland_surface *surface,
                                                    struct wayland_shm_buffer *shm_buffer);
static void wayland_surface_orphan_direct_client(struct wayland_surface *surface);
static void wayland_surface_unset_viewport(struct wayland_surface *surface);
static void wayland_client_surface_set_content_type(struct wayland_client_surface *client);
static BOOL wayland_client_surface_set_opaque_region(struct wayland_client_surface *surface,
                                                     BOOL opaque);
static void wayland_client_surface_retarget_image_description(
        struct wayland_client_surface *surface, struct wl_surface *wl_surface);
static const char *wayland_client_surface_direct_toplevel_failure(
        struct wayland_client_surface *surface, HWND hwnd);

enum wayland_opaque_region_state
{
    WAYLAND_OPAQUE_REGION_UNKNOWN = -1,
    WAYLAND_OPAQUE_REGION_CLEAR,
    WAYLAND_OPAQUE_REGION_SET,
};

static void init_slicing(void)
{
    const char *env = getenv("PROTON_WAYLAND_SLICING");

    slicing_enabled = !env || strcmp(env, "0");
}

BOOL wayland_window_slicing_enabled(void)
{
    pthread_once(&slicing_once, init_slicing);
    return slicing_enabled;
}

/* Keep only complete 4x4 cells inside a complex shape. Erode by three pixels
 * first, so rounding cannot expose pixels outside the original region. This
 * runs on shape updates, before child clipping and input share the result. */
static HRGN create_coarse_shape_region(HRGN shape_region)
{
    RGNDATA *data = NULL, *result_data = NULL;
    HRGN region = 0, shifted = 0, result = 0;
    unsigned int original_count, count = 0, i, axis, step;
    RECT *rects;

    if (!(data = get_region_data(shape_region))) goto done;
    original_count = data->rdh.nCount;
    if (original_count <= 1) goto done;
    if (data->rdh.rcBound.left < INT_MIN + 3 || data->rdh.rcBound.top < INT_MIN + 3 ||
        data->rdh.rcBound.right > INT_MAX - 3 || data->rdh.rcBound.bottom > INT_MAX - 3)
        goto done;
    free(data);
    data = NULL;

    if (!(region = NtGdiCreateRectRgn(0, 0, 0, 0)) ||
        !(shifted = NtGdiCreateRectRgn(0, 0, 0, 0))) goto done;
    if (NtGdiCombineRgn(region, shape_region, 0, RGN_COPY) == ERROR) goto done;

    /* Intersect offsets 0..1, then 0..3, along each axis. */
    for (axis = 0; axis < 2; axis++)
        for (step = 1; step <= 2; step *= 2)
            if (NtGdiCombineRgn(shifted, region, 0, RGN_COPY) == ERROR ||
                NtGdiOffsetRgn(shifted, axis ? 0 : -(int)step, axis ? -(int)step : 0) == ERROR ||
                NtGdiCombineRgn(region, region, shifted, RGN_AND) == ERROR)
                goto done;

    if (!(data = get_region_data(region))) goto done;
    rects = (RECT *)data->Buffer;
    for (i = 0; i < data->rdh.nCount; i++)
    {
        RECT rect = rects[i];

        rect.left = ((LONGLONG)rect.left + 3) & ~3ll;
        rect.top = ((LONGLONG)rect.top + 3) & ~3ll;
        rect.right = ((LONGLONG)rect.right + 3) & ~3ll;
        rect.bottom = ((LONGLONG)rect.bottom + 3) & ~3ll;
        if (!IsRectEmpty(&rect)) rects[count++] = rect;
    }
    if (!count) goto done;
    data->rdh.nCount = count;
    data->rdh.nRgnSize = count * sizeof(*rects);
    if (!(result = NtGdiExtCreateRegion(NULL, sizeof(data->rdh) + data->rdh.nRgnSize, data)))
        goto done;

    /* Do not lose detail unless the region needs fewer rectangles. */
    if (!(result_data = get_region_data(result)) ||
        result_data->rdh.nCount >= original_count)
    {
        NtGdiDeleteObjectApp(result);
        result = 0;
    }
    else TRACE("4-pixel shape grid: %u -> %u rectangles\n",
               original_count, result_data->rdh.nCount);

done:
    free(result_data);
    free(data);
    if (shifted) NtGdiDeleteObjectApp(shifted);
    if (region) NtGdiDeleteObjectApp(region);
    return result;
}

static HRGN create_child_region(HRGN shape_region)
{
    HRGN region;

    if (!shape_region) return 0;
    if (wayland_window_slicing_enabled() && (region = create_coarse_shape_region(shape_region))) return region;
    if (!(region = NtGdiCreateRectRgn(0, 0, 0, 0))) return 0;

    if (NtGdiCombineRgn(region, shape_region, 0, RGN_COPY) == ERROR)
    {
        NtGdiDeleteObjectApp(region);
        return 0;
    }

    return region;
}

static void wayland_surface_set_region_constraints(struct wayland_surface *surface,
                                                   HRGN shape_region, HRGN clip_region,
                                                   HWND clip_producer)
{
    if (surface->child_region) NtGdiDeleteObjectApp(surface->child_region);
    surface->child_region = create_child_region(shape_region);
    surface->clip_producer = clip_producer;
    surface->shaped = shape_region != 0;
    surface->occlusion_clipped = clip_region != 0 &&
        (!shape_region || !NtGdiEqualRgn(clip_region, shape_region));
}

static struct wl_region *wayland_surface_create_shape_input_region(struct wayland_surface *surface,
                                                                   HRGN shape_region)
{
    struct wl_region *region;
    RGNDATA *data;
    RECT *rect, *end;

    if (!(region = wl_compositor_create_region(process_wayland.wl_compositor)))
        return NULL;

    if (!(data = get_region_data(shape_region)))
    {
        wl_region_destroy(region);
        return NULL;
    }

    rect = (RECT *)data->Buffer;
    end = rect + data->rdh.nCount;
    for (; rect < end; rect++)
    {
        RECT mapped = *rect;

        if (surface->window.virtual_size.cx && surface->window.virtual_size.cy)
            OffsetRect(&mapped, -surface->window.shm_source.left, -surface->window.shm_source.top);
        mapped = wayland_surface_map_child_rect(surface, mapped);
        if (!IsRectEmpty(&mapped))
            wl_region_add(region, mapped.left, mapped.top,
                          mapped.right - mapped.left, mapped.bottom - mapped.top);
    }

    free(data);
    return region;
}

static void wayland_surface_sync_shape_input_region(struct wayland_surface *surface,
                                                    HRGN shape_region, DWORD exstyle)
{
    BOOL transparent = (exstyle & WS_EX_TRANSPARENT) && (exstyle & WS_EX_LAYERED);
    struct wl_region *region = NULL;

    if (transparent)
    {
        region = wl_compositor_create_region(process_wayland.wl_compositor);
        if (region) wl_surface_set_input_region(surface->wl_surface, region);
    }
    else if (shape_region)
    {
        region = wayland_surface_create_shape_input_region(surface, shape_region);
        if (region) wl_surface_set_input_region(surface->wl_surface, region);
    }
    else wl_surface_set_input_region(surface->wl_surface, NULL);

    if (region) wl_region_destroy(region);
    wayland_surface_mark_pending_commit(surface);
}

void wayland_surface_sync_window_regions(struct wayland_surface *surface,
                                         struct window_surface *window_surface, DWORD exstyle)
{
    HRGN shape_region;

    assert(window_surface);
    shape_region = window_surface->shape_region;
    wayland_surface_set_region_constraints(surface, shape_region, window_surface->clip_region,
                                           window_surface->clip_producer);
    wayland_surface_sync_shape_input_region(surface,
            surface->child_region ? surface->child_region : shape_region, exstyle);
}

static void request_window_surface_expose(HWND hwnd, BOOL allow_inline)
{
    /* The direct dmabuf fast path may run inline from event callbacks because
     * it only commits Wayland state under win_data_mutex. It must not enter the
     * win32u window_surface flush path, which has its own lock ordering. */
    if (wayland_surface_try_direct_dmabuf(hwnd)) return;

    /* Inline exposes preserve the initial-configure path for windows that draw
     * without pumping messages. */
    if (allow_inline)
    {
        NtUserExposeWindowSurface(hwnd, 0, NULL, 0);
        return;
    }

    NtUserPostMessage(hwnd, WM_WAYLAND_EXPOSE, 0, 0);
}

#define POPUP_GRAB_SERIAL_TIMEOUT_MS 1000

unsigned long long wayland_time_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Refresh and expose on the window thread, without making the event dispatcher
 * wait for it. The expose must follow the refresh of the host window state. */
static void request_window_state_update(HWND hwnd)
{
    NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
    NtUserPostMessage(hwnd, WM_WAYLAND_EXPOSE, 0, 0);
}

/* The result is borrowed while win_data_mutex is held. Multiple memberships
 * do not identify a preferred output, so leave that case unresolved. */
struct wl_output *wayland_surface_get_output(struct wayland_surface *surface)
{
    struct wayland_surface_output *entry;

    if (wl_list_empty(&surface->output_list) ||
        surface->output_list.next != surface->output_list.prev) return NULL;
    entry = wl_container_of(surface->output_list.next, entry, link);
    return entry->output->wl_output;
}

static void wayland_surface_clear_outputs(struct wayland_surface *surface)
{
    struct wayland_surface_output *entry, *next;

    wl_list_for_each_safe(entry, next, &surface->output_list, link)
    {
        wl_list_remove(&entry->link);
        wayland_output_release(entry->output);
        free(entry);
    }
    wayland_surface_reset_presentation_output(surface);
}

/* Caller holds win_data_mutex. Placement is separate from output membership
 * so a transient zero/multiple-output state does not switch presentation back
 * to the original fullscreen preference. */
void wayland_surface_reset_presentation_output(struct wayland_surface *surface)
{
    if (surface->presentation_output)
        wayland_output_release(surface->presentation_output);
    surface->presentation_output = NULL;
}

/* Reader callbacks only queue work. Win32 geometry is reconciled on its owner. */
void wayland_surface_queue_output_update(struct wayland_surface *surface)
{
    if (surface->output_update_queued) return;
    surface->output_update_queued = TRUE;
    if (!NtUserPostMessage(surface->hwnd, WM_WAYLAND_OUTPUT_CHANGE, 0, 0))
        surface->output_update_queued = FALSE;
}

/* Caller holds win_data_mutex. Each membership owns an output reference. */
BOOL wayland_surface_update_output(struct wayland_surface *surface,
                                    struct wl_output *wl_output, BOOL entered)
{
    struct wayland_surface_output *entry;
    struct wayland_output *output;

    if (!wl_output) return FALSE;
    wl_list_for_each(entry, &surface->output_list, link)
    {
        if (entry->output->wl_output != wl_output) continue;
        if (entered) return FALSE;
        wl_list_remove(&entry->link);
        wayland_output_release(entry->output);
        free(entry);
        return TRUE;
    }
    if (!entered || !(output = wayland_output_get(wl_output))) return FALSE;
    if (!(entry = malloc(sizeof(*entry))))
    {
        wayland_output_release(output);
        return FALSE;
    }
    entry->output = output;
    wl_list_insert(surface->output_list.prev, &entry->link);
    return TRUE;
}

static void wayland_surface_handle_output(void *private, struct wl_surface *wl_surface,
                                          struct wl_output *wl_output, BOOL entered)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;

    if (!(data = wayland_win_data_get(private))) return;
    /* A retired direct-WSI proxy can outlive its HWND's current surface. */
    if ((surface = data->wayland_surface) && surface->wl_surface == wl_surface && wl_output)
    {
        if (wayland_surface_update_output(surface, wl_output, entered))
            TRACE("hwnd=%p wl_surface=%p output=%p entered=%u single_output=%p\n",
                  surface->hwnd, wl_surface, wl_output, entered, wayland_surface_get_output(surface));
        /* A repeated event also retries a previously failed message post. */
        wayland_surface_queue_output_update(surface);
    }
    wayland_win_data_release(data);
}

static void wl_surface_handle_enter(void *private, struct wl_surface *wl_surface,
                                     struct wl_output *wl_output)
{
    wayland_surface_handle_output(private, wl_surface, wl_output, TRUE);
}

static void wl_surface_handle_leave(void *private, struct wl_surface *wl_surface,
                                     struct wl_output *wl_output)
{
    wayland_surface_handle_output(private, wl_surface, wl_output, FALSE);
}

/* wl_compositor is bound at version 4, before preferred buffer scale events. */
static const struct wl_surface_listener wl_surface_listener =
{
    .enter = wl_surface_handle_enter,
    .leave = wl_surface_handle_leave,
};

static BOOL wayland_surface_config_has_bounds(const struct wayland_surface_config *config)
{
    return config->bounds_set && config->bounds_width > 0 && config->bounds_height > 0;
}

static const struct wayland_surface_config *wayland_surface_latest_config(struct wayland_surface *surface)
{
    if (surface->queued.serial) return &surface->queued;
    if (surface->processing.serial) return &surface->processing;
    if (surface->current.serial) return &surface->current;
    return NULL;
}

BOOL wayland_surface_repaint_suspended(struct wayland_surface *surface)
{
    const struct wayland_surface_config *config = wayland_surface_latest_config(surface);

    return config && (config->state & WAYLAND_SURFACE_CONFIG_STATE_SUSPENDED);
}

static void wayland_surface_config_inherit_caps_and_bounds(struct wayland_surface_config *config,
                                                           struct wayland_surface *surface)
{
    const struct wayland_surface_config *prev = wayland_surface_latest_config(surface);

    if (!prev) return;

    if (!config->caps && prev->caps) config->caps = prev->caps;
    if (!config->bounds_set)
    {
        config->bounds_set = prev->bounds_set;
        config->bounds_width = prev->bounds_width;
        config->bounds_height = prev->bounds_height;
    }
}

static void xdg_surface_handle_configure(void *private, struct xdg_surface *xdg_surface,
                                         uint32_t serial)
{
    struct wayland_surface *surface;
    BOOL should_post = FALSE, should_expose = FALSE;
    struct wayland_win_data *data;
    HWND hwnd = private;

    TRACE("hwnd=%p serial=%u\n", hwnd, serial);

    if (!(data = wayland_win_data_get(hwnd))) return;

    /* Handle this event only if wayland_surface is still associated with
     * the target xdg_surface. */
    if (!(surface = data->wayland_surface) || surface->xdg_surface != xdg_surface)
    {
        wayland_win_data_release(data);
        return;
    }

    if (wayland_surface_is_toplevel(surface))
    {
        /* If we have a queued configure, we have already sent a
         * WM_WAYLAND_CONFIGURE which hasn't been handled yet. In that case,
         * avoid sending another message to reduce message queue traffic. */
        should_post = surface->queued.serial == 0;
        should_expose = surface->current.serial == 0;
        surface->pending.serial = serial;
        wayland_surface_config_inherit_caps_and_bounds(&surface->pending, surface);
        if (!surface->pending.decor && surface->current.decor)
            surface->pending.decor = surface->current.decor;
        else if (!surface->pending.decor && surface->queued.decor)
            surface->pending.decor = surface->queued.decor;
        if (surface->pending.decor &&
            surface->pending.decor != surface->current.decor)
        {
            should_post = TRUE;
            should_expose = TRUE;
        }
        surface->queued = surface->pending;
        memset(&surface->pending, 0, sizeof(surface->pending));
    }
    else if (wayland_surface_is_popup(surface))
    {
        /* We cannot check if the owner moved so we must expose every configure. */
        should_expose = TRUE;
        surface->pending.serial = serial;
        surface->processing = surface->pending;
        surface->processing.processed = 1;
        memset(&surface->pending, 0, sizeof(surface->pending));
    }

    wayland_win_data_release(data);

    if (should_post) NtUserPostMessage(hwnd, WM_WAYLAND_CONFIGURE, 0, 0);

    /* Flush the window surface in case there is content that we weren't
     * able to flush before due to the lack of the initial configure. */
    if (should_expose) request_window_surface_expose(hwnd, TRUE);
}

static const struct xdg_surface_listener xdg_surface_listener =
{
    xdg_surface_handle_configure
};

static RECT wayland_toplevel_configure_rect(struct wayland_win_data *data,
                                           enum wayland_surface_config_state state, RECT rect)
{
    struct wayland_surface *surface = data->wayland_surface;
    RECT output_rect, logical_rect;

    if ((state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) && !surface->window.preserve_fullscreen_size &&
        surface->window.scale > 1.0 && !IsRectEmpty(&rect) &&
        wayland_win_data_get_fullscreen_rect(data, TRUE, &output_rect))
    {
        /* The logical fullscreen size can round back to a different pixel width or height. */
        OffsetRect(&output_rect, -output_rect.left, -output_rect.top);
        logical_rect = map_rect_to_surface(surface, output_rect);
        if (EqualRect(&logical_rect, &rect)) return output_rect;
    }
    return map_rect_from_surface(surface, rect);
}

static void xdg_toplevel_handle_configure(void *private,
                                          struct xdg_toplevel *xdg_toplevel,
                                          int32_t width, int32_t height,
                                          struct wl_array *states)
{
    struct wayland_surface *surface;
    HWND hwnd = private;
    uint32_t *state;
    enum wayland_surface_config_state config_state = 0;
    struct wayland_win_data *data;
    RECT rect;

    SetRect(&rect, 0, 0, width, height);

    wl_array_for_each(state, states)
    {
        switch(*state)
        {
        case XDG_TOPLEVEL_STATE_MAXIMIZED:
            config_state |= WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
            break;
        case XDG_TOPLEVEL_STATE_RESIZING:
            config_state |= WAYLAND_SURFACE_CONFIG_STATE_RESIZING;
            break;
        case XDG_TOPLEVEL_STATE_TILED_LEFT:
        case XDG_TOPLEVEL_STATE_TILED_RIGHT:
        case XDG_TOPLEVEL_STATE_TILED_TOP:
        case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
            config_state |= WAYLAND_SURFACE_CONFIG_STATE_TILED;
            break;
        case XDG_TOPLEVEL_STATE_FULLSCREEN:
            config_state |= WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;
            break;
        case XDG_TOPLEVEL_STATE_SUSPENDED:
            config_state |= WAYLAND_SURFACE_CONFIG_STATE_SUSPENDED;
            break;
        default:
            break;
        }
    }

    if (!(data = wayland_win_data_get(hwnd))) return;

    if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
    {
        surface->pending.surface_width = width;
        surface->pending.surface_height = height;
        surface->pending.scale = surface->window.scale;
        surface->pending.rect = rect = wayland_toplevel_configure_rect(data, config_state, rect);
        surface->pending.state = config_state;
        /* Record who initiated fullscreen before applying the configure can
         * resize a borderless window to exactly cover the monitor. */
        surface->pending.compositor_fullscreen =
            (config_state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) && !surface->fullscreen_requested &&
            (!(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) ||
             surface->current.compositor_fullscreen);
        if (!surface->pending.decor)
            surface->pending.decor = surface->current.decor;
    }

    wayland_win_data_release(data);

    TRACE("hwnd=%p %s,%#x suspended=%u\n", hwnd, wine_dbgstr_rect(&rect), config_state,
          !!(config_state & WAYLAND_SURFACE_CONFIG_STATE_SUSPENDED));
}

static void xdg_toplevel_handle_close(void *data, struct xdg_toplevel *xdg_toplevel)
{
    NtUserPostMessage((HWND)data, WM_SYSCOMMAND, SC_CLOSE, 0);
}

static void xdg_toplevel_handle_configure_bounds(void *private,
                                                 struct xdg_toplevel *xdg_toplevel,
                                                 int width, int height)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    HWND hwnd = private;

    TRACE("hwnd=%p bounds=%dx%d\n", hwnd, width, height);

    if (!(data = wayland_win_data_get(hwnd))) return;

    if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
    {
        surface->pending.bounds_width = width;
        surface->pending.bounds_height = height;
        surface->pending.bounds_set = TRUE;
    }

    wayland_win_data_release(data);
}

static void xdg_toplevel_handle_wm_caps(void *private, struct xdg_toplevel *xdg_toplevel, struct wl_array *caps)
{
    int *state;
    HWND hwnd = private;
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    enum wayland_surface_wm_caps cap = WAYLAND_SURFACE_WM_CAPS_CHANGED;

    wl_array_for_each(state, caps)
    {
        switch (*state)
        {
            case XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN:
                cap |= WAYLAND_SURFACE_WM_CAPS_FULLSCREEN;
                break;
            case XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE:
                cap |= WAYLAND_SURFACE_WM_CAPS_MINIMIZE;
                break;
            case XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE:
                cap |= WAYLAND_SURFACE_WM_CAPS_MAXIMIZE;
                break;
            case XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU:
                cap |= WAYLAND_SURFACE_WM_CAPS_SHOW_WINDOW;
                break;
            default: break;
        }
    }

    TRACE("hwnd %p caps %x\n", hwnd, cap);

    if (!(cap & WAYLAND_SURFACE_WM_CAPS_FULLSCREEN))
        WARN("Compositor does not support fullscreen!\n");
    if (!(cap & WAYLAND_SURFACE_WM_CAPS_MAXIMIZE))
        WARN("Compositor does not support maximize!\n");
    if (!(cap & WAYLAND_SURFACE_WM_CAPS_MINIMIZE))
        WARN("Compositor does not support minimize, cannot implement window focus loss!\n");

    if (!(data = wayland_win_data_get(hwnd))) return;

    if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
    {
        surface->pending.caps = cap;
    }

    wayland_win_data_release(data);
}

static const struct xdg_toplevel_listener xdg_toplevel_listener =
{
    xdg_toplevel_handle_configure,
    xdg_toplevel_handle_close,
    xdg_toplevel_handle_configure_bounds,
    xdg_toplevel_handle_wm_caps
};

static void xdg_popup_handle_configure(void *private, struct xdg_popup *xdg_popup,
                                       int32_t x, int32_t y, int32_t width, int32_t height)
{
    HWND hwnd = private;
    struct wayland_win_data *data;
    struct wayland_surface *surface;

    if (!(data = wayland_win_data_get(hwnd))) return;

    if ((surface = data->wayland_surface) && wayland_surface_is_popup(surface) &&
        surface->xdg_popup == xdg_popup)
    {
        SetRect(&surface->pending.rect, x, y, x + width, y + height);
        surface->pending.rect = map_rect_from_surface(surface, surface->pending.rect);

        TRACE("hwnd=%p rect=%s\n", hwnd, wine_dbgstr_rect(&surface->pending.rect));
        surface->pending.state = 0;
    }

    wayland_win_data_release(data);
}

static void xdg_popup_handle_done(void *private, struct xdg_popup *xdg_popup)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    HWND hwnd = private;
    BOOL grabbed;

    TRACE("Compositor dismissed popup hwnd=%p\n", hwnd);

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface) || !wayland_surface_is_popup(surface) ||
        surface->xdg_popup != xdg_popup)
    {
        wayland_win_data_release(data);
        return;
    }
    grabbed = surface->xdg_popup_grabbed;
    /* Queue an ungrabbed popup's refresh before its children's. */
    if (!grabbed) request_window_state_update(hwnd);
    wayland_surface_clear_role(surface);
    wayland_win_data_release(data);

    if (grabbed)
    {
        HWND owner = wayland_keyboard_get_focus_owner(hwnd);

        /* This is the compositor's dismissal of the menu, not a request to
         * map it again. End tracking on the owning window thread. */
        NtUserPostMessage(owner, WM_CANCELMODE, 0, 0);
        NtUserPostMessage(owner, WM_WINE_WINDOW_STATE_CHANGED, 0, 0);
    }
}

static void xdg_popup_handle_reposition(void *private, struct xdg_popup *xdg_popup, uint32_t token)
{
    /* we also get a configure event in this case */
    TRACE("hwnd=%p\n", private);
}

static const struct xdg_popup_listener xdg_popup_listener =
{
    xdg_popup_handle_configure,
    xdg_popup_handle_done,
    xdg_popup_handle_reposition,
};

static void zwlr_layer_surface_v1_handle_configure(void *private,
                                                   struct zwlr_layer_surface_v1 *layer_surface,
                                                   uint32_t serial, uint32_t width, uint32_t height)
{
    HWND hwnd = private;
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("hwnd=%p %ux%u serial=%u\n", hwnd, width, height, serial);

    if (!(data = wayland_win_data_get(hwnd))) return;

    if ((surface = data->wayland_surface) && surface->role == WAYLAND_SURFACE_ROLE_LAYER &&
        surface->zwlr_layer_surface_v1 == layer_surface)
    {
        int window_width = surface->window.rect.right - surface->window.rect.left;
        int window_height = surface->window.rect.bottom - surface->window.rect.top;
        int surface_width, surface_height;

        wayland_surface_coords_from_window(surface, window_width, window_height,
                                           &surface_width, &surface_height);
        if (!width) width = max(1, surface_width);
        if (!height) height = max(1, surface_height);

        SetRect(&surface->pending.rect, 0, 0, width, height);
        surface->pending.serial = serial;
        surface->processing = surface->pending;
        surface->processing.processed = TRUE;
        memset(&surface->pending, 0, sizeof(surface->pending));
    }

    wayland_win_data_release(data);

    request_window_surface_expose(hwnd, FALSE);
}

static void zwlr_layer_surface_v1_handle_closed(void *private,
                                                struct zwlr_layer_surface_v1 *layer_surface)
{
    HWND hwnd = private;
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    enum wayland_layer_kind kind = WAYLAND_LAYER_NONE;

    TRACE("hwnd=%p\n", hwnd);
    if (!(data = wayland_win_data_get(hwnd))) return;
    if ((surface = data->wayland_surface) && wayland_surface_is_layer(surface) &&
        surface->zwlr_layer_surface_v1 == layer_surface)
    {
        kind = surface->layer_kind;
        if (kind == WAYLAND_LAYER_NOTIFICATION) wayland_surface_clear_role(surface);
    }
    wayland_win_data_release(data);

    if (kind == WAYLAND_LAYER_MENU) wayland_cancel_layer_menu(hwnd);
    else if (kind == WAYLAND_LAYER_NOTIFICATION) NtUserPostMessage(hwnd, WM_CLOSE, 0, 0);
}

static const struct zwlr_layer_surface_v1_listener zwlr_layer_surface_v1_listener =
{
    zwlr_layer_surface_v1_handle_configure,
    zwlr_layer_surface_v1_handle_closed,
};

void wp_fractional_scale_handle_scale(void* user_data,
                                      struct wp_fractional_scale_v1 *fractional_scale_v1,
                                      uint32_t scale_fixed)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    double scale = scale_fixed / 120.0;
    HWND hwnd = user_data;

    TRACE("hwnd=%p scale=%lf\n", hwnd, scale);

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface) || scale == surface->window.scale)
    {
        wayland_win_data_release(data);
        return;
    }

    surface->window.scale = scale;
    wayland_pointer_update_cursor_scale(hwnd, scale);

    /* Scale changes keep the wl_surface and are applied by the next commit
     * through the updated viewport destination. */

    wayland_win_data_release(data);

    request_window_state_update(hwnd);
}

static const struct wp_fractional_scale_v1_listener wp_fractional_scale_listener =
{
    wp_fractional_scale_handle_scale
};

static void zxdg_toplevel_decoration_v1_configure(void *user_data,
                                                  struct zxdg_toplevel_decoration_v1 *decoration,
                                                  uint32_t mode)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    HWND hwnd = user_data;

    if ((data = wayland_win_data_get(hwnd)))
    {
        if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
        {
            TRACE("hwnd=%p mode=%u\n", hwnd, mode);
            surface->pending.decor = mode;
        }
        wayland_win_data_release(data);
    }
}

static const struct zxdg_toplevel_decoration_v1_listener zxdg_toplevel_decoration_listener =
{
    zxdg_toplevel_decoration_v1_configure
};

/* Clear cached input state when the wl_surface is destroyed. Role changes are
 * not input events; compositor enter/leave handles focus while the surface lives. */
static void wayland_surface_clear_input_state(struct wayland_surface *surface)
{
    pthread_mutex_lock(&process_wayland.pointer.mutex);
    if (process_wayland.pointer.focused_wl_surface == surface->wl_surface)
        wayland_pointer_clear_focus();
    if (process_wayland.pointer.constraint_wl_surface == surface->wl_surface)
        wayland_pointer_clear_constraint();
    if (process_wayland.pointer.popup_serial_hwnd == surface->hwnd)
    {
        process_wayland.pointer.popup_serial = 0;
        process_wayland.pointer.popup_serial_hwnd = NULL;
        process_wayland.pointer.popup_serial_time = 0;
    }
    pthread_mutex_unlock(&process_wayland.pointer.mutex);

    pthread_mutex_lock(&process_wayland.keyboard.mutex);
    if (process_wayland.keyboard.focused_hwnd == surface->hwnd)
        process_wayland.keyboard.focused_hwnd = NULL;
    pthread_mutex_unlock(&process_wayland.keyboard.mutex);

    pthread_mutex_lock(&process_wayland.text_input.mutex);
    if (process_wayland.text_input.focused_hwnd == surface->hwnd)
        process_wayland.text_input.focused_hwnd = NULL;
    pthread_mutex_unlock(&process_wayland.text_input.mutex);
}

static struct wl_surface *wayland_surface_client_stack_anchor(struct wayland_surface *surface)
{
    struct wl_surface *bottom = wayland_surface_dmabuf_stack_bottom(surface);

    return bottom ? bottom : surface->wl_surface;
}

/**********************************************************************
 *          wayland_surface_create
 *
 * Creates a role-less wayland surface.
 */
struct wayland_surface *wayland_surface_create(HWND hwnd, BYTE alpha, DWORD flags)
{
    struct wayland_surface *surface;

    surface = calloc(1, sizeof(*surface));
    if (!surface)
    {
        ERR("Failed to allocate space for Wayland surface\n");
        goto err;
    }

    TRACE("surface=%p\n", surface);

    surface->hwnd = hwnd;
    surface->serial = InterlockedIncrement(&wayland_surface_serial_counter);
    surface->alpha_multiplier = UINT32_MAX;
    wl_list_init(&surface->output_list);
    wl_list_init(&surface->hwnd_dmabuf_surfaces);
    list_init(&surface->client_surfaces);
    list_init(&surface->popup_children);
    surface->wl_surface = wl_compositor_create_surface(process_wayland.wl_compositor);
    if (!surface->wl_surface)
    {
        ERR("Failed to create wl_surface Wayland surface\n");
        goto err;
    }
    wl_surface_add_listener(surface->wl_surface, &wl_surface_listener, hwnd);

    surface->wp_viewport =
        wp_viewporter_get_viewport(process_wayland.wp_viewporter,
                                   surface->wl_surface);
    if (!surface->wp_viewport)
    {
        ERR("Failed to create wp_viewport Wayland surface\n");
        goto err;
    }
    wayland_surface_set_opacity(surface, alpha, flags);

    surface->window.scale = 1.0;
    surface->comitted.scale = 0.0;
    surface->ensured_contents = WAYLAND_SURFACE_NOT_ENSURED;

    return surface;

err:
    if (surface) wayland_surface_destroy(surface);
    return NULL;
}

/**********************************************************************
 *          wayland_surface_destroy
 *
 * Destroys a wayland surface.
 */
void wayland_surface_destroy(struct wayland_surface *surface)
{
    struct wayland_client_surface *client, *next;

    wayland_surface_clear_outputs(surface);

    /* Attachment and client destruction are serialized by win_data_mutex.
     * Do not call update_client_surfaces here: its callbacks acquire that
     * mutex while holding win32u's surface-list lock in the opposite order.
     */
    LIST_FOR_EACH_ENTRY_SAFE(client, next, &surface->client_surfaces,
                             struct wayland_client_surface, parent_entry)
        wayland_client_surface_attach(client, NULL);

    wayland_surface_clear_input_state(surface);
    if (!wayland_surface_clear_role(surface))
    {
        wayland_surface_orphan_direct_client(surface);
        /* Stop issuing buffer requests after transferring ownership of this
         * proxy to the client surface. */
        surface->wl_surface = NULL;
        if (!wayland_surface_clear_role(surface))
        {
            ERR("Failed to detach direct WSI from surface=%p\n", surface);
            return;
        }
    }

    if (surface->wp_alpha_modifier_surface_v1)
    {
        wp_alpha_modifier_surface_v1_destroy(surface->wp_alpha_modifier_surface_v1);
        surface->wp_alpha_modifier_surface_v1 = NULL;
    }

    if (surface->wp_viewport)
    {
        wp_viewport_destroy(surface->wp_viewport);
        surface->wp_viewport = NULL;
        surface->configured_wp_viewport = NULL;
    }

    if (surface->wl_surface)
    {
        wl_surface_destroy(surface->wl_surface);
        surface->wl_surface = NULL;
    }

    if (surface->big_icon_buffer)
    {
        wayland_shm_buffer_unref(surface->big_icon_buffer);
        surface->big_icon_buffer = NULL;
    }

    if (surface->small_icon_buffer)
    {
        wayland_shm_buffer_unref(surface->small_icon_buffer);
        surface->small_icon_buffer = NULL;
    }

    if (surface->child_region)
    {
        NtGdiDeleteObjectApp(surface->child_region);
        surface->child_region = 0;
    }

    wl_display_flush(process_wayland.wl_display);

    free(surface);
}

static void wayland_surface_init_fractional_scale(struct wayland_surface *surface,
                                                  double initial_scale)
{
    surface->window.scale = initial_scale;

    if (!process_wayland.wp_fractional_scale_manager_v1) return;

    surface->wp_fractional_scale_v1 =
        wp_fractional_scale_manager_v1_get_fractional_scale(
            process_wayland.wp_fractional_scale_manager_v1,
            surface->wl_surface);
    if (!surface->wp_fractional_scale_v1)
    {
        ERR("Failed to create wp_fractional_scale_v1\n");
        return;
    }
    wp_fractional_scale_v1_add_listener(
        surface->wp_fractional_scale_v1,
        &wp_fractional_scale_listener,
        surface->hwnd);
}

static void wayland_surface_init_decoration(struct wayland_surface *surface)
{
    if (!process_wayland.zxdg_decoration_manager_v1) return;

    TRACE("surface %p\n", surface);

    surface->current.decor = 0;
    surface->zxdg_toplevel_decoration_v1 =
    zxdg_decoration_manager_v1_get_toplevel_decoration(
        process_wayland.zxdg_decoration_manager_v1,
        surface->xdg_toplevel);

    if (!surface->zxdg_toplevel_decoration_v1)
    {
        ERR("Failed to create toplevel zxdg_toplevel_decoration_v1\n");
        return;
    }

    zxdg_toplevel_decoration_v1_set_mode(
        surface->zxdg_toplevel_decoration_v1,
        ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    zxdg_toplevel_decoration_v1_add_listener(
        surface->zxdg_toplevel_decoration_v1,
        &zxdg_toplevel_decoration_listener,
        surface->hwnd);
}

void wayland_surface_sync_alpha(struct wayland_surface *surface)
{
    if (!process_wayland.wp_alpha_modifier_v1) return;

    if (surface->alpha_multiplier != UINT32_MAX)
    {
        if (!surface->wp_alpha_modifier_surface_v1)
        {
            surface->wp_alpha_modifier_surface_v1 =
                wp_alpha_modifier_v1_get_surface(process_wayland.wp_alpha_modifier_v1,
                                                 surface->wl_surface);
        }
        if (!surface->wp_alpha_modifier_surface_v1)
        {
            ERR("Failed to create alpha modifier surface\n");
            return;
        }
        wp_alpha_modifier_surface_v1_set_multiplier(surface->wp_alpha_modifier_surface_v1,
                                                    surface->alpha_multiplier);
        wayland_surface_mark_pending_commit(surface);
    }
    else if (surface->wp_alpha_modifier_surface_v1)
    {
        wp_alpha_modifier_surface_v1_destroy(surface->wp_alpha_modifier_surface_v1);
        surface->wp_alpha_modifier_surface_v1 = NULL;
        wayland_surface_mark_pending_commit(surface);
    }
}

/**********************************************************************
 *          wayland_surface_make_toplevel
 *
 * Gives the toplevel role to a plain wayland surface.
 */
BOOL wayland_surface_make_toplevel(struct wayland_surface *surface, BOOL server_decor,
                                   HWND owner, LPCWSTR title)
{
    const char *app_id = getenv("SteamAppId");

    TRACE("surface=%p\n", surface);

    assert(!surface->role || surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL);
    surface->owner_hwnd = owner;

    if (surface->xdg_surface && surface->xdg_toplevel)
    {
        if (!process_wayland.zxdg_decoration_manager_v1) return FALSE;

        if (!server_decor && surface->zxdg_toplevel_decoration_v1)
        {
            zxdg_toplevel_decoration_v1_destroy(surface->zxdg_toplevel_decoration_v1);
            surface->zxdg_toplevel_decoration_v1 = NULL;
            surface->pending.decor = surface->current.decor = 0;
        }
        else if (server_decor && !surface->zxdg_toplevel_decoration_v1)
            wayland_surface_init_decoration(surface);

        wayland_surface_commit_pending_state(surface);
        wl_display_flush(process_wayland.wl_display);

        return FALSE;
    }

    if (!wayland_surface_clear_role(surface)) return FALSE;
    surface->role = WAYLAND_SURFACE_ROLE_TOPLEVEL;
    surface->parent_set = FALSE;

    surface->xdg_surface =
        xdg_wm_base_get_xdg_surface(process_wayland.xdg_wm_base, surface->wl_surface);
    if (!surface->xdg_surface) goto err;
    xdg_surface_add_listener(surface->xdg_surface, &xdg_surface_listener, surface->hwnd);

    surface->xdg_toplevel = xdg_surface_get_toplevel(surface->xdg_surface);
    if (!surface->xdg_toplevel) goto err;
    xdg_toplevel_add_listener(surface->xdg_toplevel, &xdg_toplevel_listener, surface->hwnd);
    wayland_surface_inhibit_idle(surface, process_wayland.display_required);

    if (!app_id || !*app_id || !strcmp(app_id, "0"))
        app_id = getenv("WINE_WMCLASS");

    if (app_id && *app_id)
    {
        char proton_app_class[128];

        snprintf(proton_app_class, sizeof(proton_app_class), "steam_app_%s", app_id);
        xdg_toplevel_set_app_id(surface->xdg_toplevel, proton_app_class);
    }
    else if (process_name)
        xdg_toplevel_set_app_id(surface->xdg_toplevel, process_name);

    if (process_wayland.xdg_toplevel_tag_manager_v1)
    {
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(
            process_wayland.xdg_toplevel_tag_manager_v1, surface->xdg_toplevel,
            "proton-game"
        );
        xdg_toplevel_tag_manager_v1_set_toplevel_description(
            process_wayland.xdg_toplevel_tag_manager_v1, surface->xdg_toplevel,
            "This is a game running through proton"
        );
    }

    wayland_surface_set_title(surface, title);

    wayland_surface_assign_icon(surface);

    wayland_surface_init_fractional_scale(surface, 1.0);

    wayland_surface_sync_alpha(surface);

    if (server_decor) wayland_surface_init_decoration(surface);

    /* The caller must apply initial toplevel state before committing. */
    return TRUE;

err:
    wayland_surface_clear_role(surface);
    ERR("Failed to assign toplevel role to wayland surface\n");
    return FALSE;
}

/**********************************************************************
 *          wayland_surface_make_subsurface
 *
 * Gives the subsurface role to a plain Wayland surface.
 */
void wayland_surface_make_subsurface(struct wayland_surface *surface,
                                    struct wayland_surface *parent)
{
    assert(!surface->role || surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE);
    if (surface->wl_subsurface && surface->toplevel_hwnd == parent->hwnd)
    {
        if (surface->parent_serial == parent->serial) return;

        TRACE("hwnd=%p parent_hwnd=%p serial changed %u -> %u; recreating subsurface\n",
              surface->hwnd, parent->hwnd, surface->parent_serial, parent->serial);
    }

    if (!wayland_surface_clear_role(surface)) return;
    surface->role = WAYLAND_SURFACE_ROLE_SUBSURFACE;

    TRACE("surface=%p parent=%p\n", surface, parent);

    surface->wl_subsurface =
        wl_subcompositor_get_subsurface(process_wayland.wl_subcompositor,
                                        surface->wl_surface, parent->wl_surface);
    if (!surface->wl_subsurface) goto err;

    wayland_surface_init_fractional_scale(surface, parent->window.scale);
    wayland_surface_sync_alpha(surface);
    surface->toplevel_hwnd = parent->hwnd;
    surface->parent_serial = parent->serial;
    surface->subsurface_position = (POINT){0};

    /* Present contents independently of the parent surface. */
    wl_subsurface_set_desync(surface->wl_subsurface);
    wl_display_flush(process_wayland.wl_display);

    /* Restore retained GDI content on the window thread, including when
     * only the parent changed roles and the application won't repaint. */
    NtUserPostMessage(surface->hwnd, WM_WAYLAND_EXPOSE, 0, 0);
    return;

err:
    wayland_surface_clear_role(surface);
    ERR("Failed to assign subsurface role to Wayland surface\n");
}

static struct xdg_positioner *create_xdg_positioner(RECT rect)
{
    int width, height;
    struct xdg_positioner *xdg_positioner =
        xdg_wm_base_create_positioner(process_wayland.xdg_wm_base);

    if (!xdg_positioner) return NULL;

    width = max(1, rect.right - rect.left);
    height = max(1, rect.bottom - rect.top);

    /* this anchor rect is always valid, then we offset by the requested amount */
    xdg_positioner_set_anchor_rect(xdg_positioner, 0, 0, 1, 1);
    xdg_positioner_set_anchor(xdg_positioner, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(xdg_positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(xdg_positioner,
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y |
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X |
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X |
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_Y);
    xdg_positioner_set_offset(xdg_positioner, rect.left, rect.top);
    xdg_positioner_set_size(xdg_positioner, width, height);

    return xdg_positioner;
}

static BOOL hwnd_matches_popup_owner(HWND hwnd, HWND owner)
{
    struct wayland_win_data *data;

    /* The popup role is assigned with win_data_mutex held. */
    if (hwnd == owner) return TRUE;
    return (data = wayland_win_data_get_nolock(hwnd)) && data->toplevel == owner;
}

static void clear_pointer_popup_serial(uint32_t serial, HWND hwnd)
{
    pthread_mutex_lock(&process_wayland.pointer.mutex);
    if (process_wayland.pointer.popup_serial == serial &&
        (!hwnd || process_wayland.pointer.popup_serial_hwnd == hwnd))
    {
        process_wayland.pointer.popup_serial = 0;
        process_wayland.pointer.popup_serial_hwnd = NULL;
        process_wayland.pointer.popup_serial_time = 0;
    }
    pthread_mutex_unlock(&process_wayland.pointer.mutex);
}

static uint32_t popup_grab_serial_for_owner(struct wayland_surface *owner)
{
    uint32_t button_serial, popup_serial, serial = 0;
    unsigned long long popup_serial_time, now;
    HWND focused, popup_hwnd;

    if (wayland_surface_is_popup(owner) && !owner->xdg_popup_grabbed) return 0;

    pthread_mutex_lock(&process_wayland.pointer.mutex);
    focused = process_wayland.pointer.focused_hwnd;
    button_serial = process_wayland.pointer.button_serial;
    popup_serial = process_wayland.pointer.popup_serial;
    popup_hwnd = process_wayland.pointer.popup_serial_hwnd;
    popup_serial_time = process_wayland.pointer.popup_serial_time;
    pthread_mutex_unlock(&process_wayland.pointer.mutex);

    if (button_serial && focused && hwnd_matches_popup_owner(focused, owner->hwnd))
    {
        clear_pointer_popup_serial(button_serial, focused);
        return button_serial;
    }

    if (!popup_serial || !popup_hwnd) return 0;

    now = wayland_time_ms();
    if (now - popup_serial_time > POPUP_GRAB_SERIAL_TIMEOUT_MS ||
        !hwnd_matches_popup_owner(popup_hwnd, owner->hwnd))
    {
        if (now - popup_serial_time > POPUP_GRAB_SERIAL_TIMEOUT_MS)
        {
            clear_pointer_popup_serial(popup_serial, NULL);
        }
        return 0;
    }

    pthread_mutex_lock(&process_wayland.pointer.mutex);
    if (process_wayland.pointer.popup_serial == popup_serial &&
        process_wayland.pointer.popup_serial_hwnd == popup_hwnd)
    {
        serial = process_wayland.pointer.popup_serial;
        process_wayland.pointer.popup_serial = 0;
        process_wayland.pointer.popup_serial_hwnd = NULL;
        process_wayland.pointer.popup_serial_time = 0;
    }
    pthread_mutex_unlock(&process_wayland.pointer.mutex);

    return serial;
}

/**********************************************************************
 *          wayland_surface_make_popup
 *
 * Gives the popup role to a plain wayland surface.
 */
void wayland_surface_make_popup(struct wayland_surface *surface,
                                struct wayland_surface *owner)
{
    struct xdg_positioner *xdg_positioner = NULL;
    RECT rect = surface->window.rect, current;
    uint32_t grab_serial = 0;

    assert(owner->xdg_surface);
    assert(!surface->role || surface->role == WAYLAND_SURFACE_ROLE_POPUP);

    OffsetRect(&rect, -owner->window.rect.left, -owner->window.rect.top);
    if (surface->xdg_popup && surface->popup_parent == owner)
    {
        if (!surface->current.serial) return;

        rect = map_rect_to_surface(surface, rect);
        OffsetRect(&rect, -owner->geometry.left, -owner->geometry.top);

        /* reposition the popup if needed */
        current = map_rect_to_surface(surface, surface->current.rect);
        if (EqualRect(&current, &rect)) return;

        xdg_positioner = create_xdg_positioner(rect);
        if (!xdg_positioner)
        {
            ERR("Failed to create positioner!\n");
            return;
        }

        xdg_popup_reposition(surface->xdg_popup, xdg_positioner, 0);
        xdg_positioner_destroy(xdg_positioner);
        wayland_surface_commit(surface);
        wl_display_flush(process_wayland.wl_display);
        return;
    }

    if (!wayland_surface_clear_role(surface)) return;
    surface->role = WAYLAND_SURFACE_ROLE_POPUP;
    surface->xdg_popup_grabbed = FALSE;

    wayland_surface_init_fractional_scale(surface, owner->window.scale);
    rect = map_rect_to_surface(surface, rect);
    OffsetRect(&rect, -owner->geometry.left, -owner->geometry.top);

    surface->xdg_surface = xdg_wm_base_get_xdg_surface(process_wayland.xdg_wm_base,
                                                       surface->wl_surface);
    if (!surface->xdg_surface) goto err;
    xdg_surface_add_listener(surface->xdg_surface, &xdg_surface_listener, surface->hwnd);

    xdg_positioner = create_xdg_positioner(rect);
    if (!xdg_positioner) goto err;

    surface->xdg_popup = xdg_surface_get_popup(surface->xdg_surface, owner->xdg_surface,
                                               xdg_positioner);
    xdg_positioner_destroy(xdg_positioner);
    if (!surface->xdg_popup) goto err;
    surface->popup_parent = owner;
    list_add_head(&owner->popup_children, &surface->popup_entry);
    xdg_popup_add_listener(surface->xdg_popup, &xdg_popup_listener, surface->hwnd);

    if (wayland_is_popup_menu_class(surface->hwnd))
        grab_serial = popup_grab_serial_for_owner(owner);
    if (grab_serial)
    {
        pthread_mutex_lock(&process_wayland.seat.mutex);
        if (process_wayland.seat.wl_seat)
        {
            TRACE("grabbing popup hwnd=%p owner=%p serial=%u\n",
                  surface->hwnd, owner->hwnd, grab_serial);
            xdg_popup_grab(surface->xdg_popup, process_wayland.seat.wl_seat, grab_serial);
            surface->xdg_popup_grabbed = TRUE;
        }
        pthread_mutex_unlock(&process_wayland.seat.mutex);
    }

    wayland_surface_sync_alpha(surface);
    wayland_surface_commit(surface);
    wl_display_flush(process_wayland.wl_display);

    return;
err:
    wayland_surface_clear_role(surface);
    ERR("Failed to assign popup role to wayland surface\n");
}

static void wayland_surface_update_layer_config(struct wayland_surface *surface,
                                                const RECT *rect,
                                                const RECT *output_rect)
{
    int x = rect->left, y = rect->top;
    int width = rect->right - rect->left, height = rect->bottom - rect->top;

    if (surface->layer_output && !IsRectEmpty(output_rect))
    {
        x -= output_rect->left;
        y -= output_rect->top;
    }

    wayland_surface_coords_from_window(surface, x, y, &x, &y);
    wayland_surface_coords_from_window(surface, width, height, &width, &height);

    width = max(1, width);
    height = max(1, height);

    zwlr_layer_surface_v1_set_size(surface->zwlr_layer_surface_v1, width, height);
    zwlr_layer_surface_v1_set_margin(surface->zwlr_layer_surface_v1, y, 0, 0, x);
}

/**********************************************************************
 *          wayland_surface_make_layer
 *
 * Gives the layer-shell role to a plain wayland surface.
 */
void wayland_surface_make_layer(struct wayland_surface *surface, const RECT *rect,
                                const struct wayland_layer_config *layer)
{
    TRACE("surface=%p rect=%s\n", surface, wine_dbgstr_rect(rect));

    assert(!surface->role || surface->role == WAYLAND_SURFACE_ROLE_LAYER);
    if (!surface->zwlr_layer_surface_v1)
    {
        surface->role = WAYLAND_SURFACE_ROLE_LAYER;
        surface->layer_kind = layer->kind;
        surface->layer_initial_input_serial = wayland_activation_get_input_serial(surface->hwnd);
        surface->layer_output = layer->output;
        if (layer->output) wayland_output_add_ref(layer->output);
        surface->zwlr_layer_surface_v1 = zwlr_layer_shell_v1_get_layer_surface(
                process_wayland.zwlr_layer_shell_v1, surface->wl_surface,
                layer->output ? layer->output->wl_output : NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                layer->kind == WAYLAND_LAYER_MENU ? "wine-menu" : "wine-notification");
        if (!surface->zwlr_layer_surface_v1) goto err;
        zwlr_layer_surface_v1_add_listener(surface->zwlr_layer_surface_v1,
                                           &zwlr_layer_surface_v1_listener, surface->hwnd);
        zwlr_layer_surface_v1_set_anchor(surface->zwlr_layer_surface_v1,
                ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT);
        zwlr_layer_surface_v1_set_exclusive_zone(surface->zwlr_layer_surface_v1, -1);
        /* Notifications leave keyboard focus with the foreground application. */
        zwlr_layer_surface_v1_set_keyboard_interactivity(surface->zwlr_layer_surface_v1,
                layer->kind == WAYLAND_LAYER_MENU ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
                                                  : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
        wayland_surface_init_fractional_scale(surface, layer->scale);
        wayland_surface_sync_alpha(surface);
    }
    wayland_surface_update_layer_config(surface, rect, &layer->output_rect);
    if (layer->kind == WAYLAND_LAYER_MENU) wayland_set_layer_menu_hwnd(surface->hwnd);
    wayland_surface_commit(surface);
    wl_display_flush(process_wayland.wl_display);

    return;

err:
    wayland_surface_clear_role(surface);
    ERR("Failed to assign layer role to wayland surface\n");
}

/* Keep a retired client wl_surface until its matching host VkSurfaceKHR dies. */
static BOOL wayland_client_surface_retire_wl_surface(struct wayland_client_surface *client,
                                                     struct wl_surface *wl_surface,
                                                     UINT64 host_surface)
{
    struct wayland_retired_wl_surface *retired;

    retired = realloc(client->retired_wl_surfaces,
                      (client->retired_wl_surface_count + 1) * sizeof(*retired));
    if (!retired) return FALSE;
    retired[client->retired_wl_surface_count].host_surface = host_surface;
    retired[client->retired_wl_surface_count++].wl_surface = wl_surface;
    retired[client->retired_wl_surface_count - 1].handoff_subsurface = NULL;
    client->retired_wl_surfaces = retired;
    return TRUE;
}

static void wayland_client_surface_remove_retired_wl_surface(
        struct wayland_client_surface *client, unsigned int index)
{
    struct wayland_retired_wl_surface *retired = &client->retired_wl_surfaces[index];

    if (retired->handoff_subsurface)
        wl_subsurface_destroy(retired->handoff_subsurface);
    wl_surface_destroy(retired->wl_surface);
    memmove(retired, retired + 1,
            (client->retired_wl_surface_count - index - 1) * sizeof(*retired));
    if (!--client->retired_wl_surface_count)
    {
        free(client->retired_wl_surfaces);
        client->retired_wl_surfaces = NULL;
    }
}

static BOOL wayland_client_surface_finish_direct_handoff(
        struct wayland_client_surface *client)
{
    unsigned int i = 0;
    BOOL changed = FALSE;

    while (i < client->retired_wl_surface_count)
    {
        struct wayland_retired_wl_surface *retired = &client->retired_wl_surfaces[i];

        if (!retired->handoff_subsurface)
        {
            i++;
            continue;
        }

        wl_subsurface_destroy(retired->handoff_subsurface);
        retired->handoff_subsurface = NULL;
        changed = TRUE;
        if (!retired->host_surface)
            wayland_client_surface_remove_retired_wl_surface(client, i);
        else
            i++;
    }
    return changed;
}

static BOOL wayland_client_surface_has_retired_wl_surface(struct wayland_client_surface *client,
                                                          struct wl_surface *wl_surface)
{
    unsigned int i;

    for (i = 0; i < client->retired_wl_surface_count; i++)
        if (client->retired_wl_surfaces[i].wl_surface == wl_surface) return TRUE;

    return FALSE;
}

/* Registered surfaces are inspected while holding the win data lock. */
BOOL wayland_surface_has_external_commit_owner(const struct wayland_surface *surface)
{
    const struct wayland_client_surface *client = surface->direct_client;

    return client && client->direct_host_surface &&
           client->direct_wl_surface == surface->wl_surface;
}

void wayland_surface_mark_pending_commit(struct wayland_surface *surface)
{
    InterlockedExchange(&surface->pending_commit, TRUE);
}

void wayland_surface_commit(struct wayland_surface *surface)
{
    if (!surface->wl_surface) return;
    InterlockedExchange(&surface->pending_commit, FALSE);
    wl_surface_commit(surface->wl_surface);
}

void wayland_surface_commit_pending_state(struct wayland_surface *surface)
{
    if (!surface->wl_surface || !ReadAcquire(&surface->pending_commit)) return;
    if (wayland_surface_has_external_commit_owner(surface))
    {
        struct client_surface *client = &surface->direct_client->client;
        BOOL wait;

        if (!ReadAcquire(&surface->direct_client->direct_toplevel_invalidated)) return;

        /* Invalidation rejects new presents, but an already registered host
         * call may still be between setting sync points and attaching its
         * buffer. Keep our pending state until that call has committed. */
        pthread_mutex_lock(&client->presentation_mutex);
        wait = client->presentation_wait_count != 0;
        if (wait) client->presentation_update_pending = TRUE;
        pthread_mutex_unlock(&client->presentation_mutex);
        if (wait) return;
    }

    /* Once drained, the invalidated WSI's last buffer can latch the parent
     * state needed by a replacement subsurface. */
    if (!InterlockedExchange(&surface->pending_commit, FALSE)) return;
    wl_surface_commit(surface->wl_surface);
}

/* Transfer a borrowed root wl_surface to its client before changing the root
 * role or destroying its wrapper. The client releases it with the host WSI
 * surface that still references it. */
static void wayland_surface_orphan_direct_client(struct wayland_surface *surface)
{
    struct wayland_client_surface *client = surface->direct_client;

    if (!client) return;

    client_surface_invalidate_presentation_once(&client->client,
                                                &client->direct_toplevel_invalidated);
    client_surface_drain_present_waits(&client->client);

    if (ReadAcquire(&client->direct_toplevel))
        client->owns_wl_surface = TRUE;
    else if (!wayland_client_surface_has_retired_wl_surface(client, surface->wl_surface))
    {
        client->direct_wl_surface = surface->wl_surface;
        client->owns_direct_wl_surface = TRUE;
    }

    surface->direct_client = NULL;
}

void wayland_surface_invalidate_direct_toplevel(struct wayland_surface *surface,
                                                const char *reason)
{
    struct wayland_client_surface *client = surface->direct_client;

    if (!client || !client->direct_host_surface || !ReadAcquire(&client->direct_toplevel)) return;
    if (client_surface_invalidate_presentation_once(&client->client,
                                                     &client->direct_toplevel_invalidated))
    {
        TRACE("invalidating direct toplevel %s: %s\n",
              debugstr_client_surface(&client->client), reason);
    }
}

static void wayland_surface_clear_direct_client(struct wayland_surface *surface,
                                                struct wayland_win_data *data,
                                                struct wayland_client_surface *client)
{
    if (!surface || surface->direct_client != client) return;

    surface->direct_client = NULL;
    if (data->client_surface && data->client_surface != client)
        wayland_client_surface_attach(data->client_surface, data->hwnd);
    else
    {
        wayland_surface_restore_gdi_shm_contents(surface, data->window_contents);
        if (data->client_surface == client)
            wayland_client_surface_attach(client, data->hwnd);
    }
}

void wayland_client_surface_release_vulkan_surface(struct client_surface *client_surface,
                                                   UINT64 host_surface)
{
    struct wayland_client_surface *client = impl_from_client_surface(client_surface);
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    struct wl_surface *direct_wl_surface;

    /* Serializes client ownership with direct-surface eviction and teardown. */
    wayland_win_data_lock();
    data = wayland_win_data_get_nolock(client_surface->hwnd);
    for (unsigned int i = 0; i < client->retired_wl_surface_count;)
    {
        struct wl_surface *retired_wl_surface;

        if (client->retired_wl_surfaces[i].host_surface != host_surface)
        {
            i++;
            continue;
        }

        retired_wl_surface = client->retired_wl_surfaces[i].wl_surface;
        if (client->direct_wl_surface == retired_wl_surface)
        {
            client->direct_wl_surface = NULL;
            client->owns_direct_wl_surface = FALSE;
        }
        if (client->retired_wl_surfaces[i].handoff_subsurface)
        {
            client->retired_wl_surfaces[i].host_surface = 0;
            i++;
        }
        else
            wayland_client_surface_remove_retired_wl_surface(client, i);
    }

    if (client->direct_host_surface == host_surface)
    {
        direct_wl_surface = client->direct_wl_surface;
        client->direct_host_surface = 0;
        if (client->owns_direct_wl_surface)
        {
            if (direct_wl_surface) wl_surface_destroy(direct_wl_surface);
            client->owns_direct_wl_surface = FALSE;
        }
        if (data)
        {
            BOOL selected = data->client_surface == client;

            /* Keep a selected direct toplevel available for VkSurface reuse.
             * Demoted and superseded clients relinquish the root here. */
            surface = data->wayland_surface;
            if (!ReadAcquire(&client->direct_toplevel) || !selected)
                wayland_surface_clear_direct_client(surface, data, client);
        }
        client->direct_wl_surface = NULL;
    }

    wayland_win_data_unlock();
}

/* An external WSI producer owns buffer commits on a borrowed toplevel
 * wl_surface. Before changing that surface's role, invalidate its swapchains
 * and give the client ownership of the old proxy. It will be released after
 * those swapchains are destroyed. */
static BOOL wayland_surface_evict_direct_client(struct wayland_surface *surface)
{
    struct wayland_client_surface *client = surface->direct_client;
    struct wp_viewport *viewport;
    struct wl_surface *fresh;

    if (!client) return TRUE;

    if (!(fresh = wl_compositor_create_surface(process_wayland.wl_compositor)))
    {
        ERR("Failed to create replacement wl_surface for hwnd=%p\n", surface->hwnd);
        return FALSE;
    }
    wl_surface_add_listener(fresh, &wl_surface_listener, surface->hwnd);
    if (!(viewport = wp_viewporter_get_viewport(process_wayland.wp_viewporter, fresh)))
    {
        ERR("Failed to create replacement wp_viewport for hwnd=%p\n", surface->hwnd);
        wl_surface_destroy(fresh);
        return FALSE;
    }

    TRACE("surface=%p hwnd=%p handing borrowed wl_surface=%p to %s\n",
          surface, surface->hwnd, surface->wl_surface, debugstr_client_surface(&client->client));

    wayland_client_surface_finish_direct_handoff(client);
    wayland_surface_orphan_direct_client(surface);

    /* Per-surface objects targeting the borrowed wl_surface. */
    if (surface->wp_alpha_modifier_surface_v1)
    {
        wp_alpha_modifier_surface_v1_destroy(surface->wp_alpha_modifier_surface_v1);
        surface->wp_alpha_modifier_surface_v1 = NULL;
    }
    if (surface->zwp_keyboard_shortcuts_inhibitor_v1)
    {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(surface->zwp_keyboard_shortcuts_inhibitor_v1);
        surface->zwp_keyboard_shortcuts_inhibitor_v1 = NULL;
    }
    if (surface->wp_viewport) wp_viewport_destroy(surface->wp_viewport);
    surface->configured_wp_viewport = NULL;
    surface->viewport_dest_width = surface->viewport_dest_height = 0;

    wayland_surface_clear_outputs(surface);
    surface->wl_surface = fresh;
    surface->serial = InterlockedIncrement(&wayland_surface_serial_counter);
    surface->wp_viewport = viewport;
    if (process_wayland.wp_alpha_modifier_v1)
        surface->wp_alpha_modifier_surface_v1 =
            wp_alpha_modifier_v1_get_surface(process_wayland.wp_alpha_modifier_v1, surface->wl_surface);
    /* Cached state reflecting the old wl_surface; reapplied on the fresh one
     * by the regular sync/attach paths. */
    surface->alpha_multiplier = UINT32_MAX;
    surface->content_width = surface->content_height = 0;
    return TRUE;
}

void wayland_surface_clear_carrier(struct wayland_surface *surface)
{
    /* wl_surface state survives buffer replacement. */
    if (surface->carrier_attached && surface->carrier_opaque)
        wl_surface_set_opaque_region(surface->wl_surface, NULL);

    surface->carrier_attached = FALSE;
    surface->carrier_opaque = FALSE;
    surface->carrier_single_pixel = FALSE;
    surface->carrier_width = surface->carrier_height = 0;
    SetRectEmpty(&surface->carrier_opening);
}

static BOOL wayland_surface_clear_single_role(struct wayland_surface *surface)
{
    struct wl_surface *parent = surface->wl_surface;

    TRACE("surface=%p\n", surface);

    if (!wayland_surface_evict_direct_client(surface)) return FALSE;

    if (surface->role != WAYLAND_SURFACE_ROLE_NONE)
        wayland_surface_invalidate_attached_clients(surface->hwnd, parent);

    /* Keep input state across role churn; it follows wl_surface enter/leave. */
    wayland_surface_clear_dmabufs(surface);
    wayland_surface_clear_carrier(surface);

    /* some objects are shared between several roles */

    if (surface->wp_fractional_scale_v1)
    {
        wp_fractional_scale_v1_destroy(surface->wp_fractional_scale_v1);
        surface->wp_fractional_scale_v1 = NULL;
    }

    switch (surface->role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
        break;

    case WAYLAND_SURFACE_ROLE_POPUP:

        if (surface->xdg_popup)
        {
            list_remove(&surface->popup_entry);
            surface->popup_parent = NULL;
            xdg_popup_destroy(surface->xdg_popup);
            surface->xdg_popup = NULL;
        }

        if (surface->xdg_surface)
        {
            xdg_surface_destroy(surface->xdg_surface);
            surface->xdg_surface = NULL;
        }

        surface->xdg_popup_grabbed = FALSE;
        break;

    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        if (surface->xdg_toplevel_icon)
        {
            xdg_toplevel_icon_manager_v1_set_icon(
                process_wayland.xdg_toplevel_icon_manager_v1,
                surface->xdg_toplevel, NULL);
            xdg_toplevel_icon_v1_destroy(surface->xdg_toplevel_icon);
            surface->xdg_toplevel_icon = NULL;
        }

        if (surface->zwp_keyboard_shortcuts_inhibitor_v1)
        {
            zwp_keyboard_shortcuts_inhibitor_v1_destroy(
                surface->zwp_keyboard_shortcuts_inhibitor_v1);
            surface->zwp_keyboard_shortcuts_inhibitor_v1 = NULL;
        }

        if (surface->zxdg_toplevel_decoration_v1)
        {
            zxdg_toplevel_decoration_v1_destroy(surface->zxdg_toplevel_decoration_v1);
            surface->zxdg_toplevel_decoration_v1 = NULL;
        }

        if (surface->xdg_toplevel)
        {
            wayland_surface_inhibit_idle(surface, FALSE);
            xdg_toplevel_destroy(surface->xdg_toplevel);
            surface->xdg_toplevel = NULL;
        }

        if (surface->xdg_surface)
        {
            xdg_surface_destroy(surface->xdg_surface);
            surface->xdg_surface = NULL;
        }

        surface->requested_output = NULL;
        surface->fullscreen_requested = FALSE;
        wayland_surface_reset_presentation_output(surface);
        break;

    case WAYLAND_SURFACE_ROLE_LAYER:
        if (surface->layer_kind == WAYLAND_LAYER_MENU) wayland_clear_layer_menu_hwnd(surface->hwnd);
        if (surface->zwlr_layer_surface_v1)
        {
            zwlr_layer_surface_v1_destroy(surface->zwlr_layer_surface_v1);
            surface->zwlr_layer_surface_v1 = NULL;
        }

        if (surface->layer_output) wayland_output_release(surface->layer_output);
        surface->layer_output = NULL;
        surface->layer_kind = WAYLAND_LAYER_NONE;
        break;

    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        if (surface->wl_subsurface)
        {
            wl_subsurface_destroy(surface->wl_subsurface);
            surface->wl_subsurface = NULL;
        }

        surface->toplevel_hwnd = 0;
        surface->parent_serial = 0;
        break;
    }

    memset(&surface->pending, 0, sizeof(surface->pending));
    memset(&surface->queued, 0, sizeof(surface->queued));
    memset(&surface->processing, 0, sizeof(surface->processing));
    memset(&surface->current, 0, sizeof(surface->current));
    memset(&surface->comitted, 0, sizeof(surface->comitted));
    surface->comitted.scale = 0.0;
    memset(&surface->toplevel_size_limits, 0, sizeof(surface->toplevel_size_limits));

    /* Ensure no buffer is attached, otherwise future role assignments may fail. */
    if (surface->wl_surface)
    {
        wayland_surface_unset_viewport(surface);
        wl_surface_attach(surface->wl_surface, NULL, 0, 0);
        wayland_surface_commit(surface);
    }

    surface->ensured_contents = WAYLAND_SURFACE_NOT_ENSURED;
    SetRect(&surface->geometry, 0, 0, 0, 0);
    surface->geometry_applied = FALSE;

    wl_display_flush(process_wayland.wl_display);
    return TRUE;
}

/**********************************************************************
 *          wayland_surface_clear_role
 *
 * Queue refreshes on the way down and release roles on the way back up.
 * The caller holds win_data_mutex until the parent links are detached.
 * The wl_surface can later take the same role again.
 */
BOOL wayland_surface_clear_role(struct wayland_surface *surface)
{
    struct wayland_surface *current = surface, *parent;
    struct list *entry;

    for (;;)
    {
        while ((entry = list_head(&current->popup_children)))
        {
            current = LIST_ENTRY(entry, struct wayland_surface, popup_entry);
            request_window_state_update(current->hwnd);
        }
        if (current == surface) return wayland_surface_clear_single_role(surface);

        /* Clearing a popup unlinks it. Its HWND may outlive the parent role. */
        parent = current->popup_parent;
        if (!wayland_surface_clear_single_role(current)) return FALSE;
        current = parent;
    }
}

BOOL wayland_surface_unmap(struct wayland_surface *surface)
{
    wayland_surface_clear_input_state(surface);
    return wayland_surface_clear_role(surface);
}

/**********************************************************************
 *          wayland_surface_attach_shm
 *
 * Attaches a SHM buffer to a wayland surface.
 *
 * The buffer is marked as unavailable until committed and subsequently
 * released by the compositor.
 */
static void wayland_surface_damage_shm_buffer(struct wl_surface *wl_surface, HRGN damage_region)
{
    RGNDATA *surface_damage;

    /* Add surface damage, i.e., which parts of the surface have changed since
     * the last surface commit. Note that this is different from the buffer
     * damage region. */
    surface_damage = get_region_data(damage_region);
    if (surface_damage)
    {
        RECT *rgn_rect = (RECT *)surface_damage->Buffer;
        RECT *rgn_rect_end = rgn_rect + surface_damage->rdh.nCount;

        for (;rgn_rect < rgn_rect_end; rgn_rect++)
        {
            wl_surface_damage_buffer(wl_surface,
                                     rgn_rect->left, rgn_rect->top,
                                     rgn_rect->right - rgn_rect->left,
                                     rgn_rect->bottom - rgn_rect->top);
        }
        free(surface_damage);
    }
}

static void wayland_surface_attach_shm_buffer(struct wayland_surface *surface,
                                              struct wayland_shm_buffer *shm_buffer,
                                              HRGN surface_damage_region,
                                              const RECT *source_rect)
{
    RECT source = {0, 0, shm_buffer->width, shm_buffer->height};
    int source_width, source_height;

    TRACE("surface=%p shm_buffer=%p (%dx%d)\n",
          surface, shm_buffer, shm_buffer->width, shm_buffer->height);

    shm_buffer->busy = TRUE;
    wayland_shm_buffer_ref(shm_buffer);

    wl_surface_attach(surface->wl_surface, shm_buffer->wl_buffer, 0, 0);
    wayland_surface_damage_shm_buffer(surface->wl_surface, surface_damage_region);

    if (source_rect) source = *source_rect;
    /* A viewport source must be non-empty and contained in the buffer. */
    source.left = max(0, min(source.left, shm_buffer->width - 1));
    source.top = max(0, min(source.top, shm_buffer->height - 1));
    source.right = max(source.left + 1, min(source.right, shm_buffer->width));
    source.bottom = max(source.top + 1, min(source.bottom, shm_buffer->height));
    source_width = source.right - source.left;
    source_height = source.bottom - source.top;

    wp_viewport_set_source(surface->wp_viewport,
                           wl_fixed_from_int(source.left),
                           wl_fixed_from_int(source.top),
                           wl_fixed_from_int(source_width),
                           wl_fixed_from_int(source_height));
    wayland_surface_mark_pending_commit(surface);

    surface->content_width = source_width;
    surface->content_height = source_height;
}

static void wayland_viewport_unset(struct wp_viewport *viewport)
{
    if (!viewport) return;

    wp_viewport_set_source(viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
                           wl_fixed_from_int(-1), wl_fixed_from_int(-1));
    wp_viewport_set_destination(viewport, -1, -1);
}

static void wayland_surface_unset_viewport(struct wayland_surface *surface)
{
    wayland_viewport_unset(surface->wp_viewport);
    wayland_surface_mark_pending_commit(surface);
    surface->configured_wp_viewport = NULL;
    surface->viewport_dest_width = surface->viewport_dest_height = 0;
    surface->content_width = surface->content_height = 0;
}

/* External WSI needs the full buffer source, but keeps Wine's logical
 * destination for fractional-scale mapping. */
static void wayland_surface_unset_viewport_source(struct wayland_surface *surface)
{
    if (!surface->wp_viewport) return;

    wp_viewport_set_source(surface->wp_viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1),
                           wl_fixed_from_int(-1), wl_fixed_from_int(-1));
    wayland_surface_mark_pending_commit(surface);
}

void wayland_surface_commit_shm(struct wayland_surface *surface,
                                struct wayland_shm_buffer *shm_buffer,
                                HRGN surface_damage_region)
{
    wayland_surface_clear_carrier(surface);
    wayland_surface_attach_shm_buffer(surface, shm_buffer, surface_damage_region,
                                      &surface->window.shm_source);
    wayland_surface_commit(surface);

    /* xdg-shell clamps geometry to the surface tree at commit time. Only
     * reuse a rectangle known to fit the buffer we just committed. */
    surface->geometry_applied = wayland_surface_is_toplevel(surface) &&
                                !surface->geometry.left && !surface->geometry.top &&
                                surface->geometry.right == surface->viewport_dest_width &&
                                surface->geometry.bottom == surface->viewport_dest_height;
}

static void wayland_shm_buffer_clone_release(void *data, struct wl_buffer *buffer)
{
    struct wayland_shm_buffer *shm_buffer = data;

    TRACE("shm_buffer=%p\n", shm_buffer);
    shm_buffer->busy = FALSE;
    wayland_shm_buffer_unref(shm_buffer);
}

static const struct wl_buffer_listener wayland_shm_buffer_clone_listener =
{
    wayland_shm_buffer_clone_release
};

static struct wayland_shm_buffer *wayland_shm_buffer_clone(struct wayland_shm_buffer *source)
{
    struct wayland_shm_buffer *clone;

    if (!(clone = wayland_shm_buffer_create(source->width, source->height, source->format))) return NULL;
    memcpy(clone->map_data, source->map_data, source->map_size);
    clone->content_over_producer = source->content_over_producer;
    if (source->client_paint_region)
    {
        if (!(clone->client_paint_region = NtGdiCreateRectRgn(0, 0, 0, 0)) ||
            NtGdiCombineRgn(clone->client_paint_region, source->client_paint_region, 0, RGN_COPY) == ERROR)
        {
            wayland_shm_buffer_unref(clone);
            return NULL;
        }
    }
    NtGdiSetRectRgn(clone->damage_region, 0, 0, clone->width, clone->height);
    wl_buffer_add_listener(clone->wl_buffer, &wayland_shm_buffer_clone_listener, clone);
    return clone;
}

struct wayland_shm_buffer *wayland_shm_buffer_without_client_paint(struct wayland_shm_buffer *source)
{
    struct wayland_shm_buffer *buffer;

    /* Never alter an in-flight wl_buffer. Only a GDI-to-client handoff
     * needs this copy. Child-window overlays retain their own lifetime. */
    if (!(buffer = wayland_shm_buffer_clone(source))) return NULL;
    if (!wayland_shm_buffer_clear_region(buffer, buffer->client_paint_region))
    {
        wayland_shm_buffer_unref(buffer);
        return NULL;
    }
    NtGdiDeleteObjectApp(buffer->client_paint_region);
    buffer->client_paint_region = 0;
    return buffer;
}


/**********************************************************************
 *          wayland_surface_config_is_compatible
 *
 * Checks whether a wayland_surface_config object is compatible with the
 * the provided arguments.
 */
BOOL wayland_surface_config_is_compatible(struct wayland_surface_config *conf, RECT rect,
                                          enum wayland_surface_config_state state,
                                          BOOL preserve_fullscreen_size)
{
    static enum wayland_surface_config_state mask =
        WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
    int conf_width = conf->rect.right - conf->rect.left;
    int conf_height = conf->rect.bottom - conf->rect.top;

    /* Explicit presentation modes retain their application-owned extent.
     * Ordinary fullscreen windows must first accept the compositor extent. */
    if (conf->state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)
        return preserve_fullscreen_size ||
               ((!conf_width || rect.right - rect.left == conf_width) &&
                (!conf_height || rect.bottom - rect.top == conf_height));

    /* We require the same state. */
    if ((state & mask) != (conf->state & mask)) return FALSE;

    /* The maximized state requires the configured size. During surface
     * reconfiguration we can use surface geometry to provide smaller areas
     * from larger sizes, so only smaller sizes are incompatible. */
    if ((conf->state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
        (rect.right - rect.left < conf->rect.right - conf->rect.left ||
         rect.bottom - rect.top < conf->rect.bottom - conf->rect.top))
    {
        return FALSE;
    }

    return TRUE;
}

/**********************************************************************
 *          wayland_surface_get_rect_in_monitor
 *
 * Gets the largest rectangle within a surface's window (in window coordinates)
 * that is visible in a monitor.
 */
static void wayland_surface_get_rect_in_monitor(struct wayland_surface *surface,
                                                RECT *rect)
{
    struct wayland_output *output;
    RECT monitor_rect;

    if (!(output = wayland_output_for_rect(&surface->window.rect, &monitor_rect, NULL)))
    {
        SetRectEmpty(rect);
        return;
    }
    wayland_output_release(output);

    intersect_rect(rect, &monitor_rect, &surface->window.rect);
    OffsetRect(rect, -surface->window.rect.left, -surface->window.rect.top);
}

void wayland_surface_update_toplevel_parent(struct wayland_surface *surface)
{
    struct wayland_win_data *owner_data = NULL;
    struct wayland_surface *owner_surface = NULL;

    if (!wayland_surface_is_toplevel(surface)) return;
    if (!surface->owner_hwnd && !surface->parent_set) return;

    TRACE("hwnd=%p owner=%p\n", surface->hwnd, surface->owner_hwnd);

    if (surface->owner_hwnd && (owner_data = wayland_win_data_get(surface->owner_hwnd)))
    {
        if (owner_data->wayland_surface && wayland_surface_is_toplevel(owner_data->wayland_surface))
            owner_surface = owner_data->wayland_surface;
    }

    /* A mapped owner may have acquired a new role since the last update. */
    if (owner_surface || surface->parent_set)
    {
        xdg_toplevel_set_parent(surface->xdg_toplevel, owner_surface ? owner_surface->xdg_toplevel : NULL);
        surface->parent_set = !!owner_surface;
    }
    if (owner_data) wayland_win_data_release(owner_data);
}

static BOOL wayland_surface_config_is_managed(const struct wayland_surface_config *config)
{
    return config->state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                            WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN |
                            WAYLAND_SURFACE_CONFIG_STATE_TILED);
}

/* Tiled does not imply a compositor-owned size. */
static BOOL wayland_surface_config_dictates_size(const struct wayland_surface_config *config)
{
    return config->state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                            WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN);
}

BOOL wayland_surface_get_max_track_size(struct wayland_surface *surface, SIZE *size)
{
    const struct wayland_surface_config *config = &surface->current;
    int width, height;

    if (!surface->window.resizeable || !wayland_surface_is_toplevel(surface) ||
        !surface->xdg_toplevel)
        return FALSE;
    if (!config->serial || wayland_surface_config_is_managed(config) ||
        !wayland_surface_config_has_bounds(config))
        return FALSE;

    wayland_surface_coords_to_window(surface, config->bounds_width,
                                     config->bounds_height, &width, &height);
    if (width <= 0 || height <= 0) return FALSE;

    size->cx = width;
    size->cy = height;
    return TRUE;
}

static void wayland_surface_apply_toplevel_size_limits(struct wayland_surface *surface,
                                                       int width, int height)
{
    struct wayland_toplevel_size_limits limits = {0};

    if (!wayland_surface_is_toplevel(surface)) return;

    if (surface->window.resizeable)
    {
        if (!wayland_surface_config_is_managed(&surface->current) &&
            wayland_surface_config_has_bounds(&surface->current))
        {
            limits.max_width = surface->current.bounds_width;
            limits.max_height = surface->current.bounds_height;
        }
    }
    else if (!wayland_surface_config_dictates_size(&surface->current))
    {
        limits.min_width = limits.max_width = width;
        limits.min_height = limits.max_height = height;
    }

    if (surface->toplevel_size_limits.valid &&
        surface->toplevel_size_limits.min_width == limits.min_width &&
        surface->toplevel_size_limits.min_height == limits.min_height &&
        surface->toplevel_size_limits.max_width == limits.max_width &&
        surface->toplevel_size_limits.max_height == limits.max_height)
        return;

    xdg_toplevel_set_min_size(surface->xdg_toplevel, limits.min_width,
                              limits.min_height);
    xdg_toplevel_set_max_size(surface->xdg_toplevel, limits.max_width,
                              limits.max_height);
    wayland_surface_mark_pending_commit(surface);

    limits.valid = TRUE;
    surface->toplevel_size_limits = limits;
}

/**********************************************************************
 *          wayland_surface_get_surface_size
 *
 * Computes the surface-local size for a window-space rect.
 */
void wayland_surface_get_surface_size(struct wayland_surface *surface, RECT rect,
                                      int *width, int *height)
{
    const struct wayland_surface_config *config = &surface->current;
    int win_width = rect.right - rect.left, win_height = rect.bottom - rect.top;

    /* Avoid position-dependent per-edge rounding. */
    *width = round(win_width / surface->window.scale);
    *height = round(win_height / surface->window.scale);

    /* Raw configure sizes are scale-specific. */
    if (!config->serial || config->scale != surface->window.scale) return;

    if (config->surface_width > 0 && win_width == config->rect.right - config->rect.left)
        *width = config->surface_width;
    if (config->surface_height > 0 && win_height == config->rect.bottom - config->rect.top)
        *height = config->surface_height;
}

static void set_subsurface_position(struct wayland_surface *surface, POINT pos)
{
    if (pos.x == surface->subsurface_position.x && pos.y == surface->subsurface_position.y) return;
    wl_subsurface_set_position(surface->wl_subsurface, pos.x, pos.y);
    surface->subsurface_position = pos;
}

/**********************************************************************
 *          wayland_surface_reconfigure_geometry
 *
 * Sets the xdg_surface geometry
 */
static void wayland_surface_reconfigure_geometry(struct wayland_surface *surface, RECT rect)
{
    const RECT *current = &surface->current.rect;
    POINT origin = {0};
    int width, height;

    if (!IsRectEmpty(&surface->window.backdrop_rect))
    {
        struct wayland_win_data *host = wayland_win_data_get_nolock(surface->hwnd);
        struct wayland_win_data *backdrop = wayland_win_data_get_mapped_backdrop(host);

        /* The geometry and subsurface position both latch on the root commit. */
        if (backdrop)
        {
            origin.x = rect.left - surface->window.rect.left;
            origin.y = rect.top - surface->window.rect.top;
            origin = map_point_to_surface(surface, origin);
            set_subsurface_position(backdrop->wayland_surface, origin);
        }
        else rect = surface->window.rect;
    }
    /* If the window size is bigger than the current state accepts, use the
     * largest visible (from Windows' perspective) subregion of the window. */
    if ((surface->current.state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                                   WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)) &&
        (rect.right - rect.left > current->right - current->left ||
         rect.bottom - rect.top > current->bottom - current->top))
    {
        if (IsRectEmpty(&surface->window.backdrop_rect))
            wayland_surface_get_rect_in_monitor(surface, &rect);

        /* If the window rect in the monitor is smaller than required,
         * fall back to an appropriately sized rect at the top-left. */
        if ((surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
            (rect.right - rect.left < current->right - current->left ||
             rect.bottom - rect.top < current->bottom - current->top))
        {
            SetRect(&rect, 0, 0, current->right - current->left, current->bottom - current->top);
        }
        else
        {
            rect.right = min(rect.right, rect.left + current->right - current->left);
            rect.bottom = min(rect.bottom, rect.top + current->bottom - current->top);
        }
        TRACE("Window is too large for Wayland state, using subregion\n");
    }

    wayland_surface_get_surface_size(surface, rect, &width, &height);
    SetRect(&rect, origin.x, origin.y, origin.x + width, origin.y + height);

    TRACE("hwnd=%p geometry=%s\n", surface->hwnd, wine_dbgstr_rect(&rect));

    if (width > 0 && height > 0)
    {
        if (!surface->geometry_applied || surface->direct_client || !EqualRect(&rect, &surface->geometry))
        {
            xdg_surface_set_window_geometry(surface->xdg_surface, origin.x, origin.y, width, height);
            wayland_surface_mark_pending_commit(surface);
            surface->geometry = rect;
            surface->geometry_applied = FALSE;
        }
        /* min/max size are toplevel-only. xdg_popup aliases xdg_toplevel in the union. */
        if (!wayland_surface_is_toplevel(surface)) return;

        wayland_surface_apply_toplevel_size_limits(surface, width, height);
        wayland_surface_update_toplevel_parent(surface);
    }
}

/**********************************************************************
 *          wayland_surface_reconfigure_size
 *
 * Sets the surface size with viewporter
 */
static void wayland_surface_reconfigure_size(struct wayland_surface *surface,
                                             int width, int height)
{
    struct wayland_win_data *data;
    int dest_width = width, dest_height = height;

    if (!surface->wp_viewport) return;

    if (width <= 0 || height <= 0)
        dest_width = dest_height = -1;

    if (surface->configured_wp_viewport == surface->wp_viewport &&
        surface->viewport_dest_width == dest_width &&
        surface->viewport_dest_height == dest_height)
        return;

    TRACE("hwnd=%p size=%dx%d\n", surface->hwnd, dest_width, dest_height);

    if (dest_width > 0 && dest_height > 0)
        wp_viewport_set_destination(surface->wp_viewport, dest_width, dest_height);
    else
        wp_viewport_set_destination(surface->wp_viewport, -1, -1);
    if (!wayland_surface_has_external_commit_owner(surface))
        wayland_surface_mark_pending_commit(surface);

    surface->configured_wp_viewport = surface->wp_viewport;
    surface->viewport_dest_width = dest_width;
    surface->viewport_dest_height = dest_height;

    if (surface->child_region && (data = wayland_win_data_get_nolock(surface->hwnd)) &&
        data->virtual_desktop)
        wayland_surface_sync_shape_input_region(surface, surface->child_region, data->exstyle);
}

/**********************************************************************
 *          wayland_surface_reconfigure_client
 *
 * Reconfigures the subsurface covering the client area.
 */
BOOL wayland_surface_client_fills_window(struct wayland_surface *surface)
{
    /* The visible rect excludes compositor-drawn decorations. */
    return EqualRect(&surface->window.window_rect, &surface->window.client_rect);
}

static BOOL wayland_surface_client_covers_presentation(struct wayland_surface *surface)
{
    /* Keep letterbox and pillarbox areas on the parent carrier. */
    return EqualRect(&surface->window.rect, &surface->window.client_rect);
}

BOOL wayland_client_surface_scales_presentation(struct wayland_surface *surface,
                                                struct wayland_client_surface *client,
                                                BOOL content_over_producer)
{
    if (!surface || !client || ReadAcquire(&client->direct_toplevel)) return FALSE;
    if (client->client.hwnd != surface->hwnd || surface->window.minimized) return FALSE;
    if (content_over_producer) return FALSE;
    if (surface->shaped || ReadAcquire(&client->has_alpha)) return FALSE;
    return wayland_surface_is_toplevel(surface) &&
           wayland_surface_client_fills_window(surface) &&
           !wayland_surface_client_covers_presentation(surface);
}

static BOOL wayland_client_surface_should_stack_above_parent(struct wayland_surface *surface,
                                                             struct wayland_client_surface *client,
                                                             HWND hwnd, HWND toplevel,
                                                             BOOL content_over_producer,
                                                             DWORD exstyle)
{
    struct wayland_client_surface *other;

    /* A pending present can keep a child of the previous wl_surface in the
     * list. Only current children belong between this renderer and GDI. */
    if (hwnd != toplevel || content_over_producer) return FALSE;
    LIST_FOR_EACH_ENTRY(other, &surface->client_surfaces, struct wayland_client_surface, parent_entry)
        if (other->toplevel_wl_surface == surface->wl_surface && other->client.hwnd != hwnd)
            return FALSE;

    if (ReadAcquire(&client->has_presented) &&
        wayland_client_surface_scales_presentation(surface, client,
                                                   content_over_producer))
        return TRUE;

    /* A single opaque client surface covering the whole toplevel can sit above
     * an opaque parent carrier without using transparent punch-through. */
    if (ReadAcquire(&client->has_alpha)) return FALSE;
    if (exstyle & WS_EX_LAYERED) return FALSE;
    if (!wayland_surface_is_toplevel(surface) || surface->window.minimized) return FALSE;
    if (!wayland_surface_client_fills_window(surface)) return FALSE;
    if (surface->shaped) return FALSE;
    if (wayland_surface_dmabuf_stack_bottom(surface)) return FALSE;
    return TRUE;
}

static void wayland_client_surface_stack(struct wayland_surface *surface,
                                         struct wayland_client_surface *client,
                                         BOOL stack_above_parent)
{
    if (surface->direct_client == client || stack_above_parent)
        wl_subsurface_place_above(client->wl_subsurface, surface->wl_surface);
    else
    {
        struct wayland_client_surface *above;
        struct wl_surface *anchor = wayland_surface_client_stack_anchor(surface);
        struct list *entry = &client->parent_entry;

        while ((entry = list_prev(&surface->client_surfaces, entry)))
        {
            above = LIST_ENTRY(entry, struct wayland_client_surface, parent_entry);
            if (above->toplevel_wl_surface != surface->wl_surface || above->stack_above_parent) continue;
            anchor = above->wl_surface;
            break;
        }
        wl_subsurface_place_below(client->wl_subsurface, anchor);
    }
    wayland_surface_mark_pending_commit(surface);
}

/* Read the whole tree in stacking order. Separate subtree size queries
 * could describe a different tree if another thread moved a window. */
static void wayland_surface_order_clients(struct wayland_surface *surface)
{
    struct wayland_client_surface *client, *next;
    struct list ordered = LIST_INIT(ordered);
    user_handle_t buffer[128], *windows = buffer;
    unsigned int count = ARRAY_SIZE(buffer), i;
    NTSTATUS status;

    for (;;)
    {
        SERVER_START_REQ(get_window_list)
        {
            req->handle = wine_server_user_handle(surface->hwnd);
            req->children = TRUE;
            req->descendants_first = TRUE;
            wine_server_set_reply(req, windows, count * sizeof(*windows));
            status = wine_server_call(req);
            count = reply->count;
        }
        SERVER_END_REQ;
        if (!status) break;
        if (windows != buffer) free(windows);
        if (status != STATUS_BUFFER_TOO_SMALL) return;
        if (!(windows = malloc(count * sizeof(*windows)))) return;
    }

    /* Preserve replacement order for the same HWND. The toplevel's own
     * renderer stays after all its children. */
    for (i = 0; i < count; i++)
    {
        LIST_FOR_EACH_ENTRY_SAFE(client, next, &surface->client_surfaces, struct wayland_client_surface, parent_entry)
        {
            if (client->client.hwnd != wine_server_ptr_handle(windows[i])) continue;
            list_remove(&client->parent_entry);
            list_add_tail(&ordered, &client->parent_entry);
        }
    }
    list_move_head(&surface->client_surfaces, &ordered);
    if (windows != buffer) free(windows);
}

/* A Win32 Z-order change moves the whole subtree, even if the window
 * being moved has no client surface of its own. */
void wayland_surface_restack_clients(struct wayland_surface *surface)
{
    struct wayland_client_surface *client;

    if (list_head(&surface->client_surfaces) == list_tail(&surface->client_surfaces)) return;
    wayland_surface_order_clients(surface);
    LIST_FOR_EACH_ENTRY(client, &surface->client_surfaces, struct wayland_client_surface, parent_entry)
        if (client->toplevel_wl_surface == surface->wl_surface && !client->stack_above_parent)
            wayland_client_surface_stack(surface, client, FALSE);
    wayland_surface_commit_pending_state(surface);
    wl_display_flush(process_wayland.wl_display);
}

/* Child rectangles stay in Win32 client space even when the virtual desktop's
 * fullscreen parent is stretched to an output. Map their edges together so
 * adjacent children retain a shared edge after scaling. */
RECT wayland_surface_map_child_rect(struct wayland_surface *surface, RECT rect)
{
    const struct wayland_window_config *window = &surface->window;
    double scale_x, scale_y;

    if (!window->virtual_size.cx || !window->virtual_size.cy)
        return map_rect_to_surface(surface, rect);

    scale_x = (double)(window->client_rect.right - window->client_rect.left) /
              window->virtual_size.cx / window->scale;
    scale_y = (double)(window->client_rect.bottom - window->client_rect.top) /
              window->virtual_size.cy / window->scale;
    rect.left = round(rect.left * scale_x);
    rect.right = round(rect.right * scale_x);
    rect.top = round(rect.top * scale_y);
    rect.bottom = round(rect.bottom * scale_y);
    return rect;
}

static void wayland_surface_reconfigure_client(struct wayland_surface *surface,
                                               struct wayland_client_surface *client,
                                               const RECT *client_rect,
                                               BOOL stack_above_parent)
{
    struct wayland_window_config *window = &surface->window;
    BOOL effective_stack_above;
    BOOL rect_changed, stack_changed;
    RECT rect = *client_rect;

    /* The offset of the client area origin relatively to the window origin. */
    OffsetRect(&rect, window->client_rect.left - window->rect.left,
               window->client_rect.top - window->rect.top);
    if (client->client.hwnd == surface->hwnd)
        rect = map_rect_to_surface(surface, rect);
    else
        rect = wayland_surface_map_child_rect(surface, rect);

    TRACE("hwnd=%p rect=%s\n", surface->hwnd, wine_dbgstr_rect(&rect));

    effective_stack_above = surface->direct_client == client || stack_above_parent;
    rect_changed = !EqualRect(&client->rect, &rect);
    stack_changed = client->stack_above_parent != effective_stack_above;

    if (rect_changed || stack_changed)
    {
        client->stack_above_parent = effective_stack_above;

        if (client->wl_subsurface)
        {
            if (rect_changed)
            {
                wl_subsurface_set_position(client->wl_subsurface, rect.left, rect.top);
                wayland_surface_mark_pending_commit(surface);
            }
            /* A resize does not change the order of overlapping child windows. */
            if (stack_changed) wayland_client_surface_stack(surface, client, stack_above_parent);
        }

        if (rect_changed)
        {
            client->rect = rect;
            if (rect.left != rect.right && rect.top != rect.bottom)
                wp_viewport_set_destination(client->wp_viewport,
                                            rect.right - rect.left, rect.bottom - rect.top);
            else /* We can't have a 0x0 destination, use 1x1 instead. */
                wp_viewport_set_destination(client->wp_viewport, 1, 1);
        }
    }
}

void wayland_surface_classify_child_visibility(struct wayland_surface *surface,
        const RECT *dst, struct wayland_child_visibility_info *info)
{
    HRGN dst_region, visible_region;
    RGNDATA *data;

    info->visibility = WAYLAND_CHILD_VISIBILITY_AS_IS;
    info->rect = *dst;
    info->rect_count = 0;
    if (!surface->child_region) return;

    info->visibility = WAYLAND_CHILD_VISIBILITY_UNMASKABLE;

    if (!(dst_region = NtGdiCreateRectRgn(dst->left, dst->top, dst->right, dst->bottom)))
        return;
    if (!(visible_region = NtGdiCreateRectRgn(0, 0, 0, 0)))
    {
        NtGdiDeleteObjectApp(dst_region);
        return;
    }

    if (NtGdiCombineRgn(visible_region, dst_region, surface->child_region, RGN_AND) != ERROR)
    {
        if (NtGdiEqualRgn(visible_region, dst_region))
        {
            info->visibility = WAYLAND_CHILD_VISIBILITY_AS_IS;
        }
        else if ((data = get_region_data(visible_region)))
        {
            info->rect = data->rdh.rcBound;
            info->rect_count = data->rdh.nCount;
            if (data->rdh.nCount == 1)
            {
                info->rect = *(RECT *)data->Buffer;
                info->visibility = WAYLAND_CHILD_VISIBILITY_CROPPED;
            }
            free(data);
        }
    }

    NtGdiDeleteObjectApp(visible_region);
    NtGdiDeleteObjectApp(dst_region);
}

BOOL wayland_surface_client_is_unmaskable(struct wayland_surface *surface)
{
    struct wayland_child_visibility_info visibility;
    RECT dst;

    dst = surface->window.client_rect;
    OffsetRect(&dst, -surface->window.rect.left, -surface->window.rect.top);
    wayland_surface_classify_child_visibility(surface, &dst, &visibility);
    return visibility.visibility == WAYLAND_CHILD_VISIBILITY_UNMASKABLE;
}

void wayland_surface_update_child_visibility(const RECT *dst,
        const struct wayland_child_visibility_info *info, struct wayland_visual_constraint *cache)
{
    if (info->visibility == WAYLAND_CHILD_VISIBILITY_AS_IS)
    {
        cache->valid = FALSE;
        return;
    }

    if (cache->valid && cache->visibility == info->visibility &&
        EqualRect(&cache->dst, dst) && EqualRect(&cache->rect, &info->rect) &&
        cache->rect_count == info->rect_count)
        return;

    cache->valid = TRUE;
    cache->visibility = info->visibility;
    cache->dst = *dst;
    cache->rect = info->rect;
    cache->rect_count = info->rect_count;
}

static void carrier_buffer_release(void *data, struct wl_buffer *buffer)
{
    struct wayland_shm_buffer *shm_buffer = data;

    TRACE("shm_buffer=%p\n", shm_buffer);
    shm_buffer->busy = FALSE;
    wayland_shm_buffer_unref(shm_buffer);
}

static const struct wl_buffer_listener carrier_buffer_listener =
{
    carrier_buffer_release
};

static BOOL wayland_surface_has_black_carrier(const struct wayland_surface *surface)
{
    return surface->carrier_attached && (surface->carrier_opaque || !IsRectEmpty(&surface->carrier_opening));
}

static void wayland_surface_fill_carrier(struct wayland_shm_buffer *buffer, const RECT *opening)
{
    UINT32 *pixel = buffer->map_data;
    int x, y;

    if (IsRectEmpty(opening))
    {
        memset(buffer->map_data, 0, buffer->map_size);
        return;
    }

    /* A child puts the renderers below the parent. Leave their client area
     * transparent while keeping the surrounding bars opaque black. */
    for (y = 0; y < buffer->height; ++y)
        for (x = 0; x < buffer->width; ++x)
            *pixel++ = x < opening->left || x >= opening->right ||
                       y < opening->top || y >= opening->bottom ? 0xff000000 : 0;
}

static BOOL wayland_surface_attach_carrier(struct wayland_surface *surface, BOOL opaque,
                                           BOOL single_pixel, RECT opening)
{
    struct wayland_shm_buffer *shm_buffer;
    struct wl_region *region = NULL;
    enum wl_shm_format format;
    int width, height, buffer_width, buffer_height;

    if (wayland_surface_has_external_commit_owner(surface)) return FALSE;

    width = max(1, surface->window.rect.right - surface->window.rect.left);
    height = max(1, surface->window.rect.bottom - surface->window.rect.top);
    /* The viewport stretches a single black pixel over the parent. */
    buffer_width = single_pixel ? 1 : width;
    buffer_height = single_pixel ? 1 : height;

    if (surface->carrier_attached && surface->carrier_opaque == opaque &&
        surface->carrier_single_pixel == single_pixel &&
        EqualRect(&surface->carrier_opening, &opening) &&
        surface->carrier_width == width && surface->carrier_height == height)
        return TRUE;

    if (!wayland_surface_reconfigure(surface)) return FALSE;

    format = opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;
    if (!(shm_buffer = wayland_shm_buffer_create(buffer_width, buffer_height, format)))
        return FALSE;

    if (opaque && !(region = wl_compositor_create_region(process_wayland.wl_compositor)))
    {
        wayland_shm_buffer_unref(shm_buffer);
        return FALSE;
    }

    wayland_surface_fill_carrier(shm_buffer, &opening);
    wl_buffer_add_listener(shm_buffer->wl_buffer, &carrier_buffer_listener, shm_buffer);
    if (region)
    {
        wl_region_add(region, 0, 0, width, height);
        wl_surface_set_opaque_region(surface->wl_surface, region);
        wl_region_destroy(region);
    }
    else wl_surface_set_opaque_region(surface->wl_surface, NULL);
    wayland_surface_attach_shm_buffer(surface, shm_buffer, shm_buffer->damage_region, NULL);
    wayland_surface_commit(surface);
    wayland_shm_buffer_unref(shm_buffer);
    surface->carrier_attached = TRUE;
    surface->carrier_opaque = opaque;
    surface->carrier_single_pixel = single_pixel;
    surface->carrier_opening = opening;
    /* Cache the viewport destination, not the backing buffer size. */
    surface->carrier_width = width;
    surface->carrier_height = height;
    return TRUE;
}

BOOL wayland_surface_attach_transparent_carrier(struct wayland_surface *surface)
{
    return wayland_surface_attach_carrier(surface, FALSE, FALSE, (RECT){0});
}

static void wayland_surface_attach_client_carrier(struct wayland_surface *surface, BOOL opaque, BOOL scaled)
{
    RECT opening = {0};

    if (scaled && !opaque)
    {
        opening = surface->window.client_rect;
        OffsetRect(&opening, -surface->window.rect.left, -surface->window.rect.top);
    }
    wayland_surface_attach_carrier(surface, opaque,
                                   opaque && wayland_surface_client_covers_presentation(surface), opening);
}

void wayland_surface_commit_dmabuf_children(struct wayland_surface *surface,
                                           struct wayland_win_data *data,
                                           enum wayland_dmabuf_update_mode update_mode,
                                           BOOL children_changed)
{
    struct wayland_client_surface *client = data ? data->client_surface : NULL;
    BOOL client_above = FALSE;

    /* Changing the carrier commits the parent, so stage the final stacking order first. */
    if (client && client->wl_subsurface && client->toplevel == surface->hwnd &&
        client->toplevel_wl_surface == surface->wl_surface)
    {
        client_above = client->stack_above_parent;
        if (children_changed) wayland_client_surface_stack(surface, client, client_above);
    }

    if (update_mode == WAYLAND_DMABUF_UPDATE_ALL && data && !data->window_contents &&
        wayland_surface_has_hwnd_dmabuf_content(surface))
    {
        /* Hosted overlays sit above the parent. Only children underneath it
         * need the parent to be transparent. */
        wayland_surface_attach_client_carrier(surface, client_above && !surface->dmabuf_bottom,
                                              wayland_win_data_has_scaled_client(data));
    }

    /* Reconfiguration may have staged parent geometry even without a frame. */
    wayland_surface_commit_pending_state(surface);
}

/**********************************************************************
 *          wayland_surface_reconfigure_xdg
 *
 * Reconfigures the xdg surface as needed to match the latest processed
 * configure.
 */
static BOOL wayland_surface_reconfigure_xdg(struct wayland_surface *surface, RECT rect)
{
    struct wayland_window_config *window = &surface->window;
    BOOL configure_acked = FALSE;

    if (!IsRectEmpty(&window->backdrop_rect)) rect = window->backdrop_rect;
    /* Acknowledge any compatible processed config. */
    if (surface->processing.serial && surface->processing.processed &&
        wayland_surface_config_is_compatible(&surface->processing, rect,
                                             window->state,
                                             window->preserve_fullscreen_size))
    {
        surface->current = surface->processing;
        memset(&surface->processing, 0, sizeof(surface->processing));
        xdg_surface_ack_configure(surface->xdg_surface, surface->current.serial);
        wayland_surface_mark_pending_commit(surface);
        configure_acked = TRUE;
    }
    else if (!surface->current.serial && surface->queued.serial &&
             surface->current.decor == surface->queued.decor &&
             wayland_surface_config_is_compatible(&surface->queued, rect,
                                                  window->state,
                                                  window->preserve_fullscreen_size))
    {
        surface->current = surface->queued;
        memset(&surface->processing, 0, sizeof(surface->processing));
        memset(&surface->queued, 0, sizeof(surface->queued));
        xdg_surface_ack_configure(surface->xdg_surface, surface->current.serial);
        wayland_surface_mark_pending_commit(surface);
        configure_acked = TRUE;
    }
    else if (!surface->current.serial ||
             !wayland_surface_config_is_compatible(&surface->current, rect,
                                                   window->state,
                                                   window->preserve_fullscreen_size))
    {
        return FALSE;
    }

    if (configure_acked && surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
        surface->fullscreen_requested &&
        !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
    {
        wayland_surface_shortcut_control(surface, FALSE);
        surface->requested_output = NULL;
        surface->fullscreen_requested = FALSE;
    }

    wayland_surface_reconfigure_geometry(surface, rect);

    return TRUE;
}

static BOOL wayland_surface_reconfigure_layer(struct wayland_surface *surface)
{
    if (surface->processing.serial && surface->processing.processed)
    {
        if (surface->processing.serial != surface->current.serial)
        {
            zwlr_layer_surface_v1_ack_configure(surface->zwlr_layer_surface_v1,
                                                surface->processing.serial);
            wayland_surface_mark_pending_commit(surface);
        }
        surface->current = surface->processing;
        memset(&surface->processing, 0, sizeof(surface->processing));
    }
    else if (!surface->current.serial)
    {
        return FALSE;
    }

    return TRUE;
}

/* Select the outer edge of the parent's GDI and GPU content. */
static struct wl_surface *wayland_surface_owner_content_anchor(
        struct wayland_surface *surface, struct wayland_win_data *data, BOOL below)
{
    struct wayland_client_surface *client = data->client_surface;

    if (client && client->wl_subsurface && client->stack_above_parent != below &&
        client->toplevel == surface->hwnd &&
        client->toplevel_wl_surface == surface->wl_surface)
        return client->wl_surface;

    return below ? wayland_surface_client_stack_anchor(surface) : surface->wl_surface;
}

static void wayland_surface_reconfigure_subsurface(struct wayland_surface *surface)
{
    struct wayland_win_data *data = wayland_win_data_get_nolock(surface->hwnd);
    struct wayland_win_data *sibling_data;
    struct wayland_win_data *toplevel_data;
    struct wayland_surface *sibling_surface;
    struct wayland_surface *toplevel_surface;
    struct wl_surface *stack_target;
    HWND sibling_hwnd;
    BOOL below = data && data->subsurface_below_parent;
    POINT point;

    if (!(toplevel_data = wayland_win_data_get_nolock(surface->toplevel_hwnd)) ||
        !(toplevel_surface = toplevel_data->wayland_surface))
        return;

    if (surface->parent_serial != toplevel_surface->serial)
    {
        TRACE("hwnd=%p parent_hwnd=%p serial changed %u -> %u; recreating subsurface\n",
              surface->hwnd, toplevel_surface->hwnd, surface->parent_serial,
              toplevel_surface->serial);
        wayland_surface_make_subsurface(surface, toplevel_surface);
        if (!surface->wl_subsurface) return;
    }

    point.x = surface->window.rect.left - toplevel_surface->window.rect.left;
    point.y = surface->window.rect.top - toplevel_surface->window.rect.top;
    if (toplevel_data->fullscreen_backdrop == surface->hwnd &&
        !IsRectEmpty(&toplevel_surface->window.backdrop_rect) && wayland_surface_is_toplevel(toplevel_surface))
    {
        point = map_point_to_surface(toplevel_surface, point);
        if (point.x != surface->subsurface_position.x || point.y != surface->subsurface_position.y)
            wayland_surface_reconfigure_xdg(toplevel_surface, toplevel_surface->window.rect);
    }
    else set_subsurface_position(surface, map_point_to_surface(surface, point));

    /* Inferred background windows stack below all parent content. Other
     * attached windows retain their above-parent placement. */
    stack_target = wayland_surface_owner_content_anchor(toplevel_surface, toplevel_data, below);
    sibling_hwnd = surface->hwnd;
    while ((sibling_hwnd = NtUserGetWindowRelative(sibling_hwnd, below ? GW_HWNDPREV : GW_HWNDNEXT)))
    {
        if (sibling_hwnd == surface->toplevel_hwnd) break;
        if (!(sibling_data = wayland_win_data_get_nolock(sibling_hwnd)) ||
            sibling_data->subsurface_parent != surface->toplevel_hwnd ||
            sibling_data->subsurface_below_parent != below ||
            !(sibling_surface = sibling_data->wayland_surface) ||
            sibling_surface->role != WAYLAND_SURFACE_ROLE_SUBSURFACE ||
            !sibling_surface->wl_subsurface ||
            sibling_surface->toplevel_hwnd != surface->toplevel_hwnd ||
            sibling_surface->parent_serial != toplevel_surface->serial)
            continue;
        stack_target = sibling_surface->wl_surface;
        break;
    }
    if (below) wl_subsurface_place_below(surface->wl_subsurface, stack_target);
    else wl_subsurface_place_above(surface->wl_subsurface, stack_target);
    wayland_surface_mark_pending_commit(toplevel_surface);
    wayland_surface_commit_pending_state(toplevel_surface);
    memset(&surface->processing, 0, sizeof(surface->processing));
}

/**********************************************************************
 *          wayland_surface_reconfigure
 *
 * Reconfigures the wayland surface as needed to match the latest processed
 * configure.
 */
BOOL wayland_surface_reconfigure(struct wayland_surface *surface)
{
    struct wayland_window_config *window = &surface->window;
    RECT rect = surface->window.rect;
    int width, height;

    TRACE("hwnd=%p window=%s,%#x processing=%s,%#x current=%s,%#x\n",
          surface->hwnd, wine_dbgstr_rect(&rect), window->state,
          wine_dbgstr_rect(&surface->processing.rect), surface->processing.state,
          wine_dbgstr_rect(&surface->current.rect), surface->current.state);

    switch (surface->role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
        break;
    case WAYLAND_SURFACE_ROLE_POPUP:
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        if (!surface->xdg_surface) break; /* surface role has been cleared */
        if (!wayland_surface_reconfigure_xdg(surface, rect)) return FALSE;
        break;
    case WAYLAND_SURFACE_ROLE_LAYER:
        if (!surface->zwlr_layer_surface_v1) break; /* surface role has been cleared */
        if (!wayland_surface_reconfigure_layer(surface)) return FALSE;
        break;
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        if (!surface->wl_subsurface) break; /* surface role has been cleared */
        wayland_surface_reconfigure_subsurface(surface);
        break;
    }

    wayland_surface_get_surface_size(surface, rect, &width, &height);
    wayland_surface_reconfigure_size(surface, width, height);

    return TRUE;
}

struct wayland_client_surface *impl_from_client_surface(struct client_surface *client)
{
    return CONTAINING_RECORD(client, struct wayland_client_surface, client);
}

BOOL wayland_client_surface_get_fullscreen_rect(struct wayland_client_surface *client,
                                                BOOL active, RECT *rect)
{
    struct wayland_fullscreen_request *request;

    if (list_empty(&client->fullscreen_requests)) return FALSE;
    if (!active)
    {
        request = LIST_ENTRY(list_tail(&client->fullscreen_requests),
                             struct wayland_fullscreen_request, entry);
        if (request->invalid) return FALSE;
        return wayland_output_get_layout_rect(request->output->wl_output, rect);
    }
    if (!client->fullscreen_active_owner) return FALSE;

    LIST_FOR_EACH_ENTRY(request, &client->fullscreen_requests,
                        struct wayland_fullscreen_request, entry)
    {
        if (request->owner != client->fullscreen_active_owner) continue;
        if (request->invalid) return FALSE;
        return wayland_output_get_layout_rect(request->output->wl_output, rect);
    }
    return FALSE;
}

BOOL wayland_client_surface_refresh_fullscreen_targets(struct wayland_client_surface *client,
                                                       const struct wl_output *removed)
{
    struct wayland_fullscreen_request *request;
    BOOL changed = FALSE, invalidate = FALSE;

    if (!removed) return FALSE;
    LIST_FOR_EACH_ENTRY(request, &client->fullscreen_requests,
                        struct wayland_fullscreen_request, entry)
    {
        if (request->invalid) continue;
        if (request->output->wl_output == removed)
        {
            request->invalid = TRUE;
            changed = TRUE;
            if (request->owner == client->fullscreen_active_owner)
            {
                client->fullscreen_active_owner = 0;
                invalidate = TRUE;
            }
        }
    }

    /* A lost active target retires its swapchains once. Keep the request
     * invalid until destruction, even if another output takes its old rect. */
    if (invalidate) client_surface_invalidate_presentation(&client->client);
    return changed;
}

BOOL wayland_client_surface_update_fullscreen_target(struct wayland_client_surface *client,
                                                     const RECT *window_rect)
{
    struct wayland_fullscreen_request *request;
    struct wayland_output *output;
    BOOL changed = FALSE, follows_window = FALSE;

    if (IsRectEmpty(window_rect)) return FALSE;

    LIST_FOR_EACH_ENTRY(request, &client->fullscreen_requests,
                        struct wayland_fullscreen_request, entry)
    {
        if (!request->invalid && request->target == VULKAN_SURFACE_FULLSCREEN_TARGET_WINDOW)
        {
            follows_window = TRUE;
            break;
        }
    }
    if (!follows_window) return FALSE;

    if (!(output = wayland_output_for_rect(window_rect, NULL, NULL)))
        return FALSE;

    LIST_FOR_EACH_ENTRY(request, &client->fullscreen_requests,
                        struct wayland_fullscreen_request, entry)
    {
        /* An explicit Vulkan monitor remains fixed for the swapchain's
         * lifetime. Only an implicit target follows an application move. */
        if (request->invalid || request->target != VULKAN_SURFACE_FULLSCREEN_TARGET_WINDOW ||
            request->output == output)
            continue;

        TRACE("fullscreen owner %s follows window %s: output %p -> %p\n",
              wine_dbgstr_longlong(request->owner), wine_dbgstr_rect(window_rect),
              request->output->wl_output, output->wl_output);
        wayland_output_add_ref(output);
        wayland_output_release(request->output);
        request->output = output;
        changed = TRUE;
    }

    /* Retargeting does not replace the client wl_surface or host VkSurfaceKHR.
     * Keep its swapchains valid while the normal state update applies it. */
    wayland_output_release(output);
    return changed;
}

static void wayland_client_surface_clear_fullscreen_requests(struct wayland_client_surface *client)
{
    struct wayland_fullscreen_request *request, *next;

    LIST_FOR_EACH_ENTRY_SAFE(request, next, &client->fullscreen_requests,
                             struct wayland_fullscreen_request, entry)
    {
        list_remove(&request->entry);
        wayland_output_release(request->output);
        free(request);
    }
    client->fullscreen_active_owner = 0;
}

static void wayland_client_surface_reset_opaque_region(struct wayland_client_surface *surface)
{
    InterlockedExchange(&surface->opaque_region_state, WAYLAND_OPAQUE_REGION_UNKNOWN);
}

static BOOL wayland_client_surface_can_set_opaque_region(struct wayland_client_surface *surface,
                                                         BOOL opaque)
{
    /* A busy WSI may still present an alpha frame. */
    return !opaque || !ReadAcquire(&surface->has_presented) ||
           !ReadAcquire(&surface->client.busy_ref);
}

static void wayland_surface_restore_gdi_shm_contents(struct wayland_surface *surface,
                                                    struct wayland_shm_buffer *shm_buffer)
{
    struct wayland_shm_buffer *clone;

    if (wayland_surface_has_external_commit_owner(surface)) return;

    if (!wayland_surface_reconfigure(surface)) return;

    if (!shm_buffer)
    {
        wayland_surface_attach_transparent_carrier(surface);
        return;
    }

    if (!(clone = wayland_shm_buffer_clone(shm_buffer)))
    {
        wayland_surface_attach_transparent_carrier(surface);
        return;
    }
    wl_surface_set_opaque_region(surface->wl_surface, NULL);
    wayland_surface_commit_shm(surface, clone, clone->damage_region);
    wayland_shm_buffer_unref(clone);
}

static void wayland_client_surface_destroy(struct client_surface *client)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wl_callback *callback;
    struct wayland_win_data *data;

    TRACE("%s\n", debugstr_client_surface(client));

    wayland_win_data_lock();
    data = wayland_win_data_get_nolock(client->hwnd);
    if (data)
    {
        if (data->wayland_surface && data->wayland_surface->direct_client == surface)
            wayland_surface_clear_direct_client(data->wayland_surface, data, surface);
    }

    if ((callback = InterlockedExchangePointer((void **)&surface->wl_callback, NULL)))
        wl_callback_destroy(callback);
    if (surface->throttle)
        NtClose(surface->throttle);
    if (surface->wp_color_management_surface_v1)
        wp_color_management_surface_v1_destroy(surface->wp_color_management_surface_v1);
    if (surface->wp_content_type_v1)
        wp_content_type_v1_destroy(surface->wp_content_type_v1);
    if (surface->wp_viewport)
        wp_viewport_destroy(surface->wp_viewport);
    if (surface->wl_subsurface)
    {
        list_remove(&surface->parent_entry);
        wl_subsurface_destroy(surface->wl_subsurface);
    }
    if (surface->owns_wl_surface && surface->wl_surface)
        wl_surface_destroy(surface->wl_surface);
    if (surface->owns_direct_wl_surface && surface->direct_wl_surface &&
        surface->direct_wl_surface != surface->wl_surface &&
        !wayland_client_surface_has_retired_wl_surface(surface, surface->direct_wl_surface))
        wl_surface_destroy(surface->direct_wl_surface);
    while (surface->retired_wl_surface_count)
        wayland_client_surface_remove_retired_wl_surface(surface, 0);
    wayland_client_surface_clear_fullscreen_requests(surface);

    wayland_win_data_unlock();
}

static void wayland_client_surface_detach(struct client_surface *client)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;

    TRACE("%s\n", debugstr_client_surface(client));

    if ((data = wayland_win_data_get(client->hwnd)))
    {
        if (data->client_surface == surface) data->client_surface = NULL;
        wayland_client_surface_attach(surface, NULL);
        wayland_win_data_release(data);
    }
}

static BOOL wayland_surface_has_live_role(struct wayland_surface *surface);

enum client_surface_attachment
{
    CLIENT_SURFACE_DETACH,
    CLIENT_SURFACE_KEEP,
    CLIENT_SURFACE_ATTACH,
};

static enum client_surface_attachment client_surface_attachment_for_window(
        struct wayland_win_data *data, struct wayland_client_surface *client,
        HWND toplevel)
{
    struct wayland_win_data *toplevel_data;
    struct wayland_surface *surface;

    if (!toplevel || data->explicitly_hidden || NtUserIsWindowPresentationCloaked(data->hwnd))
        return CLIENT_SURFACE_DETACH;
    /* A kept toplevel remains mapped while WS_VISIBLE is transiently clear. */
    if (data->hwnd != toplevel && !data->visible && !data->has_present_rect)
        return CLIENT_SURFACE_DETACH;

    toplevel_data = data->hwnd == toplevel ? data : wayland_win_data_get_nolock(toplevel);
    if (!toplevel_data || toplevel_data->explicitly_hidden ||
        !(surface = toplevel_data->wayland_surface) ||
        !surface->window.visible || !wayland_surface_has_live_role(surface))
        return CLIENT_SURFACE_DETACH;

    if ((data->style & WS_MINIMIZE) || (toplevel_data->style & WS_MINIMIZE))
    {
        if (client->toplevel == toplevel &&
            client->toplevel_wl_surface == surface->wl_surface)
            return CLIENT_SURFACE_KEEP;
        return CLIENT_SURFACE_DETACH;
    }

    return CLIENT_SURFACE_ATTACH;
}

static void wayland_client_surface_refresh_attachment(struct wayland_win_data *data,
                                                       struct wayland_client_surface *client,
                                                       HWND toplevel)
{
    enum client_surface_attachment attachment;

    attachment = client_surface_attachment_for_window(data, client, toplevel);
    if (attachment == CLIENT_SURFACE_ATTACH)
    {
        wayland_client_surface_attach(client, toplevel);
        client_surface_resume_presentation(&client->client);
    }
    else if (attachment == CLIENT_SURFACE_DETACH)
    {
        if (client_surface_suspend_presentation(&client->client, TRUE)) return;
        wayland_client_surface_attach(client, NULL);
    }
}

static void wayland_client_surface_update(struct client_surface *client)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;
    const char *reason;

    TRACE("%s\n", debugstr_client_surface(client));

    if (ReadAcquire(&surface->direct_toplevel) && !ReadAcquire(&surface->direct_toplevel_invalidated) &&
        (reason = wayland_client_surface_direct_toplevel_failure(surface, client->hwnd)))
    {
        TRACE("invalidating direct toplevel %s: %s\n", debugstr_client_surface(client), reason);
        client_surface_invalidate_presentation_once(client,
                                                     &surface->direct_toplevel_invalidated);
    }

    /* Keep the selected client attached without letting list order choose the
     * renderer. Also attach an active replacement before its first present so
     * host WSI can make progress while the old client preserves the last frame. */
    if ((data = wayland_win_data_get(client->hwnd)))
    {
        if (data->client_surface == surface ||
            (ReadAcquire(&surface->client.busy_ref) &&
             !ReadAcquire(&surface->has_presented)))
        {
            wayland_client_surface_refresh_attachment(data, surface,
                                                       data->toplevel);
            surface->updated_attachment_generation =
                ReadAcquire(&surface->attachment_generation);
        }
        wayland_win_data_release(data);
    }
}

static BOOL wayland_visual_constraint_equal(const struct wayland_visual_constraint *a,
                                            const struct wayland_visual_constraint *b)
{
    if (a->valid != b->valid) return FALSE;
    if (!a->valid) return TRUE;
    return a->visibility == b->visibility && a->rect_count == b->rect_count &&
           EqualRect(&a->dst, &b->dst) && EqualRect(&a->rect, &b->rect);
}

static BOOL wayland_client_surface_update_visual_constraint(struct wayland_client_surface *client,
                                                            HWND toplevel)
{
    struct wayland_visual_constraint previous;
    struct wayland_child_visibility_info visibility;
    struct wayland_win_data *client_data, *toplevel_data;
    struct wayland_surface *surface;
    HWND hwnd = client->client.hwnd;
    RECT client_rect, dst;
    BOOL ret = FALSE;

    wayland_win_data_lock();
    previous = client->visual_constraint;

    if (!(toplevel_data = wayland_win_data_get_nolock(toplevel)) ||
        !(surface = toplevel_data->wayland_surface) ||
        !wayland_surface_has_live_role(surface))
        goto done;

    if (hwnd == toplevel)
    {
        SetRect(&client_rect, 0, 0,
                surface->window.client_rect.right - surface->window.client_rect.left,
                surface->window.client_rect.bottom - surface->window.client_rect.top);
    }
    else if ((client_data = wayland_win_data_get_nolock(hwnd)) &&
             client_data->toplevel == toplevel &&
             client_data->client_rect_in_toplevel_valid)
    {
        client_rect = client_data->client_rect_in_toplevel;
    }
    else
        goto done;

    dst = client_rect;
    OffsetRect(&dst, surface->window.client_rect.left - surface->window.rect.left,
               surface->window.client_rect.top - surface->window.rect.top);
    wayland_surface_classify_child_visibility(surface, &dst, &visibility);
    wayland_surface_update_child_visibility(&dst, &visibility, &client->visual_constraint);
    ret = TRUE;

done:
    if (!ret) client->visual_constraint.valid = FALSE;
    if (!wayland_visual_constraint_equal(&previous, &client->visual_constraint))
        InterlockedIncrement(&client->attachment_generation);
    wayland_win_data_unlock();
    return ret;
}

static BOOL wayland_client_surface_is_unmaskable(const struct wayland_client_surface *surface)
{
    return surface->visual_constraint.valid &&
           surface->visual_constraint.visibility == WAYLAND_CHILD_VISIBILITY_UNMASKABLE;
}

static BOOL wayland_client_surface_is_hwnd_dmabuf_producer(struct wayland_client_surface *surface)
{
    HWND hwnd = surface->client.hwnd;
    BOOL local, producer;
    HANDLE handle = 0;

    wayland_win_data_lock();
    local = !!wayland_win_data_get_nolock(hwnd);
    producer = surface->hwnd_dmabuf_producer;
    if (local && !wayland_client_surface_is_unmaskable(surface))
        producer = FALSE;
    else if (!producer)
    {
        /* Recheck the window and its clip after the server round trip. */
        wayland_win_data_unlock();
        if (wine_hwnd_dmabuf_claim_channel(hwnd, &handle) != HWND_DMABUF_OK || !handle)
            return FALSE;
        NtClose(handle);
        wayland_win_data_lock();
        local = !!wayland_win_data_get_nolock(hwnd);
        producer = !ReadAcquire(&surface->direct_toplevel) &&
                   (!local || wayland_client_surface_is_unmaskable(surface));
    }

    /* Restacking walks the parent's client list under this same lock. */
    if (producer != surface->hwnd_dmabuf_producer)
    {
        WriteRelease(&surface->hwnd_dmabuf_producer, producer);
        if (producer && local) wayland_client_surface_attach(surface, NULL);
    }
    wayland_win_data_unlock();

    if (producer && handle)
        TRACE("hwnd=%p is an HWND dmabuf producer %s; skipping client surface presents\n",
              hwnd, local ? "for an unmaskable local client surface" : "without local wayland data");
    return producer;
}

static void wayland_client_surface_present(struct client_surface *client, HDC hdc)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    HWND hwnd = client->hwnd, toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct wayland_win_data *data;
    BOOL first_present;

    TRACE("%s hdc=%p toplevel=%p\n", debugstr_client_surface(client), hdc, toplevel);
    wayland_client_surface_update_visual_constraint(surface, toplevel);

    if (ReadAcquire(&surface->direct_toplevel))
    {
        if (!ReadAcquire(&surface->has_presented) &&
            (data = wayland_win_data_get(toplevel)))
        {
            first_present = !InterlockedExchange(&surface->has_presented, TRUE);
            if (first_present && wayland_client_surface_finish_direct_handoff(surface))
                wl_display_flush(process_wayland.wl_display);
            wayland_win_data_release(data);
        }
        return;
    }

    /* A dmabuf producer presents through the hwnd-dmabuf path, not this
     * client subsurface. Still mark it presented for lifecycle state. */
    if (wayland_client_surface_is_hwnd_dmabuf_producer(surface))
    {
        InterlockedExchange(&surface->has_presented, TRUE);
        return;
    }

    first_present = !InterlockedExchange(&surface->has_presented, TRUE);

    /* Apply attachment changes made after the pre-present update. */
    if (first_present ||
        ReadAcquire(&surface->attachment_generation) !=
        surface->updated_attachment_generation)
    {
        set_client_surface(hwnd, surface);
        surface->updated_attachment_generation =
            ReadAcquire(&surface->attachment_generation);
    }
    ensure_window_surface_contents(toplevel, surface);
}

static BOOL wayland_client_surface_get_presentation_rects(struct client_surface *client,
                                                          RECT *host, RECT *dst)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_surface *toplevel_surface;
    struct wayland_win_data *data;
    RECT presentation_rect;
    BOOL ret = FALSE;

    if (!ReadAcquire(&surface->direct_toplevel)) return FALSE;
    if (!(data = wayland_win_data_get(client->hwnd))) return FALSE;

    if ((toplevel_surface = data->wayland_surface) &&
        toplevel_surface->direct_client == surface &&
        surface->direct_wl_surface == toplevel_surface->wl_surface)
    {
        if (wayland_win_data_get_presentation_rect(data, FALSE, &presentation_rect))
        {
            SetRect(host, 0, 0, presentation_rect.right - presentation_rect.left,
                    presentation_rect.bottom - presentation_rect.top);
            *dst = *host;
        }
        else
        {
            *host = toplevel_surface->window.rect;
            *dst = toplevel_surface->window.client_rect;
            OffsetRect(dst, -host->left, -host->top);
            OffsetRect(host, -host->left, -host->top);
        }
        ret = !IsRectEmpty(host) && !IsRectEmpty(dst);
    }

    wayland_win_data_release(data);
    return ret;
}

static BOOL wayland_client_surface_is_presentation_scaled(struct client_surface *client)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;
    BOOL ret;

    /* Direct-toplevel eligibility requires the client to cover the
     * presentation surface, so only the child path can scale here. */
    if (ReadAcquire(&surface->direct_toplevel)) return FALSE;
    if (!(data = wayland_win_data_get(client->hwnd))) return FALSE;

    ret = wayland_client_surface_scales_presentation(data->wayland_surface, surface,
                                                     data->content_over_producer);

    wayland_win_data_release(data);
    return ret;
}

void set_client_surface(HWND hwnd, struct wayland_client_surface *new_client)
{
    HWND toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    struct wayland_client_surface *old_client;
    struct wayland_win_data *data;
    BOOL refresh_state = FALSE;

    /* ownership is shared with the callers, the last caller to release
     * its reference will also destroy it and clear our pointer. */

    if (!(data = wayland_win_data_get(hwnd))) return;

    if (new_client && new_client != data->client_surface && data->client_surface &&
        ReadAcquire(&data->client_surface->has_presented) &&
        !ReadAcquire(&new_client->has_presented))
        goto done;

    if (new_client != data->client_surface)
    {
        if ((old_client = data->client_surface))
            wayland_client_surface_attach(old_client, NULL);

        data->client_surface = new_client;
        refresh_state = new_client && data->wayland_surface &&
                        data->wayland_surface->role == WAYLAND_SURFACE_ROLE_NONE &&
                        data->wayland_surface->window.visible;
    }

    if (data->client_surface)
        wayland_client_surface_refresh_attachment(data, data->client_surface, toplevel);

done:
    wayland_win_data_release(data);
    if (refresh_state) NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
}

static const struct client_surface_funcs wayland_client_surface_funcs =
{
    .destroy = wayland_client_surface_destroy,
    .detach = wayland_client_surface_detach,
    .update = wayland_client_surface_update,
    .prepare_presentation_feedback = wayland_client_surface_prepare_presentation_feedback,
    .finish_presentation_feedback = wayland_client_surface_finish_presentation_feedback,
    .present = wayland_client_surface_present,
    .get_presentation_rects = wayland_client_surface_get_presentation_rects,
    .is_presentation_scaled = wayland_client_surface_is_presentation_scaled,
    .needs_acquire_revalidation = TRUE,
};

static void wayland_client_surface_set_content_type(struct wayland_client_surface *client)
{
    if (!process_wayland.wp_content_type_manager_v1) return;

    client->wp_content_type_v1 = wp_content_type_manager_v1_get_surface_content_type(
        process_wayland.wp_content_type_manager_v1, client->wl_surface);
    if (!client->wp_content_type_v1) return;

    wp_content_type_v1_set_content_type(client->wp_content_type_v1,
                                        WP_CONTENT_TYPE_V1_TYPE_GAME);
    TRACE("set game content on client surface!\n");
}

struct wayland_client_surface *wayland_client_surface_create(HWND hwnd)
{
    struct wayland_client_surface *client;
    struct wl_region *empty_region;

    if (!(client = client_surface_create(sizeof(*client), &wayland_client_surface_funcs, hwnd))) return NULL;
    client_surface_suspend_presentation(&client->client, FALSE);

    list_init(&client->fullscreen_requests);
    list_init(&client->parent_entry);

    client->wl_surface =
        wl_compositor_create_surface(process_wayland.wl_compositor);
    if (!client->wl_surface)
    {
        ERR("Failed to create client wl_surface\n");
        goto err;
    }
    client->owns_wl_surface = TRUE;
    client->opaque_region_state = WAYLAND_OPAQUE_REGION_UNKNOWN;
    wl_surface_set_user_data(client->wl_surface, hwnd);

    /* Let parent handle all pointer events. */
    empty_region = wl_compositor_create_region(process_wayland.wl_compositor);
    if (!empty_region)
    {
        ERR("Failed to create wl_region\n");
        goto err;
    }
    wl_surface_set_input_region(client->wl_surface, empty_region);
    wl_region_destroy(empty_region);

    client->wp_viewport =
        wp_viewporter_get_viewport(process_wayland.wp_viewporter,
                                    client->wl_surface);
    if (!client->wp_viewport)
    {
        ERR("Failed to create client wp_viewport\n");
        goto err;
    }

    wayland_client_surface_set_content_type(client);

    return client;

err:
    client_surface_release(&client->client);
    return NULL;
}

static BOOL direct_toplevel_enabled(void)
{
    const char *env = getenv("WAYLANDDRV_DIRECT_TOPLEVEL");

    return env && atoi(env);
}

/* Shared checks for retaining a direct toplevel. Hidden window geometry is
 * not presentation state; new promotions add their visibility requirement. */
static const char *wayland_surface_check_direct_eligibility(struct wayland_win_data *data,
                                                            struct wayland_client_surface *expected_client)
{
    struct wayland_surface *surface = data->wayland_surface;
    RECT fullscreen_rect;
    BOOL application_fullscreen = expected_client &&
        wayland_win_data_get_fullscreen_rect(data, FALSE, &fullscreen_rect);

    if (!direct_toplevel_enabled())
        return "direct toplevel not enabled by environment";
    if (!surface) return "no Wayland surface";
    if (!wayland_surface_is_toplevel(surface)) return "surface is not a live toplevel";
    if (surface->window.minimized) return "the toplevel is minimized";
    if (!wayland_surface_reconfigure(surface)) return "the toplevel is not ready for a buffer";
    if (data->content_over_producer) return "GDI content overlaps the client surface";
    if (data->client_surface != expected_client)
        return expected_client ? "the window has a different client surface"
                               : "another client surface is attached";
    if (wayland_toplevel_has_visible_child_surface(data->hwnd))
        return "the toplevel has a visible child surface";
    if (wayland_toplevel_has_other_client_surface(data->hwnd, expected_client))
        return "another client surface is attached";
    if (wayland_surface_has_hwnd_dmabuf_content(surface))
        return "the toplevel has cross-process content";
    if (surface->direct_client && surface->direct_client != expected_client)
        return "a previous direct WSI surface is still retiring";
    if (surface->shaped) return "the window is shaped";
    if (data->visible && !application_fullscreen &&
        !wayland_surface_client_fills_window(surface))
        return "the client does not fill the toplevel";
    if (data->visible && !application_fullscreen &&
        !wayland_surface_client_covers_presentation(surface))
        return "the client does not cover the presentation surface";
    return NULL;
}

static const char *wayland_surface_check_direct_promotion(
        struct wayland_win_data *data, struct wayland_client_surface *client)
{
    if (client->hwnd_dmabuf_producer) return "the client is a dmabuf producer";
    if (!data->visible) return "the window is not visible";
    return wayland_surface_check_direct_eligibility(data, client);
}

static const char *wayland_client_surface_direct_toplevel_failure(
        struct wayland_client_surface *surface, HWND hwnd)
{
    struct wayland_win_data *data;
    struct wayland_surface *toplevel;
    const char *failure = NULL;
    RECT fullscreen_rect;
    BOOL application_fullscreen;

    if (!(data = wayland_win_data_get(hwnd))) return "no Wayland window data";

    toplevel = data->wayland_surface;
    application_fullscreen = wayland_win_data_get_fullscreen_rect(
        data, FALSE, &fullscreen_rect);
    if (!toplevel) failure = "no Wayland surface";
    else if (toplevel->wl_surface != surface->wl_surface)
        failure = "the toplevel wl_surface was replaced";
    else if (!wayland_surface_is_toplevel(toplevel)) failure = "surface is not a live toplevel";
    else if (data->client_surface != surface) failure = "the window has a different client surface";
    else if (toplevel->direct_client != surface) failure = "the toplevel has a different direct client";
    else if (toplevel->shaped) failure = "the window is shaped";
    else if (data->content_over_producer) failure = "GDI content overlaps the client surface";
    /* Hidden and iconic window rectangles are not presentation geometry. */
    else if (data->visible && !application_fullscreen && !toplevel->window.minimized &&
             !wayland_surface_client_fills_window(toplevel))
        failure = "the client does not fill the toplevel";
    else if (data->visible && !application_fullscreen && !toplevel->window.minimized &&
             !wayland_surface_client_covers_presentation(toplevel))
        failure = "the client does not cover the presentation surface";

    wayland_win_data_release(data);
    return failure;
}

/* Reserve the toplevel while the host WSI surface is created without the win
 * data lock. Eviction transfers the reserved wl_surface to the client, just
 * as it does for a completed promotion. */
struct wl_surface *wayland_client_surface_prepare_direct_promotion(struct client_surface *client,
                                                                   HWND hwnd, const char **reason)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wl_surface *toplevel_wl_surface = NULL;
    struct wayland_win_data *data;
    const char *failure;

    *reason = NULL;
    if (client->hwnd != hwnd || NtUserGetAncestor(hwnd, GA_ROOT) != hwnd)
    {
        *reason = "not a root window";
        return NULL;
    }
    if (!(data = wayland_win_data_get(hwnd)))
    {
        *reason = "no Wayland window data";
        return NULL;
    }

    if (ReadAcquire(&surface->direct_toplevel))
        failure = "already a direct toplevel";
    else if (surface->direct_host_surface || surface->direct_wl_surface)
        failure = "a previous direct host surface is still retiring";
    else
        failure = wayland_surface_check_direct_promotion(data, surface);

    if (!failure)
    {
        toplevel_wl_surface = data->wayland_surface->wl_surface;
        /* Apply pending state before WSI takes ownership. */
        wayland_surface_commit(data->wayland_surface);
        wl_display_flush(process_wayland.wl_display);
        surface->direct_wl_surface = toplevel_wl_surface;
        data->wayland_surface->direct_client = surface;
    }

    wayland_win_data_release(data);
    *reason = failure;
    return toplevel_wl_surface;
}

/* The caller must destroy any temporary host VkSurfaceKHR before canceling. */
void wayland_client_surface_cancel_direct_promotion(struct client_surface *client, HWND hwnd)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;

    wayland_win_data_lock();
    data = wayland_win_data_get_nolock(hwnd);
    if (data && data->wayland_surface && data->wayland_surface->direct_client == surface)
        data->wayland_surface->direct_client = NULL;
    if (surface->owns_direct_wl_surface)
        wl_surface_destroy(surface->direct_wl_surface);
    surface->direct_wl_surface = NULL;
    surface->owns_direct_wl_surface = FALSE;
    wayland_win_data_unlock();
}

/* Final phase of a direct-toplevel promotion, after the caller created the new
 * host WSI surface: re-validate and re-home the client onto the toplevel. The
 * previously owned wl_surface is retired but kept alive because the retired
 * host VkSurfaceKHR still references it. */
BOOL wayland_client_surface_finish_direct_promotion(struct client_surface *client, HWND hwnd,
                                                    struct wl_surface *toplevel_wl_surface,
                                                    UINT64 old_host_surface,
                                                    UINT64 new_host_surface,
                                                    const char **reason)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;
    const char *failure;

    *reason = NULL;
    if (!(data = wayland_win_data_get(hwnd)))
    {
        *reason = "no Wayland window data";
        return FALSE;
    }

    if (!(failure = wayland_surface_check_direct_promotion(data, surface)) &&
        data->wayland_surface->wl_surface != toplevel_wl_surface)
        failure = "the toplevel surface changed during promotion";

    if (failure)
    {
        wayland_win_data_release(data);
        *reason = failure;
        return FALSE;
    }

    if (!wayland_client_surface_retire_wl_surface(surface, surface->wl_surface, old_host_surface))
    {
        wayland_win_data_release(data);
        *reason = "out of memory retiring the child surface";
        return FALSE;
    }

    /* Keep the old child mapped until the first root present has been queued. */
    if (surface->wl_subsurface)
    {
        surface->retired_wl_surfaces[surface->retired_wl_surface_count - 1].handoff_subsurface =
                surface->wl_subsurface;
        surface->wl_subsurface = NULL;
        list_remove(&surface->parent_entry);
        list_init(&surface->parent_entry);
    }
    /* Per-surface objects targeting the retired wl_surface; the direct path
     * recreates what it needs against the toplevel on demand. */
    if (surface->wp_viewport)
    {
        wp_viewport_destroy(surface->wp_viewport);
        surface->wp_viewport = NULL;
    }
    wayland_client_surface_retarget_image_description(surface, toplevel_wl_surface);
    if (surface->wp_content_type_v1)
    {
        wp_content_type_v1_destroy(surface->wp_content_type_v1);
        surface->wp_content_type_v1 = NULL;
    }
    wayland_surface_unset_viewport_source(data->wayland_surface);
    wayland_client_surface_reset_opaque_region(surface);
    surface->owns_wl_surface = FALSE;
    surface->owns_direct_wl_surface = FALSE;
    InterlockedExchange(&surface->direct_toplevel, TRUE);
    InterlockedExchange(&surface->direct_toplevel_invalidated, FALSE);
    surface->toplevel = hwnd;
    surface->toplevel_wl_surface = toplevel_wl_surface;
    surface->direct_host_surface = new_host_surface;
    surface->direct_wl_surface = toplevel_wl_surface;
    InterlockedExchange(&surface->has_presented, FALSE);
    wayland_client_surface_set_content_type(surface);
    data->wayland_surface->direct_client = surface;
    /* The external producer replaces any Wine root buffer. */
    wayland_surface_clear_carrier(data->wayland_surface);
    wayland_client_surface_set_opaque_region(surface, !ReadAcquire(&surface->has_alpha));

    /* The first WSI commit applies the pending root state before the retained
     * child is removed, keeping the previous frame visible through handoff. */

    TRACE("promoted %s to borrowed toplevel wl_surface=%p for hwnd=%p scale=%.3f dest=%dx%d client=%s\n",
          debugstr_client_surface(client), toplevel_wl_surface, hwnd,
          data->wayland_surface->window.scale,
          data->wayland_surface->viewport_dest_width, data->wayland_surface->viewport_dest_height,
          wine_dbgstr_rect(&data->wayland_surface->window.client_rect));

    wayland_win_data_release(data);
    return TRUE;
}

/* Bind a reused client to its current host VkSurfaceKHR. An idle client can
 * transfer the borrowed toplevel directly. A client whose old host was
 * destroyed first must revalidate the toplevel before reclaiming it. */
BOOL wayland_client_surface_bind_direct_toplevel(struct client_surface *client, HWND hwnd,
                                                 UINT64 host_surface)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_win_data *data;
    const char *failure;
    BOOL ret = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;

    if (!ReadAcquire(&surface->direct_toplevel)) goto done;

    if (surface->direct_host_surface)
    {
        if (surface->direct_host_surface == host_surface)
            ret = TRUE;
        else if (ReadAcquire(&surface->client.busy_ref))
            TRACE("not transferring active direct toplevel %s from host 0x%s to 0x%s\n",
                  debugstr_client_surface(client),
                  wine_dbgstr_longlong(surface->direct_host_surface),
                  wine_dbgstr_longlong(host_surface));
        else
        {
            TRACE("transferring direct toplevel %s from host 0x%s to 0x%s\n",
                  debugstr_client_surface(client),
                  wine_dbgstr_longlong(surface->direct_host_surface),
                  wine_dbgstr_longlong(host_surface));
            surface->direct_host_surface = host_surface;
            ret = TRUE;
        }
        goto done;
    }

    failure = wayland_surface_check_direct_eligibility(data, surface);
    if (!failure && data->wayland_surface->wl_surface != surface->wl_surface)
        failure = "the toplevel surface changed while the host surface was absent";
    if (failure)
    {
        TRACE("not reactivating direct toplevel %s: %s\n",
              debugstr_client_surface(client), failure);
        InterlockedExchange(&surface->direct_toplevel_invalidated, TRUE);
        goto done;
    }

    surface->direct_host_surface = host_surface;
    surface->direct_wl_surface = surface->wl_surface;
    InterlockedExchange(&surface->direct_toplevel_invalidated, FALSE);
    if (data->wayland_surface) wayland_surface_unset_viewport_source(data->wayland_surface);
    wayland_client_surface_reset_opaque_region(surface);
    InterlockedExchange(&surface->has_presented, FALSE);
    if (data->wayland_surface)
    {
        data->wayland_surface->direct_client = surface;
        wayland_surface_clear_carrier(data->wayland_surface);
        wayland_client_surface_set_opaque_region(surface, !ReadAcquire(&surface->has_alpha));
    }

    wayland_surface_commit(data->wayland_surface);
    wl_display_flush(process_wayland.wl_display);
    TRACE("reactivated %s on borrowed toplevel wl_surface=%p for hwnd=%p scale=%.3f dest=%dx%d client=%s\n",
          debugstr_client_surface(client), surface->wl_surface, hwnd,
          data->wayland_surface ? data->wayland_surface->window.scale : 0.0,
          data->wayland_surface ? data->wayland_surface->viewport_dest_width : 0,
          data->wayland_surface ? data->wayland_surface->viewport_dest_height : 0,
          data->wayland_surface ? wine_dbgstr_rect(&data->wayland_surface->window.client_rect) : "(none)");
    ret = TRUE;

done:
    wayland_win_data_release(data);
    return ret;
}

/* First phase of demoting a direct-toplevel client back to the child
 * subsurface model: check whether the client is still a valid borrower of the
 * current toplevel and, if not, create (but do not install) the wl_surface
 * that will carry the client content. *needed distinguishes "still direct" from
 * a failure to prepare the required demotion. */
struct wl_surface *wayland_client_surface_prepare_demotion(struct client_surface *client,
                                                           HWND hwnd, const char **reason,
                                                           BOOL *needed)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wl_surface *new_wl_surface;
    const char *failure = NULL;

    *reason = NULL;
    *needed = FALSE;
    if (!ReadAcquire(&surface->direct_toplevel))
    {
        *reason = "not a direct toplevel";
        return NULL;
    }

    /* An update that invalidated the borrowed toplevel must be followed by a
     * demotion. The Wayland window snapshot can still describe the old
     * fullscreen geometry while the replacement swapchain is created. */
    if (ReadAcquire(&surface->direct_toplevel_invalidated))
        failure = "the direct toplevel was invalidated";
    else
        failure = wayland_client_surface_direct_toplevel_failure(surface, hwnd);

    if (!failure)
    {
        *reason = "still an eligible direct toplevel";
        return NULL;
    }
    *reason = failure;
    *needed = TRUE;

    if (!(new_wl_surface = wl_compositor_create_surface(process_wayland.wl_compositor)))
    {
        ERR("Failed to create demotion wl_surface for hwnd=%p\n", hwnd);
        *reason = "failed to create demotion wl_surface";
        return NULL;
    }
    wl_surface_set_user_data(new_wl_surface, hwnd);
    return new_wl_surface;
}

/* Final phase of a demotion, after the caller created the new host WSI
 * surface against new_wl_surface: re-home the client onto it and restore the
 * toplevel to the regular GDI presentation model. The borrowed wl_surface is
 * retired if the client came to own it (via eviction), or simply released
 * back to the live toplevel otherwise. */
BOOL wayland_client_surface_finish_demotion(struct client_surface *client, HWND hwnd,
                                            struct wl_surface *new_wl_surface,
                                            UINT64 old_host_surface)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wp_viewport *viewport;
    struct wayland_win_data *data;
    struct wl_region *empty_region;
    BOOL root_borrowed, root_evicted;

    if (!(viewport = wp_viewporter_get_viewport(process_wayland.wp_viewporter, new_wl_surface)))
    {
        ERR("Failed to create demotion wp_viewport for hwnd=%p\n", hwnd);
        return FALSE;
    }
    /* Let the parent handle all pointer events, like the regular client path. */
    if (!(empty_region = wl_compositor_create_region(process_wayland.wl_compositor)))
    {
        wp_viewport_destroy(viewport);
        return FALSE;
    }
    wl_surface_set_input_region(new_wl_surface, empty_region);
    wl_region_destroy(empty_region);

    wayland_win_data_lock();
    data = wayland_win_data_get_nolock(hwnd);
    root_evicted = surface->owns_wl_surface;
    root_borrowed = data && data->wayland_surface &&
                    data->wayland_surface->direct_client == surface;
    /* A root borrower or an evicted generation can demote independently of
     * which replacement client the HWND currently selects. */
    if (!root_evicted && !root_borrowed)
    {
        wayland_win_data_unlock();
        wp_viewport_destroy(viewport);
        return FALSE;
    }
    if (surface->direct_host_surface && surface->direct_host_surface != old_host_surface)
    {
        wayland_win_data_unlock();
        wp_viewport_destroy(viewport);
        return FALSE;
    }
    surface->direct_host_surface = old_host_surface;
    wayland_client_surface_finish_direct_handoff(surface);

    /* Release the borrowed toplevel wl_surface. */
    if (root_evicted)
    {
        struct wl_surface *retired_wl_surface = surface->wl_surface;

        if (!wayland_client_surface_retire_wl_surface(surface, surface->wl_surface, old_host_surface))
        {
            wayland_win_data_unlock();
            wp_viewport_destroy(viewport);
            return FALSE;
        }
        if (surface->direct_wl_surface == retired_wl_surface)
        {
            surface->direct_wl_surface = NULL;
            surface->owns_direct_wl_surface = FALSE;
        }
    }
    wayland_client_surface_retarget_image_description(surface, new_wl_surface);
    if (surface->wp_viewport)
    {
        wp_viewport_destroy(surface->wp_viewport);
        surface->wp_viewport = NULL;
    }

    wayland_client_surface_reset_opaque_region(surface);
    surface->owns_wl_surface = TRUE;
    surface->wp_viewport = viewport;
    InterlockedExchange(&surface->direct_toplevel, FALSE);
    InterlockedExchange(&surface->direct_toplevel_invalidated, FALSE);
    surface->toplevel = 0;
    surface->toplevel_wl_surface = NULL;
    InterlockedExchange(&surface->has_presented, FALSE);
    if (root_borrowed) data->wayland_surface->direct_client = surface;

    if (surface->wp_content_type_v1)
    {
        wp_content_type_v1_destroy(surface->wp_content_type_v1);
        surface->wp_content_type_v1 = NULL;
    }
    wayland_client_surface_set_content_type(surface);

    wayland_win_data_unlock();

    wl_display_flush(process_wayland.wl_display);
    TRACE("demoted %s to child wl_surface=%p for hwnd=%p\n",
          debugstr_client_surface(client), new_wl_surface, hwnd);
    return TRUE;
}

static BOOL wayland_surface_has_live_role(struct wayland_surface *surface)
{
    switch (surface->role)
    {
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        return surface->xdg_surface != NULL && surface->xdg_toplevel != NULL;
    case WAYLAND_SURFACE_ROLE_POPUP:
        return surface->xdg_surface != NULL && surface->xdg_popup != NULL;
    case WAYLAND_SURFACE_ROLE_LAYER:
        return surface->zwlr_layer_surface_v1 != NULL;
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        return surface->wl_subsurface != NULL;
    case WAYLAND_SURFACE_ROLE_NONE:
        return FALSE;
    }

    return FALSE;
}

static void wayland_client_surface_attach_internal(struct wayland_client_surface *client,
                                                   HWND toplevel)
{
    struct wayland_win_data *client_data, *toplevel_data;
    struct wayland_surface *surface = NULL;
    HWND hwnd = client->client.hwnd;
    RECT client_rect, dst;
    struct wayland_child_visibility_info visibility;
    BOOL opaque, stack_above_parent;

    if (NtUserIsWindowPresentationCloaked(hwnd) ||
        (toplevel && NtUserIsWindowPresentationCloaked(toplevel)))
        toplevel = NULL;

    if (ReadAcquire(&client->direct_toplevel))
    {
        if (toplevel != client->client.hwnd) toplevel = 0;
        client->toplevel = toplevel;
        client->toplevel_wl_surface = toplevel ? client->wl_surface : NULL;
        return;
    }

    if (!toplevel)
    {
        HWND previous_toplevel = client->toplevel;
        struct wl_surface *parent = client->toplevel_wl_surface;

        if (client->wl_subsurface)
        {
            client_surface_invalidate_presentation(&client->client);
            wl_subsurface_destroy(client->wl_subsurface);
            client->wl_subsurface = NULL;
            list_remove(&client->parent_entry);
            list_init(&client->parent_entry);
            client->toplevel_wl_surface = NULL;
        }

        client->toplevel = 0;
        client->stack_above_parent = FALSE;

        if (previous_toplevel && (toplevel_data = wayland_win_data_get(previous_toplevel)))
        {
            surface = toplevel_data->wayland_surface;
            if (surface && surface->wl_surface == parent && surface->direct_client != client &&
                wayland_surface_has_black_carrier(surface) && !wayland_win_data_has_scaled_client(toplevel_data))
            {
                if (toplevel_data->window_contents)
                    wayland_surface_restore_gdi_shm_contents(surface,
                                                            toplevel_data->window_contents);
                else
                    wayland_surface_attach_transparent_carrier(surface);
            }
            wayland_win_data_release(toplevel_data);
        }
        return;
    }

    if (client->hwnd_dmabuf_producer)
    {
        wayland_client_surface_attach_internal(client, NULL);
        return;
    }

    if (!(toplevel_data = wayland_win_data_get(toplevel)) ||
        !(surface = toplevel_data->wayland_surface) ||
        !wayland_surface_has_live_role(surface))
    {
        if (toplevel_data) wayland_win_data_release(toplevel_data);
        return wayland_client_surface_attach_internal(client, NULL);
    }
    if (surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL && surface->window.minimized)
    {
        BOOL attached = client->toplevel == toplevel &&
                        client->toplevel_wl_surface == surface->wl_surface;

        wayland_win_data_release(toplevel_data);
        if (!attached) wayland_client_surface_attach_internal(client, NULL);
        return;
    }

    /* Close the old direct presentation generation before attaching its
     * replacement as a child of the same live toplevel. */
    if (wayland_surface_has_external_commit_owner(surface) &&
        surface->direct_client != client)
        wayland_surface_invalidate_direct_toplevel(surface, "another client surface appeared");

    client_data = wayland_win_data_get_nolock(hwnd);
    stack_above_parent = wayland_client_surface_should_stack_above_parent(
            surface, client, hwnd, toplevel, toplevel_data->content_over_producer,
            client_data ? client_data->exstyle : WS_EX_LAYERED);

    if (client->toplevel != toplevel ||
        client->toplevel_wl_surface != surface->wl_surface)
    {
        wayland_client_surface_attach_internal(client, NULL);

        client->wl_subsurface =
            wl_subcompositor_get_subsurface(process_wayland.wl_subcompositor,
                                            client->wl_surface,
                                            surface->wl_surface);
        if (!client->wl_subsurface) goto done;
        client->toplevel = toplevel;
        client->toplevel_wl_surface = surface->wl_surface;
        list_add_head(&surface->client_surfaces, &client->parent_entry);
        if (list_next(&surface->client_surfaces, &client->parent_entry))
            wayland_surface_order_clients(surface);

        /* Present contents independently of the parent surface. */
        wl_subsurface_set_desync(client->wl_subsurface);
        client->stack_above_parent = surface->direct_client == client || stack_above_parent;
        wayland_client_surface_stack(surface, client, stack_above_parent);

        /* An opaque toplevel may already sit above the carrier. Move it
         * behind the new child even if it never presents another frame. */
        if (hwnd != toplevel)
        {
            struct wayland_client_surface *other;

            LIST_FOR_EACH_ENTRY(other, &surface->client_surfaces, struct wayland_client_surface, parent_entry)
            {
                if (other->toplevel_wl_surface != surface->wl_surface ||
                    !other->stack_above_parent || surface->direct_client == other) continue;
                other->stack_above_parent = FALSE;
                wayland_client_surface_stack(surface, other, FALSE);
            }
        }

        SetRect(&client->rect, 0, 0, -1, -1);

        TRACE("Created subsurface for toplevel=%p\n", toplevel);
    }

    if (hwnd == toplevel)
    {
        /* Keep own-toplevel client surfaces in the same geometry generation as
         * the parent surface during xdg configure / rawpos transitions. */
        SetRect(&client_rect, 0, 0,
                surface->window.client_rect.right - surface->window.client_rect.left,
                surface->window.client_rect.bottom - surface->window.client_rect.top);
    }
    else if (client_data && client_data->toplevel == toplevel &&
             client_data->client_rect_in_toplevel_valid)
    {
        client_rect = client_data->client_rect_in_toplevel;
    }
    else
    {
        wayland_win_data_release(toplevel_data);
        wayland_client_surface_attach_internal(client, NULL);
        return;
    }

    dst = client_rect;
    OffsetRect(&dst, surface->window.client_rect.left - surface->window.rect.left,
               surface->window.client_rect.top - surface->window.rect.top);
    wayland_surface_classify_child_visibility(surface, &dst, &visibility);
    wayland_surface_update_child_visibility(&dst, &visibility, &client->visual_constraint);

    wayland_surface_reconfigure_client(surface, client, &client_rect, stack_above_parent);
    opaque = !ReadAcquire(&client->has_alpha);
    /* OpenGL clients do not report their composite-alpha state. */
    if (wayland_client_surface_can_set_opaque_region(client, opaque))
        wayland_client_surface_set_opaque_region(client, opaque);

    /* Apply pending parent state. */
    wayland_surface_commit_pending_state(surface);

    if (wayland_win_data_has_scaled_client(toplevel_data))
        wayland_surface_attach_client_carrier(surface, toplevel_data->client_surface->stack_above_parent, TRUE);
    else if (toplevel_data->window_contents && wayland_surface_has_black_carrier(surface))
        wayland_surface_restore_gdi_shm_contents(surface,
                                                toplevel_data->window_contents);
    else if (!toplevel_data->window_contents)
        wayland_surface_attach_client_carrier(surface, stack_above_parent, FALSE);

done:
    wayland_win_data_release(toplevel_data);
}

void wayland_client_surface_attach(struct wayland_client_surface *client, HWND toplevel)
{
    wayland_client_surface_attach_internal(client, toplevel);
    InterlockedIncrement(&client->attachment_generation);
}

static BOOL wayland_image_description_state_equal(
        const struct wayland_image_description_state *a,
        const struct wayland_image_description_state *b)
{
    return a->wl_surface == b->wl_surface &&
           a->color_space == b->color_space;
}

static void wayland_client_surface_reset_image_description_locked(
        struct wayland_client_surface *surface)
{
    if (surface->wp_color_management_surface_v1)
    {
        wp_color_management_surface_v1_destroy(surface->wp_color_management_surface_v1);
        surface->wp_color_management_surface_v1 = NULL;
    }
    surface->image_description_state.wl_surface = NULL;
    InterlockedExchange(&surface->has_image_description, FALSE);
}

static void wayland_client_surface_retarget_image_description(
        struct wayland_client_surface *surface, struct wl_surface *wl_surface)
{
    pthread_mutex_lock(&surface->client.presentation_mutex);
    wayland_client_surface_reset_image_description_locked(surface);
    surface->wl_surface = wl_surface;
    pthread_mutex_unlock(&surface->client.presentation_mutex);
}

BOOL wayland_client_surface_set_image_description(
        struct client_surface *client,
        enum wayland_image_description_color_space color_space)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wayland_image_description_state state = {.color_space = color_space};
    struct wp_image_description_v1 *image_desc = NULL;

    pthread_mutex_lock(&surface->client.presentation_mutex);
    state.wl_surface = surface->wl_surface;
    if (!state.wl_surface && color_space != WAYLAND_IMAGE_DESCRIPTION_DEFAULT)
    {
        wayland_client_surface_reset_image_description_locked(surface);
        pthread_mutex_unlock(&surface->client.presentation_mutex);
        return FALSE;
    }
    if (wayland_image_description_state_equal(&surface->image_description_state, &state))
    {
        pthread_mutex_unlock(&surface->client.presentation_mutex);
        return TRUE;
    }

    if (color_space != WAYLAND_IMAGE_DESCRIPTION_DEFAULT &&
        wayland_color_manager_get_image_description(color_space, &image_desc) !=
            WAYLAND_IMAGE_DESCRIPTION_READY)
    {
        wayland_client_surface_reset_image_description_locked(surface);
        pthread_mutex_unlock(&surface->client.presentation_mutex);
        return FALSE;
    }

    if (image_desc)
    {
        if (!surface->wp_color_management_surface_v1)
            surface->wp_color_management_surface_v1 =
                wp_color_manager_v1_get_surface(process_wayland.wp_color_manager_v1,
                                                surface->wl_surface);
        if (!surface->wp_color_management_surface_v1)
        {
            wayland_client_surface_reset_image_description_locked(surface);
            pthread_mutex_unlock(&surface->client.presentation_mutex);
            return FALSE;
        }
        wp_color_management_surface_v1_set_image_description(
                surface->wp_color_management_surface_v1, image_desc,
                WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    }
    else
        wayland_client_surface_reset_image_description_locked(surface);
    surface->image_description_state = state;
    InterlockedExchange(&surface->has_image_description,
                        color_space != WAYLAND_IMAGE_DESCRIPTION_DEFAULT);
    pthread_mutex_unlock(&surface->client.presentation_mutex);
    return TRUE;
}

static BOOL wayland_client_surface_set_opaque_region(struct wayland_client_surface *surface,
                                                     BOOL opaque)
{
    struct wl_region *region = NULL;
    LONG state = opaque ? WAYLAND_OPAQUE_REGION_SET : WAYLAND_OPAQUE_REGION_CLEAR;

    if (!surface->wl_surface) return FALSE;
    if (ReadAcquire(&surface->opaque_region_state) == state) return TRUE;

    if (opaque)
    {
        if (!(region = wl_compositor_create_region(process_wayland.wl_compositor)))
        {
            ERR("Failed to create opaque region for client surface\n");
            return FALSE;
        }
        wl_region_add(region, 0, 0, INT32_MAX, INT32_MAX);
    }

    wl_surface_set_opaque_region(surface->wl_surface, region);
    if (region) wl_region_destroy(region);
    InterlockedExchange(&surface->opaque_region_state, state);
    return TRUE;
}

void wayland_client_surface_set_alpha(struct client_surface *client, BOOL alpha)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    BOOL opaque = !alpha;

    InterlockedExchange(&surface->has_alpha, alpha);

    /* Vulkan reports the aggregate state of its live swapchains. */
    if (surface->wl_surface)
    {
        TRACE("%s opaque=%d\n", debugstr_client_surface(client), opaque);
        if (wayland_client_surface_set_opaque_region(surface, opaque))
            wl_display_flush(process_wayland.wl_display);
    }
}

/**********************************************************************
 *          wayland_surface_ensure_contents
 *
 * Import any direct or child dmabuf content. Parent SHM contents normally come
 * from the real window surface expose path; child-below-parent composition uses
 * a transparent carrier when below-main content has no real parent buffer yet.
 */
void wayland_surface_ensure_contents(struct wayland_surface *surface,
                                     struct wayland_client_surface *client)
{
    (void)client;
    wayland_surface_update_hwnd_dmabufs(surface);
}

/**********************************************************************
 *          wayland_surface_set_title
 */
void wayland_surface_set_title(struct wayland_surface *surface, LPCWSTR text)
{
    DWORD text_len;
    DWORD utf8_count;
    char *utf8 = NULL;

    assert(wayland_surface_is_toplevel(surface));

    TRACE("surface=%p hwnd=%p text='%s'\n",
          surface, surface->hwnd, wine_dbgstr_w(text));

    text_len = (lstrlenW(text) + 1) * sizeof(WCHAR);

    if (!RtlUnicodeToUTF8N(NULL, 0, &utf8_count, text, text_len) &&
        (utf8 = malloc(utf8_count)))
    {
        RtlUnicodeToUTF8N(utf8, utf8_count, &utf8_count, text, text_len);
        xdg_toplevel_set_title(surface->xdg_toplevel, utf8);
    }

    free(utf8);
}

/**********************************************************************
 *          wayland_surface_set_icon_buffer
 */
void wayland_surface_set_icon_buffer(struct wayland_surface *surface, UINT type, const ICONINFO *ii)
{
    struct wayland_shm_buffer *icon_buf;
    HDC hDC;

    if (!process_wayland.xdg_toplevel_icon_manager_v1) return;

    assert(ii);

    TRACE("surface=%p type=%x ii=%p\n", surface, type, ii);

    hDC = NtGdiCreateCompatibleDC(0);
    icon_buf = wayland_shm_buffer_from_color_bitmaps(hDC, ii->hbmColor, ii->hbmMask, TRUE);
    NtGdiDeleteObjectApp(hDC);

    if (surface->big_icon_buffer && type == ICON_BIG)
    {
        wayland_shm_buffer_unref(surface->big_icon_buffer);
        surface->big_icon_buffer = NULL;
    }
    else if (surface->small_icon_buffer && type != ICON_BIG)
    {
        wayland_shm_buffer_unref(surface->small_icon_buffer);
        surface->small_icon_buffer = NULL;
    }

    if (icon_buf)
    {
        if (type == ICON_BIG) surface->big_icon_buffer = icon_buf;
        else surface->small_icon_buffer = icon_buf;
    }
}

/**********************************************************************
 *          wayland_surface_assign_icon
 */
void wayland_surface_assign_icon(struct wayland_surface *surface)
{
    if (!process_wayland.xdg_toplevel_icon_manager_v1) return;

    assert(wayland_surface_is_toplevel(surface));

    TRACE("surface=%p\n", surface);

    if (surface->xdg_toplevel_icon)
    {
        xdg_toplevel_icon_manager_v1_set_icon(process_wayland.xdg_toplevel_icon_manager_v1,
                                              surface->xdg_toplevel, NULL);
        xdg_toplevel_icon_v1_destroy(surface->xdg_toplevel_icon);
        surface->xdg_toplevel_icon = NULL;
    }

    if (surface->big_icon_buffer)
    {
        surface->xdg_toplevel_icon =
            xdg_toplevel_icon_manager_v1_create_icon(process_wayland.xdg_toplevel_icon_manager_v1);

        /* FIXME: what to do with scale ? */
        xdg_toplevel_icon_v1_add_buffer(surface->xdg_toplevel_icon,
                                        surface->big_icon_buffer->wl_buffer, 1);
        if (surface->small_icon_buffer)
        {
            xdg_toplevel_icon_v1_add_buffer(surface->xdg_toplevel_icon,
                                            surface->small_icon_buffer->wl_buffer, 1);
        }

        xdg_toplevel_icon_v1_set_name(surface->xdg_toplevel_icon, "");

        xdg_toplevel_icon_manager_v1_set_icon(process_wayland.xdg_toplevel_icon_manager_v1,
                                              surface->xdg_toplevel, surface->xdg_toplevel_icon);
    }
}

UINT32 wayland_alpha_multiplier(BYTE alpha, UINT flags)
{
    return (flags & LWA_ALPHA) ? (UINT32_MAX / 0xff) * alpha : UINT32_MAX;
}

void wayland_surface_set_opacity(struct wayland_surface *surface, BYTE alpha, UINT flags)
{
    surface->alpha_multiplier = wayland_alpha_multiplier(alpha, flags);
    wayland_surface_sync_alpha(surface);
    wayland_surface_commit_pending_state(surface);
    wl_display_flush(process_wayland.wl_display);
}

void wayland_surface_inhibit_idle(struct wayland_surface *surface, BOOL inhibit)
{
    if (!process_wayland.idle_manager || !surface->xdg_toplevel) return;
    if (inhibit && !surface->idle_inhibitor)
        surface->idle_inhibitor = zwp_idle_inhibit_manager_v1_create_inhibitor(
                process_wayland.idle_manager, surface->wl_surface);
    else if (!inhibit && surface->idle_inhibitor)
    {
        zwp_idle_inhibitor_v1_destroy(surface->idle_inhibitor);
        surface->idle_inhibitor = NULL;
    }
}

static BOOL use_inhibit(void)
{
    static int enabled = -1;

    if (enabled == -1)
    {
        const char *env = getenv("WAYLANDDRV_SHORTCUT_INHIBIT");
        enabled = env && atoi(env);
    }

    return enabled;
}

void wayland_surface_shortcut_control(struct wayland_surface *surface, BOOL inhibit)
{
    BOOL should_inhibit = inhibit && use_inhibit();

    if (!process_wayland.zwp_keyboard_shortcuts_inhibit_manager_v1) return;

    if (should_inhibit)
    {
        if (!surface->zwp_keyboard_shortcuts_inhibitor_v1)
        {
            surface->zwp_keyboard_shortcuts_inhibitor_v1 =
                zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
                    process_wayland.zwp_keyboard_shortcuts_inhibit_manager_v1,
                    surface->wl_surface, process_wayland.seat.wl_seat);
            /* dont create a listener since we dont care
             * if the shortcuts are actually inhibited or not */
        }
    }
    else if (surface->zwp_keyboard_shortcuts_inhibitor_v1)
    {
        zwp_keyboard_shortcuts_inhibitor_v1_destroy(
            surface->zwp_keyboard_shortcuts_inhibitor_v1);
        surface->zwp_keyboard_shortcuts_inhibitor_v1 = NULL;
    }
}
