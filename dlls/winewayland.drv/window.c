/*
 * Wayland window handling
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
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "waylanddrv.h"

#include "wine/debug.h"
#include "wine/hwnd_dmabuf.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);
WINE_DECLARE_DEBUG_CHANNEL(dmabuf);


static int wayland_win_data_cmp_rb(const void *key,
                                   const struct rb_entry *entry)
{
    HWND key_hwnd = (HWND)key; /* cast to work around const */
    const struct wayland_win_data *entry_win_data =
        RB_ENTRY_VALUE(entry, const struct wayland_win_data, entry);

    if (key_hwnd < entry_win_data->hwnd) return -1;
    if (key_hwnd > entry_win_data->hwnd) return 1;
    return 0;
}

static pthread_mutex_t win_data_mutex;
static struct rb_tree win_data_rb = { wayland_win_data_cmp_rb };
static BOOL window_surface_has_hwnd_dmabuf_content(HWND hwnd);

static const WCHAR frameless_window_prop[] =
    {'_','_','w','i','n','e','_','w','i','n','3','2','u','_','f','r','a','m','e','l','e','s','s',0};
static const WCHAR layer_menu_hwnd_prop[] =
    {'_','_','w','i','n','e','_','w','a','y','l','a','n','d','_','l','a','y','e','r','_','m','e','n','u',0};
static const WCHAR layer_menu_restore_hwnd_prop[] =
    {'_','_','w','i','n','e','_','w','a','y','l','a','n','d','_','l','a','y','e','r','_','m','e','n','u','_','r','e','s','t','o','r','e',0};
static const WCHAR emptyW[] = {0};

static BOOL get_client_rect_in_toplevel(HWND hwnd, HWND toplevel, RECT *rect)
{
    UINT dpi;

    SetRectEmpty(rect);
    if (!toplevel || hwnd == toplevel) return FALSE;
    dpi = NtUserGetWinMonitorDpi(hwnd, MDT_RAW_DPI);
    if (!NtUserGetClientRect(hwnd, rect, dpi)) return FALSE;
    NtUserMapWindowPoints(hwnd, toplevel, (POINT *)rect, 2, dpi);
    return TRUE;
}

static WCHAR *copy_window_text(LPCWSTR text)
{
    size_t size = (lstrlenW(text) + 1) * sizeof(*text);
    WCHAR *copy;

    if ((copy = malloc(size))) memcpy(copy, text, size);
    return copy;
}

static WCHAR *get_window_text(HWND hwnd)
{
    WCHAR text[1024];

    if (!NtUserInternalGetWindowText(hwnd, text, ARRAY_SIZE(text))) text[0] = 0;
    return copy_window_text(text);
}

/***********************************************************************
 *           wayland_win_data_create
 *
 * Create a data window structure for an existing window.
 */
static struct wayland_win_data *wayland_win_data_create(HWND hwnd, const struct window_rects *rects)
{
    struct wayland_win_data *data;
    struct rb_entry *rb_entry;
    USEROBJECTFLAGS desktop_flags;
    HDESK desktop;
    HWND parent;

    /* Don't create win data for desktop or HWND_MESSAGE windows. */
    if (!(parent = NtUserGetAncestor(hwnd, GA_PARENT))) return NULL;
    if (parent != NtUserGetDesktopWindow() && !NtUserGetAncestor(parent, GA_PARENT))
        return NULL;

    if (!(data = calloc(1, sizeof(*data)))) return NULL;

    data->hwnd = hwnd;
    /* A window remains on its owning thread's desktop for its lifetime. */
    desktop = NtUserGetThreadDesktop(NtUserGetWindowThread(hwnd, NULL));
    if (NtUserGetObjectInformation(desktop, UOI_FLAGS, &desktop_flags, sizeof(desktop_flags), NULL))
        data->virtual_desktop = !!(desktop_flags.dwFlags & DF_WINE_VIRTUAL_DESKTOP);
    data->toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    data->owner = NtUserGetWindowRelative(hwnd, GW_OWNER);
    data->window_text = get_window_text(hwnd);
    data->style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    data->exstyle = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);
    data->frameless = NtUserGetProp(hwnd, frameless_window_prop) != NULL;
    data->layered_attribs_set = NtUserGetLayeredWindowAttributes(
        hwnd, NULL, &data->layered_alpha, &data->layered_flags);
    if (!data->layered_attribs_set) data->layered_flags = 0;
    data->alpha_multiplier = wayland_alpha_multiplier(data->layered_alpha,
                                                       data->layered_flags);
    data->client_rect_in_toplevel_valid =
        get_client_rect_in_toplevel(hwnd, data->toplevel,
                                    &data->client_rect_in_toplevel);
    data->rects = *rects;
    data->ime_enabled = FALSE;
    data->num_ime_children = 0;

    pthread_mutex_lock(&win_data_mutex);

    /* Check that another thread hasn't already created the wayland_win_data. */
    if ((rb_entry = rb_get(&win_data_rb, hwnd)))
    {
        free(data->window_text);
        free(data);
        return RB_ENTRY_VALUE(rb_entry, struct wayland_win_data, entry);
    }

    rb_put(&win_data_rb, hwnd, &data->entry);

    TRACE("hwnd=%p\n", data->hwnd);

    return data;
}

/***********************************************************************
 *           wayland_win_data_destroy
 */
static void wayland_win_data_destroy(struct wayland_win_data *data)
{
    struct wayland_client_surface *stashed_client = data->stashed_client;
    struct wayland_shm_buffer *window_contents = data->window_contents;
    struct wayland_output *fullscreen_output = data->application_fullscreen_output;

    TRACE("hwnd=%p\n", data->hwnd);

    rb_remove(&win_data_rb, &data->entry);

    /* Keep direct-surface ownership changes serialized with Vulkan release.
     * Release client references after unlocking to preserve lock ordering. */
    if (data->wayland_surface) wayland_surface_destroy(data->wayland_surface);

    pthread_mutex_unlock(&win_data_mutex);
    if (fullscreen_output) wayland_output_release(fullscreen_output);
    if (stashed_client) client_surface_release(&stashed_client->client);
    if (window_contents) wayland_shm_buffer_unref(window_contents);
    free(data->window_text);
    free(data->pending_activation_token);
    free(data);
}

/***********************************************************************
 *           wayland_win_data_get
 *
 * Lock and return the data structure associated with a window.
 */
struct wayland_win_data *wayland_win_data_get_nolock(HWND hwnd)
{
    struct rb_entry *entry;

    if ((entry = rb_get(&win_data_rb, hwnd)))
        return RB_ENTRY_VALUE(entry, struct wayland_win_data, entry);
    return NULL;
}

struct wayland_win_data *wayland_win_data_get(HWND hwnd)
{
    struct wayland_win_data *data;

    pthread_mutex_lock(&win_data_mutex);
    if ((data = wayland_win_data_get_nolock(hwnd))) return data;
    pthread_mutex_unlock(&win_data_mutex);
    return NULL;
}

void wayland_win_data_lock(void)
{
    pthread_mutex_lock(&win_data_mutex);
}

void wayland_win_data_unlock(void)
{
    pthread_mutex_unlock(&win_data_mutex);
}

/***********************************************************************
 *           wayland_win_data_release
 *
 * Release the data returned by wayland_win_data_get.
 */
void wayland_win_data_release(struct wayland_win_data *data)
{
    assert(data);
    pthread_mutex_unlock(&win_data_mutex);
}

static void wayland_win_data_queue_state_update(struct wayland_win_data *data,
                                                UINT state_cmd, const RECT *rect)
{
    data->state_update_cmd = state_cmd;
    data->state_update_swp_flags = 0;
    data->state_update_rect = *rect;
    data->state_update_foreground = NULL;
}

static const RECT *wayland_win_data_configure_surface_rect(
    const struct wayland_win_data *data)
{
    RECT fullscreen_rect;

    if (wayland_win_data_get_fullscreen_rect(data, TRUE, &fullscreen_rect) ||
        (wayland_win_data_is_fullscreen(data) &&
         (data->style & (WS_CAPTION | WS_THICKFRAME))))
        return &data->rects.client;
    return &data->rects.visible;
}

static BOOL wayland_win_data_configure_state_applied(const struct wayland_win_data *data)
{
    const struct wayland_surface *surface = data->wayland_surface;

    if (!data->configure_state_serial || !surface ||
        surface->processing.serial != data->configure_state_serial)
        return FALSE;

    return !!(surface->processing.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) ==
           !!(data->style & WS_MAXIMIZE);
}

static RECT wayland_win_data_configure_window_rect(const struct wayland_win_data *data,
                                                   int width, int height)
{
    const RECT *surface_rect = wayland_win_data_configure_surface_rect(data);
    RECT rect;

    /* Configure sizes describe the xdg window geometry selected in get_config. */
    SetRect(&rect, surface_rect->left, surface_rect->top,
            surface_rect->left + width, surface_rect->top + height);
    if (!IsRectEmpty(&rect))
    {
        rect.left += data->rects.window.left - surface_rect->left;
        rect.top += data->rects.window.top - surface_rect->top;
        rect.right += data->rects.window.right - surface_rect->right;
        rect.bottom += data->rects.window.bottom - surface_rect->bottom;
    }
    return rect;
}

static void wayland_win_data_update_restore_rect(struct wayland_win_data *data,
                                                 DWORD style,
                                                 const struct window_rects *rects)
{
    if ((style & WS_MINIMIZE) || IsRectEmpty( &rects->window )) return;
    if (IsRectEmpty( &rects->client )) return;
    if (!wayland_output_layout_intersects_rect( &rects->window )) return;

    data->restore_rect = rects->window;
    data->restore_rect_valid = TRUE;
}

static BOOL wayland_window_style_allows_fullscreen(DWORD style)
{
    /* Custom-decorated applications may combine WS_POPUP with the complete
     * overlapped-window style while sizing an ordinary window to the monitor. */
    if ((style & (WS_POPUP | WS_OVERLAPPEDWINDOW)) ==
        (WS_POPUP | WS_OVERLAPPEDWINDOW))
        return FALSE;
    if (!(style & WS_POPUP) &&
        (style & (WS_MAXIMIZE | WS_THICKFRAME)) == (WS_MAXIMIZE | WS_THICKFRAME))
        return FALSE;
    if (!(style & (WS_CAPTION | WS_THICKFRAME))) return TRUE;
    return (style & WS_POPUP) && !(style & WS_MAXIMIZE);
}

static BOOL wayland_win_data_preserves_fullscreen(const struct wayland_win_data *data,
                                                  const struct window_rects *rects,
                                                  DWORD style, UINT swp_flags)
{
    /* A desktop refresh sends unchanged window-state updates before output
     * reconciliation can move the HWND into the newly accepted layout.
     * Preserve the application request, not a target inferred from its old
     * rectangle. Only our own position update waives the geometry check.
     * Style and visibility changes are always reconsidered. */
    return data->is_fullscreen && style == data->style &&
           wayland_window_style_allows_fullscreen(style) &&
           !(style & WS_MINIMIZE) && !(swp_flags & SWP_HIDEWINDOW) &&
           (data->updating_output ||
            (EqualRect(&data->rects.window, &rects->window) &&
             EqualRect(&data->rects.client, &rects->client)));
}

static BOOL wayland_window_matches_display_mode(const struct window_rects *rects,
                                                RECT *fullscreen_rect)
{
    MONITORINFOEXW monitor_info = {.cbSize = sizeof(monitor_info)};
    DEVMODEW mode = {.dmSize = sizeof(mode)};
    UNICODE_STRING device;
    HMONITOR monitor;
    UINT context;
    DWORD index;
    BOOL ret = FALSE;

    if (!EqualRect(&rects->window, &rects->client) || IsRectEmpty(&rects->client))
        return FALSE;

    context = NtUserSetThreadDpiAwarenessContext(NTUSER_DPI_PER_MONITOR_AWARE);
    monitor = NtUserMonitorFromRect(&rects->client, MONITOR_DEFAULTTONULL);
    if (!monitor || !NtUserGetMonitorInfo(monitor, (MONITORINFO *)&monitor_info))
        goto done;
    if (rects->client.left != monitor_info.rcMonitor.left ||
        rects->client.top != monitor_info.rcMonitor.top)
        goto done;

    RtlInitUnicodeString(&device, monitor_info.szDevice);
    for (index = 0; NtUserEnumDisplaySettings(&device, index, &mode, 0); index++)
    {
        if (mode.dmPelsWidth != rects->client.right - rects->client.left ||
            mode.dmPelsHeight != rects->client.bottom - rects->client.top)
            continue;
        *fullscreen_rect = monitor_info.rcMonitor;
        TRACE("display mode %ux%u at %d,%d selects fullscreen target %s\n",
              mode.dmPelsWidth, mode.dmPelsHeight, rects->client.left,
              rects->client.top, wine_dbgstr_rect(fullscreen_rect));
        ret = TRUE;
        break;
    }

done:
    NtUserSetThreadDpiAwarenessContext(context);
    return ret;
}

static BOOL wayland_win_data_get_requested_fullscreen_rect(const struct wayland_win_data *data,
                                                           BOOL active, RECT *rect)
{
    struct wayland_surface *surface = data->wayland_surface;

    if (data->client_surface &&
        wayland_client_surface_get_fullscreen_rect(data->client_surface, active, rect))
        return TRUE;
    if (!data->virtual_desktop || !data->is_fullscreen ||
        !wayland_window_style_allows_fullscreen(data->style))
    {
        /* A removed target ends its output claim, not fullscreen intent. The
         * cached rectangle belongs to the old layout and cannot select a new
         * output. Presentation may still follow a surviving entered output. */
        return data->is_fullscreen &&
               (data->has_present_rect || wayland_window_style_allows_fullscreen(data->style)) &&
               data->application_fullscreen_output &&
               wayland_output_get_layout_rect(data->application_fullscreen_output->wl_output, rect);
    }

    /* Virtual desktop coordinates do not identify a physical output. Present
     * without resizing Win32 geometry, keeping an existing fullscreen target
     * or starting on the configured primary output. */
    if (surface && surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
        surface->fullscreen_requested &&
        wayland_output_get_layout_rect(surface->requested_output, rect))
        return TRUE;
    return wayland_output_get_primary_rect(rect);
}

/* An explicit Vulkan monitor remains application-owned. Compositor placement
 * is an observation, not permission to replace its fullscreen claim. */
static BOOL wayland_win_data_has_fixed_output(const struct wayland_win_data *data, BOOL active)
{
    struct wayland_client_surface *client = data->client_surface;
    struct wayland_fullscreen_request *request;

    if (!client || list_empty(&client->fullscreen_requests)) return FALSE;
    if (!active)
    {
        request = LIST_ENTRY(list_tail(&client->fullscreen_requests),
                             struct wayland_fullscreen_request, entry);
        return !request->invalid && request->target == VULKAN_SURFACE_FULLSCREEN_TARGET_FIXED;
    }
    LIST_FOR_EACH_ENTRY(request, &client->fullscreen_requests, struct wayland_fullscreen_request, entry)
        if (request->owner == client->fullscreen_active_owner)
            return !request->invalid && request->target == VULKAN_SURFACE_FULLSCREEN_TARGET_FIXED;
    return FALSE;
}

/* win32u expands the visible rect to the whole output and centers the
 * scaled client inside it. Keep both rectangles through fullscreen configures. */
static BOOL wayland_win_data_has_fullscreen_bars(const struct wayland_win_data *data)
{
    const struct window_rects *rects = &data->rects;
    RECT intersection;

    return data->is_fullscreen && !data->application_fullscreen &&
           !data->virtual_desktop && !data->has_present_rect &&
           !(data->style & (WS_CAPTION | WS_THICKFRAME)) &&
           (!data->client_surface || list_empty(&data->client_surface->fullscreen_requests)) &&
           EqualRect(&rects->window, &rects->client) && !EqualRect(&rects->visible, &rects->client) &&
           intersect_rect(&intersection, &rects->visible, &rects->client) &&
           EqualRect(&intersection, &rects->client);
}

BOOL wayland_win_data_get_fullscreen_rect(const struct wayland_win_data *data,
                                          BOOL active, RECT *rect)
{
    struct wayland_surface *surface = data->wayland_surface;

    if (wayland_win_data_has_fullscreen_bars(data)) return FALSE;
    if (!wayland_win_data_get_requested_fullscreen_rect(data, active, rect))
    {
        if (!data->is_fullscreen || (!data->has_present_rect &&
            !wayland_window_style_allows_fullscreen(data->style)) ||
            !surface || !surface->presentation_output)
            return FALSE;
        return wayland_output_get_layout_rect(surface->presentation_output->wl_output, rect);
    }
    if (!wayland_win_data_has_fixed_output(data, active) && surface &&
        surface->presentation_output)
        wayland_output_get_layout_rect(surface->presentation_output->wl_output, rect);
    return TRUE;
}

static BOOL wayland_win_data_has_fixed_fullscreen_size(const struct wayland_win_data *data,
                                                       BOOL active)
{
    RECT rect;

    return data->virtual_desktop || data->has_present_rect || wayland_win_data_has_fullscreen_bars(data) ||
           (data->client_surface &&
            wayland_client_surface_get_fullscreen_rect(data->client_surface, active, &rect));
}

