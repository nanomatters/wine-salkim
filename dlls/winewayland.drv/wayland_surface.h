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
#include "dmabuf.h"

struct wayland_child_visibility_info
{
    enum wayland_child_visibility visibility;
    RECT rect;
    unsigned int rect_count;
};

/* wayland_surface.c */
BOOL wayland_window_slicing_enabled(void);
BOOL wayland_surface_repaint_suspended(struct wayland_surface *surface);
BOOL wayland_surface_client_fills_window(struct wayland_surface *surface);
void wayland_surface_invalidate_direct_toplevel(struct wayland_surface *surface,
                                                const char *reason);
void wayland_surface_clear_carrier(struct wayland_surface *surface);
void wayland_surface_commit_dmabuf_children(struct wayland_surface *surface,
                                           struct wayland_win_data *data,
                                           enum wayland_dmabuf_update_mode update_mode,
                                           BOOL children_changed);
RECT wayland_surface_map_child_rect(struct wayland_surface *surface, RECT rect);
void wayland_surface_classify_child_visibility(struct wayland_surface *surface,
        const RECT *dst, struct wayland_child_visibility_info *info);
void wayland_surface_update_child_visibility(const RECT *dst,
        const struct wayland_child_visibility_info *info, struct wayland_visual_constraint *cache);

/* wayland_dmabuf.c */
BOOL wayland_surface_try_direct_dmabuf(HWND hwnd);
void wayland_surface_clear_dmabufs(struct wayland_surface *surface);
struct wl_surface *wayland_surface_dmabuf_stack_bottom(struct wayland_surface *surface);

/* wayland_presentation.c */
BOOL wayland_client_surface_prepare_presentation_feedback(struct client_surface *client);
void wayland_client_surface_finish_presentation_feedback(struct client_surface *client, BOOL submitted);
void wayland_hwnd_dmabuf_prepare_presentation(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc,
                                              struct wl_surface *const *wl_surfaces, unsigned int count);
void wayland_hwnd_dmabuf_discard_presentation_desc(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc);

#endif /* __WINE_WAYLAND_SURFACE_H */
