/*
 * Wayland file drag and drop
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

#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "waylanddrv.h"
#include "oleidl.h"

#define COPY WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY

/* The reader owns the protocol events. Only the window thread may call
 * user32, and neither a pipe read nor an application callback may hold a
 * driver lock. A generation identifies queued events across leave/enter. */
static pthread_mutex_t drag_mutex = PTHREAD_MUTEX_INITIALIZER;
static UINT next_id, ole_id;
static struct
{
    UINT id;
    HWND hwnd;
    struct wl_surface *surface;
    struct wl_data_offer *offer;
    const char *mime;
    uint32_t serial, action;
    wl_fixed_t x, y;
    BOOL posted, pending, dropped, accepted, moved;
} target;

static void clear_target(void)
{
    if (!target.offer) return;
    wayland_destroy_drag_offer(target.offer);
    memset(&target, 0, sizeof(target));
    wl_display_flush(process_wayland.wl_display);
}

static void post_update(void)
{
    if (!target.posted)
    {
        if (NtUserPostMessage(target.hwnd, WM_WAYLAND_DRAG_UPDATE, target.id, 0))
            target.posted = TRUE;
        else clear_target();
    }
}

static void leave_ole(UINT id);

static void cancel_target(void)
{
    if (target.offer && ole_id == target.id) post_update();
    clear_target();
}

void wayland_drag_cancel(HWND hwnd)
{
    UINT id = 0;

    pthread_mutex_lock(&drag_mutex);
    if (!hwnd) cancel_target();
    else if (hwnd == target.hwnd)
    {
        id = target.id;
        clear_target();
    }
    pthread_mutex_unlock(&drag_mutex);
    /* A dying window cannot receive another posted update. */
    if (id) leave_ole(id);
}

void wayland_drag_enter(struct wl_surface *surface, uint32_t serial, wl_fixed_t x, wl_fixed_t y,
                        struct wl_data_offer *offer, const char *mime, uint32_t action)
{
    HWND hwnd = surface ? wl_surface_get_user_data(surface) : NULL;

    pthread_mutex_lock(&drag_mutex);
    cancel_target();
    if (offer && hwnd && mime)
    {
        target.id = ++next_id;
        if (!target.id) target.id = ++next_id;
        target.hwnd = hwnd;
        target.surface = surface;
        target.offer = offer;
        target.mime = mime;
        target.serial = serial;
        target.action = action;
        target.x = x;
        target.y = y;
        target.pending = TRUE;
        target.accepted = TRUE;
        if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION)
            wl_data_offer_set_actions(offer, COPY, COPY);
        else target.action = COPY;
        wl_data_offer_accept(offer, serial, mime);
        post_update();
    }
    else if (offer)
    {
        wl_data_offer_accept(offer, serial, NULL);
        wayland_destroy_drag_offer(offer);
    }
    pthread_mutex_unlock(&drag_mutex);
}

void wayland_drag_action(struct wl_data_offer *offer, uint32_t action)
{
    pthread_mutex_lock(&drag_mutex);
    if (target.offer == offer) target.action = action;
    pthread_mutex_unlock(&drag_mutex);
}

void wayland_drag_motion(wl_fixed_t x, wl_fixed_t y)
{
    pthread_mutex_lock(&drag_mutex);
    if (target.offer && !target.dropped)
    {
        target.x = x;
        target.y = y;
        target.moved = TRUE;
        post_update();
    }
    pthread_mutex_unlock(&drag_mutex);
}

void wayland_drag_leave(void)
{
    pthread_mutex_lock(&drag_mutex);
    /* A leave following drop ends pointer focus, not the transfer. */
    if (!target.dropped) cancel_target();
    pthread_mutex_unlock(&drag_mutex);
}

void wayland_drag_drop(void)
{
    pthread_mutex_lock(&drag_mutex);
    if (target.offer)
    {
        target.dropped = TRUE;
        post_update();
    }
    pthread_mutex_unlock(&drag_mutex);
}

static BOOL drag_point(HWND hwnd, struct wl_surface *surface, double x, double y, POINT *point)
{
    struct wayland_win_data *data;
    RECT rect;
    BOOL ret;

    if (!(data = wayland_win_data_get(hwnd)))
        return wayland_hwnd_dmabuf_surface_coords_to_screen(surface, x, y, point, &rect, TRUE) &&
               point->x >= rect.left && point->x < rect.right &&
               point->y >= rect.top && point->y < rect.bottom;

    if ((ret = !!data->wayland_surface))
    {
        wayland_surface_coords_to_screen(data->wayland_surface, data, x, y, &x, &y);
        point->x = floor(x);
        point->y = floor(y);
        rect = wayland_surface_get_input_rect(data->wayland_surface, data);
        ret = point->x >= rect.left && point->x < rect.right &&
              point->y >= rect.top && point->y < rect.bottom;
    }
    wayland_win_data_release(data);
    return ret;
}