BOOL wayland_win_data_get_presentation_rect(const struct wayland_win_data *data,
                                            BOOL active, RECT *rect)
{
    struct wayland_output *output;
    RECT target_rect = {0};
    BOOL fullscreen = wayland_win_data_get_fullscreen_rect(data, active, &target_rect);

    /* Output identity selects an origin, not the size of an ordinary window.
     * A configure may resize it before the compositor sends surface.enter. */
    if (fullscreen && !wayland_win_data_has_fixed_fullscreen_size(data, active))
    {
        target_rect.right = target_rect.left + data->rects.client.right - data->rects.client.left;
        target_rect.bottom = target_rect.top + data->rects.client.bottom - data->rects.client.top;
    }

    if (!data->has_present_rect)
    {
        if (fullscreen) *rect = target_rect;
        return fullscreen;
    }

    /* A Vulkan fullscreen request selects its output directly. Otherwise use
     * the output selected by the HWND, while keeping the D3DKMT request intact. */
    if (fullscreen)
    {
        *rect = target_rect;
        return TRUE;
    }
    if (!IsRectEmpty(&data->rects.client) &&
        (output = wayland_output_for_rect(&data->rects.client, rect, NULL)))
    {
        wayland_output_release(output);
        return TRUE;
    }

    *rect = data->present_rect;
    return TRUE;
}

BOOL wayland_win_data_is_fullscreen(const struct wayland_win_data *data)
{
    DWORD style = data->style;
    RECT rect;

    if (wayland_win_data_get_fullscreen_rect(data, TRUE, &rect))
        return TRUE;

    if (!data->is_fullscreen) return FALSE;
    if (data->has_present_rect) return TRUE;
    return wayland_window_style_allows_fullscreen(style);
}

static BOOL wayland_win_data_retargets_fullscreen(const struct wayland_win_data *data,
                                                  const struct window_rects *new_rects,
                                                  DWORD style, UINT swp_flags,
                                                  RECT *fullscreen_rect)
{
    struct wayland_surface *surface = data->wayland_surface;
    struct wayland_output *new_output;
    BOOL ret = FALSE;

    if ((swp_flags & SWP_HIDEWINDOW) || (style & WS_MINIMIZE)) return FALSE;
    if (!data->application_fullscreen ||
        !wayland_window_style_allows_fullscreen(style) ||
        !surface || surface->role != WAYLAND_SURFACE_ROLE_TOPLEVEL)
        return FALSE;
    if (!(surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
        return FALSE;

    if (!EqualRect(&new_rects->window, &new_rects->client)) return FALSE;
    if (!(new_output = wayland_output_for_rect(&new_rects->client,
                                                fullscreen_rect, NULL)))
        return FALSE;

    ret = new_rects->client.left == fullscreen_rect->left &&
          new_rects->client.top == fullscreen_rect->top &&
          !EqualRect(fullscreen_rect, &data->application_fullscreen_rect);

    wayland_output_release(new_output);
    return ret;
}

BOOL wayland_win_data_covers_virtual_screen(const struct wayland_win_data *data)
{
    RECT intersection, virtual_screen = NtUserGetVirtualScreenRect(MDT_RAW_DPI);
    RECT rect = wayland_win_data_has_fullscreen_bars(data) ? data->rects.visible : data->rects.client;

    if (!data->virtual_desktop)
        wayland_win_data_get_presentation_rect(data, TRUE, &rect);

    intersect_rect(&intersection, &rect, &virtual_screen);
    return EqualRect(&intersection, &virtual_screen);
}

static RECT wayland_win_data_get_shm_source(const struct wayland_win_data *data,
                                            BOOL application_fullscreen, BOOL fullscreen)
{
    RECT buffer_rect = data->has_present_rect ? data->present_rect : data->rects.visible;
    RECT source = buffer_rect;

    if (!data->has_present_rect &&
        (application_fullscreen ||
         (fullscreen && (data->style & (WS_CAPTION | WS_THICKFRAME)))))
        source = data->rects.client;
    OffsetRect(&source, -buffer_rect.left, -buffer_rect.top);
    return source;
}

static RECT map_virtual_overlay_rect(const struct wayland_win_data *data,
                                      const struct wayland_window_config *parent, RECT rect)
{
    double scale_x = (double)(parent->client_rect.right - parent->client_rect.left) /
                    parent->virtual_size.cx;
    double scale_y = (double)(parent->client_rect.bottom - parent->client_rect.top) /
                    parent->virtual_size.cy;

    OffsetRect(&rect, data->client_rect_in_toplevel.left - data->rects.client.left,
               data->client_rect_in_toplevel.top - data->rects.client.top);
    rect.left = parent->client_rect.left + round(rect.left * scale_x);
    rect.right = parent->client_rect.left + round(rect.right * scale_x);
    rect.top = parent->client_rect.top + round(rect.top * scale_y);
    rect.bottom = parent->client_rect.top + round(rect.bottom * scale_y);
    return rect;
}

/* Caller holds win_data_mutex. A recreated root has a new surface serial,
 * even if it still represents the same HWND. */
struct wayland_win_data *wayland_win_data_get_mapped_backdrop(const struct wayland_win_data *host)
{
    struct wayland_win_data *backdrop;
    struct wayland_surface *surface;

    if (!host || !host->fullscreen_backdrop || !host->wayland_surface) return NULL;
    if (!(backdrop = wayland_win_data_get_nolock(host->fullscreen_backdrop))) return NULL;
    surface = backdrop->wayland_surface;
    if (!surface || surface->role != WAYLAND_SURFACE_ROLE_SUBSURFACE || !surface->wl_subsurface ||
        !surface->window.visible || surface->toplevel_hwnd != host->hwnd ||
        surface->parent_serial != host->wayland_surface->serial)
        return NULL;
    return backdrop;
}

static RECT get_fullscreen_backdrop_rect(const struct wayland_win_data *data, const RECT *root_rect)
{
    struct wayland_win_data *backdrop;
    RECT output, intersection;

    if (!(data->style & (WS_MINIMIZE | WS_CAPTION | WS_THICKFRAME)) &&
        (backdrop = wayland_win_data_get_mapped_backdrop(data)) &&
        wayland_win_data_get_fullscreen_rect(backdrop, TRUE, &output) &&
        EqualRect(&backdrop->wayland_surface->window.rect, &output) &&
        intersect_rect(&intersection, &output, root_rect) && EqualRect(&intersection, root_rect))
        return output;

    return (RECT){0};
}

static void wayland_win_data_get_config(struct wayland_win_data *data,
                                        struct wayland_window_config *conf)
{
    struct wayland_win_data *owner;
    const struct wayland_window_config *parent = NULL;
    enum wayland_surface_config_state window_state = 0;
    DWORD style = data->style, exstyle = data->exstyle;
    RECT presentation_rect, fullscreen_rect;
    BOOL has_presentation_rect =
        wayland_win_data_get_presentation_rect(data, TRUE, &presentation_rect);
    BOOL application_fullscreen =
        wayland_win_data_get_fullscreen_rect(data, TRUE, &fullscreen_rect);
    BOOL fullscreen = wayland_win_data_is_fullscreen(data);

    if (data->virtual_desktop && data->subsurface_parent && data->client_rect_in_toplevel_valid &&
        (owner = wayland_win_data_get_nolock(data->subsurface_parent)) && owner->wayland_surface &&
        owner->wayland_surface->window.virtual_size.cx && owner->wayland_surface->window.virtual_size.cy)
        parent = &owner->wayland_surface->window;

    conf->minimized = style & WS_MINIMIZE;
    /* The Win32 iconic rect is not compositor geometry. */
    if (!conf->minimized || IsRectEmpty(&conf->rect))
    {
        if (conf->minimized && data->restore_rect_valid)
        {
            conf->rect = data->restore_rect;
            conf->window_rect = data->restore_rect;
            conf->client_rect = data->restore_rect;
        }
        else if (parent)
        {
            /* Owned panels share their owner's presentation transform, including
             * panels that in turn host windows from another process. */
            conf->rect = map_virtual_overlay_rect(data, parent, data->rects.visible);
            conf->window_rect = map_virtual_overlay_rect(data, parent, data->rects.window);
            conf->client_rect = map_virtual_overlay_rect(data, parent, data->rects.client);
        }
        else if (has_presentation_rect)
        {
            conf->rect = presentation_rect;
            conf->window_rect = presentation_rect;
            conf->client_rect = presentation_rect;
        }
        else
        {
            conf->rect = data->rects.visible;
            conf->window_rect = data->rects.window;
            conf->client_rect = data->rects.client;
        }

        /* Keep framed fullscreen extents out of the Wayland geometry. */
        if (!conf->minimized && !parent && !has_presentation_rect && fullscreen &&
            (style & (WS_CAPTION | WS_THICKFRAME)))
        {
            conf->rect = data->rects.client;
            conf->window_rect = data->rects.client;
            conf->client_rect = data->rects.client;
        }

        conf->shm_source = wayland_win_data_get_shm_source(data, application_fullscreen,
                                                           fullscreen);
    }

    TRACE("window=%s shm_source=%s style=%#x exstyle=%#x\n",
          wine_dbgstr_rect(&conf->rect), wine_dbgstr_rect(&conf->shm_source), style, exstyle);

    conf->backdrop_rect = get_fullscreen_backdrop_rect(data, &conf->rect);
    fullscreen |= !IsRectEmpty(&conf->backdrop_rect);
    if (conf->minimized)
    {
        window_state = 0;
    }
    else if (fullscreen)
    {
        if ((style & WS_MAXIMIZE) && (style & WS_CAPTION) == WS_CAPTION)
            window_state = WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
        else
            window_state = WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;
    }
    else if (style & WS_MAXIMIZE)
    {
        window_state = WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED;
    }

    conf->resizeable = (style & WS_THICKFRAME) && !fullscreen;
    conf->state = window_state;
    conf->managed = data->managed;
    conf->preserve_fullscreen_size = !IsRectEmpty(&conf->backdrop_rect) ||
                                     wayland_win_data_has_fixed_fullscreen_size(data, TRUE);
    conf->virtual_size.cx = conf->virtual_size.cy = 0;
    if (data->virtual_desktop && !conf->minimized &&
        (parent || (has_presentation_rect && (window_state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))) &&
        !IsRectEmpty(&data->rects.client))
    {
        conf->virtual_size.cx = data->rects.client.right - data->rects.client.left;
        conf->virtual_size.cy = data->rects.client.bottom - data->rects.client.top;
    }
}

static void reapply_cursor_clipping(void)
{
    RECT rect;
    UINT context = NtUserSetThreadDpiAwarenessContext(NTUSER_DPI_PER_MONITOR_AWARE);
    if (NtUserGetClipCursor(&rect)) NtUserClipCursor(&rect);
    NtUserSetThreadDpiAwarenessContext(context);
}

static BOOL should_keep_toplevel_mapped(struct wayland_surface *surface,
                                        DWORD style, BOOL explicitly_hidden)
{
    if (!surface || surface->role != WAYLAND_SURFACE_ROLE_TOPLEVEL) return FALSE;
    if (explicitly_hidden) return FALSE;
    if (!(style & WS_MINIMIZE))
    {
        /* A fullscreen toplevel is placed by the compositor. After output
         * removal its Win32 origin may be outside the new layout until enter.
         * Keep it mapped so the replacement configure can be acknowledged. */
        return !(style & WS_VISIBLE) ||
               (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) ||
               (surface->processing.serial &&
                (surface->processing.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)) ||
               (surface->queued.serial &&
                (surface->queued.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN));
    }

    return !surface->current.caps ||
           (surface->current.caps & WAYLAND_SURFACE_WM_CAPS_MINIMIZE);
}

static BOOL window_or_root_minimized(struct wayland_win_data *data)
{
    struct wayland_win_data *root_data;

    if (data->style & WS_MINIMIZE) return TRUE;
    if (!data->toplevel || data->toplevel == data->hwnd) return FALSE;
    root_data = wayland_win_data_get_nolock(data->toplevel);
    return root_data && (root_data->style & WS_MINIMIZE);
}

/* The caller holds win_data_mutex. Direct WSI can borrow a toplevel only when
 * it is the sole attached client surface, since the borrowed wl_surface cannot
 * also carry the parent state required by another client subsurface. */
BOOL wayland_toplevel_has_other_client_surface(HWND toplevel,
                                               struct wayland_client_surface *client)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_client_surface *other = data->client_surface;

        if (other && other != client && other->toplevel == toplevel && other->wl_subsurface)
            return TRUE;
    }
    return FALSE;
}

static void invalidate_direct_toplevel(struct wayland_surface *surface)
{
    struct wayland_client_surface *client = surface->direct_client;

    if (!client || !client->direct_host_surface || !ReadAcquire(&client->direct_toplevel)) return;
    client_surface_invalidate_presentation_once(&client->client,
                                                &client->direct_toplevel_invalidated);
}

/* Caller holds win_data_mutex. */
BOOL wayland_toplevel_has_visible_child_surface(HWND toplevel)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_surface *surface = data->wayland_surface;

        if (data->hwnd == toplevel || data->toplevel != toplevel ||
            !data->visible || IsRectEmpty(&data->rects.visible) || !surface)
            continue;
        if (surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE ||
            surface->role == WAYLAND_SURFACE_ROLE_POPUP)
            return TRUE;
    }
    return FALSE;
}

/* Caller holds win_data_mutex. */
void wayland_surface_invalidate_attached_clients(HWND hwnd, struct wl_surface *parent)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_client_surface *client = data->client_surface;

        if (!client || !client->wl_subsurface) continue;
        if (client->toplevel != hwnd || client->toplevel_wl_surface != parent) continue;

        client_surface_invalidate_presentation(&client->client);
    }
}

static BOOL is_menu_popup_candidate_style(DWORD style, DWORD exstyle)
{
    if (!(style & WS_POPUP)) return FALSE;
    if ((style & WS_CAPTION) == WS_CAPTION) return FALSE;
    if (style & WS_SYSMENU) return FALSE;
    if (exstyle & WS_EX_APPWINDOW) return FALSE;
    return TRUE;
}

static BOOL is_notification_popup(DWORD style, DWORD exstyle, HWND owner, BOOL shown_without_activation)
{
    const DWORD required = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;

    return shown_without_activation && !owner && (style & WS_POPUP) &&
           !(style & (WS_CHILD | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU)) &&
           (exstyle & required) == required && !(exstyle & WS_EX_APPWINDOW);
}

static BOOL should_defer_unanchored_menu_popup(DWORD style, DWORD exstyle,
                                               BOOL fullscreen, BOOL has_owner)
{
    if (!has_owner) return FALSE;
    if (!(exstyle & WS_EX_TOOLWINDOW)) return FALSE;
    if (fullscreen) return FALSE;
    return is_menu_popup_candidate_style(style, exstyle);
}

/* Bind positioned layered windows to their owner's surface tree. */
static HWND get_owned_overlay_owner(HWND hwnd, HWND owner, DWORD style, DWORD exstyle)
{
    HWND host = owner;

    if (!host || host == hwnd || host == NtUserGetDesktopWindow()) return NULL;
    if (!(style & WS_POPUP) || (style & WS_CAPTION) == WS_CAPTION ||
        !(style & WS_SYSMENU))
        return NULL;
    if (!(exstyle & WS_EX_LAYERED) || (exstyle & WS_EX_APPWINDOW))
        return NULL;

    host = NtUserGetAncestor(host, GA_ROOT);
    if (!host || host == hwnd || host == NtUserGetDesktopWindow()) return NULL;
    if ((DWORD)(ULONG_PTR)NtUserQueryWindow(host, WindowProcess) != GetCurrentProcessId())
        return NULL;
    return host;
}

static BOOL popup_needs_subsurface(const struct wayland_win_data *owner, BOOL helper, const RECT *rect)
{
    struct wayland_surface *parent = owner->wayland_surface;
    const RECT *bounds = &parent->window.rect;
    int left, right, top, bottom;

    /* A helper can switch roles when its owner moves. An xdg_popup child
     * would prevent replacing the parent's role while the child is mapped. */
    if (owner->popup_anchor && (wayland_surface_is_popup(parent) ||
                                 parent->role == WAYLAND_SURFACE_ROLE_SUBSURFACE))
        return TRUE;

    if (!helper || !parent->xdg_surface) return FALSE;

    /* xdg_positioner requires an overlap or a shared edge. A single corner
     * isn't enough. Compare the visible surfaces, excluding frame margins. */
    left = max(rect->left, bounds->left);
    right = min(rect->right, bounds->right);
    top = max(rect->top, bounds->top);
    bottom = min(rect->bottom, bounds->bottom);
    return left > right || top > bottom || (left == right && top == bottom);
}

