/*
 * Wayland primary text selection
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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "waylanddrv.h"
#include "primary-selection-unstable-v1-client-protocol.h"

/* Primary belongs to the client with keyboard focus. Keep it independent
 * from both the Win32 clipboard owner and the desktop's data-control device. */
static pthread_mutex_t primary_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct zwp_primary_selection_device_v1 *device;
static struct zwp_primary_selection_source_v1 *source;
static struct zwp_primary_selection_offer_v1 *offer;
static char *selection;
static HWND pending_hwnd;
static const char utf8[] = "text/plain;charset=utf-8";

static void primary_send(void *data, struct zwp_primary_selection_source_v1 *sender,
                         const char *type, int fd)
{
    pthread_mutex_lock(&primary_mutex);
    if (sender == source && (!strcmp(type, utf8) || !strcmp(type, "text/plain")))
        wayland_send_data(fd, selection, strlen(selection));
    else close(fd);
    pthread_mutex_unlock(&primary_mutex);
}

static void clear_source(void)
{
    if (source) zwp_primary_selection_source_v1_destroy(source);
    source = NULL;
    free(selection);
    selection = NULL;
}

static void primary_cancelled(void *data, struct zwp_primary_selection_source_v1 *sender)
{
    pthread_mutex_lock(&primary_mutex);
    if (sender == source) clear_source();
    pthread_mutex_unlock(&primary_mutex);
}

static const struct zwp_primary_selection_source_v1_listener source_listener =
{
    primary_send,
    primary_cancelled,
};

static void primary_type(void *data, struct zwp_primary_selection_offer_v1 *proxy, const char *type)
{
    char *current = zwp_primary_selection_offer_v1_get_user_data(proxy);

    if (strcasecmp(type, utf8) && strcasecmp(type, "text/plain")) return;
    if (current && !strcasecmp(current, utf8)) return;
    free(current);
    zwp_primary_selection_offer_v1_set_user_data(proxy, strdup(type));
}

static const struct zwp_primary_selection_offer_v1_listener offer_listener = {primary_type};

static void primary_offer(void *data, struct zwp_primary_selection_device_v1 *dev,
                          struct zwp_primary_selection_offer_v1 *proxy)
{
    zwp_primary_selection_offer_v1_add_listener(proxy, &offer_listener, NULL);
}

static void primary_selection(void *data, struct zwp_primary_selection_device_v1 *dev,
                              struct zwp_primary_selection_offer_v1 *proxy)
{
    pthread_mutex_lock(&primary_mutex);
    if (offer)
    {
        free(zwp_primary_selection_offer_v1_get_user_data(offer));
        zwp_primary_selection_offer_v1_destroy(offer);
    }
    offer = proxy;
    pthread_mutex_unlock(&primary_mutex);
}

static const struct zwp_primary_selection_device_v1_listener device_listener =
{
    primary_offer,
    primary_selection,
};

void wayland_primary_init(void)
{
    pthread_mutex_lock(&primary_mutex);
    device = zwp_primary_selection_device_manager_v1_get_device(
            process_wayland.primary_manager, process_wayland.seat.wl_seat);
    if (device) zwp_primary_selection_device_v1_add_listener(device, &device_listener, NULL);
    pthread_mutex_unlock(&primary_mutex);
}

void wayland_primary_deinit(void)
{
    primary_selection(NULL, device, NULL);
    pthread_mutex_lock(&primary_mutex);
    clear_source();
    if (device) zwp_primary_selection_device_v1_destroy(device);
    device = NULL;
    pending_hwnd = NULL;
    pthread_mutex_unlock(&primary_mutex);
}

static void publish(HWND hwnd, uint32_t serial)
{
    char *text;

    if (!serial || serial != wayland_activation_get_input_serial(hwnd)) return;
    if (!(text = wayland_edit_selection(hwnd))) return;

    pthread_mutex_lock(&primary_mutex);
    if (device && (!selection || strcmp(selection, text)))
    {
        clear_source();
        source = zwp_primary_selection_device_manager_v1_create_source(process_wayland.primary_manager);
        if (source)
        {
            selection = text;
            text = NULL;
            zwp_primary_selection_source_v1_add_listener(source, &source_listener, NULL);
            zwp_primary_selection_source_v1_offer(source, utf8);
            zwp_primary_selection_source_v1_offer(source, "text/plain");
            zwp_primary_selection_device_v1_set_selection(device, source, serial);
            wl_display_flush(process_wayland.wl_display);
        }
    }
    pthread_mutex_unlock(&primary_mutex);
    free(text);
}

void wayland_primary_queue(HWND hwnd)
{
    uint32_t serial;

    if (!(serial = wayland_activation_get_input_serial(hwnd))) return;
    pthread_mutex_lock(&primary_mutex);
    if (device && pending_hwnd != hwnd &&
        NtUserPostMessage(hwnd, WM_WAYLAND_PRIMARY_SELECTION, serial, 0))
        pending_hwnd = hwnd;
    pthread_mutex_unlock(&primary_mutex);
}

void wayland_primary_update(HWND hwnd, uint32_t serial)
{
    pthread_mutex_lock(&primary_mutex);
    if (pending_hwnd == hwnd) pending_hwnd = NULL;
    pthread_mutex_unlock(&primary_mutex);
    publish(hwnd, serial);
}

void wayland_primary_paste(HWND hwnd, uint32_t serial)
{
    char *type, *bytes;
    size_t size;
    int fds[2], fd = -1;
    HWND edit;

    if (!serial || serial != wayland_activation_get_input_serial(hwnd) ||
        !(edit = wayland_edit_paste_target(hwnd))) return;
    pthread_mutex_lock(&primary_mutex);
    if (offer && (type = zwp_primary_selection_offer_v1_get_user_data(offer)) &&
        !pipe2(fds, O_CLOEXEC))
    {
        zwp_primary_selection_offer_v1_receive(offer, type, fds[1]);
        close(fds[1]);
        wl_display_flush(process_wayland.wl_display);
        fd = fds[0];
    }
    pthread_mutex_unlock(&primary_mutex);

    if (fd < 0) return;
    bytes = wayland_receive_data(fd, &size);
    close(fd);
    if (!bytes) return;
    if (edit == wayland_edit_paste_target(hwnd)) wayland_edit_paste(edit, bytes, size);
    free(bytes);
}
