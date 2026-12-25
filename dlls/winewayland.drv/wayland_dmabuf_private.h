/*
 * Private cross-process surface state and geometry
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

#ifndef __WINE_WAYLAND_DMABUF_PRIVATE_H
#define __WINE_WAYLAND_DMABUF_PRIVATE_H

#include "wayland_surface.h"

#define WAYLAND_DMABUF_MAX_SLICES 512

struct wayland_hwnd_dmabuf_surface;
struct wayland_hwnd_dmabuf_color_surface;
struct wayland_hwnd_dmabuf_frame_sync;

struct wayland_hwnd_dmabuf_buffer
{
    struct wl_list link;
    struct wayland_hwnd_dmabuf_surface *surface;
    struct wl_buffer *wl_buffer;
    UINT64 producer_unique_id;
    UINT64 release_token;
    hwnd_dmabuf_frame_desc_t desc;
    UINT64 modifier;              /* cached-slot layout identity */
    unsigned int image_id;        /* producer ring slot. Cache key (stable-slot path) */
    unsigned int ring_generation; /* swapchain-rebuild counter. Invalidates a cached slot */
    unsigned int fourcc;
    unsigned int stride;
    unsigned int offset;
    unsigned int alpha_mode;
    unsigned int dirty_count;
    unsigned short dirty_rects[HWND_DMABUF_MAX_DIRTY_RECTS][4];
    int width;
    int height;
    LONG ref;          /* owner ref + one ref per outstanding compositor commit */
    LONG commit_refs;  /* outstanding compositor commits holding this buffer */
    LONG syncobj_refs; /* prepared syncobj releases retaining this buffer */
    LONG released;     /* uncached path: set by wl_buffer.release, reaped next pass */
    LONG cache_valid;  /* stable-slot cache entry is still retained by this surface */
    BOOL stable_slot;  /* cached and reused per slot. Release token sent on release */
    unsigned int release_flags;
    int channel_fd;    /* dup of surface->channel_fd for sending release tokens */
    int data_fd;       /* dup of the producer backing fd, for per-slice wrappers */
    int acquire_fd;    /* sync_file for the current frame, consumed at commit */
    BOOL acquire_monitored;
    struct wayland_syncobj_buffer *syncobj;
    LONG ignore_wl_release;
};

struct wayland_hwnd_dmabuf_source
{
    wl_fixed_t x, y, width, height;
};

struct wayland_hwnd_dmabuf_slice_geometry
{
    int x, y;
    int width, height;
    wl_fixed_t source_x, source_y;
    wl_fixed_t source_width, source_height;
};

enum wayland_hwnd_dmabuf_consumer_state
{
    WAYLAND_HWNDDMABUF_CONSUMER_UNKNOWN,
    WAYLAND_HWNDDMABUF_CONSUMER_ACTIVE,
    WAYLAND_HWNDDMABUF_CONSUMER_SUSPENDED,
};

struct wayland_hwnd_dmabuf_surface
{
    struct wl_list link;
    struct wl_list child_link;
    struct wl_list children;
    struct wl_list input_link;
    HWND hwnd;
    struct wayland_surface *parent;
    struct wayland_hwnd_dmabuf_surface *container;
    struct wl_surface *wl_surface;
    struct wl_subsurface *wl_subsurface;
    struct wp_viewport *wp_viewport;
    struct zwp_linux_surface_synchronization_v1 *explicit_sync;
    struct wp_linux_drm_syncobj_surface_v1 *syncobj_surface;
    struct wp_alpha_modifier_surface_v1 *wp_alpha_modifier_surface_v1;
    struct wayland_hwnd_dmabuf_color_surface *color_surface;
    struct wayland_hwnd_dmabuf_buffer *current;
    struct wl_list buffers;
    struct wl_list slices;
    UINT slice_count;
    BOOL current_committed;
    BOOL logged_first_attach;
    BOOL logged_first_import;
    BOOL seen;
    BOOL gdi_overlay;
    BOOL host_surface;
    BOOL layered_composite;
    BOOL suppressed;
    BOOL direct;
    BOOL sliced;
    BOOL syncobj_failed;
    unsigned long long last_seen_ms; /* tick when last present in the producer list */
    int committed_width, committed_height;
    RECT host_visible_rect;
    struct wayland_hwnd_dmabuf_source host_source;
    int host_dest_width, host_dest_height;
    int host_client_x, host_client_y;
    BOOL input_transparent;
    UINT32 effective_alpha_multiplier;
    UINT32 alpha_multiplier;
    UINT input_dpi;
    int channel_fd;                 /* consumer end of the producer socket, or -1 */
    enum wayland_hwnd_dmabuf_consumer_state consumer_state;
    struct wl_surface *stack_bottom;
    struct wl_surface *slice_layout_sibling;
    RECT *slice_source_rects, *slice_cover_rects;
    unsigned int slice_source_count, slice_cover_count;
    struct wayland_visual_constraint visual_constraint;
};

struct wayland_hwnd_dmabuf_geometry
{
    double source_x, source_y;
    double source_width, source_height;
    int x, y;
    int width, height;
    RECT host_visible_rect;
};

enum wayland_hwnd_dmabuf_configure_result
{
    WAYLAND_HWNDDMABUF_CONFIGURE_FAILED,
    WAYLAND_HWNDDMABUF_CONFIGURE_NOT_APPLICABLE,
    WAYLAND_HWNDDMABUF_CONFIGURE_NOOP,
    WAYLAND_HWNDDMABUF_CONFIGURE_PARENT_ONLY,
    WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED,
};

/* wayland_dmabuf_geometry.c */
BOOL wayland_hwnd_dmabuf_surface_compute_geometry(struct wayland_surface *parent,
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_info_t *info,
        struct wayland_hwnd_dmabuf_geometry *geometry);
BOOL wayland_hwnd_dmabuf_surface_compute_hosted_geometry(
        struct wayland_hwnd_dmabuf_surface *container,
        struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info,
        struct wayland_hwnd_dmabuf_geometry *geometry);
enum wayland_hwnd_dmabuf_configure_result wayland_hwnd_dmabuf_surface_configure_slices(
        struct wayland_surface *parent, struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info, struct wl_surface *sibling, BOOL attach_frame,
        struct wayland_hwnd_dmabuf_frame_sync *frame_sync);
enum wayland_hwnd_dmabuf_configure_result
wayland_hwnd_dmabuf_surface_configure_hosted_slices(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_surface *container,
        const hwnd_dmabuf_frame_info_t *info, struct wl_surface *sibling,
        BOOL attach_frame, struct wayland_hwnd_dmabuf_frame_sync *frame_sync);

/* wayland_dmabuf.c */
enum wayland_hwnd_dmabuf_configure_result
wayland_hwnd_dmabuf_surface_apply_slices(struct wayland_hwnd_dmabuf_surface *surface,
        struct wl_surface *sibling, const struct wayland_hwnd_dmabuf_slice_geometry *layout,
        unsigned int count, BOOL attach_frame, struct wayland_hwnd_dmabuf_frame_sync *frame_sync);

#endif /* __WINE_WAYLAND_DMABUF_PRIVATE_H */
