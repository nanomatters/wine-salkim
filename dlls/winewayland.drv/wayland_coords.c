/*
 * Wayland coordinate transformations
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

#include <math.h>

#include "waylanddrv.h"

/**********************************************************************
 *          map_rect_to_surface
 *
 * Converts the window (logical) coordinates to wayland surface-local coordinates.
 */
RECT map_rect_to_surface(struct wayland_surface *surface, RECT rect)
{
    rect.left = round(rect.left / surface->window.scale);
    rect.top  = round(rect.top / surface->window.scale);
    rect.right = round(rect.right / surface->window.scale);
    rect.bottom  = round(rect.bottom / surface->window.scale);
    return rect;
}

/**********************************************************************
 *          map_point_to_surface
 *
 * Converts the window (logical) coordinates to wayland surface-local coordinates.
 */
POINT map_point_to_surface(struct wayland_surface *surface, POINT point)
{
    point.x = round(point.x / surface->window.scale);
    point.y  = round(point.y / surface->window.scale);
    return point;
}

/**********************************************************************
 *          map_rect_from_surface
 *
 * Converts the surface-local coordinates to window (logical) coordinates.
 */
RECT map_rect_from_surface(struct wayland_surface *surface, RECT rect)
{
    rect.left = round(rect.left * surface->window.scale);
    rect.top  = round(rect.top * surface->window.scale);
    rect.right = round(rect.right * surface->window.scale);
    rect.bottom  = round(rect.bottom * surface->window.scale);
    return rect;
}

/**********************************************************************
 *          map_point_from_surface
 *
 * Converts the surface-local coordinates to window (logical) coordinates.
 */
POINT map_point_from_surface(struct wayland_surface *surface, POINT point)
{
    point.x = round(point.x * surface->window.scale);
    point.y = round(point.y * surface->window.scale);
    return point;
}

struct wayland_surface_input_transform
{
    RECT surface; /* Wayland surface-local logical coordinates */
    RECT screen;  /* Win32 raw desktop coordinates */
    double scale_x, scale_y;
};

static RECT wayland_surface_get_input_surface_rect(struct wayland_surface *surface,
                                                   const struct wayland_win_data *data)
{
    struct wayland_client_surface *client;
    LONG width = surface->viewport_dest_width;
    LONG height = surface->viewport_dest_height;
    RECT rect;

    if (width <= 0)
        width = round((surface->window.rect.right - surface->window.rect.left) /
                      surface->window.scale);
    if (height <= 0)
        height = round((surface->window.rect.bottom - surface->window.rect.top) /
                       surface->window.scale);
    SetRect(&rect, 0, 0, width, height);

    if (data && (client = data->client_surface) &&
        !ReadAcquire(&client->direct_toplevel) &&
        client->toplevel_wl_surface == surface->wl_surface &&
        !IsRectEmpty(&client->rect))
        rect = client->rect;

    return rect;
}

static void wayland_surface_get_input_transform(struct wayland_surface *surface,
                                                const struct wayland_win_data *data,
                                                struct wayland_surface_input_transform *transform)
{
    RECT fullscreen_rect;
    BOOL fullscreen;
    LONG surface_width, surface_height, screen_width, screen_height;

    fullscreen = data && wayland_win_data_get_fullscreen_rect(data, TRUE,
                                                              &fullscreen_rect);
    if (data && !IsRectEmpty(&data->rects.client) &&
        (fullscreen || data->has_present_rect ||
         (surface->window.virtual_size.cx && surface->window.virtual_size.cy)))
    {
        /* Input remains in HWND client space while the present rectangle controls display. */
        transform->screen = data->rects.client;
    }
    else
    {
        transform->screen = surface->window.rect;
        data = NULL;
    }

    transform->surface = wayland_surface_get_input_surface_rect(surface, data);
    surface_width = transform->surface.right - transform->surface.left;
    surface_height = transform->surface.bottom - transform->surface.top;
    screen_width = transform->screen.right - transform->screen.left;
    screen_height = transform->screen.bottom - transform->screen.top;
    transform->scale_x = surface_width > 0 && screen_width > 0 ?
                         (double)screen_width / surface_width : surface->window.scale;
    transform->scale_y = surface_height > 0 && screen_height > 0 ?
                         (double)screen_height / surface_height : surface->window.scale;
}

RECT wayland_surface_get_input_rect(struct wayland_surface *surface,
                                    const struct wayland_win_data *data)
{
    struct wayland_surface_input_transform transform;

    wayland_surface_get_input_transform(surface, data, &transform);
    return transform.screen;
}

void wayland_surface_coords_to_screen(struct wayland_surface *surface,
                                      const struct wayland_win_data *data,
                                      double surface_x, double surface_y,
                                      double *screen_x, double *screen_y)
{
    struct wayland_surface_input_transform transform;

    wayland_surface_get_input_transform(surface, data, &transform);
    *screen_x = transform.screen.left +
                (surface_x - transform.surface.left) * transform.scale_x;
    *screen_y = transform.screen.top +
                (surface_y - transform.surface.top) * transform.scale_y;
}