/* Caller holds win_data_mutex. */
static void refresh_subsurface_windows(HWND owner, BOOL wake_unbound, BOOL moved)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_surface *surface;

        /* A popup on another thread may have refreshed before its owner. */
        if (wake_unbound && data->pending_popup_owner == owner)
        {
            struct wayland_win_data *parent = wayland_win_data_get_nolock(owner);
            if (parent && parent->wayland_surface && parent->wayland_surface->xdg_surface)
            {
                if (NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0))
                    data->pending_popup_owner = NULL;
                continue;
            }
        }

        /* An owned popup can stay at the same screen position while its
         * owner moves. Re-evaluate the attachment on the popup thread. */
        if (moved && data->popup_anchor == owner && data->visible)
        {
            NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
            continue;
        }
        if (data->subsurface_parent != owner) continue;
        /* An inferred host may move, hide or change its own presentation
         * parent without a position notification for this window. */
        if (data->subsurface_below_parent && wake_unbound)
        {
            NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
            continue;
        }
        data->client_rect_in_toplevel_valid =
            get_client_rect_in_toplevel(data->hwnd, owner,
                                        &data->client_rect_in_toplevel);
        surface = data->wayland_surface;
        if (surface && surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE)
        {
            if (data->virtual_desktop) wayland_win_data_get_config(data, &surface->window);
            wayland_surface_reconfigure(surface);
            if (data->virtual_desktop)
            {
                wayland_surface_commit_pending_state(surface);
                refresh_subsurface_windows(data->hwnd, FALSE, FALSE);
            }
        }
        else if (wake_unbound)
            NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
    }
}

/* Caller holds win_data_mutex. */
static void queue_subsurface_updates(HWND owner)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        if (data->subsurface_parent == owner)
            NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
    }
}

static void wayland_surface_update_state_toplevel(struct wayland_surface *surface,
                                                 const struct wayland_win_data *data);

static BOOL wayland_win_data_create_wayland_surface(struct wayland_win_data *data,
                                                    struct wayland_surface *toplevel_surface,
                                                    struct wayland_surface *owner_surface,
                                                    const struct wayland_layer_config *layer,
                                                    struct window_surface *window_surface,
                                                    BOOL has_menu_popup_owner,
                                                    BOOL subsurface_window,
                                                    BOOL foreground,
                                                    BOOL *initial_state_committed)
{
    struct wayland_client_surface *client = data->client_surface;
    struct wayland_surface *parent_surface, *surface;
    enum wayland_surface_role role;
    BOOL visible, layer_set, keep_toplevel_mapped, fullscreen_target_active;
    BOOL first_show_minimized;
    BOOL recreate_surface = FALSE;
    BOOL server_decor = FALSE;
    DWORD exstyle = data->exstyle;
    DWORD style = data->style;

    TRACE("hwnd=%p\n", data->hwnd);

    *initial_state_committed = FALSE;

    surface = data->wayland_surface;

    if (data->external_host)
    {
        if (client && client_surface_suspend_presentation(&client->client, TRUE))
        {
            TRACE("deferring external hosting for hwnd=%p while a present is active\n", data->hwnd);
            return TRUE;
        }
        if (client) wayland_client_surface_attach(client, NULL);
        if (surface)
        {
            data->wayland_surface = NULL;
            wayland_surface_destroy(surface);
        }
        return TRUE;
    }

    layer_set = !(exstyle & WS_EX_LAYERED) || data->layered_attribs_set;
    visible = !data->explicitly_hidden && ((style & WS_VISIBLE) == WS_VISIBLE);

    /* if a window is layered and visible but doesn't have attributes set,
     * that only delays when it gets mapped: it doesn't cause the window to get unmapped. */
    if (!surface || !surface->window.visible)
        visible = visible && layer_set;

    keep_toplevel_mapped = !subsurface_window && !owner_surface && !layer->kind &&
                           !toplevel_surface && should_keep_toplevel_mapped(
                                   surface, style, data->explicitly_hidden);
    fullscreen_target_active = surface && surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
                               surface->fullscreen_requested &&
                               wayland_output_get_layout_rect(surface->requested_output, NULL);
    /* An initially iconic window has no toplevel yet to preserve. Its
     * off-screen Win32 coordinates must not prevent its first mapping. */
    first_show_minimized = (style & WS_MINIMIZE) && (!surface || !surface->role);
    if (keep_toplevel_mapped)
        visible = TRUE;

    /* Cloaking suppresses presentation, not Win32 visibility or painting. */
    if (NtUserIsWindowPresentationCloaked(data->hwnd)) visible = FALSE;

    if (visible && !subsurface_window && !owner_surface && layer->kind != WAYLAND_LAYER_MENU && !toplevel_surface &&
        !wayland_output_layout_intersects_rect(&data->rects.window) &&
        !keep_toplevel_mapped && !fullscreen_target_active && !first_show_minimized)
        visible = FALSE;

    /* If the toplevel has no observable area, make it roleless. */
    if (!visible || (subsurface_window && !toplevel_surface)) role = WAYLAND_SURFACE_ROLE_NONE;
    else if (owner_surface) role = WAYLAND_SURFACE_ROLE_POPUP;
    else if (layer->kind && !IsRectEmpty(&data->rects.window)) role = WAYLAND_SURFACE_ROLE_LAYER;
    else if (toplevel_surface) role = WAYLAND_SURFACE_ROLE_SUBSURFACE;
    else if (!client && should_defer_unanchored_menu_popup(style, exstyle,
                                                           data->is_fullscreen,
                                                           has_menu_popup_owner))
        role = WAYLAND_SURFACE_ROLE_NONE;
    else if (!IsRectEmpty(&data->rects.window)) role = WAYLAND_SURFACE_ROLE_TOPLEVEL;
    else role = WAYLAND_SURFACE_ROLE_NONE;

    /* A layer's output and namespace are fixed when the role is created.
     * The initial commit must also be on a surface with no previous buffer. */
    if (role == WAYLAND_SURFACE_ROLE_LAYER && surface)
        recreate_surface = surface->role == WAYLAND_SURFACE_ROLE_NONE ||
                           (surface->role == WAYLAND_SURFACE_ROLE_LAYER &&
                            (!surface->zwlr_layer_surface_v1 || surface->layer_output != layer->output ||
                             surface->layer_kind != layer->kind));

    /* A new popup parent starts a new branch. Reusing the old wl_surface
     * can attach children to the retired branch until the compositor has
     * removed it from its popup tree. */
    if (role == WAYLAND_SURFACE_ROLE_POPUP && surface && surface->role == role &&
        surface->popup_parent != owner_surface)
        recreate_surface = TRUE;

    /* Keep frame callbacks reachable until registered native presentation returns. */
    if (client && surface && surface->role != WAYLAND_SURFACE_ROLE_NONE &&
        (surface->role != role || recreate_surface) &&
        client_surface_suspend_presentation(&client->client, TRUE))
    {
        TRACE("deferring role change for hwnd=%p while a present is active\n", data->hwnd);
        return TRUE;
    }

    parent_surface = owner_surface ? owner_surface : toplevel_surface;
    if (parent_surface &&
        (role == WAYLAND_SURFACE_ROLE_POPUP || role == WAYLAND_SURFACE_ROLE_SUBSURFACE) &&
        wayland_surface_has_external_commit_owner(parent_surface))
        invalidate_direct_toplevel(parent_surface);

    if (recreate_surface)
    {
        if (client) wayland_client_surface_attach(client, NULL);
        wayland_surface_destroy(data->wayland_surface);
        data->wayland_surface = NULL;
        surface = NULL;
    }

    /* we can temporarily clear the role of a surface but cannot assign a different one after it's set */
    if (surface && role && surface->role && surface->role != role)
    {
        /* Destruction detaches the surface's clients without entering win32u's
         * surface list under win_data_mutex. They are reattached by the normal
         * client update after WindowPosChanged.
         */
        data->wayland_surface = NULL;
        wayland_surface_destroy(surface);
    }

    if (!(surface = data->wayland_surface) &&
        !(surface = wayland_surface_create(data->hwnd, data->layered_alpha,
                                           data->layered_flags)))
        return FALSE;

    surface->ensured_contents = WAYLAND_SURFACE_NOT_ENSURED;

    if (!wayland_win_data_is_fullscreen(data) &&
        !EqualRect(&data->rects.visible, &data->rects.window)
        && !data->frameless
        && is_decoration_enabled(style, exstyle))
    {
        server_decor = TRUE;
    }

    surface->window.visible = visible;
    wayland_win_data_get_config(data, &surface->window);

    /* If the window is a visible toplevel make it a wayland
     * xdg_toplevel. Otherwise keep it role-less to avoid polluting the
     * compositor with empty xdg_toplevels. */
    switch (role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
        if (surface->role && !wayland_surface_unmap(surface)) return FALSE;
        break;
    case WAYLAND_SURFACE_ROLE_POPUP:
        wayland_surface_make_popup(surface, owner_surface);
        break;
    case WAYLAND_SURFACE_ROLE_LAYER:
        wayland_surface_make_layer(surface, &data->rects.window, layer);
        break;
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
        wayland_surface_make_subsurface(surface, toplevel_surface);
        break;
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        if (wayland_surface_make_toplevel(surface, server_decor, data->owner,
                                          data->window_text ? data->window_text : emptyW))
        {
            /* Send initial state before the empty commit that requests the
             * first configure. */
            wayland_surface_update_state_toplevel(surface, data);
            wayland_surface_commit(surface);
            wl_display_flush(process_wayland.wl_display);
            *initial_state_committed = TRUE;
        }
        break;
    }

    if (client)
    {
        if (role == WAYLAND_SURFACE_ROLE_NONE)
        {
            client_surface_suspend_presentation(&client->client, FALSE);
            wayland_client_surface_attach(client, NULL);
        }
        else if (!window_or_root_minimized(data))
        {
            wayland_client_surface_attach(client, data->hwnd);
            client_surface_resume_presentation(&client->client);
        }
    }
    wayland_surface_sync_window_regions(surface, window_surface, data->exstyle);

    TRACE("hwnd=%p surface=%p=>%p\n", data->hwnd, data->wayland_surface, surface);
    data->wayland_surface = surface;
    if (role == WAYLAND_SURFACE_ROLE_TOPLEVEL)
        wayland_activation_apply_pending(data, foreground);
    return TRUE;
}

static BOOL wayland_surface_has_pending_state(struct wayland_surface *surface,
                                              enum wayland_surface_config_state state)
{
    if (surface->queued.serial && (surface->queued.state & state)) return TRUE;
    if (surface->processing.serial && (surface->processing.state & state)) return TRUE;
    return FALSE;
}

