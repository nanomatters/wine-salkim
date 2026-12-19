/*
 * Wayland file drag source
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

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "waylanddrv.h"
#include "oleidl.h"

#define COPY WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY

/* Outgoing drags use the initiating pointer grab. The data device mutex
 * protects the source and the private copy of the delayed OLE data. */
static struct
{
    HWND tracker;
    struct wl_data_source *proxy;
    void *uris;
    size_t size;
    enum { UNKNOWN, ACCEPTED, REJECTED } mime, action;
    UINT64 dropped;
    HRESULT result;
} source;

static void source_target(void *data, struct wl_data_source *proxy, const char *type)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy)
        source.mime = type && !strcmp(type, "text/uri-list") ? ACCEPTED : REJECTED;
    pthread_mutex_unlock(&device->mutex);
}

static void source_send(void *data, struct wl_data_source *proxy, const char *type, int fd)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy && !strcmp(type, "text/uri-list"))
        wayland_send_data(fd, source.uris, source.size);
    else close(fd);
    pthread_mutex_unlock(&device->mutex);
}

static void clear_source(HRESULT result)
{
    wl_data_source_destroy(source.proxy);
    source.proxy = NULL;
    free(source.uris);
    source.uris = NULL;
    source.result = result;
    wl_display_flush(process_wayland.wl_display);
}

/* Called while removing the seat, with the data device locked. */
void wayland_drag_source_deinit(void)
{
    if (source.proxy) clear_source(DRAGDROP_S_CANCEL);
}

static void source_cancelled(void *data, struct wl_data_source *proxy)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy) clear_source(DRAGDROP_S_CANCEL);
    pthread_mutex_unlock(&device->mutex);
}

static void source_performed(void *data, struct wl_data_source *proxy)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy) source.dropped = wayland_time_ms();
    pthread_mutex_unlock(&device->mutex);
}

/* COPY is our only offered action. Some compositors send just the
 * accepted MIME type, others send only the negotiated action. */
static BOOL source_accepted(void)
{
    return source.mime != REJECTED && source.action != REJECTED &&
           (source.mime == ACCEPTED || source.action == ACCEPTED);
}

static void source_finished(void *data, struct wl_data_source *proxy)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy) clear_source(source_accepted() ? DRAGDROP_S_DROP : DRAGDROP_S_CANCEL);
    pthread_mutex_unlock(&device->mutex);
}

static void source_action(void *data, struct wl_data_source *proxy, uint32_t action)
{
    struct wayland_data_device *device = &process_wayland.data_device;

    pthread_mutex_lock(&device->mutex);
    if (source.proxy == proxy) source.action = action == COPY ? ACCEPTED : REJECTED;
    pthread_mutex_unlock(&device->mutex);
}

static const struct wl_data_source_listener source_listener =
{
    source_target,
    source_send,
    source_cancelled,
    source_performed,
    source_finished,
    source_action,
};

static BOOL start_drag(HWND tracker, void *uris, size_t size)
{
    struct wayland_data_device *device = &process_wayland.data_device;
    struct wayland_pointer *pointer = &process_wayland.pointer;
    BOOL ready;

    pthread_mutex_lock(&device->mutex);
    pthread_mutex_lock(&pointer->mutex);
    ready = !source.tracker && device->wl_data_device &&
            wl_data_device_get_version(device->wl_data_device) >= WL_DATA_SOURCE_SET_ACTIONS_SINCE_VERSION &&
            pointer->focused_wl_surface && pointer->button_serial && pointer->drag_outside &&
            pointer->button_count == 1 && !pointer->external_input_active;
    if (ready && uris)
    {
        source.proxy = wl_data_device_manager_create_data_source(process_wayland.wl_data_device_manager);
        if (!source.proxy) ready = FALSE;
        else
        {
            source.tracker = tracker;
            source.uris = uris;
            source.size = size;
            wl_data_source_add_listener(source.proxy, &source_listener, NULL);
            wl_data_source_offer(source.proxy, "text/uri-list");
            wl_data_source_set_actions(source.proxy, COPY);
            wl_data_device_start_drag(device->wl_data_device, source.proxy,
                                      pointer->focused_wl_surface, NULL, pointer->button_serial);
            wl_display_flush(process_wayland.wl_display);
        }
    }
    pthread_mutex_unlock(&pointer->mutex);
    pthread_mutex_unlock(&device->mutex);
    return ready;
}

LRESULT WAYLAND_DragDropSource(HWND hwnd, UINT msg, const void *data, SIZE_T size)
{
    struct wayland_data_device *device = &process_wayland.data_device;
    HRESULT result = DRAGDROP_S_CANCEL;
    BOOL release = FALSE;
    void *uris;

    switch (msg)
    {
    case WINE_DRAG_DROP_SOURCE_QUERY:
        return start_drag(hwnd, NULL, 0);
    case WINE_DRAG_DROP_SOURCE_START:
        if (!hwnd || !data || !(uris = wayland_export_files((void *)data, size, &size))) return FALSE;
        if (start_drag(hwnd, uris, size)) return TRUE;
        free(uris);
        return FALSE;
    }

    pthread_mutex_lock(&device->mutex);
    if (hwnd && source.tracker == hwnd)
    {
        /* A target can disappear after drop_performed without a finish. */
        if (source.proxy && (msg == WINE_DRAG_DROP_SOURCE_CANCEL ||
            (source.dropped && wayland_time_ms() - source.dropped > 5000)))
            clear_source(DRAGDROP_S_CANCEL);
        result = source.result;
        if (result == S_OK)
        {
            if (!source_accepted()) result = S_FALSE;
        }
        else
        {
            release = TRUE;
            memset(&source, 0, sizeof(source));
        }
    }
    pthread_mutex_unlock(&device->mutex);

    /* A compositor grab consumes the release. Pair it with the original
     * down before the OLE tracker lets go of mouse capture. */
    if (release && (NtUserGetAsyncKeyState(VK_LBUTTON) & 0x8000))
    {
        INPUT input = {.type = INPUT_MOUSE, .mi.dwFlags = MOUSEEVENTF_LEFTUP};
        NtUserSendHardwareInput(hwnd, 0, &input, 0);
    }
    return result;
}