void wayland_surface_delta_to_screen(struct wayland_surface *surface,
                                     const struct wayland_win_data *data,
                                     double surface_x, double surface_y,
                                     double *screen_x, double *screen_y)
{
    struct wayland_surface_input_transform transform;

    wayland_surface_get_input_transform(surface, data, &transform);
    *screen_x = surface_x * transform.scale_x;
    *screen_y = surface_y * transform.scale_y;
}

struct wayland_external_input_transform
{
    RECT surface;
    LONG width, height;
    double scale_x, scale_y;
};

static void wayland_surface_get_external_input_transform(
        struct wayland_surface *surface, const struct wayland_win_data *data,
        struct wayland_external_input_transform *transform)
{
    struct wayland_client_surface *client = data ? data->client_surface : NULL;
    UINT width = 0, height = 0;

    transform->surface = wayland_surface_get_input_surface_rect(surface, data);
    if (!client || !client_surface_get_presentation_size(&client->client, &width, &height))
    {
        width = max(1, transform->surface.right - transform->surface.left);
        height = max(1, transform->surface.bottom - transform->surface.top);
    }
    transform->width = width;
    transform->height = height;
    transform->scale_x = transform->surface.right > transform->surface.left ?
                         (double)width / (transform->surface.right - transform->surface.left) : 1.0;
    transform->scale_y = transform->surface.bottom > transform->surface.top ?
                         (double)height / (transform->surface.bottom - transform->surface.top) : 1.0;
}

void wayland_surface_coords_to_external_input(struct wayland_surface *surface,
                                              const struct wayland_win_data *data,
                                              double surface_x, double surface_y,
                                              LONG *input_x, LONG *input_y,
                                              LONG *input_width, LONG *input_height)
{
    struct wayland_external_input_transform transform;

    wayland_surface_get_external_input_transform(surface, data, &transform);
    *input_width = transform.width;
    *input_height = transform.height;
    *input_x = max(0, min((LONG)round((surface_x - transform.surface.left) *
                                     transform.scale_x), transform.width - 1));
    *input_y = max(0, min((LONG)round((surface_y - transform.surface.top) *
                                     transform.scale_y), transform.height - 1));
}

void wayland_surface_delta_to_external_input(struct wayland_surface *surface,
                                             const struct wayland_win_data *data,
                                             double surface_x, double surface_y,
                                             double *input_x, double *input_y,
                                             LONG *input_width, LONG *input_height)
{
    struct wayland_external_input_transform transform;

    wayland_surface_get_external_input_transform(surface, data, &transform);
    *input_width = transform.width;
    *input_height = transform.height;
    *input_x = surface_x * transform.scale_x;
    *input_y = surface_y * transform.scale_y;
}

void wayland_surface_coords_from_screen(struct wayland_surface *surface,
                                        const struct wayland_win_data *data,
                                        double screen_x, double screen_y,
                                        double *surface_x, double *surface_y)
{
    struct wayland_surface_input_transform transform;

    wayland_surface_get_input_transform(surface, data, &transform);
    *surface_x = transform.surface.left +
                 (screen_x - transform.screen.left) / transform.scale_x;
    *surface_y = transform.surface.top +
                 (screen_y - transform.screen.top) / transform.scale_y;
}

void wayland_surface_get_cursor_warp(struct wayland_surface *surface, const struct wayland_win_data *data,
                                     POINT pos, double *x, double *y)
{
    const RECT *geometry = &surface->geometry;
    const double inset = 0.5 + wl_fixed_to_double(1);

    wayland_surface_coords_from_screen(surface, data, pos.x + 0.5, pos.y + 0.5, x, y);

    /* KWin can assign a half-pixel tie to the adjacent output. Stay one
     * Wayland fixed-point unit inside that boundary after scaling. */
    if ((surface->current.state & WAYLAND_SURFACE_CONFIG_STATE_FULLSCREEN) &&
        *x >= geometry->left && *x < geometry->right && *y >= geometry->top && *y < geometry->bottom)
    {
        *x = min(*x, geometry->right - inset);
        *y = min(*y, geometry->bottom - inset);
    }
}

void wayland_surface_coords_from_window(struct wayland_surface *surface,
                                        int window_x, int window_y,
                                        int *surface_x, int *surface_y)
{
    POINT point = {window_x, window_y};

    point = map_point_to_surface(surface, point);
    *surface_x = point.x;
    *surface_y = point.y;
}

void wayland_surface_coords_to_window(struct wayland_surface *surface,
                                      double surface_x, double surface_y,
                                      int *window_x, int *window_y)
{
    POINT point = {round(surface_x), round(surface_y)};

    point = map_point_from_surface(surface, point);
    *window_x = point.x;
    *window_y = point.y;
}