static void wayland_surface_update_state_toplevel(struct wayland_surface *surface,
                                                 const struct wayland_win_data *data)
{
    const struct wayland_window_config *window = &surface->window;
    const RECT *rect = &window->rect;
    BOOL processing_config = surface->processing.serial;
    BOOL configure_requested = FALSE;

    TRACE("hwnd=%p window_state=%#x %s->state=%#x\n",
          surface->hwnd, window->state,
          processing_config ? "processing" : "current",
          processing_config ? surface->processing.state : surface->current.state);

    /* update the parent here as well to ensure that its not stale if the owner is updated
     * with no new contents comitted or state change */
    wayland_surface_update_toplevel_parent(surface);

    /* set_minimized is a one-shot request. */
    if (!window->minimized) surface->comitted.minimized = FALSE;

    /* If we are not processing a compositor configure, use the latest Win32
     * window state to update the Wayland state. */
    if (!processing_config)
    {
        /* While fullscreen is owned by the compositor, maximization is
         * its restore state. For app fullscreen, follow the Win32 target. */
        BOOL keep_maximized = (surface->fullscreen_requested ? window->state : surface->current.state) &
                              WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;

        /* A compositor toggle owns the extent until the app chooses a
         * different size or supplies an explicit presentation target. */
        if (surface->current.compositor_fullscreen && !window->minimized &&
            (window->preserve_fullscreen_size ||
             !wayland_surface_config_is_compatible(&surface->current, *rect, window->state, FALSE)))
            surface->current.compositor_fullscreen = FALSE;

        if (!window->minimized && !surface->current.compositor_fullscreen &&
            !(window->state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
            !surface->current.fullscreen_unset &&
            (surface->fullscreen_requested ||
             (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)))
        {
            xdg_toplevel_unset_fullscreen(surface->xdg_toplevel);
            surface->current.fullscreen_unset = TRUE;
            wayland_surface_shortcut_control(surface, FALSE);
            surface->requested_output = NULL;
            surface->fullscreen_requested = FALSE;
            configure_requested = TRUE;
        }

        /* Some compositors ignore unmaximize while fullscreen. */
        if (!window->minimized && !keep_maximized &&
            !(window->state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED))
        {
            xdg_toplevel_unset_maximized(surface->xdg_toplevel);
            configure_requested = TRUE;
        }

        if ((window->state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            !(surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) &&
            !wayland_surface_has_pending_state(surface,
                                               WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED))
        {
            xdg_toplevel_set_maximized(surface->xdg_toplevel);
            configure_requested = TRUE;
        }
        if (!surface->current.compositor_fullscreen && !data->restoring_from_fullscreen &&
            (window->state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
        {
            struct wayland_output *output = NULL;
            struct wl_output *wl_output = NULL;
            RECT requested_rect;

            /* Send application intent, not the presentation rectangle derived
             * from enter/leave. Otherwise observing B after requesting A would
             * turn into another fullscreen request and fight compositor policy. */
            if (wayland_win_data_get_requested_fullscreen_rect(data, TRUE, &requested_rect))
                output = wayland_output_for_rect(&requested_rect, NULL, NULL);
            else if (!IsRectEmpty(&window->backdrop_rect))
                output = wayland_output_for_rect(&window->backdrop_rect, NULL, NULL);
            else if (surface->presentation_output && surface->fullscreen_requested)
                wl_output = (struct wl_output *)surface->requested_output;
            else
                output = wayland_output_for_rect(rect, NULL, NULL);
            if (output)
                wl_output = output->wl_output;

            if (surface->fullscreen_requested && surface->requested_output == wl_output)
                goto skip_fullscreen;

            if (surface->fullscreen_requested ||
                (surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
            {
                xdg_toplevel_unset_fullscreen(surface->xdg_toplevel);
                configure_requested = TRUE;
            }

            surface->current.fullscreen_unset = FALSE;
            xdg_toplevel_set_fullscreen(surface->xdg_toplevel, wl_output);
            wayland_surface_shortcut_control(surface, TRUE);
            surface->requested_output = wl_output;
            surface->fullscreen_requested = TRUE;
            configure_requested = TRUE;

        skip_fullscreen:
            if (output) wayland_output_release(output);
        }
        if (configure_requested)
        {
            int width = 0, height = 0;

            /* Publish a fixed restore size only for a windowed placement.
             * Equal limits can prevent the compositor from maximizing. */
            if (surface->current.fullscreen_unset && !window->resizeable &&
                !(window->state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) && !IsRectEmpty(rect))
                wayland_surface_get_surface_size(surface, *rect, &width, &height);
            xdg_toplevel_set_min_size(surface->xdg_toplevel, width, height);
            xdg_toplevel_set_max_size(surface->xdg_toplevel, width, height);
            wayland_surface_mark_pending_commit(surface);
            if (width && height) wayland_surface_commit_pending_state(surface);
            memset(&surface->toplevel_size_limits, 0, sizeof(surface->toplevel_size_limits));
        }
    }
    else
    {
        /* Keep compositor configures authoritative until promotion. */
        surface->processing.processed = TRUE;
    }
}

static void wayland_win_data_update_wayland_state(struct wayland_win_data *data)
{
    struct wayland_surface *surface = data->wayland_surface;

    if (!surface) return;

    switch (surface->role)
    {
    case WAYLAND_SURFACE_ROLE_NONE:
    /* popups do not have any state to update */
    case WAYLAND_SURFACE_ROLE_SUBSURFACE:
    case WAYLAND_SURFACE_ROLE_POPUP:
    case WAYLAND_SURFACE_ROLE_LAYER:
        break;
    case WAYLAND_SURFACE_ROLE_TOPLEVEL:
        if (!surface->xdg_surface) break; /* surface role has been cleared */
        wayland_surface_update_state_toplevel(surface, data);
        break;
    }

    /* Also retry parent state deferred until an invalidated host present ends. */
    if (wayland_surface_has_external_commit_owner(surface))
        wayland_surface_commit_pending_state(surface);
    wl_display_flush(process_wayland.wl_display);
}

void wayland_win_data_refresh_fullscreen(struct wayland_win_data *data)
{
    if (!data->wayland_surface) return;
    wayland_win_data_get_config(data, &data->wayland_surface->window);
    wayland_win_data_update_wayland_state(data);
    if (data->virtual_desktop)
    {
        refresh_subsurface_windows(data->hwnd, FALSE, FALSE);
        wl_display_flush(process_wayland.wl_display);
    }
}

static void refresh_backdrop_host(struct wayland_win_data *host)
{
    struct wayland_surface *surface = host->wayland_surface;
    RECT rect;

    if (!surface || !wayland_surface_is_toplevel(surface)) return;
    rect = get_fullscreen_backdrop_rect(host, &surface->window.rect);
    if (EqualRect(&rect, &surface->window.backdrop_rect)) return;
    wayland_win_data_refresh_fullscreen(host);
    if (wayland_surface_reconfigure(surface)) wayland_surface_commit_pending_state(surface);
}

static BOOL is_managed(HWND hwnd)
{
    struct wayland_win_data *data = wayland_win_data_get(hwnd);
    BOOL ret = data && data->managed;
    if (data) wayland_win_data_release(data);
    return ret;
}

static HWND *build_hwnd_list(HWND parent)
{
    NTSTATUS status;
    HWND *list;
    ULONG count = 128;

    for (;;)
    {
        if (!(list = malloc(count * sizeof(*list)))) return NULL;
        status = NtUserBuildHwndList(0, parent, !!parent, 0, 0, count, list, &count);
        if (!status) return list;
        free(list);
        if (status != STATUS_BUFFER_TOO_SMALL) return NULL;
    }
}

/* An ancestor's move, visibility change or reparenting changes descendant
 * state without sending WindowPosChanged to those descendants. Refresh their
 * snapshots before win32u updates client surfaces. Query Win32 state without
 * win_data_mutex held, preserving the user lock -> driver lock ordering. */
static void refresh_child_window_state(HWND parent)
{
    struct wayland_win_data *data;
    HWND *list, hwnd, toplevel;
    RECT client_rect;
    BOOL visible, rect_valid;
    UINT i;

    if (!NtUserGetWindowRelative(parent, GW_CHILD)) return;
    if (!(list = build_hwnd_list(parent))) return;

    for (i = 0; list[i] != HWND_BOTTOM; i++)
    {
        hwnd = list[i];
        toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
        visible = NtUserIsWindowVisible(hwnd);
        rect_valid = get_client_rect_in_toplevel(hwnd, toplevel, &client_rect);

        if (!(data = wayland_win_data_get(hwnd))) continue;
        data->toplevel = toplevel;
        data->visible = visible && !data->explicitly_hidden;
        data->client_rect_in_toplevel = client_rect;
        data->client_rect_in_toplevel_valid = rect_valid;
        wayland_win_data_release(data);
    }

    free(list);
}

static BOOL has_owned_popups(HWND hwnd)
{
    HWND *list;
    UINT i;
    BOOL ret = FALSE;

    if (!(list = build_hwnd_list(NULL))) return FALSE;

    for (i = 0; list[i] != HWND_BOTTOM; i++)
    {
        if (list[i] == hwnd) break;  /* popups are always above owner */
        if (NtUserGetWindowRelative(list[i], GW_OWNER) != hwnd) continue;
        if ((ret = is_managed(list[i]))) break;
    }

    free(list);
    return ret;
}

BOOL wayland_is_popup_menu_class(HWND hwnd)
{
    static const WCHAR popup_menu_classW[] = {'#','3','2','7','6','8',0};
    WCHAR buffer[16];
    UNICODE_STRING name;
    INT len;

    name.Buffer = buffer;
    name.MaximumLength = sizeof(buffer);
    if (!(len = NtUserGetClassName(hwnd, FALSE, &name))) return FALSE;
    return len == sizeof(popup_menu_classW) / sizeof(WCHAR) - 1 &&
           !memcmp(name.Buffer, popup_menu_classW, len * sizeof(WCHAR));
}

static HWND layer_menu_restore_fg;

static HWND get_layer_menu_hwnd(void)
{
    return NtUserGetProp(NtUserGetDesktopWindow(), layer_menu_hwnd_prop);
}

static BOOL same_window_process(HWND hwnd, HWND other)
{
    DWORD pid = 0, other_pid = 0;

    if (!hwnd || !other) return FALSE;
    NtUserGetWindowThread(hwnd, &pid);
    NtUserGetWindowThread(other, &other_pid);
    return pid && pid == other_pid;
}

static HWND get_layer_menu_restore_target(HWND menu)
{
    HWND foreground;

    if (layer_menu_restore_fg && NtUserIsWindow(layer_menu_restore_fg) &&
        same_window_process(layer_menu_restore_fg, menu))
        return layer_menu_restore_fg;

    foreground = NtUserGetForegroundWindow();
    if (foreground && foreground != menu && NtUserIsWindow(foreground) &&
        same_window_process(foreground, menu))
        return foreground;

    return NULL;
}

void wayland_set_layer_menu_hwnd(HWND hwnd)
{
    HWND desktop = NtUserGetDesktopWindow();
    HWND restore = get_layer_menu_restore_target(hwnd);

    NtUserSetProp(desktop, layer_menu_hwnd_prop, hwnd);
    if (restore)
        NtUserSetProp(desktop, layer_menu_restore_hwnd_prop, restore);
    else
        NtUserRemoveProp(desktop, layer_menu_restore_hwnd_prop);
}

void wayland_clear_layer_menu_hwnd(HWND hwnd)
{
    HWND desktop = NtUserGetDesktopWindow();

    if (!hwnd || NtUserGetProp(desktop, layer_menu_hwnd_prop) == hwnd)
    {
        NtUserRemoveProp(desktop, layer_menu_hwnd_prop);
        NtUserRemoveProp(desktop, layer_menu_restore_hwnd_prop);
    }
}

BOOL wayland_is_layer_menu_hwnd(HWND hwnd)
{
    return hwnd && get_layer_menu_hwnd() == hwnd;
}

static HWND get_layer_menu_restore_hwnd(HWND menu)
{
    HWND desktop = NtUserGetDesktopWindow();
    HWND restore;

    if (NtUserGetProp(desktop, layer_menu_hwnd_prop) != menu) return NULL;
    restore = NtUserGetProp(desktop, layer_menu_restore_hwnd_prop);
    return restore && NtUserIsWindow(restore) ? restore : NtUserGetDesktopWindow();
}

void wayland_cancel_layer_menu(HWND hwnd)
{
    HWND desktop = NtUserGetDesktopWindow();
    HWND menu = hwnd ? hwnd : NtUserGetProp(desktop, layer_menu_hwnd_prop);
    HWND restore;

    if (!menu) return;

    restore = get_layer_menu_restore_hwnd(menu);
    TRACE("dismissing layer menu %p restore %p\n", menu, restore);
    NtUserPostMessage(menu, WM_WAYLAND_SET_FOREGROUND, TRUE, (LPARAM)restore);
}

void wayland_cancel_layer_menu_if_needed(HWND hwnd)
{
    HWND menu = get_layer_menu_hwnd();

    if (!menu) return;
    if (hwnd && (hwnd == menu ||
                 NtUserGetAncestor(hwnd, GA_ROOT) == menu ||
                 NtUserGetAncestor(hwnd, GA_ROOTOWNER) == menu))
        return;

    wayland_cancel_layer_menu(menu);
}

static inline HWND get_active_window(void)
{
    GUITHREADINFO info;
    info.cbSize = sizeof(info);
    return NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) ? info.hwndActive : 0;
}

/***********************************************************************
 *		is_window_managed
 *
 * Check if a given window should be managed
 */
/* Owned, caption-less popups (menus, dropdowns, tooltips) become xdg_popups
 * anchored to their owner. A Wayland toplevel has no client-set position. */
static struct wayland_surface *get_surface_parent(struct wayland_surface *surface)
{
    struct wayland_win_data *data;

    if (!surface) return NULL;
    if (wayland_surface_is_popup(surface)) return surface->popup_parent;
    if (surface->role != WAYLAND_SURFACE_ROLE_SUBSURFACE) return NULL;
    data = wayland_win_data_get_nolock(surface->toplevel_hwnd);
    return data ? data->wayland_surface : NULL;
}

/* Check mixed popup/subsurface trees too. Positional hints do not establish
 * the acyclic hierarchy guaranteed by a real Win32 parent. */
static BOOL has_surface_parent_cycle(HWND hwnd, struct wayland_surface *parent)
{
    struct wayland_surface *fast = parent;

    while (parent)
    {
        if (parent->hwnd == hwnd) return TRUE;
        parent = get_surface_parent(parent);
        fast = get_surface_parent(get_surface_parent(fast));
        if (parent && parent == fast) return TRUE;
    }
    return FALSE;
}

/* Caption-less, sysmenu-less popups are menu-like transient windows. When they
 * have an owner, force them unmanaged so they become xdg_popups, not
 * compositor-positioned toplevels. */
BOOL wayland_is_menu_popup_candidate(HWND hwnd)
{
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    DWORD exstyle = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);

    return is_menu_popup_candidate_style(style, exstyle);
}

/* Positive means hwnd is above other, negative below, zero unknown. */
static int get_window_z_order(HWND hwnd, HWND other)
{
    HWND *list;
    unsigned int i;
    int order = 0, result = 0;

    if (!(list = build_hwnd_list(NULL))) return 0;
    for (i = 0; list[i] != HWND_BOTTOM; i++)
    {
        if (list[i] == hwnd)
        {
            if (order) { result = order; break; }
            order = 1;
        }
        else if (list[i] == other)
        {
            if (order) { result = order; break; }
            order = -1;
        }
    }
    free(list);
    return result;
}

static HWND get_popup_owner(HWND hwnd, HWND owner_hint)
{
    HWND owner = NtUserGetWindowRelative(hwnd, GW_OWNER);
    HWND ancestor;

    if (NtUserGetAncestor(hwnd, GA_ROOT) != hwnd) return NULL;

    if (!owner) owner = owner_hint;
    if (!owner || owner == hwnd || owner == NtUserGetDesktopWindow() ||
        !NtUserIsWindow(owner))
        return NULL;

    owner = NtUserGetAncestor(owner, GA_ROOT);
    if (!owner || owner == hwnd || owner == NtUserGetDesktopWindow() ||
        !NtUserIsWindow(owner))
        return NULL;
    if ((DWORD)(ULONG_PTR)NtUserQueryWindow(owner, WindowProcess) != GetCurrentProcessId())
        return NULL;

    /* A positional hint must not put a window below one of its own popups. */
    for (ancestor = owner; ancestor; ancestor = NtUserGetWindowRelative(ancestor, GW_OWNER))
    {
        ancestor = NtUserGetAncestor(ancestor, GA_ROOT);
        if (!ancestor || ancestor == hwnd) return NULL;
    }

    return owner;
}

static HWND get_captured_popup_owner(HWND hwnd)
{
    GUITHREADINFO info = { .cbSize = sizeof(info) };
    DWORD tid = NtUserGetWindowThread(hwnd, NULL);

    if (!tid || !NtUserGetGUIThreadInfo(tid, &info) || info.hwndCapture != hwnd) return NULL;
    return info.hwndActive != hwnd ? info.hwndActive : NULL;
}

void WAYLAND_SetCapture(HWND hwnd, UINT flags)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    HWND owner = NULL;

    if (!hwnd || !(data = wayland_win_data_get(hwnd))) return;
    /* Some controls show their list before taking capture. Keep its parent
     * until it is hidden, including when capture is released to select an item. */
    if (data->shown_without_activation && !data->capture_popup_owner &&
        (surface = data->wayland_surface) && wayland_surface_is_layer(surface) &&
        surface->layer_kind == WAYLAND_LAYER_NOTIFICATION)
    {
        uint32_t serial = wayland_activation_get_input_serial(hwnd);

        /* Taking capture in response to a click on the toast itself leaves it in place. */
        if (!serial || serial == surface->layer_initial_input_serial)
            data->capture_popup_owner = owner = get_captured_popup_owner(hwnd);
    }
    wayland_win_data_release(data);
    if (owner) NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
}

/* SetWindowPos can explicitly stack an unowned tool window under its host.
 * Retain that relationship across position-only updates while they are still
 * adjacent. An application may pass any hWndInsertAfter with SWP_NOZORDER. */
static HWND get_backdrop_parent(HWND hwnd, HWND insert_after, UINT flags, HWND previous)
{
    struct wayland_win_data *host;
    HWND parent = previous;

    if (!(flags & SWP_NOZORDER) || (flags & WINE_SWP_STACKED_AFTER)) parent = insert_after;
    if (!parent || NtUserGetWindowRelative(hwnd, GW_HWNDPREV) != parent) return NULL;
    if (!(host = wayland_win_data_get(parent))) return NULL;
    if (host->toplevel != parent || host->subsurface_parent || host->external_host ||
        host->virtual_desktop || (host->style & WS_CHILD) || (host->exstyle & WS_EX_TOOLWINDOW) ||
        ((host->style & WS_DISABLED) && parent != previous))
        parent = NULL;
    wayland_win_data_release(host);
    return parent;
}

/* Caller holds win_data_mutex. A host can move across an inferred popup in
 * Z-order without a position notification for that popup. NOZORDER updates
 * do not schedule this again. Include hints which were previously rejected. */
static void queue_inferred_popup_updates(HWND changed)
{
    struct wayland_win_data *data;

    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        if (data->hwnd == changed || data->owner || !data->visible ||
            (data->toplevel != data->hwnd && !data->subsurface_parent) ||
            !is_menu_popup_candidate_style(data->style, data->exstyle))
            continue;
        /* The host-specific refresh already notified these windows. */
        if (data->subsurface_below_parent && data->subsurface_parent == changed) continue;
        NtUserPostMessage(data->hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
    }
}

BOOL wayland_is_menu_popup(HWND hwnd)
{
    if (!wayland_is_menu_popup_candidate(hwnd)) return FALSE;
    return get_popup_owner(hwnd, NULL) != NULL;
}

HWND wayland_keyboard_get_focus_owner(HWND hwnd)
{
    HWND owner;

    /* Win32 menus retain their owner's focus, even when a Wayland popup grab
     * moves keyboard focus to the menu. Use the HWND ownership so this also
     * works after popup_done has destroyed the Wayland role. */
    while (wayland_is_popup_menu_class(hwnd) && !wayland_is_layer_menu_hwnd(hwnd) &&
           (owner = get_popup_owner(hwnd, NULL)))
        hwnd = owner;

    return hwnd;
}

BOOL wayland_window_has_popup_grab(HWND hwnd)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface, *popup;
    BOOL grabbed = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    if ((surface = data->wayland_surface))
    {
        /* A nested grab requires a grab on each intervening popup. */
        grabbed = wayland_surface_is_popup(surface) && surface->xdg_popup_grabbed;
        LIST_FOR_EACH_ENTRY(popup, &surface->popup_children, struct wayland_surface, popup_entry)
        {
            if (popup->xdg_popup_grabbed)
            {
                grabbed = TRUE;
                break;
            }
        }
    }
    wayland_win_data_release(data);
    return grabbed;
}

static BOOL is_layer_shell_menu_popup(HWND hwnd)
{
    return wayland_is_menu_popup_candidate(hwnd) && wayland_is_popup_menu_class(hwnd);
}

static BOOL is_window_managed(HWND hwnd, HWND menu_popup_owner, UINT swp_flags, BOOL fullscreen)
{
    DWORD style, ex_style;

    /* child windows are not managed */
    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if ((style & (WS_CHILD|WS_POPUP)) == WS_CHILD) return FALSE;
    if (wayland_is_menu_popup_candidate(hwnd) && menu_popup_owner) return FALSE;
    /* activated windows are managed */
    if (!(swp_flags & (SWP_NOACTIVATE|SWP_HIDEWINDOW))) return TRUE;
    if (hwnd == get_active_window()) return TRUE;
    /* windows with caption are managed */
    if ((style & WS_CAPTION) == WS_CAPTION) return TRUE;
    /* windows with thick frame are managed */
    if (style & WS_THICKFRAME) return TRUE;
    if (style & WS_POPUP)
    {
        /* popup with sysmenu == caption are managed */
        if (style & WS_SYSMENU) return TRUE;
        /* full-screen popup windows are managed */
        if (fullscreen) return TRUE;
    }
    /* application windows are managed */
    ex_style = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);
    if (ex_style & WS_EX_APPWINDOW) return TRUE;
    /* windows that own popups are managed */
    if (has_owned_popups(hwnd)) return TRUE;
    /* default: not managed */
    return FALSE;
}

BOOL wayland_window_is_externally_hosted(HWND hwnd, HWND *host)
{
    HWND root = NtUserGetAncestor(hwnd, GA_ROOT), owner;
    DWORD process = GetCurrentProcessId(), owner_process;

    if (host) *host = NULL;
    while (root && (owner = NtUserGetWindowRelative(root, GW_OWNER)))
    {
        owner = NtUserGetAncestor(owner, GA_ROOT);
        if (!owner || owner == root || owner == NtUserGetDesktopWindow()) break;
        /* Ownership does not make an owned window follow its owner's visibility.
         * A hidden owner cannot host subsurfaces; keep this tree independent. */
        if (!NtUserIsWindowVisible(owner)) break;
        owner_process = (DWORD)(ULONG_PTR)NtUserQueryWindow(owner, WindowProcess);
        if (!owner_process) break;
        if (owner_process != process)
        {
            if (host) *host = owner;
            return TRUE;
        }
        root = owner;
    }
    return FALSE;
}

static void queue_external_host_updates(HWND hwnd, BOOL children)
{
    HWND *list, owner;
    UINT i;

    /* Owned roots re-evaluate their host and propagate a changed host through
     * their own trees. Do not wait for another process while changing roles. */
    if ((list = build_hwnd_list(NULL)))
    {
        for (i = 0; list[i] != HWND_BOTTOM; i++)
        {
            owner = NtUserGetWindowRelative(list[i], GW_OWNER);
            if (owner && NtUserGetAncestor(owner, GA_ROOT) == hwnd)
                NtUserPostMessage(list[i], WM_WINE_UPDATEWINDOWSTATE, 0, 0);
        }
        free(list);
    }

    /* Child surfaces use the root's owner chain too, including children in
     * other processes. Refresh them when that chain changes presentation host. */
    if (children && (list = build_hwnd_list(hwnd)))
    {
        for (i = 0; list[i] != HWND_BOTTOM; i++)
            NtUserPostMessage(list[i], WM_WINE_UPDATEWINDOWSTATE, 0, 0);
        free(list);
    }
}

BOOL wayland_window_get_effective_alpha(HWND hwnd, BYTE *alpha)
{
    struct wayland_win_data *data;
    BOOL ret;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    *alpha = 0xff;
    ret = !(data->exstyle & WS_EX_LAYERED) || data->layered_attribs_set;
    if (ret && (data->exstyle & WS_EX_LAYERED) && (data->layered_flags & LWA_ALPHA))
        *alpha = data->layered_alpha;
    wayland_win_data_release(data);
    return ret;
}

/***********************************************************************
 *           WAYLAND_DestroyWindow
 */
void WAYLAND_DestroyWindow(HWND hwnd)
{
    struct wayland_win_data *data, *parent;
    HWND host;

    TRACE("%p\n", hwnd);

    wayland_drag_cancel(hwnd);
    wayland_clipboard_destroy_window(hwnd);
    if (!(data = wayland_win_data_get(hwnd))) return;
    if (data->subsurface_below_parent && (parent = wayland_win_data_get_nolock(data->subsurface_parent)) &&
        parent->fullscreen_backdrop == hwnd)
    {
        parent->fullscreen_backdrop = NULL;
        refresh_backdrop_host(parent);
    }
    queue_subsurface_updates(hwnd);
    queue_inferred_popup_updates(hwnd);
    host = data->external_host;
    wayland_win_data_destroy(data);

    if (host) NtUserPostMessage(host, WM_WAYLAND_DMABUF_FRAME, 0, 0);
}

/***********************************************************************
 *           WAYLAND_WindowPosChanging
 */
BOOL WAYLAND_WindowPosChanging(HWND hwnd, UINT swp_flags, BOOL shaped, const struct window_rects *rects)
{
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    struct wayland_win_data *data = wayland_win_data_get(hwnd);

    TRACE("hwnd %p, swp_flags %04x, shaped %u, rects %s\n", hwnd, swp_flags, shaped, debugstr_window_rects(rects));

    if (!data)
    {
        /* Join the desktop's coordinate map before interpreting the first
         * Win32 rectangle, not after a surface has already been presented. */
        output_info_array_sync_shared_layout();
        if (!(data = wayland_win_data_create(hwnd, rects))) return FALSE;
    }
    wayland_win_data_update_restore_rect(data, style, rects);

    wayland_win_data_release(data);

    return TRUE;
}

/***********************************************************************
 *           WAYLAND_SetParent
 */
void WAYLAND_SetParent(HWND hwnd, HWND parent, HWND old_parent)
{
    HWND root = NtUserGetAncestor(parent, GA_ROOT);
    struct wayland_win_data *data;

    /* SetParent links the subtree at the top of its new siblings. The
     * following WindowPosChanged can therefore have SWP_NOZORDER set. */
    if (!root || root != NtUserGetAncestor(old_parent, GA_ROOT)) return;
    if (!(data = wayland_win_data_get(root))) return;
    if (data->wayland_surface) wayland_surface_restack_clients(data->wayland_surface);
    wayland_win_data_release(data);
}

/***********************************************************************
 *           WAYLAND_WindowPosChanged
 */
void WAYLAND_WindowPosChanged(HWND hwnd, HWND insert_after, HWND owner_hint, UINT swp_flags,
                              const struct window_rects *new_rects, struct window_surface *surface)
{
    HWND root = NtUserGetAncestor(hwnd, GA_ROOT), toplevel = root, owner = NULL, menu_popup_owner = NULL;
    struct wayland_surface *toplevel_surface = NULL, *owner_surface = NULL;
    struct wayland_client_surface *client;
    struct wayland_win_data *data, *toplevel_data, *owner_data;
    RECT client_rect_in_toplevel;
    HWND window_owner = NtUserGetWindowRelative(hwnd, GW_OWNER), capture_owner = NULL;
    DWORD style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    DWORD exstyle = NtUserGetWindowLongW(hwnd, GWL_EXSTYLE);
    BOOL frameless = NtUserGetProp(hwnd, frameless_window_prop) != NULL;
    BOOL client_rect_in_toplevel_valid;
    BOOL managed = FALSE, visible = NtUserIsWindowVisible(hwnd), fullscreen = swp_flags & WINE_SWP_FULLSCREEN;
    BOOL tray_menu = swp_flags & WINE_SWP_TRAY_MENU, notification = FALSE;
    BOOL continue_configure = FALSE;
    BOOL update_owned;
    BOOL update_inferred;
    BOOL owner_moved;
    BOOL foreground = NtUserGetForegroundWindow() == hwnd;
    HWND previous_host = NULL;
    HWND external_host = NULL;
    HWND subsurface_parent = NULL;
    HWND popup_anchor = NULL;
    HWND backdrop_parent = NULL, previous_backdrop_parent = NULL;
    BOOL subsurface_below_parent = FALSE;
    BOOL externally_hosted = wayland_window_is_externally_hosted(hwnd, &external_host);
    RECT present_rect = {0};
    BOOL has_present_rect;
    BOOL initial_state_committed = FALSE;
    BOOL application_fullscreen = FALSE;
    RECT application_fullscreen_rect = {0};
    struct wayland_layer_config layer = {0};
    BOOL preserve_fullscreen = FALSE;
    BOOL updating_output = FALSE;
    BOOL update_fullscreen_target = FALSE;

    if ((data = wayland_win_data_get(hwnd)))
    {
        if ((swp_flags & SWP_HIDEWINDOW) || !(swp_flags & SWP_NOACTIVATE))
        {
            data->shown_without_activation = FALSE;
            data->capture_popup_owner = NULL;
        }
        else if (swp_flags & SWP_SHOWWINDOW)
            data->shown_without_activation = TRUE;
        notification = !data->virtual_desktop && !tray_menu && surface && process_wayland.zwlr_layer_shell_v1 &&
                       is_notification_popup(style, exstyle, window_owner, data->shown_without_activation);
        if (notification)
        {
            if (!data->capture_popup_owner && ((swp_flags & SWP_SHOWWINDOW) || !data->wayland_surface ||
                !wayland_surface_is_layer(data->wayland_surface)))
                data->capture_popup_owner = get_captured_popup_owner(hwnd);
            capture_owner = data->capture_popup_owner;
        }
        if (data->subsurface_below_parent && (owner_data = wayland_win_data_get_nolock(data->subsurface_parent)) &&
            owner_data->fullscreen_backdrop == hwnd)
            previous_backdrop_parent = data->subsurface_parent;
        /* A corner hit on the backdrop must not turn the host into its popup. */
        if (owner_hint == data->fullscreen_backdrop) owner_hint = NULL;
        updating_output = data->updating_output;
        preserve_fullscreen = wayland_win_data_preserves_fullscreen(data, new_rects, style, swp_flags);
        /* The waiver belongs to this driver position update, not application
         * changes from the subsequent WM_WINDOWPOSCHANGED/WM_SIZE handlers. */
        data->updating_output = FALSE;
        data->restoring_from_fullscreen = FALSE;
        if (preserve_fullscreen)
        {
            fullscreen = data->is_fullscreen;
            application_fullscreen = data->application_fullscreen;
            application_fullscreen_rect = data->application_fullscreen_rect;
        }
        wayland_win_data_release(data);
    }

    /* Infer application fullscreen only when win32u has not supplied fullscreen intent. */
    if (!preserve_fullscreen && !fullscreen && hwnd == root && (style & WS_VISIBLE) &&
        !(style & WS_MINIMIZE) && !(swp_flags & SWP_HIDEWINDOW) &&
        wayland_window_style_allows_fullscreen(style))
    {
        application_fullscreen = wayland_window_matches_display_mode(
            new_rects, &application_fullscreen_rect);
        if (!application_fullscreen && (data = wayland_win_data_get(hwnd)))
        {
            application_fullscreen = wayland_win_data_retargets_fullscreen(
                data, new_rects, style, swp_flags, &application_fullscreen_rect);
            wayland_win_data_release(data);
        }
        fullscreen |= application_fullscreen;
    }
    has_present_rect = fullscreen && NtUserGetPresentRect(hwnd, &present_rect, -1);

    /* SetParent does not update WS_CHILD/WS_POPUP. Preserve the real parent
     * before considering popup owners or positional hints. */
    if (root == hwnd)
    {
        HWND popup_owner;

        if (!window_owner && (style & WS_DISABLED) && (exstyle & WS_EX_TOOLWINDOW) &&
            is_menu_popup_candidate_style(style, exstyle) &&
            (fullscreen || (previous_backdrop_parent && !(style & WS_VISIBLE))))
        {
            backdrop_parent = get_backdrop_parent(hwnd, insert_after, swp_flags, previous_backdrop_parent);
            subsurface_parent = backdrop_parent;
            subsurface_below_parent = !!backdrop_parent;
        }
        /* A captured list belongs to the active window. A desktop notification
         * can overlap a window without belonging to it. */
        notification = notification && !fullscreen && !wayland_is_popup_menu_class(hwnd);
        popup_owner = NULL;
        if (!backdrop_parent && (!notification || capture_owner))
            popup_owner = get_popup_owner(hwnd, notification ? capture_owner : owner_hint);
        if (popup_owner) notification = FALSE;

        /* xdg_popups always stack above their parent. Preserve the actual
         * Win32 order for inferred background helpers with a subsurface.
         * Keep the popup fallback when the order cannot be determined. */
        if (popup_owner && !window_owner && wayland_is_menu_popup_candidate(hwnd))
        {
            int order = get_window_z_order(hwnd, popup_owner);

            if (order < 0)
            {
                subsurface_parent = popup_owner;
                subsurface_below_parent = TRUE;
                popup_owner = NULL;
            }
        }

        /* Get the managed state with win_data unlocked, as is_window_managed
         * may need to query win_data information about other HWNDs and thus
         * acquire the lock itself internally. */
        menu_popup_owner = wayland_is_menu_popup_candidate(hwnd) ? popup_owner : NULL;
        managed = is_window_managed(hwnd, menu_popup_owner, swp_flags, fullscreen);
        if (!subsurface_parent)
            subsurface_parent = get_owned_overlay_owner(hwnd, window_owner, style, exstyle);
        if (subsurface_parent)
        {
            managed = FALSE;
            toplevel = subsurface_parent;
        }
        else if (tray_menu && surface && process_wayland.zwlr_layer_shell_v1)
        {
            managed = FALSE;
            toplevel = NULL;
            layer.kind = WAYLAND_LAYER_MENU;
        }
        else if (!managed && surface)
        {
            toplevel = NULL;
            owner = popup_owner;
            /* Subsurfaces cannot take keyboard focus or a popup grab. */
            if (window_owner && menu_popup_owner && (exstyle & WS_EX_NOACTIVATE) &&
                !wayland_is_popup_menu_class(hwnd))
                popup_anchor = owner;
            if (notification) layer.kind = WAYLAND_LAYER_NOTIFICATION;
            else if (owner && process_wayland.zwlr_layer_shell_v1 && is_layer_shell_menu_popup(hwnd))
                layer.kind = WAYLAND_LAYER_MENU;
        }
    }

    client_rect_in_toplevel_valid =
        get_client_rect_in_toplevel(hwnd, subsurface_parent ? subsurface_parent : root,
                                    &client_rect_in_toplevel);

    TRACE("hwnd %p toplevel %p window_owner %p role_owner %p owner_hint %p menu_owner %p "
          "new_rects %s after %p flags %08x\n",
          hwnd, toplevel, window_owner, owner, owner_hint, menu_popup_owner,
          debugstr_window_rects(new_rects), insert_after, swp_flags);

    if (!(data = wayland_win_data_get(hwnd))) return;
    previous_host = data->external_host;
    toplevel_data = toplevel && toplevel != hwnd ? wayland_win_data_get_nolock(toplevel) : NULL;
    toplevel_surface = toplevel_data ? toplevel_data->wayland_surface : NULL;
    owner_data = owner && owner != hwnd ? wayland_win_data_get_nolock(owner) : NULL;
    owner_surface = owner_data ? owner_data->wayland_surface : NULL;
    if (owner_surface && popup_needs_subsurface(owner_data, !!popup_anchor, &new_rects->visible))
    {
        toplevel = subsurface_parent = owner;
        toplevel_surface = owner_surface;
        owner_surface = NULL;
        layer.kind = WAYLAND_LAYER_NONE;
    }
    /* for it to be a popup, we need a valid xdg surface.
     * Demote to subsurface instead if this condition is not met. */
    data->pending_popup_owner = NULL;
    if (owner_surface && !owner_surface->xdg_surface)
    {
        /* if the window is unmanaged and the owner
         * is not visible, we cannot use a subsurface. */
        if (owner_surface->role != WAYLAND_SURFACE_ROLE_NONE)
        {
            toplevel_surface = owner_surface;
            data->pending_popup_owner = owner;
        }
        owner_surface = NULL;
    }
    if (owner_surface) layer.kind = WAYLAND_LAYER_NONE;
    /* Cycles can occur during some transition states.
     * They can be corrected the next time their position updates (after the toplevel gets its role)
     * otherwise these windows will remain as toplevels. */
    if (owner_surface && has_surface_parent_cycle(hwnd, owner_surface))
    {
        ERR("hwnd=%p owner=%p forms a cycle!\n", hwnd, owner);
        owner_surface = NULL;
    }
    if (toplevel_surface && has_surface_parent_cycle(hwnd, toplevel_surface))
    {
        ERR("hwnd=%p parent=%p forms a cycle!\n", hwnd, toplevel);
        toplevel_surface = NULL;
        if (subsurface_parent)
        {
            toplevel = root;
            SetRectEmpty(&client_rect_in_toplevel);
            client_rect_in_toplevel_valid = FALSE;
        }
        subsurface_parent = NULL;
        subsurface_below_parent = FALSE;
        backdrop_parent = NULL;
    }

    /* Keep explicit hide intent across later position-only updates. */
    if (swp_flags & SWP_HIDEWINDOW)
        data->explicitly_hidden = TRUE;
    else if ((swp_flags & SWP_SHOWWINDOW) || visible)
        data->explicitly_hidden = FALSE;
    visible = visible && !data->explicitly_hidden;

    update_owned = hwnd == root && (data->visible != visible || data->owner != window_owner ||
                                   previous_host != external_host);
    owner_moved = hwnd == root && !EqualRect(&data->rects.visible, &new_rects->visible);
    update_inferred = hwnd == root && (!(swp_flags & SWP_NOZORDER) ||
                                      data->visible != visible || ((data->style ^ style) & WS_MINIMIZE));
    if (!preserve_fullscreen)
    {
        BOOL moved = data->rects.client.left != new_rects->client.left ||
                     data->rects.client.top != new_rects->client.top;

        update_fullscreen_target = moved && !updating_output && !data->virtual_desktop &&
                                   (style & WS_VISIBLE) && !(style & WS_MINIMIZE) &&
                                   !(swp_flags & SWP_HIDEWINDOW);

        if (!fullscreen || data->virtual_desktop || !(style & WS_VISIBLE) ||
            (style & WS_MINIMIZE) || (swp_flags & SWP_HIDEWINDOW))
        {
            if (data->application_fullscreen_output)
                wayland_output_release(data->application_fullscreen_output);
            data->application_fullscreen_output = NULL;
        }
        else if (!updating_output &&
                 (moved || !data->is_fullscreen || !data->application_fullscreen_output))
        {
            struct wayland_output *output;

            /* Retain Win32 monitor intent even when win32u supplied fullscreen.
             * A deferred configure or output reconciliation may move the HWND
             * again before this request can be sent. A resize alone does not
             * replace an existing target with the observed output. */
            output = wayland_output_for_rect(application_fullscreen ?
                                              &application_fullscreen_rect : &new_rects->client,
                                              NULL, NULL);
            if (data->application_fullscreen_output)
                wayland_output_release(data->application_fullscreen_output);
            data->application_fullscreen_output = output;
        }
        if (data->wayland_surface && moved && !updating_output)
        {
            struct wayland_surface *wayland_surface = data->wayland_surface;
            struct wl_output *observed = wayland_surface_get_output(wayland_surface);
            BOOL keep_fullscreen_request = wayland_surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
                                           observed && observed == wayland_surface->requested_output &&
                                           !wayland_surface->queued.serial && !wayland_surface->processing.serial &&
                                           (wayland_surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN);
            RECT fullscreen_rect;

            wayland_surface_reset_presentation_output(wayland_surface);
            /* Moving back to a previously requested output is a new request.
             * Keep the invalidation until pending configures have completed,
             * but retain a settled request when already on that output.
             * A changed target is detected by the state update itself. */
            if (update_fullscreen_target && !keep_fullscreen_request &&
                wayland_surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
                !wayland_win_data_has_fixed_output(data, TRUE) &&
                ((fullscreen && (has_present_rect || wayland_window_style_allows_fullscreen(style))) ||
                 (data->client_surface && wayland_client_surface_get_fullscreen_rect(
                      data->client_surface, TRUE, &fullscreen_rect))))
                wayland_surface->fullscreen_requested = FALSE;
        }
    }
    data->rects = *new_rects;
    data->toplevel = subsurface_parent ? subsurface_parent : root;
    data->owner = window_owner;
    data->popup_anchor = popup_anchor;
    data->subsurface_parent = subsurface_parent;
    data->subsurface_below_parent = subsurface_below_parent;
    data->external_host = external_host;
    data->visible = visible;
    data->style = style;
    data->exstyle = exstyle;
    data->frameless = frameless;
    data->client_rect_in_toplevel = client_rect_in_toplevel;
    data->client_rect_in_toplevel_valid = client_rect_in_toplevel_valid;
    data->is_fullscreen = fullscreen;
    data->has_present_rect = has_present_rect;
    data->present_rect = present_rect;
    data->application_fullscreen = application_fullscreen;
    data->application_fullscreen_rect = application_fullscreen_rect;
    data->managed = managed;
    if (surface) wayland_window_surface_set_external_host(surface, external_host);
    if (data->client_surface && update_fullscreen_target)
        wayland_client_surface_update_fullscreen_target(data->client_surface,
                                                        &new_rects->client);
    wayland_win_data_update_restore_rect(data, style, new_rects);

    if (!surface)
    {
        if ((client = data->client_surface))
        {
            if (toplevel && visible && !window_or_root_minimized(data))
                wayland_client_surface_attach(client, toplevel);
            else
                wayland_client_surface_attach(client, NULL);
        }
        if (data->wayland_surface)
        {
            wayland_surface_destroy(data->wayland_surface);
            data->wayland_surface = NULL;
        }
    }
    else
    {
        if (layer.kind)
            layer.output = wayland_output_for_rect(&new_rects->window, &layer.output_rect, &layer.scale);
        if (wayland_win_data_create_wayland_surface(data, toplevel_surface, owner_surface, &layer, surface,
                                                    menu_popup_owner != NULL, subsurface_parent != NULL,
                                                    foreground, &initial_state_committed) && !initial_state_committed)
            wayland_win_data_update_wayland_state(data);
        if (layer.output) wayland_output_release(layer.output);
    }

    if (hwnd != root && !(swp_flags & SWP_NOZORDER) && toplevel_surface)
        wayland_surface_restack_clients(toplevel_surface);

    if (previous_backdrop_parent && previous_backdrop_parent != backdrop_parent &&
        (owner_data = wayland_win_data_get_nolock(previous_backdrop_parent)) &&
        owner_data->fullscreen_backdrop == hwnd)
    {
        owner_data->fullscreen_backdrop = NULL;
        refresh_backdrop_host(owner_data);
    }
    if (backdrop_parent && toplevel_data)
    {
        toplevel_data->fullscreen_backdrop = hwnd;
        refresh_backdrop_host(toplevel_data);
    }
    if (subsurface_parent) refresh_subsurface_windows(subsurface_parent, FALSE, FALSE);
    refresh_subsurface_windows(hwnd, TRUE, owner_moved);
    if (update_inferred) queue_inferred_popup_updates(hwnd);

    continue_configure = wayland_win_data_configure_state_applied(data);

    /* xdg-shell has no unminimize request. Defer minimizing until the
     * application has finished processing the Win32 state change so a
     * reentrant restore can cancel it. */
    if (data->wayland_surface && wayland_surface_is_toplevel(data->wayland_surface) &&
        data->wayland_surface->window.minimized &&
        !data->wayland_surface->comitted.minimized &&
        !data->wayland_surface->minimize_queued)
    {
        data->wayland_surface->minimize_queued = TRUE;
        if (!NtUserPostMessage(hwnd, WM_WAYLAND_MINIMIZE, 0, 0))
            data->wayland_surface->minimize_queued = FALSE;
    }

    wayland_win_data_release(data);

    refresh_child_window_state(hwnd);

    if (previous_host && previous_host != external_host)
        NtUserPostMessage(previous_host, WM_WAYLAND_DMABUF_FRAME, 0, 0);
    if (externally_hosted)
        NtUserPostMessage(external_host, WM_WAYLAND_DMABUF_FRAME, 0, 0);
    if (update_owned)
        queue_external_host_updates(hwnd, previous_host != external_host);

    if (continue_configure) NtUserPostMessage(hwnd, WM_WAYLAND_CONFIGURE, 0, 0);

    /* Size and position changes affect the effective pointer constraint. */
    if (hwnd == NtUserGetForegroundWindow()) reapply_cursor_clipping();
}

static void wayland_win_data_refresh_output_targets(struct wayland_win_data *data,
                                                    const struct wl_output *removed)
{
    struct wayland_surface *surface = data->wayland_surface;
    struct wayland_output *output = data->application_fullscreen_output;

    if (!removed) return;
    if (data->client_surface)
        wayland_client_surface_refresh_fullscreen_targets(data->client_surface, removed);
    if (output && output->wl_output == removed)
    {
        wayland_output_release(output);
        data->application_fullscreen_output = NULL;
    }
    if (!surface) return;
    if (surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL && surface->requested_output == removed)
    {
        surface->requested_output = NULL;
        surface->fullscreen_requested = FALSE;
    }
    if (surface->presentation_output && surface->presentation_output->wl_output == removed)
        wayland_surface_reset_presentation_output(surface);
}

void wayland_window_update_idle(int fd)
{
    struct wayland_win_data *data;
    EXECUTION_STATE state = ntdll_monitor_display_state(fd);

    wayland_win_data_lock();
    process_wayland.display_required = !!(state & ES_CONTINUOUS);
    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        struct wayland_surface *surface = data->wayland_surface;

        if (!surface || surface->role != WAYLAND_SURFACE_ROLE_TOPLEVEL) continue;
        /* Wayland has no reset-idle request. Pulse the inhibitor for
         * non-continuous requests without leaving an inhibitor behind. */
        if (state == ES_DISPLAY_REQUIRED) wayland_surface_inhibit_idle(surface, TRUE);
        wayland_surface_inhibit_idle(surface, process_wayland.display_required);
    }
    wayland_win_data_unlock();
}