static struct format_entry *receive_files(int fd, UINT *total)
{
    struct format_entry *entry;
    void *bytes, *files;
    size_t size;

    bytes = wayland_receive_data(fd, &size);
    close(fd);
    if (!bytes) return NULL;
    files = wayland_import_files(bytes, size, &size);
    free(bytes);
    if (!files) return NULL;
    /* KeUserModeCallback copies the payload onto the Windows stack. */
    if (size > 65536)
    {
        free(files);
        return NULL;
    }
    *total = offsetof(struct format_entry, data) + ((size + 7) & ~7);
    if ((entry = calloc(1, *total)))
    {
        entry->format = CF_HDROP;
        entry->size = size;
        memcpy(entry->data, files, size);
    }
    free(files);
    return entry;
}

static void leave_ole(UINT id)
{
    BOOL leave;

    pthread_mutex_lock(&drag_mutex);
    if ((leave = id && ole_id == id)) ole_id = 0;
    pthread_mutex_unlock(&drag_mutex);
    if (leave) NtUserMessageCall(0, WINE_DRAG_DROP_LEAVE, 0, 0, NULL, NtUserDragDropCall, FALSE);
}

void wayland_drag_update(HWND hwnd, UINT id)
{
    struct format_entry *entry;
    struct wl_surface *surface;
    BOOL accepted = FALSE, dropped;
    int fds[2];
    double x, y;
    POINT pt;
    UINT size;

    pthread_mutex_lock(&drag_mutex);
    if (!id || id != target.id || hwnd != target.hwnd)
    {
        pthread_mutex_unlock(&drag_mutex);
        leave_ole(id);
        return;
    }
    if (target.pending)
    {
        target.pending = FALSE;
        if (pipe2(fds, O_CLOEXEC)) goto failed;
        wl_data_offer_receive(target.offer, target.mime, fds[1]);
        close(fds[1]);
        wl_display_flush(process_wayland.wl_display);
        pthread_mutex_unlock(&drag_mutex);
        entry = receive_files(fds[0], &size);
        pthread_mutex_lock(&drag_mutex);
        if (target.id != id || !entry)
        {
            free(entry);
            goto failed;
        }
        pthread_mutex_unlock(&drag_mutex);
        accepted = !NtUserMessageCall(0, WINE_DRAG_DROP_ENTER, size, (LPARAM)entry,
                                      NULL, NtUserDragDropCall, FALSE);
        free(entry);
        pthread_mutex_lock(&drag_mutex);
        if (!accepted) goto failed;
        ole_id = id;
        if (target.id != id) goto failed;
    }
    surface = target.surface;
    x = wl_fixed_to_double(target.x);
    y = wl_fixed_to_double(target.y);
    target.moved = FALSE;
    dropped = target.dropped;
    if (dropped && (!target.accepted || target.action != COPY)) goto failed;
    pthread_mutex_unlock(&drag_mutex);

    accepted = drag_point(hwnd, surface, x, y, &pt) &&
               (NtUserMessageCall(hwnd, WINE_DRAG_DROP_DRAG, MAKELONG(pt.x, pt.y),
                                  DROPEFFECT_COPY, NULL, NtUserDragDropCall, FALSE) & DROPEFFECT_COPY);
    pthread_mutex_lock(&drag_mutex);
    if (id != target.id) goto failed;
    if (dropped)
    {
        if (!accepted) goto failed;
        ole_id = 0;
        pthread_mutex_unlock(&drag_mutex);
        accepted = NtUserMessageCall(hwnd, WINE_DRAG_DROP_DROP, 0, 0, NULL,
                                     NtUserDragDropCall, FALSE) & DROPEFFECT_COPY;
        pthread_mutex_lock(&drag_mutex);
        if (id == target.id)
        {
            if (accepted && wl_data_offer_get_version(target.offer) >= WL_DATA_OFFER_FINISH_SINCE_VERSION)
                wl_data_offer_finish(target.offer);
            clear_target();
        }
    }
    else
    {
        /* DragEnter and DragOver can pump messages. Post the next update
         * only once the previous callback has returned. */
        target.posted = FALSE;
        if (target.moved || target.dropped) post_update();
        else if (target.accepted != accepted)
        {
            target.accepted = accepted;
            wl_data_offer_accept(target.offer, target.serial, accepted ? target.mime : NULL);
            wl_display_flush(process_wayland.wl_display);
        }
    }
    pthread_mutex_unlock(&drag_mutex);
    return;

failed:
    if (id == target.id)
    {
        if (!target.dropped) wl_data_offer_accept(target.offer, target.serial, NULL);
        clear_target();
    }
    pthread_mutex_unlock(&drag_mutex);
    leave_ole(id);
}
