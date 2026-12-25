/*
 * Wayland surface implementation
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

#ifndef __WINE_WAYLAND_SURFACE_H
#define __WINE_WAYLAND_SURFACE_H

#include "waylanddrv.h"
#include "wine/server.h"

/* wayland_presentation.c */
BOOL wayland_client_surface_prepare_presentation_feedback(struct client_surface *client);
void wayland_client_surface_finish_presentation_feedback(struct client_surface *client, BOOL submitted);
void wayland_hwnd_dmabuf_prepare_presentation(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc,
                                              struct wl_surface *const *wl_surfaces, unsigned int count);
void wayland_hwnd_dmabuf_discard_presentation_desc(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc);

#endif /* __WINE_WAYLAND_SURFACE_H */