void wayland_window_update_outputs(void)
{
    struct wayland_win_data *data;

    wayland_win_data_lock();
    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        if (data->wayland_surface)
            wayland_surface_queue_output_update(data->wayland_surface);
    }
    wayland_win_data_unlock();
}

void wayland_window_remove_output(struct wl_output *output)
{
    struct wayland_win_data *data;

    wayland_win_data_lock();
    RB_FOR_EACH_ENTRY(data, &win_data_rb, struct wayland_win_data, entry)
    {
        if (data->wayland_surface)
        {
            wayland_surface_update_output(data->wayland_surface, output, FALSE);
            wayland_surface_queue_output_update(data->wayland_surface);
        }
        wayland_win_data_refresh_output_targets(data, output);
    }
    wayland_win_data_unlock();
}

static BOOL wayland_win_data_update_presentation_output(struct wayland_win_data *data)
{
    struct wayland_surface *surface = data->wayland_surface;
    struct wayland_output *output;
    struct wl_output *observed;
    RECT rect;

    if (!surface || !wayland_surface_is_toplevel(surface) || !data->visible ||
        (data->style & WS_MINIMIZE) ||
        !(observed = wayland_surface_get_output(surface)) ||
        !wayland_output_get_layout_rect(observed, &rect))
        return FALSE;
    if (surface->presentation_output && surface->presentation_output->wl_output == observed)
        return FALSE;
    if (!(output = wayland_output_get(observed))) return FALSE;
    wayland_surface_reset_presentation_output(surface);
    surface->presentation_output = output;
    return TRUE;
}

