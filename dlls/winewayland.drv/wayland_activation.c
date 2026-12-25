/*
 * Wayland window activation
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

#include <stdlib.h>
#include <string.h>

#include "waylanddrv.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);

struct wayland_activation_request
{
    HWND target;
    BOOL require_foreground;
};

static HWND activation_root(HWND hwnd)
{
    HWND root = hwnd ? NtUserGetAncestor(hwnd, GA_ROOT) : NULL;
    return root ? root : hwnd;
}

void wayland_activation_set_serial(enum wayland_activation_serial_kind kind,
                                   HWND hwnd, uint32_t serial)
{
    struct wayland_activation_serial *entry;

    if (kind >= WAYLAND_ACTIVATION_SERIAL_COUNT || !hwnd || !serial) return;
    hwnd = activation_root(hwnd);

    pthread_mutex_lock(&process_wayland.activation_mutex);
    entry = &process_wayland.activation_serials[kind];
    entry->hwnd = hwnd;
    entry->serial = serial;
    entry->generation = ++process_wayland.activation_serial_generation;
    pthread_mutex_unlock(&process_wayland.activation_mutex);
}

void wayland_activation_clear_serial(enum wayland_activation_serial_kind kind, HWND hwnd)
{
    struct wayland_activation_serial *entry;

    if (kind >= WAYLAND_ACTIVATION_SERIAL_COUNT || !hwnd) return;
    hwnd = activation_root(hwnd);

    pthread_mutex_lock(&process_wayland.activation_mutex);
    entry = &process_wayland.activation_serials[kind];
    if (entry->hwnd == hwnd) memset(entry, 0, sizeof(*entry));
    pthread_mutex_unlock(&process_wayland.activation_mutex);
}

uint32_t wayland_activation_get_input_serial(HWND hwnd)
{
    const struct wayland_activation_serial *input =
        &process_wayland.activation_serials[WAYLAND_ACTIVATION_SERIAL_INPUT];
    uint32_t serial;

    pthread_mutex_lock(&process_wayland.activation_mutex);
    serial = input->hwnd == hwnd ? input->serial : 0;
    pthread_mutex_unlock(&process_wayland.activation_mutex);
    return serial;
}

uint32_t wayland_activation_get_serial(HWND hwnd)
{
    UINT64 generation = 0;
    uint32_t serial = 0;
    unsigned int i;

    hwnd = activation_root(hwnd);
    pthread_mutex_lock(&process_wayland.activation_mutex);
    for (i = 0; i < WAYLAND_ACTIVATION_SERIAL_COUNT; i++)
    {
        const struct wayland_activation_serial *entry = &process_wayland.activation_serials[i];
        if (entry->hwnd == hwnd && entry->generation > generation)
        {
            serial = entry->serial;
            generation = entry->generation;
        }
    }
    pthread_mutex_unlock(&process_wayland.activation_mutex);
    return serial;
}

static void xdg_activation_token_handle_done(void *user_data,
                                             struct xdg_activation_token_v1 *token_proxy,
                                             const char *token)
{
    struct wayland_activation_request *request = user_data;
    size_t token_size = strlen(token) + 1;
    COPYDATASTRUCT data = {
        .dwData = WAYLAND_ACTIVATION_TOKEN_MAGIC,
        .cbData = (DWORD)token_size,
        .lpData = (void *)token,
    };

    if (token_size <= WAYLAND_ACTIVATION_TOKEN_MAX_SIZE &&
        (!request->require_foreground || NtUserGetForegroundWindow() == request->target) &&
        NtUserIsWindow(request->target))
        NtUserMessageCall(request->target, WM_WINE_ACTIVATION_TOKEN,
                          request->require_foreground, (LPARAM)&data, NULL,
                          NtUserSendNotifyMessage, FALSE);

    xdg_activation_token_v1_destroy(token_proxy);
    free(request);
}

const static struct xdg_activation_token_v1_listener xdg_activation_listener = {
    xdg_activation_token_handle_done
};

void wayland_request_activation(HWND target, struct wayland_surface *requester,
                                BOOL foreground, uint32_t serial, BOOL set_app_id)
{
    struct wayland_seat *seat = &process_wayland.seat;
    struct wayland_activation_request *request;
    struct xdg_activation_token_v1 *token;

    if (!process_wayland.xdg_activation_v1) return;
    if (!requester || requester->role == WAYLAND_SURFACE_ROLE_NONE) return;

    if (!(token = xdg_activation_v1_get_activation_token(process_wayland.xdg_activation_v1)))
    {
        ERR("Failed to create activation token!\n");
        return;
    }
    if (!(request = calloc(1, sizeof(*request))))
    {
        xdg_activation_token_v1_destroy(token);
        return;
    }
    request->target = target;
    request->require_foreground = foreground;

    pthread_mutex_lock(&seat->mutex);
    xdg_activation_token_v1_add_listener(token, &xdg_activation_listener, request);
    xdg_activation_token_v1_set_surface(token, requester->wl_surface);
    if (foreground && set_app_id && process_name)
        xdg_activation_token_v1_set_app_id(token, process_name);
    if (serial && seat->wl_seat) xdg_activation_token_v1_set_serial(token, serial, seat->wl_seat);
    xdg_activation_token_v1_commit(token);
    pthread_mutex_unlock(&seat->mutex);
    wl_display_flush(process_wayland.wl_display);
}

void wayland_activation_apply_token(struct wayland_win_data *data, const char *token,
                                    BOOL defer)
{
    struct wayland_surface *surface;
    char *copy;

    if (!token || !token[0] || !process_wayland.xdg_activation_v1) return;

    surface = data->wayland_surface;
    if (surface && wayland_surface_is_toplevel(surface))
    {
        free(data->pending_activation_token);
        data->pending_activation_token = NULL;
        xdg_activation_v1_activate(process_wayland.xdg_activation_v1, token,
                                   surface->wl_surface);
        wl_display_flush(process_wayland.wl_display);
        return;
    }

    if (!defer || !(copy = strdup(token))) return;
    free(data->pending_activation_token);
    data->pending_activation_token = copy;
}

void wayland_activation_apply_pending(struct wayland_win_data *data, BOOL foreground)
{
    char *token = data->pending_activation_token;

    if (!data->wayland_surface || !wayland_surface_is_toplevel(data->wayland_surface)) return;
    data->pending_activation_token = NULL;
    if (!foreground)
    {
        free(token);
        return;
    }
    if (!token) token = wayland_take_process_activation_token();
    if (!token) return;

    wayland_activation_apply_token(data, token, FALSE);
    free(token);
}