static void wayland_window_update_output(HWND hwnd)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    RECT target, rect;
    BOOL reposition = FALSE, was_updating_output = FALSE;
    BOOL layout_ready;

    /* A desktop publication can complete after this process's output events.
     * Read its shared coordinate map before interpreting any HWND rectangle. */
    layout_ready = output_info_array_sync_shared_layout();

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface))
    {
        wayland_win_data_release(data);
        return;
    }
    surface->output_update_queued = FALSE;
    if (!layout_ready && !data->virtual_desktop)
    {
        wayland_win_data_release(data);
        return;
    }
    wayland_win_data_update_presentation_output(data);

    if (!wayland_surface_is_toplevel(surface) || !data->visible ||
        (data->style & WS_MINIMIZE))
    {
        wayland_win_data_release(data);
        return;
    }

    /* Apply the compositor's size first. The configure handler queues another
     * reconciliation once its Win32 resize has completed. */
    if (surface->queued.serial ||
        (surface->processing.serial && !surface->processing.processed))
    {
        wayland_win_data_release(data);
        return;
    }

    /* Ambiguous/transient memberships retain the last placement but cannot
     * move a window. An explicit Vulkan fullscreen target is not retargeted. */
    if (!data->virtual_desktop && wayland_win_data_is_fullscreen(data) &&
        !wayland_win_data_has_fixed_output(data, TRUE) &&
        surface->presentation_output &&
        wayland_surface_get_output(surface) == surface->presentation_output->wl_output &&
        wayland_output_get_layout_rect(surface->presentation_output->wl_output, &target))
    {
        const RECT *origin = wayland_win_data_has_fullscreen_bars(data) ?
                             &data->rects.visible : &data->rects.client;

        /* A fullscreen configure identifies its origin. Windowed placement
         * cannot be inferred from output membership and remains unchanged. */
        rect = data->rects.window;
        OffsetRect(&rect, target.left - origin->left, target.top - origin->top);
        reposition = !EqualRect(&rect, &data->rects.window);
    }
    if (reposition)
    {
        was_updating_output = data->updating_output;
        data->updating_output = TRUE;
    }
    else wayland_win_data_refresh_fullscreen(data);
    wayland_win_data_release(data);

    if (reposition)
    {
        TRACE("hwnd=%p applying observed output position %s\n", hwnd, wine_dbgstr_rect(&rect));
        NtUserSetRawWindowPos(hwnd, rect, SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER |
                             SWP_NOOWNERZORDER | SWP_NOSENDCHANGING, FALSE);
        if ((data = wayland_win_data_get(hwnd)))
        {
            data->updating_output = was_updating_output;
            wayland_win_data_refresh_fullscreen(data);
            wayland_win_data_release(data);
        }
    }
    ensure_window_surface_contents(hwnd, NULL);
}

static void wayland_configure_window(HWND hwnd)
{
    struct wayland_surface *surface;
    INT width, height, window_width, window_height;
    const enum wayland_surface_config_state managed_state =
        WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
        WAYLAND_SURFACE_CONFIG_STATE_TILED |
        WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN;
    UINT flags = 0;
    UINT state_cmd = 0;
    uint32_t state;
    DWORD style;
    BOOL needs_enter_size_move = FALSE;
    BOOL needs_exit_size_move = FALSE;
    BOOL resume_state_update;
    BOOL position_fullscreen = FALSE;
    BOOL was_updating_output = FALSE;
    struct wayland_win_data *data;
    RECT output_rect, rect;

    if (!(data = wayland_win_data_get(hwnd))) return;
    if (!(surface = data->wayland_surface))
    {
        wayland_win_data_release(data);
        return;
    }

    if (!wayland_surface_is_toplevel(surface))
    {
        TRACE("missing xdg_toplevel, returning\n");
        wayland_win_data_release(data);
        return;
    }

    resume_state_update = surface->processing.serial &&
                          surface->processing.serial == data->configure_state_serial;
    if (!surface->queued.serial && !resume_state_update)
    {
        TRACE("hwnd=%p queued configure event already handled, returning\n", hwnd);
        wayland_win_data_release(data);
        return;
    }

    if (surface->queued.serial)
    {
        surface->processing = surface->queued;
        memset(&surface->queued, 0, sizeof(surface->queued));
        resume_state_update = FALSE;
    }
    state = surface->processing.state;
    /* The application supplied a window size when it left fullscreen.
     * Tiled edges alone do not mandate the compositor's restore size. */
    if ((state & (WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN | WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                  WAYLAND_SURFACE_CONFIG_STATE_RESIZING)) ||
        surface->current.compositor_fullscreen ||
        (!surface->current.fullscreen_unset &&
         ((state & WAYLAND_SURFACE_CONFIG_STATE_TILED) ||
          (surface->current.state & (WAYLAND_SURFACE_CONFIG_STATE_TILED |
                                     WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED)))))
    {
        width = surface->processing.rect.right - surface->processing.rect.left;
        height = surface->processing.rect.bottom - surface->processing.rect.top;
    }
    else
    {
        width = height = 0;
    }

    if ((state & WAYLAND_SURFACE_CONFIG_STATE_RESIZING) && !surface->resizing)
    {
        surface->resizing = TRUE;
        needs_enter_size_move = TRUE;
    }

    if (!(state & WAYLAND_SURFACE_CONFIG_STATE_RESIZING) && surface->resizing)
    {
        surface->resizing = FALSE;
        needs_exit_size_move = TRUE;
    }

    /* Only Win32 maximize and decoration transitions change non-client metrics.
     * Fullscreen is a Wayland presentation state, not a Win32 window style. */
    if (((state ^ surface->current.state) & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) ||
        surface->processing.decor != surface->current.decor)
    {
        flags |= SWP_FRAMECHANGED;
    }

    /* Explicit presentation modes, virtual desktops and windows with a
     * separate fullscreen backdrop own their render extent.
     * Ordinary xdg fullscreen follows the compositor extent as a Win32 resize. */
    if ((!IsRectEmpty(&surface->window.backdrop_rect) || wayland_win_data_has_fixed_fullscreen_size(data, TRUE)) &&
        (surface->window.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
        (surface->window.state & managed_state) == (state & managed_state))
    {
        flags |= SWP_NOSIZE;
    }

    window_width = width;
    window_height = height;

    flags |= SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOMOVE;
    if (window_width == 0 || window_height == 0) flags |= SWP_NOSIZE;
    rect = wayland_win_data_configure_window_rect(data, window_width, window_height);
    if (!data->virtual_desktop && (state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
        wayland_win_data_has_fixed_output(data, TRUE) && surface->fullscreen_requested &&
        wayland_output_get_layout_rect(surface->requested_output, &output_rect))
    {
        const RECT *surface_rect = wayland_win_data_configure_surface_rect(data);

        OffsetRect(&rect, output_rect.left - surface_rect->left,
                   output_rect.top - surface_rect->top);
        position_fullscreen = TRUE;
        TRACE("hwnd=%p anchoring fullscreen configure to output %s\n",
              hwnd, wine_dbgstr_rect(&output_rect));
    }

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if (!(style & WS_MINIMIZE) &&
        !(state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
    {
        if ((state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) && !(style & WS_MAXIMIZE))
            state_cmd = SC_MAXIMIZE;
        else if (!(state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                            WAYLAND_SURFACE_CONFIG_STATE_TILED)) &&
                 (style & WS_MAXIMIZE))
            state_cmd = SC_RESTORE;
    }
    if (state_cmd && !resume_state_update)
    {
        data->configure_state_serial = surface->processing.serial;
        wayland_win_data_queue_state_update(data, state_cmd, &rect);
    }
    else if (!state_cmd)
    {
        data->configure_state_serial = 0;
    }

    wayland_win_data_release(data);

    TRACE("hwnd=%p processing=%s,%#x\n", hwnd, wine_dbgstr_rect(&rect), state);

    if (needs_enter_size_move) send_message(hwnd, WM_ENTERSIZEMOVE, 0, 0);
    if (needs_exit_size_move) send_message(hwnd, WM_EXITSIZEMOVE, 0, 0);

    if (state_cmd)
    {
        if (resume_state_update)
        {
            TRACE("hwnd=%p state update %#x was not applied\n", hwnd, state_cmd);
            return;
        }
        TRACE("hwnd=%p queueing state update %#x rect=%s\n", hwnd, state_cmd,
              wine_dbgstr_rect(&rect));
        NtUserPostMessage(hwnd, WM_WINE_WINDOW_STATE_CHANGED, 0, 0);
        return;
    }

    flags |= SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOMOVE;
    if (position_fullscreen) flags &= ~SWP_NOMOVE;
    if (IsRectEmpty(&rect)) flags |= SWP_NOSIZE;

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    if (!(state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED) != !(style & WS_MAXIMIZE)
        && !(state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN))
        NtUserSetWindowLong(hwnd, GWL_STYLE, style ^ WS_MAXIMIZE, FALSE);

    /* The Wayland maximized and fullscreen states are very strict about
     * surface size, so don't let the application override it. The tiled state
     * is not as strict, but it indicates a strong size preference, so try to
     * respect it. */
    if (state & (WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED |
                 WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN |
                 WAYLAND_SURFACE_CONFIG_STATE_TILED))
    {
        flags |= SWP_NOSENDCHANGING;
    }

    /* Mark pending configures processed before rawpos can flush. */
    if ((data = wayland_win_data_get(hwnd)))
    {
        surface = data->wayland_surface;
        if (surface && surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
            surface->xdg_surface && surface->processing.serial &&
            !surface->processing.processed)
            wayland_win_data_update_wayland_state(data);
        if (state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)
        {
            was_updating_output = data->updating_output;
            data->updating_output = TRUE;
        }
        /* A GDI flush can acknowledge the restore while the old Win32
         * rectangle still covers the monitor. Do not request it back. */
        else if (surface && surface->current.compositor_fullscreen)
            data->restoring_from_fullscreen = TRUE;
        wayland_win_data_release(data);
    }

    TRACE_(dmabuf)("resize-begin hwnd=%p rect=%s flags=%#x\n", hwnd, wine_dbgstr_rect(&rect), flags);
    NtUserSetRawWindowPos(hwnd, rect, flags, FALSE);
    TRACE_(dmabuf)("resize-end hwnd=%p\n", hwnd);

    /* rawpos may already have acknowledged the configure while flushing GDI.
     * Still update retained producer geometry; a replacement frame need not
     * arrive while the application recreates its swapchain. No locks are held. */
    ensure_window_surface_contents(hwnd, NULL);

    if ((data = wayland_win_data_get(hwnd)))
    {
        data->restoring_from_fullscreen = FALSE;
        if (state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN)
            data->updating_output = was_updating_output;
        if ((state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) && data->wayland_surface)
            wayland_surface_queue_output_update(data->wayland_surface);
        wayland_win_data_release(data);
    }
}

/**********************************************************************
 *           WAYLAND_WindowMessage
 */
LRESULT WAYLAND_WindowMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_WAYLAND_INIT_DISPLAY_DEVICES:
        NtUserCallOneParam(TRUE, NtUserCallOneParam_DisplayModeChanged);
        /* The Win32 desktop refresh can skip unchanged union bounds. Notify
         * every process after publication even for an in-place rearrangement. */
        NtUserPostMessage(HWND_BROADCAST, WM_WAYLAND_OUTPUT_CHANGE, 0, 0);
        return 0;
    case WM_WAYLAND_CONFIGURE:
        wayland_configure_window(hwnd);
        return 0;
    case WM_WAYLAND_PRIMARY_SELECTION:
        wayland_primary_update(hwnd, wp);
        return 0;
    case WM_WAYLAND_DRAG_UPDATE:
        wayland_drag_update(hwnd, wp);
        return 0;
    case WM_WAYLAND_PRIMARY_PASTE:
        wayland_primary_paste(hwnd, wp);
        return 0;
    case WM_WAYLAND_EDIT_CONTEXT:
        wayland_text_input_context(hwnd, wp, lp);
        return 0;
    case WM_WAYLAND_OUTPUT_CHANGE:
        wayland_window_update_output(hwnd);
        return 0;
    case WM_WAYLAND_NOTIFY_REORDER:
        NtUserNotifyWinEvent(EVENT_OBJECT_REORDER, NtUserGetDesktopWindow(), OBJID_CLIENT, 0);
        if (hwnd == NtUserGetForegroundWindow())
            NtUserNotifyWinEvent(EVENT_SYSTEM_FOREGROUND, hwnd, 0, 0);
        return 0;
    case WM_WAYLAND_CLIPBOARD_SELECTION:
    case WM_WAYLAND_CLIPBOARD_EXPORT:
        return WAYLAND_ClipboardWindowProc(hwnd, msg, wp, lp);
    case WM_WAYLAND_SET_FOREGROUND:
    {
        BOOL layer_menu;
        HWND focused, restore;

        pthread_mutex_lock(&process_wayland.keyboard.mutex);
        focused = process_wayland.keyboard.focused_hwnd;
        pthread_mutex_unlock(&process_wayland.keyboard.mutex);

        layer_menu = wayland_is_layer_menu_hwnd(hwnd);

        if (!layer_menu)
        {
            WARN("Ignoring foreground message for non-layer menu hwnd %p\n", hwnd);
            return 0;
        }

        if (wp && wayland_is_popup_menu_class(hwnd))
        {
            if (NtUserGetForegroundWindow() == hwnd)
            {
                restore = (HWND)lp;
                if (!restore || !NtUserIsWindow(restore)) restore = NtUserGetDesktopWindow();
                NtUserSetForegroundWindowInternal(restore);
            }
            if (NtUserEndMenu()) wayland_clear_layer_menu_hwnd(hwnd);
        }
        else if (wp && NtUserGetForegroundWindow() == hwnd)
        {
            restore = (HWND)lp;
            if (!restore || !NtUserIsWindow(restore)) restore = NtUserGetDesktopWindow();
            if (NtUserSetForegroundWindowInternal(restore)) wayland_clear_layer_menu_hwnd(hwnd);
        }
        else if (!wp && focused == hwnd)
        {
            NtUserSetForegroundWindowInternal(hwnd);
        }
        else
            WARN("focused %p hwnd %p, Ignoring stale %s message\n",
                 focused, hwnd, wp ? "focus loss" : "focus gain");
        return 0;
    }
    case WM_WAYLAND_DMABUF_FRAME:
    {
        BOOL had_dmabuf_content = FALSE;
        struct wayland_win_data *data;
        HWND external_host = NULL;

        if ((data = wayland_win_data_get(hwnd)))
        {
            external_host = data->external_host;
            wayland_win_data_release(data);
        }
        if (external_host)
        {
            NtUserPostMessage(external_host, WM_WAYLAND_DMABUF_FRAME, wp, lp);
            return 0;
        }

        if ((wp & HWND_DMABUF_WAKE_REANNOUNCE) &&
            (data = wayland_win_data_get(hwnd)))
        {
            if (data->wayland_surface)
                wayland_surface_reannounce_hwnd_dmabuf_consumers(data->wayland_surface);
            wayland_win_data_release(data);
        }

        /* A producer published a frame for a descendant of this toplevel.
         * Import it without entering application resize callbacks. Configures
         * have their own message and must not starve frame delivery. */
        had_dmabuf_content = window_surface_has_hwnd_dmabuf_content(hwnd);
        ensure_window_surface_contents(hwnd, NULL);
        if (had_dmabuf_content != window_surface_has_hwnd_dmabuf_content(hwnd))
            NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
        return 0;
    }
    case WM_WAYLAND_EXPOSE:
        /* Event-thread callbacks use this for exposes that must follow the
         * window-thread lock order. */
        NtUserExposeWindowSurface(hwnd, 0, NULL, 0);
        return 0;
    case WM_WAYLAND_MINIMIZE:
    {
        struct wayland_win_data *data;
        struct wayland_surface *surface;
        BOOL ensure_contents = FALSE;

        if ((data = wayland_win_data_get(hwnd)))
        {
            if ((surface = data->wayland_surface) && surface->minimize_queued)
            {
                surface->minimize_queued = FALSE;
                if (wayland_surface_is_toplevel(surface) && surface->window.minimized &&
                    !surface->comitted.minimized)
                {
                    xdg_toplevel_set_minimized(surface->xdg_toplevel);
                    surface->comitted.minimized = TRUE;
                    ensure_contents = !surface->content_width;
                    wl_display_flush(process_wayland.wl_display);
                }
            }
            wayland_win_data_release(data);
        }
        if (ensure_contents) ensure_window_surface_contents(hwnd, NULL);
        return 0;
    }
    case WM_WINE_MAP_NOTIFY_ICON_POINT:
        WAYLAND_MapNotifyIconPoint((POINT *)lp);
        return 0;
    case WM_WINE_ACTIVATION_TOKEN:
    {
        const COPYDATASTRUCT *data = (const COPYDATASTRUCT *)lp;
        struct wayland_win_data *win_data;
        BOOL valid_target;
        const char *token;

        if (!data || data->dwData != WAYLAND_ACTIVATION_TOKEN_MAGIC || !data->lpData ||
            !data->cbData || data->cbData > WAYLAND_ACTIVATION_TOKEN_MAX_SIZE)
            return 0;
        token = data->lpData;
        if (token[data->cbData - 1] || strnlen(token, data->cbData) != data->cbData - 1)
            return 0;
        valid_target = !wp || NtUserGetForegroundWindow() == hwnd;
        if (!valid_target) return 0;

        if ((win_data = wayland_win_data_get(hwnd)))
        {
            wayland_activation_apply_token(win_data, token, wp != 0);
            wayland_win_data_release(win_data);
        }
        return 0;
    }
    default:
        FIXME("got window msg %x hwnd %p wp %lx lp %lx\n", msg, hwnd, (long)wp, lp);
        return 0;
    }
}

/**********************************************************************
 *           WAYLAND_DesktopWindowProc
 */
LRESULT WAYLAND_DesktopWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return NtUserMessageCall(hwnd, msg, wp, lp, 0, NtUserDefWindowProc, FALSE);
}

/*****************************************************************
 *		WAYLAND_SetLayeredWindowAttributes
 */
void WAYLAND_SetLayeredWindowAttributes(HWND hwnd, COLORREF key, BYTE alpha, DWORD flags)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    HWND external_host;

    if (!(data = wayland_win_data_get(hwnd))) return;

    external_host = data->external_host;
    if ((surface = data->wayland_surface))
        wayland_surface_set_opacity(surface, alpha, flags);
    data->layered_attribs_set = TRUE;
    data->layered_alpha = alpha;
    data->layered_flags = flags;
    data->alpha_multiplier = wayland_alpha_multiplier(alpha, flags);

    wayland_win_data_release(data);
    if (external_host)
    {
        NtUserPostMessage(external_host, WM_WAYLAND_DMABUF_FRAME, 0, 0);
        NtUserPostMessage(hwnd, WM_WAYLAND_EXPOSE, 0, 0);
    }
}

static enum xdg_toplevel_resize_edge hittest_to_resize_edge(WPARAM hittest)
{
    switch (hittest)
    {
    case WMSZ_LEFT:        return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    case WMSZ_RIGHT:       return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    case WMSZ_TOP:         return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    case WMSZ_TOPLEFT:     return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    case WMSZ_TOPRIGHT:    return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    case WMSZ_BOTTOM:      return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    case WMSZ_BOTTOMLEFT:  return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    case WMSZ_BOTTOMRIGHT: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    default:               return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
    }
}

/*****************************************************************
 *		WAYLAND_SetWindowIcons
 */
void WAYLAND_SetWindowIcons(HWND hwnd, HICON icon, const ICONINFO *ii, HICON icon_small, const ICONINFO *ii_small)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("hwnd=%p icon=%p ii=%p icon_small=%p ii_small=%p\n", hwnd, icon, ii, icon_small, ii_small);

    if (process_wayland.xdg_toplevel_icon_manager_v1)
    {
        if ((data = wayland_win_data_get(hwnd)))
        {
            if ((surface = data->wayland_surface))
            {
                wayland_surface_set_icon_buffer(surface, ICON_BIG, ii);
                if (icon_small) wayland_surface_set_icon_buffer(surface, ICON_SMALL, ii_small);
                if (wayland_surface_is_toplevel(surface)) wayland_surface_assign_icon(surface);
            }
            wayland_win_data_release(data);
        }
    }
}

/***********************************************************************
 *		WAYLAND_SetWindowStyle
 */
void WAYLAND_SetWindowStyle(HWND hwnd, INT offset, STYLESTRUCT *style)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    DWORD changed = style->styleNew ^ style->styleOld;
    BOOL refresh_external_host = FALSE;
    BOOL refresh_overlay = FALSE;

    if (hwnd == NtUserGetDesktopWindow()) return;
    if (!(data = wayland_win_data_get(hwnd))) return;

    if (offset == GWL_STYLE)
    {
        data->style = style->styleNew;
        refresh_overlay = changed & (WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CHILD | WS_THICKFRAME);
        if (data->fullscreen_backdrop || data->subsurface_below_parent)
            refresh_overlay |= changed & WS_DISABLED;
    }
    else if (offset == GWL_EXSTYLE)
    {
        data->exstyle = style->styleNew;
        refresh_overlay = changed & (WS_EX_LAYERED | WS_EX_APPWINDOW | WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    }

    /* Changing WS_EX_LAYERED resets attributes */
    if (offset == GWL_EXSTYLE && (changed & WS_EX_LAYERED))
    {
        if ((surface = data->wayland_surface))
            wayland_surface_set_opacity(surface, 0, 0);
        data->layered_attribs_set = FALSE;
        data->layered_alpha = 0;
        data->layered_flags = 0;
        data->alpha_multiplier = UINT32_MAX;
        refresh_external_host = data->external_host != NULL;
    }

    wayland_win_data_release(data);
    if (refresh_overlay)
        NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
    if (refresh_external_host) NtUserPostMessage(hwnd, WM_WAYLAND_EXPOSE, 0, 0);
}

/*****************************************************************
 *		WAYLAND_SetWindowText
 */
void WAYLAND_SetWindowText(HWND hwnd, LPCWSTR text)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    WCHAR *old_text = NULL;
    WCHAR *new_text;

    TRACE("hwnd=%p text=%s\n", hwnd, wine_dbgstr_w(text));

    if (!(new_text = copy_window_text(text ? text : emptyW))) return;

    if ((data = wayland_win_data_get(hwnd)))
    {
        old_text = data->window_text;
        data->window_text = new_text;
        new_text = NULL;
        if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
            wayland_surface_set_title(surface, data->window_text);
        wayland_win_data_release(data);
    }

    free(old_text);
    free(new_text);
}

/***********************************************************************
 *          WAYLAND_SysCommand
 */
LRESULT WAYLAND_SysCommand(HWND hwnd, WPARAM wparam, LPARAM lparam, const POINT *pos)
{
    LRESULT ret = -1;
    WPARAM command = wparam & 0xfff0;
    uint32_t button_serial;
    struct wl_seat *wl_seat;
    struct wayland_surface *surface;
    struct wayland_win_data *data;

    TRACE("cmd=%lx hwnd=%p, %lx, %lx\n",
          (long)command, hwnd, (long)wparam, lparam);

    pthread_mutex_lock(&process_wayland.pointer.mutex);
    if (process_wayland.pointer.focused_hwnd == hwnd)
        button_serial = process_wayland.pointer.button_serial;
    else
        button_serial = 0;
    pthread_mutex_unlock(&process_wayland.pointer.mutex);

    if (command == SC_MOVE || command == SC_SIZE)
    {
        if ((data = wayland_win_data_get(hwnd)))
        {
            pthread_mutex_lock(&process_wayland.seat.mutex);
            wl_seat = process_wayland.seat.wl_seat;
            if (wl_seat && (surface = data->wayland_surface) &&
                wayland_surface_is_toplevel(surface) && button_serial)
            {
                if (command == SC_MOVE)
                {
                    xdg_toplevel_move(surface->xdg_toplevel, wl_seat, button_serial);
                }
                else if (command == SC_SIZE)
                {
                    xdg_toplevel_resize(surface->xdg_toplevel, wl_seat, button_serial,
                                        hittest_to_resize_edge(wparam & 0x0f));
                }
            }
            pthread_mutex_unlock(&process_wayland.seat.mutex);
            wayland_win_data_release(data);
            ret = 0;
        }
    }

    wl_display_flush(process_wayland.wl_display);
    return ret;
}

/***********************************************************************
 *          WAYLAND_ShowWindow
 */
UINT WAYLAND_ShowWindow(HWND hwnd, INT cmd, RECT *rect, UINT swp)
{
    struct wayland_surface *surface;
    struct wayland_win_data *data;
    UINT ret = ~0;
    int width, height;

    if (cmd != SW_MAXIMIZE) return ~0;
    if (!(data = wayland_win_data_get(hwnd))) return ~0;

    surface = data->wayland_surface;
    if (surface && surface->processing.serial &&
        surface->processing.serial == data->configure_state_serial &&
        (surface->processing.state & WAYLAND_SURFACE_CONFIG_STATE_MAXIMIZED))
    {
        width = surface->processing.rect.right - surface->processing.rect.left;
        height = surface->processing.rect.bottom - surface->processing.rect.top;
        if (width > 0 && height > 0)
        {
            *rect = wayland_win_data_configure_window_rect(data, width, height);
            swp &= ~SWP_NOSIZE;
            /* Wayland configures size, not global position. */
            swp |= SWP_NOMOVE | SWP_NOSENDCHANGING;
            TRACE("hwnd=%p using compositor maximize rect %s\n",
                  hwnd, wine_dbgstr_rect(rect));
            ret = swp;
        }
    }

    wayland_win_data_release(data);
    return ret;
}

/***********************************************************************
 *          WAYLAND_UpdateLayeredWindow
 */
void WAYLAND_UpdateLayeredWindow(HWND hwnd, BYTE alpha, UINT flags)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    BOOL externally_hosted;

    if (!(data = wayland_win_data_get(hwnd))) return;

    externally_hosted = data->external_host != NULL;
    if ((surface = data->wayland_surface))
        wayland_surface_set_opacity(surface, alpha, flags);
    data->alpha_multiplier = wayland_alpha_multiplier(alpha, flags);

    wayland_win_data_release(data);
    if (externally_hosted) NtUserPostMessage(hwnd, WM_WAYLAND_EXPOSE, 0, 0);
}

/***********************************************************************
 *          WAYLAND_HasWindowManager
 */
BOOL WAYLAND_HasWindowManager(const char *name)
{
    static int once;
    const char *env = getenv("XDG_CURRENT_DESKTOP");

    if (!once++) TRACE("DE: %s\n", debugstr_a(env));

    if (!strcmp("waylanddrv", name)) return TRUE;
    if (env && !strcmp(env, name)) return TRUE;

    return FALSE;
}

/**********************************************************************
 *          WAYLAND_FlashWindowEx
 */
void WAYLAND_FlashWindowEx(FLASHWINFO *info)
{
    struct wayland_win_data *data;

    TRACE("hwnd %p flags %u\n", info->hwnd, info->dwFlags);

    if ((data = wayland_win_data_get(info->hwnd)))
    {
        if (data->wayland_surface && info->dwFlags)
            wayland_request_activation(data->hwnd, data->wayland_surface, FALSE, 0, FALSE);
        wayland_win_data_release(data);
    }
}

/***********************************************************************
 *           WAYLAND_ActivateWindow
 */
void WAYLAND_ActivateWindow(HWND hwnd, HWND previous)
{
    struct wayland_win_data *data;
    BOOL foreground, set_app_id, used_token = FALSE;
    DWORD process_id = 0, previous_thread_id;
    uint32_t serial;
    char *token = NULL;

    TRACE("hwnd=%p previous=%p\n", hwnd, previous);

    hwnd = NtUserGetAncestor(hwnd, GA_ROOT);
    previous = NtUserGetAncestor(previous, GA_ROOT);
    if (!hwnd) return;
    foreground = NtUserGetForegroundWindow() == hwnd;
    previous_thread_id = previous ? NtUserGetWindowThread(previous, NULL) : 0;
    serial = previous ? wayland_activation_get_serial(previous) : 0;
    NtUserGetWindowThread(hwnd, &process_id);
    set_app_id = process_id == GetCurrentProcessId();

    if ((data = wayland_win_data_get(hwnd)))
    {
        if (foreground && data->shown_without_activation)
        {
            data->shown_without_activation = FALSE;
            data->capture_popup_owner = NULL;
            if (data->wayland_surface && wayland_surface_is_layer(data->wayland_surface) &&
                data->wayland_surface->layer_kind == WAYLAND_LAYER_NOTIFICATION)
                NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
        }
        if (data->wayland_surface && wayland_surface_is_toplevel(data->wayland_surface) &&
            foreground)
            token = wayland_take_process_activation_token();
        if (token)
        {
            wayland_activation_apply_token(data, token, FALSE);
            used_token = TRUE;
        }
        wayland_win_data_release(data);
    }
    free(token);
    if (used_token || !previous || hwnd == previous) return;
    if (process_id == GetCurrentProcessId() && wayland_process_activation_token_pending()) return;
    /* Cross-thread requests are created by the source thread. */
    if (previous_thread_id != GetCurrentThreadId()) return;

    if ((data = wayland_win_data_get(previous)))
    {
        if (data->wayland_surface && data->wayland_surface->role != WAYLAND_SURFACE_ROLE_NONE)
            wayland_request_activation(hwnd, data->wayland_surface, TRUE, serial, set_app_id);
        wayland_win_data_release(data);
    }
}

/***********************************************************************
 *           WAYLAND_GetWindowStyleMasks
 */
BOOL WAYLAND_GetWindowStyleMasks(HWND hwnd, UINT style, UINT ex_style, UINT *style_mask, UINT *ex_style_mask)
{
    BOOL ret = TRUE;
    struct wayland_win_data *data;
    struct wayland_surface *surface;

    TRACE("%p %x %x %p %p\n", hwnd, style, ex_style, style_mask, ex_style_mask);

    *style_mask = *ex_style_mask = 0;

    /* Hosted windows are subsurfaces and cannot receive xdg-toplevel decorations.
     * Leave their frames visible for Wine to render into the carrier. */
    if (wayland_window_is_externally_hosted(hwnd, NULL)) return FALSE;
    if (!process_wayland.zxdg_decoration_manager_v1) return FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;

    if ((surface = data->wayland_surface) && wayland_surface_is_toplevel(surface))
    {
        if (!data->managed) ret = FALSE;
        else if (surface->current.decor == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE)
            ret = FALSE;
    }

    wayland_win_data_release(data);

    if (ret && (ret = is_decoration_enabled(style, ex_style)))
    {
        *style_mask |= WS_CAPTION | WS_DLGFRAME | WS_THICKFRAME;
        *ex_style_mask |= WS_EX_DLGMODALFRAME;
    }

    return ret;
}

/***********************************************************************
 *           WAYLAND_GetWindowStateUpdates
 */
BOOL WAYLAND_GetWindowStateUpdates(HWND hwnd, UINT *state_cmd, UINT *swp_flags,
                                   RECT *rect, HWND *foreground)
{
    struct wayland_keyboard *keyboard = &process_wayland.keyboard;
    struct wayland_win_data *data;
    DWORD style;
    HWND focused_hwnd, old_foreground;
    RECT restore_rect;
    BOOL ret, restore_rect_valid, surface_focused;

    /* Only drivers which defer outgoing state updates need an unlock phase. */
    if (!state_cmd) return FALSE;

    style = NtUserGetWindowLongW(hwnd, GWL_STYLE);
    old_foreground = NtUserGetForegroundWindow();
    *state_cmd = *swp_flags = 0;
    *foreground = NULL;
    SetRectEmpty(rect);

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;

    *state_cmd = data->state_update_cmd;
    *swp_flags = data->state_update_swp_flags;
    *rect = data->state_update_rect;
    *foreground = data->state_update_foreground;
    restore_rect = data->restore_rect;
    restore_rect_valid = data->restore_rect_valid;
    ret = *state_cmd || *swp_flags || *foreground;

    data->state_update_cmd = 0;
    data->state_update_swp_flags = 0;
    SetRectEmpty(&data->state_update_rect);
    data->state_update_foreground = NULL;

    wayland_win_data_release(data);

    /* In these cases we don't need to update the window focus, borrowed from winemac. */
    if (!(style & WS_VISIBLE)) return ret;
    if ((style & (WS_POPUP | WS_CHILD)) == WS_CHILD) return ret;
    if (style & WS_DISABLED) return ret;

    pthread_mutex_lock(&keyboard->mutex);
    focused_hwnd = keyboard->focused_hwnd;
    pthread_mutex_unlock(&keyboard->mutex);
    focused_hwnd = wayland_keyboard_get_focus_owner(focused_hwnd);
    surface_focused = focused_hwnd == hwnd;

    /* A leave/enter pair may be processed by different window-thread turns.
     * A live popup grab keeps its owner active until popup_done or teardown. */
    if (!focused_hwnd && wayland_window_has_popup_grab(hwnd)) return ret;

    /* A host surface represents the foreground window in its owned tree. */
    if (!focused_hwnd && old_foreground == wayland_keyboard_get_input_hwnd(hwnd, old_foreground))
        focused_hwnd = NtUserGetDesktopWindow();
    else if (surface_focused)
        focused_hwnd = wayland_keyboard_get_input_hwnd(hwnd, old_foreground);
    else focused_hwnd = NULL;

    if (!*foreground && old_foreground != focused_hwnd)
    {
        *foreground = focused_hwnd;
        ret = TRUE;
    }

    /* xdg-shell has no unminimize event. When the compositor maps a minimized
     * toplevel again, keyboard focus is the only signal available to make the
     * Win32 window leave its iconic state. */
    if (!*state_cmd && (style & WS_MINIMIZE) && surface_focused &&
        old_foreground != hwnd)
    {
        *state_cmd = MAKELONG(SC_RESTORE, 1);
        if (restore_rect_valid) *rect = restore_rect;
        ret = TRUE;
    }

    TRACE("hwnd=%p foreground=%p state_cmd=%#x swp_flags=%#x rect=%s\n",
          hwnd, *foreground, *state_cmd, *swp_flags, wine_dbgstr_rect(rect));

    return ret;
}

BOOL WAYLAND_GetWindowMaxTrackSize(HWND hwnd, SIZE *size)
{
    struct wayland_win_data *data;
    BOOL ret = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;

    /* The cached Wayland config is refreshed from WindowPosChanged, but this
     * query runs during calc_winpos. Recheck the live style so a borderless
     * fullscreen transition cannot be clamped by stale configure bounds. */
    if ((NtUserGetWindowLongW(hwnd, GWL_STYLE) & WS_THICKFRAME) && data->wayland_surface)
        ret = wayland_surface_get_max_track_size(data->wayland_surface, size);

    wayland_win_data_release(data);
    return ret;
}

/* True when the client surface occludes this window's GDI buffer. A detached
 * or reparented client does not count. */
static BOOL window_client_surface_attached(struct wayland_win_data *data)
{
    return data->wayland_surface && data->client_surface && data->client_surface->wl_subsurface &&
           data->client_surface->toplevel == data->hwnd &&
           data->client_surface->toplevel_wl_surface == data->wayland_surface->wl_surface;
}

BOOL wayland_win_data_has_scaled_client(struct wayland_win_data *data)
{
    return window_client_surface_attached(data) && ReadAcquire(&data->client_surface->has_presented) &&
           wayland_client_surface_scales_presentation(data->wayland_surface, data->client_surface,
                                                      data->content_over_producer);
}

static BOOL window_client_surface_pending_first_frame(struct wayland_win_data *data)
{
    return data->client_surface && !ReadAcquire(&data->client_surface->has_presented);
}

static BOOL window_surface_has_hwnd_dmabuf_content(HWND hwnd)
{
    struct wayland_win_data *data;
    BOOL ret = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    ret = data->wayland_surface && wayland_surface_has_hwnd_dmabuf_content(data->wayland_surface);
    wayland_win_data_release(data);

    return ret;
}

BOOL set_window_surface_contents(HWND hwnd, struct wayland_shm_buffer *shm_buffer,
                                 HRGN damage_region, BOOL overlay_content,
                                 HRGN clip_region, struct wayland_shm_buffer *previous)
{
    struct wayland_surface *wayland_surface;
    struct wayland_win_data *data;
    BOOL committed = FALSE;
    BOOL has_content_over_producer = FALSE;
    BOOL content_over_changed;
    uint32_t current_serial;

    if (!(data = wayland_win_data_get(hwnd))) return FALSE;
    /* A client present can remove same-window GDI while the flush prepares
     * its buffer. Retry against the new contents instead of resurrecting it. */
    if (shm_buffer && shm_buffer->client_paint_region && data->window_contents != previous)
    {
        wayland_win_data_release(data);
        return FALSE;
    }
    if (shm_buffer)
    {
        RECT fullscreen_rect, source;
        BOOL application_fullscreen =
            wayland_win_data_get_fullscreen_rect(data, TRUE, &fullscreen_rect);
        BOOL fullscreen = wayland_win_data_is_fullscreen(data);
        BOOL clip_content;

        source = wayland_win_data_get_shm_source(data, application_fullscreen, fullscreen);
        if (IsRectEmpty(&source))
        {
            source.left = source.top = 0;
            source.right = shm_buffer->width;
            source.bottom = shm_buffer->height;
        }
        clip_content = clip_region && NtGdiRectInRegion(clip_region, &source);
        shm_buffer->content_over_producer = overlay_content || clip_content;
        has_content_over_producer = shm_buffer->content_over_producer || shm_buffer->client_paint_region;
    }
    content_over_changed = data->content_over_producer != has_content_over_producer;
    data->content_over_producer = has_content_over_producer;

    wayland_surface = data->wayland_surface;
    if (wayland_surface && wayland_surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
        wayland_surface->window.minimized)
    {
        wayland_win_data_release(data);
        return TRUE;
    }

    /* Direct parent presentation must see the current parent buffer. */
    if (data->window_contents)
        wayland_shm_buffer_unref(data->window_contents);
    data->window_contents = NULL;
    if (shm_buffer && !data->external_host)
    {
        wayland_shm_buffer_ref(shm_buffer);
        data->window_contents = shm_buffer;
    }

    if (data->external_host || (wayland_surface && !wayland_surface->window.visible))
    {
        /* Keep the latest bitmap while cloaked, but do not attach it to the
         * roleless surface. The next mapping exposes this retained content. */
        committed = TRUE;
    }
    else if (wayland_surface)
    {
        if (wayland_surface_has_external_commit_owner(wayland_surface))
        {
            if (has_content_over_producer) invalidate_direct_toplevel(wayland_surface);
            committed = TRUE;
        }
        else if (wayland_win_data_has_scaled_client(data))
        {
            committed = TRUE;
        }
        else if (!shm_buffer && wayland_surface_has_direct_dmabuf_content(wayland_surface))
        {
            committed = TRUE;
        }
        else
        {
            current_serial = wayland_surface->current.serial;
            if (wayland_surface_reconfigure(wayland_surface))
            {
                if (wayland_surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
                    wayland_surface->current.serial != current_serial)
                    wayland_win_data_update_wayland_state(data);

                /* sync the alpha multiplier if it has changed due to SLWA/ULW */
                if (data->alpha_multiplier != wayland_surface->alpha_multiplier)
                {
                    wayland_surface->alpha_multiplier = data->alpha_multiplier;
                    wayland_surface_sync_alpha(wayland_surface);
                }

                if (shm_buffer)
                {
                    wayland_surface_prepare_direct_dmabuf_shm_commit(wayland_surface);
                    wayland_surface_commit_shm(wayland_surface, shm_buffer, damage_region);
                    wayland_surface_finish_direct_dmabuf_shm_commit(wayland_surface);
                    wayland_surface->ensured_contents = WAYLAND_SURFACE_ENSURED_FLUSH;
                    wayland_surface_update_hwnd_dmabufs(wayland_surface);
                    committed = TRUE;
                }
                else if (data->client_surface && window_client_surface_attached(data) &&
                         !window_client_surface_pending_first_frame(data))
                    committed = TRUE;
                else
                    committed = wayland_surface_attach_transparent_carrier(wayland_surface);
            }
            else
            {
                TRACE("Wayland surface not configured yet, not flushing\n");
            }
        }
    }

    /* Reclassify when parent content over the producer changes. */
    if (committed && data->client_surface &&
        !window_client_surface_pending_first_frame(data))
    {
        if (window_client_surface_attached(data))
        {
            if (!shm_buffer || content_over_changed ||
                (has_content_over_producer && data->client_surface->stack_above_parent))
                wayland_client_surface_attach(data->client_surface, data->toplevel);
        }
        else if (shm_buffer)
            wayland_client_surface_attach(data->client_surface, NULL);
    }

    wayland_win_data_release(data);

    return committed;
}

struct wayland_shm_buffer *get_window_surface_contents(HWND hwnd)
{
    struct wayland_shm_buffer *shm_buffer;
    struct wayland_win_data *data;

    if (!(data = wayland_win_data_get(hwnd))) return NULL;
    if ((shm_buffer = data->window_contents)) wayland_shm_buffer_ref(shm_buffer);
    wayland_win_data_release(data);

    return shm_buffer;
}

void wayland_window_init(void)
{
    pthread_mutexattr_t attr;

    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&win_data_mutex, &attr);
    pthread_mutexattr_destroy(&attr);
}

void ensure_window_surface_contents(HWND hwnd, struct wayland_client_surface *presented)
{
    BOOL has_dmabuf_content = FALSE, expose = FALSE;
    struct wayland_shm_buffer *buffer;
    struct wayland_surface *wayland_surface;
    struct wayland_win_data *data;
    uint32_t current_serial;

    if (!(data = wayland_win_data_get(hwnd)))
    {
        TRACE("hwnd=%p no wayland data for ensure contents\n", hwnd);
        return;
    }

    TRACE("hwnd=%p wayland_surface=%p\n", hwnd, data->wayland_surface);

    if (presented && data->client_surface == presented && data->window_contents &&
        data->window_contents->client_paint_region &&
        (buffer = wayland_shm_buffer_without_client_paint(data->window_contents)))
    {
        set_window_surface_contents(hwnd, buffer, buffer->damage_region,
                                    buffer->content_over_producer, 0, data->window_contents);
        wayland_shm_buffer_unref(buffer);
    }

    if ((wayland_surface = data->wayland_surface))
    {
        wayland_surface_ensure_contents(wayland_surface, data->client_surface);
        has_dmabuf_content = wayland_surface_has_hwnd_dmabuf_content(wayland_surface);

        if (wayland_surface->window.visible)
        {
            /* Toplevel configure state is independent of its pixel source. */
            current_serial = wayland_surface->current.serial;
            if (wayland_surface->processing.serial &&
                wayland_surface->processing.processed &&
                wayland_surface_reconfigure(wayland_surface))
            {
                if (wayland_surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
                    wayland_surface->current.serial != current_serial)
                    wayland_win_data_update_wayland_state(data);
                wayland_surface_commit_pending_state(wayland_surface);
            }

            /* Mapping needs a buffer even when the application starts minimized
             * and never paints. Wait for both the minimize request and configure;
             * later minimized updates still leave the existing contents alone. */
            if (wayland_surface_is_toplevel(wayland_surface) &&
                wayland_surface->window.minimized && wayland_surface->comitted.minimized &&
                !wayland_surface->content_width)
                wayland_surface_attach_transparent_carrier(wayland_surface);

            /* Producer content already visible: do not create a fallback
             * window surface that could replace its carrier with default pixels. */
            if (!wayland_surface->window.minimized &&
                !data->window_contents && !has_dmabuf_content) expose = TRUE;
        }

        /* Flush queued commits now: the dmabuf present path has no other flush
         * point. They would otherwise sit in the output buffer until the event
         * thread next wakes, throttling presentation to that rate. */
        wl_display_flush(process_wayland.wl_display);
    }

    wayland_win_data_release(data);

    if (expose) NtUserExposeWindowSurface(hwnd, 0, NULL, 0);
}
