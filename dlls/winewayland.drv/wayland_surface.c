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
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <errno.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "waylanddrv.h"
#include "idle-inhibit-unstable-v1-client-protocol.h"
#include "dmabuf.h"
#include "dxgi1_2.h"
#include "wine/debug.h"
#include "wine/hwnd_dmabuf.h"
#include "wine/server.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);
WINE_DECLARE_DEBUG_CHANNEL(dmabuf);

static LONG wayland_surface_serial_counter;
static BOOL slicing_enabled = TRUE;
static pthread_once_t slicing_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t hwnd_dmabuf_input_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct wl_list hwnd_dmabuf_input_surfaces =
{
    &hwnd_dmabuf_input_surfaces,
    &hwnd_dmabuf_input_surfaces,
};

static void wayland_surface_clear_direct_dmabuf(struct wayland_surface *surface,
                                                struct wayland_win_data *data);
static void wayland_surface_restore_gdi_shm_contents(struct wayland_surface *surface,
                                                    struct wayland_shm_buffer *shm_buffer);
static void wayland_surface_orphan_direct_client(struct wayland_surface *surface);
static void wayland_surface_unset_viewport(struct wayland_surface *surface);
void wayland_surface_update_hwnd_dmabufs(struct wayland_surface *surface);
static BOOL wayland_surface_try_direct_dmabuf(HWND hwnd);
static void wayland_client_surface_set_content_type(struct wayland_client_surface *client);
static BOOL wayland_client_surface_set_opaque_region(struct wayland_client_surface *surface,
                                                     BOOL opaque);
static void wayland_client_surface_retarget_image_description(
        struct wayland_client_surface *surface, struct wl_surface *wl_surface);
static const char *wayland_client_surface_direct_toplevel_failure(
        struct wayland_client_surface *surface, HWND hwnd);
static BOOL wayland_presentation_time_to_monotonic(UINT64 source_ns,
                                                   UINT64 *monotonic_ns);
static RECT wayland_surface_map_child_rect(struct wayland_surface *surface, RECT rect);

enum wayland_opaque_region_state
{
    WAYLAND_OPAQUE_REGION_UNKNOWN = -1,
    WAYLAND_OPAQUE_REGION_CLEAR,
    WAYLAND_OPAQUE_REGION_SET,
};

struct wayland_child_visibility_info
{
    enum wayland_child_visibility visibility;
    RECT rect;
    unsigned int rect_count;
};

static void init_slicing(void)
{
    const char *env = getenv("PROTON_WAYLAND_SLICING");

    slicing_enabled = !env || strcmp(env, "0");
}

static BOOL window_slicing_enabled(void)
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
    if (window_slicing_enabled() && (region = create_coarse_shape_region(shape_region))) return region;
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

struct wayland_hwnd_dmabuf_surface;
struct wayland_hwnd_dmabuf_color_surface;
struct wayland_hwnd_dmabuf_presentation;

struct wayland_hwnd_dmabuf_presentation_part
{
    struct wayland_hwnd_dmabuf_presentation *presentation;
    struct wp_presentation_feedback *feedback;
};

struct wayland_hwnd_dmabuf_presentation
{
    int channel_fd;
    UINT64 producer_unique_id;
    UINT64 release_token;
    UINT64 presented_ns;
    UINT64 refresh_count;
    unsigned int frame_seq;
    unsigned int image_id;
    unsigned int ring_generation;
    unsigned int refresh_ns;
    unsigned int presentation_flags;
    unsigned int part_count;
    unsigned int remaining;
    BOOL discarded;
    BOOL timing_valid;
    struct wayland_hwnd_dmabuf_presentation_part parts[];
};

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

struct wayland_hwnd_dmabuf_slice_buffer
{
    struct wayland_hwnd_dmabuf_buffer *buffer;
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

struct wayland_hwnd_dmabuf_slice
{
    struct wl_list link;
    struct wayland_hwnd_dmabuf_surface *surface;
    struct wl_surface *wl_surface;
    struct wl_subsurface *wl_subsurface;
    struct wp_viewport *wp_viewport;
    struct zwp_linux_surface_synchronization_v1 *explicit_sync;
    struct wp_linux_drm_syncobj_surface_v1 *syncobj_surface;
    struct wp_alpha_modifier_surface_v1 *wp_alpha_modifier_surface_v1;
    struct wayland_hwnd_dmabuf_color_surface *color_surface;
    struct wayland_hwnd_dmabuf_slice_geometry geometry;
    UINT32 alpha_multiplier;
    BOOL geometry_valid;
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
    UINT frame_seq;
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

enum wayland_hwnd_dmabuf_sync_backend
{
    WAYLAND_HWNDDMABUF_SYNC_IMPLICIT,
    WAYLAND_HWNDDMABUF_SYNC_LEGACY,
    WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ,
};

struct wayland_hwnd_dmabuf_frame_sync
{
    enum wayland_hwnd_dmabuf_sync_backend backend;
    struct wayland_hwnd_dmabuf_buffer *buffer;
    UINT64 acquire_point;
};

struct wayland_hwnd_dmabuf_commit_sync
{
    struct wayland_hwnd_dmabuf_frame_sync *frame;
    struct wayland_syncobj_release *release;
    struct wp_linux_drm_syncobj_surface_v1 **syncobj_surface;
    struct zwp_linux_surface_synchronization_v1 **legacy_surface;
    struct wl_surface *wl_surface;
    int legacy_fd;
};

enum wayland_hwnd_dmabuf_configure_result
{
    WAYLAND_HWNDDMABUF_CONFIGURE_FAILED,
    WAYLAND_HWNDDMABUF_CONFIGURE_NOT_APPLICABLE,
    WAYLAND_HWNDDMABUF_CONFIGURE_NOOP,
    WAYLAND_HWNDDMABUF_CONFIGURE_PARENT_ONLY,
    WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED,
};

struct wayland_hwnd_dmabuf_color_state
{
    BOOL valid;
    unsigned int color_space;
};

struct wayland_hwnd_dmabuf_color_surface
{
    LONG pending_commit;
    pthread_mutex_t mutex;
    struct wl_surface *wl_surface;
    struct wp_color_management_surface_v1 *management_surface;
    struct wayland_hwnd_dmabuf_color_state state;
};

static LONG warned_unsupported_scrgb;

static void wayland_hwnd_dmabuf_color_state_from_desc(
        struct wayland_hwnd_dmabuf_color_state *state,
        const hwnd_dmabuf_frame_desc_t *desc)
{
    memset(state, 0, sizeof(*state));
    if (!(desc->flags & HWND_DMABUF_FLAG_COLOR_SPACE)) return;

    state->valid = TRUE;
    state->color_space = desc->color_space;
}

static BOOL wayland_hwnd_dmabuf_color_state_equal(
        const struct wayland_hwnd_dmabuf_color_state *a,
        const struct wayland_hwnd_dmabuf_color_state *b)
{
    return a->valid == b->valid &&
           (!a->valid ||
            a->color_space == b->color_space);
}

static enum wayland_image_description_status wayland_hwnd_dmabuf_get_color_description(
        const struct wayland_hwnd_dmabuf_color_state *state,
        struct wp_image_description_v1 **description)
{
    enum wayland_image_description_color_space color_space;

    *description = NULL;
    if (!state->valid || !process_wayland.wp_color_manager_v1)
        return WAYLAND_IMAGE_DESCRIPTION_UNSUPPORTED;

    switch (state->color_space)
    {
    case HWND_DMABUF_COLOR_SPACE_SRGB:
        return WAYLAND_IMAGE_DESCRIPTION_UNSUPPORTED;
    case HWND_DMABUF_COLOR_SPACE_SCRGB:
        color_space = WAYLAND_IMAGE_DESCRIPTION_SCRGB;
        break;
    case HWND_DMABUF_COLOR_SPACE_HDR10_ST2084:
        color_space = WAYLAND_IMAGE_DESCRIPTION_BT2100;
        break;
    default:
        return WAYLAND_IMAGE_DESCRIPTION_UNSUPPORTED;
    }

    return wayland_color_manager_get_image_description(color_space, description);
}

static void wayland_hwnd_dmabuf_color_surface_sync(
        struct wayland_hwnd_dmabuf_color_surface **surface_ptr,
        struct wl_surface *wl_surface, const hwnd_dmabuf_frame_desc_t *desc)
{
    struct wayland_hwnd_dmabuf_color_surface *surface = *surface_ptr;
    struct wayland_hwnd_dmabuf_color_state state, applied_state;
    struct wp_image_description_v1 *description = NULL;
    enum wayland_image_description_status status;
    BOOL needs_description;

    wayland_hwnd_dmabuf_color_state_from_desc(&state, desc);
    if (!surface)
    {
        if (!state.valid || !process_wayland.wp_color_manager_v1) return;
        if (!(surface = calloc(1, sizeof(*surface)))) return;
        surface->wl_surface = wl_surface;
        pthread_mutex_init(&surface->mutex, NULL);
        *surface_ptr = surface;
    }
    else if (wayland_hwnd_dmabuf_color_state_equal(&surface->state, &state))
        return;

    pthread_mutex_lock(&surface->mutex);
    if (wayland_hwnd_dmabuf_color_state_equal(&surface->state, &state))
    {
        pthread_mutex_unlock(&surface->mutex);
        return;
    }

    needs_description = state.valid &&
                        state.color_space != HWND_DMABUF_COLOR_SPACE_SRGB;
    status = wayland_hwnd_dmabuf_get_color_description(&state, &description);
    applied_state = state;
    if (needs_description && status != WAYLAND_IMAGE_DESCRIPTION_READY)
    {
        if (state.color_space == HWND_DMABUF_COLOR_SPACE_SCRGB &&
            status == WAYLAND_IMAGE_DESCRIPTION_UNSUPPORTED &&
            !InterlockedExchange(&warned_unsupported_scrgb, TRUE))
            WARN("Compositor cannot describe scRGB dmabuf content; using default color handling.\n");

        if (status == WAYLAND_IMAGE_DESCRIPTION_UNINITIALIZED ||
            status == WAYLAND_IMAGE_DESCRIPTION_PENDING)
            memset(&applied_state, 0, sizeof(applied_state));
    }

    if (!description && surface->management_surface)
    {
        wp_color_management_surface_v1_destroy(surface->management_surface);
        surface->management_surface = NULL;
        InterlockedExchange(&surface->pending_commit, TRUE);
    }
    else if (description)
    {
        if (!surface->management_surface)
            surface->management_surface = wp_color_manager_v1_get_surface(
                    process_wayland.wp_color_manager_v1, surface->wl_surface);
        if (surface->management_surface)
        {
            wp_color_management_surface_v1_set_image_description(
                    surface->management_surface, description,
                    WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
            InterlockedExchange(&surface->pending_commit, TRUE);
        }
        else
        {
            ERR("Failed to create color management surface for dmabuf content.\n");
            memset(&applied_state, 0, sizeof(applied_state));
        }
    }
    surface->state = applied_state;
    pthread_mutex_unlock(&surface->mutex);
}

static void wayland_hwnd_dmabuf_color_surface_destroy(
        struct wayland_hwnd_dmabuf_color_surface *surface)
{
    if (!surface) return;

    pthread_mutex_lock(&surface->mutex);
    surface->wl_surface = NULL;
    if (surface->management_surface)
    {
        wp_color_management_surface_v1_destroy(surface->management_surface);
        surface->management_surface = NULL;
    }
    pthread_mutex_unlock(&surface->mutex);
    pthread_mutex_destroy(&surface->mutex);
    free(surface);
}

static BOOL wayland_hwnd_dmabuf_color_surface_needs_commit(
        struct wayland_hwnd_dmabuf_color_surface *surface)
{
    return surface && ReadAcquire(&surface->pending_commit);
}

static BOOL wayland_hwnd_dmabuf_color_surface_take_pending_commit(
        struct wayland_hwnd_dmabuf_color_surface *surface)
{
    return surface && InterlockedExchange(&surface->pending_commit, FALSE);
}

static void wayland_hwnd_dmabuf_surface_commit_configuration(
        struct wayland_hwnd_dmabuf_surface *surface,
        enum wayland_hwnd_dmabuf_configure_result result)
{
    struct wayland_hwnd_dmabuf_slice *slice;

    if (result == WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED)
    {
        wayland_hwnd_dmabuf_color_surface_take_pending_commit(surface->color_surface);
        wl_surface_commit(surface->wl_surface);
    }
    else if (surface->sliced)
    {
        wl_list_for_each(slice, &surface->slices, link)
        {
            if (!wayland_hwnd_dmabuf_color_surface_take_pending_commit(
                    slice->color_surface))
                continue;
            wl_surface_commit(slice->wl_surface);
        }
    }
    else if (wayland_hwnd_dmabuf_color_surface_take_pending_commit(surface->color_surface))
    {
        wl_surface_commit(surface->wl_surface);
    }
}

static void wayland_hwnd_dmabuf_surface_reset_color(
        struct wayland_hwnd_dmabuf_surface *surface)
{
    wayland_hwnd_dmabuf_color_surface_destroy(surface->color_surface);
    surface->color_surface = NULL;
}

/* A child may briefly drop out of the descendant list between frames. Tearing its surface
 * (and dmabuf cache) down on a single miss churns the cache and, with fd-once, strands slots
 * the producer thinks are still cached. Keep an unseen surface for a grace window first. */
#define WAYLAND_DMABUF_SURFACE_GRACE_MS 1000
#define WAYLAND_DMABUF_MAX_SLICES 512
#define POPUP_GRAB_SERIAL_TIMEOUT_MS 1000

unsigned long long wayland_time_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned int wayland_hwnd_dmabuf_buffer_cache_flags(struct wayland_hwnd_dmabuf_buffer *buffer)
{
    if (buffer->stable_slot && InterlockedCompareExchange(&buffer->cache_valid, FALSE, FALSE))
        return HWND_DMABUF_RELEASE_CACHED;
    return 0;
}

static UINT64 wayland_hwnd_dmabuf_buffer_exchange_release_token(struct wayland_hwnd_dmabuf_buffer *buffer,
                                                                UINT64 release_token)
{
    LONGLONG volatile *token = (LONGLONG volatile *)&buffer->release_token;
    LONGLONG old;

    do old = *token;
    while (InterlockedCompareExchange64(token, release_token, old) != old);
    return old;
}

static int wayland_hwnd_dmabuf_surface_send_consumer_state(
        struct wayland_hwnd_dmabuf_surface *surface, unsigned int flag)
{
    hwnd_dmabuf_release_t rel;

    if (process_wayland.wp_alpha_modifier_v1)
        flag |= HWND_DMABUF_RELEASE_CAP_ALPHA_MODIFIER;
    /* channel_fd is published only after successful epoll registration. */
    if (flag & HWND_DMABUF_RELEASE_CONSUMER_ACTIVE)
        flag |= HWND_DMABUF_RELEASE_CAP_FD_READINESS;
    rel = (hwnd_dmabuf_release_t){ .flags = flag };

    if (surface->channel_fd < 0) return ENOTCONN;
    return wayland_hwnd_dmabuf_channel_send_release(surface->channel_fd, &rel);
}

static void wayland_hwnd_dmabuf_buffer_send_release(struct wayland_hwnd_dmabuf_buffer *buffer,
                                                    unsigned int flags, BOOL keep_token)
{
    UINT64 release_token;

    if (buffer->channel_fd < 0) return;
    release_token = wayland_hwnd_dmabuf_buffer_exchange_release_token(buffer, 0);
    if (release_token)
    {
        hwnd_dmabuf_release_t rel =
        {
            .producer_unique_id = buffer->producer_unique_id,
            .release_token = release_token,
            .flags = flags | wayland_hwnd_dmabuf_buffer_cache_flags(buffer),
            .image_id = buffer->image_id,
            .ring_generation = buffer->ring_generation,
        };
        if (keep_token && wayland_hwnd_dmabuf_channel_send_release(buffer->channel_fd, &rel))
            InterlockedCompareExchange64((LONGLONG volatile *)&buffer->release_token, release_token, 0);
        else if (!keep_token)
            wayland_hwnd_dmabuf_channel_send_release(buffer->channel_fd, &rel);
    }
}

/* The owner retires Wayland objects before a syncobj worker can drop the last ref. */
static void wayland_hwnd_dmabuf_buffer_unref(struct wayland_hwnd_dmabuf_buffer *buffer)
{
    if (InterlockedDecrement(&buffer->ref) > 0) return;
    wayland_hwnd_dmabuf_buffer_send_release(buffer, buffer->release_flags ?
                                            buffer->release_flags : HWND_DMABUF_RELEASE_ORPHANED, FALSE);
    if (buffer->channel_fd >= 0) close(buffer->channel_fd);
    if (buffer->data_fd >= 0) close(buffer->data_fd);
    if (buffer->acquire_fd >= 0) close(buffer->acquire_fd);
    if (buffer->wl_buffer) wl_buffer_destroy(buffer->wl_buffer);
    wayland_syncobj_buffer_destroy(buffer->syncobj);
    free(buffer);
}

static BOOL wayland_hwnd_dmabuf_ensure_legacy_sync(
        struct wl_surface *wl_surface,
        struct zwp_linux_surface_synchronization_v1 **explicit_sync)
{
    if (!process_wayland.zwp_linux_explicit_synchronization_v1) return FALSE;

    if (!*explicit_sync &&
        !(*explicit_sync = zwp_linux_explicit_synchronization_v1_get_synchronization(
                process_wayland.zwp_linux_explicit_synchronization_v1, wl_surface)))
        return FALSE;
    return TRUE;
}

static void wayland_hwnd_dmabuf_consume_acquire_fence(struct wayland_hwnd_dmabuf_buffer *buffer)
{
    if (buffer->acquire_fd < 0) return;
    if (buffer->acquire_monitored) wayland_surface_unmonitor_fd(buffer->acquire_fd);
    buffer->acquire_monitored = FALSE;
    close(buffer->acquire_fd);
    buffer->acquire_fd = -1;
}

static void wayland_hwnd_dmabuf_destroy_syncobj_surface(
        struct wp_linux_drm_syncobj_surface_v1 **syncobj_surface)
{
    if (!*syncobj_surface) return;
    wp_linux_drm_syncobj_surface_v1_destroy(*syncobj_surface);
    *syncobj_surface = NULL;
}

static struct wp_linux_drm_syncobj_surface_v1 **wayland_hwnd_dmabuf_syncobj_slot(
        struct wayland_hwnd_dmabuf_surface *surface)
{
    if (surface->direct)
    {
        assert(surface->parent);
        return &surface->parent->direct_dmabuf_syncobj_surface;
    }
    return &surface->syncobj_surface;
}

static void wayland_hwnd_dmabuf_surface_disable_syncobj(
        struct wayland_hwnd_dmabuf_surface *surface, BOOL failed)
{
    struct wayland_hwnd_dmabuf_slice *slice;

    wayland_hwnd_dmabuf_destroy_syncobj_surface(
            wayland_hwnd_dmabuf_syncobj_slot(surface));
    wl_list_for_each(slice, &surface->slices, link)
        wayland_hwnd_dmabuf_destroy_syncobj_surface(&slice->syncobj_surface);
    if (failed && !surface->syncobj_failed)
    {
        surface->syncobj_failed = TRUE;
        WARN("hwnd=%p disabling linux-drm-syncobj for this presentation surface\n",
             surface->hwnd);
    }
}

/* Return a release token to the producer. */
static void wayland_hwnd_dmabuf_send_release(struct wayland_hwnd_dmabuf_surface *surface,
                                             UINT64 producer_unique_id, UINT64 release_token,
                                             unsigned int flags, unsigned int image_id,
                                             unsigned int ring_generation)
{
    hwnd_dmabuf_release_t rel =
    {
        .producer_unique_id = producer_unique_id,
        .release_token = release_token,
        .flags = flags,
        .image_id = image_id,
        .ring_generation = ring_generation,
    };

    /* One-shot reject/orphan releases are best effort. */
    if (release_token && surface->channel_fd >= 0)
        wayland_hwnd_dmabuf_channel_send_release(surface->channel_fd, &rel);
}

static void wayland_hwnd_dmabuf_send_presentation_result(
        int channel_fd, UINT64 producer_unique_id, UINT64 release_token,
        unsigned int frame_seq, unsigned int image_id,
        unsigned int ring_generation, BOOL discarded, UINT64 presented_ns,
        unsigned int refresh_ns, UINT64 refresh_count,
        unsigned int presentation_flags)
{
    hwnd_dmabuf_release_t rel =
    {
        .producer_unique_id = producer_unique_id,
        .release_token = release_token,
        .flags = HWND_DMABUF_RELEASE_PRESENTATION_FEEDBACK |
                 (discarded ? HWND_DMABUF_RELEASE_PRESENTATION_DISCARDED : 0),
        .image_id = image_id,
        .ring_generation = ring_generation,
        .frame_seq = frame_seq,
        .presentation_flags = presentation_flags,
        .presented_ns = presented_ns,
        .refresh_ns = refresh_ns,
        .refresh_count = refresh_count,
    };
    int err;

    if (channel_fd < 0) return;
    if ((err = wayland_hwnd_dmabuf_channel_send_release(channel_fd, &rel)))
        WARN("failed to return presentation feedback for frame %u, error %d\n",
             frame_seq, err);
    TRACE_(dmabuf)("feedback-return producer=%s frame=%u discarded=%u error=%d\n",
                   wine_dbgstr_longlong(producer_unique_id), frame_seq, discarded, err);
}

static void wayland_hwnd_dmabuf_discard_presentation_desc(
        struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_desc_t *desc)
{
    if (!(desc->flags & HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK)) return;
    wayland_hwnd_dmabuf_send_presentation_result(
        surface->channel_fd, desc->producer_unique_id, desc->release_token,
        desc->frame_seq, desc->image_id, desc->ring_generation, TRUE, 0, 0, 0, 0);
}

static void wayland_hwnd_dmabuf_presentation_complete(
        struct wayland_hwnd_dmabuf_presentation *presentation)
{
    wayland_hwnd_dmabuf_send_presentation_result(
        presentation->channel_fd, presentation->producer_unique_id,
        presentation->release_token, presentation->frame_seq,
        presentation->image_id, presentation->ring_generation,
        presentation->discarded,
        presentation->timing_valid ? presentation->presented_ns : 0,
        presentation->refresh_ns, presentation->refresh_count,
        presentation->presentation_flags);
    close(presentation->channel_fd);
    free(presentation);
}

static void hwnd_dmabuf_presentation_handle_sync_output(
        void *data, struct wp_presentation_feedback *feedback,
        struct wl_output *output)
{
}

static void hwnd_dmabuf_presentation_handle_presented(
        void *data, struct wp_presentation_feedback *feedback,
        uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec,
        uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
    struct wayland_hwnd_dmabuf_presentation_part *part = data;
    struct wayland_hwnd_dmabuf_presentation *presentation = part->presentation;
    UINT64 source_ns, presented_ns;
    unsigned int presentation_flags = 0;

    assert(part->feedback == feedback);
    part->feedback = NULL;
    wp_presentation_feedback_destroy(feedback);

    if (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC)
        presentation_flags |= HWND_DMABUF_PRESENTATION_VSYNC;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK)
        presentation_flags |= HWND_DMABUF_PRESENTATION_HW_CLOCK;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION)
        presentation_flags |= HWND_DMABUF_PRESENTATION_HW_COMPLETION;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY)
        presentation_flags |= HWND_DMABUF_PRESENTATION_ZERO_COPY;
    /* Parts may follow different refresh timelines. */
    if (presentation->part_count == 1)
    {
        if (flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE)
            presentation_flags |= HWND_DMABUF_PRESENTATION_FIXED_RATE;
        if (flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE)
            presentation_flags |= HWND_DMABUF_PRESENTATION_VARIABLE_RATE;
    }
    if (presentation->remaining == presentation->part_count)
        presentation->presentation_flags = presentation_flags;
    else
        presentation->presentation_flags &= presentation_flags;

    source_ns = (((UINT64)tv_sec_hi << 32) | tv_sec_lo) * 1000000000 + tv_nsec;
    if (!wayland_presentation_time_to_monotonic(source_ns, &presented_ns))
        presentation->timing_valid = FALSE;
    else if (presented_ns >= presentation->presented_ns)
    {
        presentation->presented_ns = presented_ns;
        presentation->refresh_ns = refresh;
        presentation->refresh_count = ((UINT64)seq_hi << 32) | seq_lo;
    }

    if (!--presentation->remaining)
        wayland_hwnd_dmabuf_presentation_complete(presentation);
}

static void hwnd_dmabuf_presentation_handle_discarded(
        void *data, struct wp_presentation_feedback *feedback)
{
    struct wayland_hwnd_dmabuf_presentation_part *part = data;
    struct wayland_hwnd_dmabuf_presentation *presentation = part->presentation;

    assert(part->feedback == feedback);
    part->feedback = NULL;
    wp_presentation_feedback_destroy(feedback);
    presentation->discarded = TRUE;
    if (!--presentation->remaining)
        wayland_hwnd_dmabuf_presentation_complete(presentation);
}

static const struct wp_presentation_feedback_listener hwnd_dmabuf_presentation_listener =
{
    hwnd_dmabuf_presentation_handle_sync_output,
    hwnd_dmabuf_presentation_handle_presented,
    hwnd_dmabuf_presentation_handle_discarded,
};

static void wayland_hwnd_dmabuf_cancel_presentation(
        struct wayland_hwnd_dmabuf_presentation *presentation)
{
    unsigned int i;

    if (!presentation) return;
    for (i = 0; i < presentation->part_count; i++)
        if (presentation->parts[i].feedback)
            wp_presentation_feedback_destroy(presentation->parts[i].feedback);
    presentation->discarded = TRUE;
    wayland_hwnd_dmabuf_presentation_complete(presentation);
}

static struct wayland_hwnd_dmabuf_presentation *
wayland_hwnd_dmabuf_prepare_presentation(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wl_surface *const *wl_surfaces, unsigned int count)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;
    struct wayland_hwnd_dmabuf_presentation *presentation;
    size_t size;
    unsigned int i;
    int channel_fd;

    if (!buffer || !(buffer->desc.flags & HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK))
        return NULL;
    if (!count || !process_wayland.wp_presentation || surface->channel_fd < 0 ||
        (channel_fd = dup(surface->channel_fd)) < 0)
    {
        wayland_hwnd_dmabuf_discard_presentation_desc(surface, &buffer->desc);
        return NULL;
    }

    size = offsetof(struct wayland_hwnd_dmabuf_presentation, parts) +
           count * sizeof(presentation->parts[0]);
    if (!(presentation = calloc(1, size)))
    {
        close(channel_fd);
        wayland_hwnd_dmabuf_discard_presentation_desc(surface, &buffer->desc);
        return NULL;
    }
    presentation->channel_fd = channel_fd;
    presentation->producer_unique_id = buffer->desc.producer_unique_id;
    presentation->release_token = buffer->desc.release_token;
    presentation->frame_seq = buffer->desc.frame_seq;
    presentation->image_id = buffer->desc.image_id;
    presentation->ring_generation = buffer->desc.ring_generation;
    presentation->part_count = presentation->remaining = count;
    presentation->timing_valid = TRUE;

    for (i = 0; i < count; i++)
    {
        struct wayland_hwnd_dmabuf_presentation_part *part = &presentation->parts[i];

        part->presentation = presentation;
        part->feedback = wp_presentation_feedback(process_wayland.wp_presentation,
                                                  wl_surfaces[i]);
        if (!part->feedback ||
            wp_presentation_feedback_add_listener(part->feedback,
                                                  &hwnd_dmabuf_presentation_listener,
                                                  part))
        {
            if (part->feedback) wp_presentation_feedback_destroy(part->feedback);
            part->feedback = NULL;
            wayland_hwnd_dmabuf_cancel_presentation(presentation);
            return NULL;
        }
    }
    return presentation;
}

static void wayland_hwnd_dmabuf_surface_clear_slices(struct wayland_hwnd_dmabuf_surface *surface);
static struct wayland_hwnd_dmabuf_slice *wayland_hwnd_dmabuf_slice_create(
        struct wayland_hwnd_dmabuf_surface *surface);
static UINT32 wayland_hwnd_dmabuf_surface_alpha_multiplier(
        const struct wayland_hwnd_dmabuf_surface *surface);
static BOOL wayland_hwnd_dmabuf_sync_alpha_modifier(
        struct wl_surface *wl_surface,
        struct wp_alpha_modifier_surface_v1 **modifier,
        UINT32 *current, UINT32 multiplier);

/* Present-thread teardown: detach from the surface and drop the owner ref.
 * Must be called with win_data_mutex held.
 * If the compositor still holds the buffer it survives as an orphan until its
 * release handler drops the last ref. */
static void wayland_hwnd_dmabuf_buffer_reap(struct wayland_hwnd_dmabuf_buffer *buffer)
{
    struct wayland_hwnd_dmabuf_surface *surface = buffer->surface;

    wayland_hwnd_dmabuf_consume_acquire_fence(buffer);
    if (surface && surface->current == buffer)
    {
        surface->current = NULL;
        surface->current_committed = FALSE;
        wayland_hwnd_dmabuf_surface_clear_slices(surface);
    }
    InterlockedExchange(&buffer->cache_valid, FALSE);
    wl_list_remove(&buffer->link);
    buffer->surface = NULL;
    wayland_syncobj_buffer_destroy_wayland(buffer->syncobj);
    if (buffer->syncobj && buffer->wl_buffer)
    {
        wl_buffer_destroy(buffer->wl_buffer);
        buffer->wl_buffer = NULL;
    }
    wayland_hwnd_dmabuf_buffer_unref(buffer);
}

/* Release callbacks only update atomic buffer state. */
static void wayland_hwnd_dmabuf_buffer_complete_release(
        struct wayland_hwnd_dmabuf_buffer *buffer)
{
    LONG old, remaining;

    do
    {
        old = InterlockedCompareExchange(&buffer->commit_refs, 0, 0);
        if (old <= 0) return;
        remaining = old - 1;
    } while (InterlockedCompareExchange(&buffer->commit_refs, remaining, old) != old);

    if (buffer->stable_slot && remaining == 0)
        wayland_hwnd_dmabuf_buffer_send_release(buffer, HWND_DMABUF_RELEASE_PRESENTED, TRUE);
    else if (!buffer->stable_slot)
    {
        buffer->release_flags = HWND_DMABUF_RELEASE_PRESENTED;
        InterlockedExchange(&buffer->released, TRUE);
    }
    wayland_hwnd_dmabuf_buffer_unref(buffer);
}

static void wayland_hwnd_dmabuf_buffer_handle_release(void *data, struct wl_buffer *wl_buffer)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = data;

    if (ReadAcquire(&buffer->ignore_wl_release)) return;
    wayland_hwnd_dmabuf_buffer_complete_release(buffer);
}

static void wayland_hwnd_dmabuf_buffer_handle_syncobj_release(void *data, BOOL released)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = data;

    InterlockedDecrement(&buffer->syncobj_refs);
    if (released) wayland_hwnd_dmabuf_buffer_complete_release(buffer);
    else wayland_hwnd_dmabuf_buffer_unref(buffer);
}

static const struct wl_buffer_listener wayland_hwnd_dmabuf_buffer_listener =
{
    wayland_hwnd_dmabuf_buffer_handle_release
};

static void wayland_hwnd_dmabuf_slice_buffer_handle_release(void *data, struct wl_buffer *wl_buffer)
{
    struct wayland_hwnd_dmabuf_slice_buffer *slice_buffer = data;

    wayland_hwnd_dmabuf_buffer_handle_release(slice_buffer->buffer, wl_buffer);
    wl_buffer_destroy(wl_buffer);
    free(slice_buffer);
}

static const struct wl_buffer_listener wayland_hwnd_dmabuf_slice_buffer_listener =
{
    wayland_hwnd_dmabuf_slice_buffer_handle_release
};

static BOOL wayland_hwnd_dmabuf_desc_is_shm(const hwnd_dmabuf_frame_desc_t *desc);
static struct wl_buffer *wayland_hwnd_dmabuf_create_shm_wl_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc, int fd);
static struct wl_buffer *wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc, int fd, BOOL *rejected);
static BOOL wayland_hwnd_dmabuf_prepare_frame_sync(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_frame_sync *sync);
static BOOL wayland_hwnd_dmabuf_prepare_commit_sync(
        struct wayland_hwnd_dmabuf_frame_sync *frame, struct wl_surface *wl_surface,
        struct wp_linux_drm_syncobj_surface_v1 **syncobj_surface,
        struct zwp_linux_surface_synchronization_v1 **legacy_surface,
        struct wayland_hwnd_dmabuf_commit_sync *sync);
static BOOL wayland_hwnd_dmabuf_stage_commit_sync(
        struct wayland_hwnd_dmabuf_commit_sync *sync);
static void wayland_hwnd_dmabuf_commit_sync(struct wayland_hwnd_dmabuf_commit_sync *sync);
static void wayland_hwnd_dmabuf_cancel_commit_sync(struct wayland_hwnd_dmabuf_commit_sync *sync);

static void wayland_hwnd_dmabuf_buffer_add_commit_ref(struct wayland_hwnd_dmabuf_buffer *buffer)
{
    InterlockedIncrement(&buffer->ref);
    InterlockedIncrement(&buffer->commit_refs);
}

static void wayland_hwnd_dmabuf_buffer_prepare_syncobj_ref(
        struct wayland_hwnd_dmabuf_buffer *buffer)
{
    InterlockedIncrement(&buffer->ref);
    InterlockedIncrement(&buffer->syncobj_refs);
}

static void wayland_hwnd_dmabuf_buffer_commit_syncobj_ref(
        struct wayland_hwnd_dmabuf_buffer *buffer)
{
    InterlockedIncrement(&buffer->commit_refs);
    InterlockedExchange(&buffer->ignore_wl_release, TRUE);
}

static struct wl_buffer *wayland_hwnd_dmabuf_buffer_create_slice_wl_buffer(
        struct wayland_hwnd_dmabuf_buffer *buffer)
{
    struct wl_buffer *wl_buffer;
    int fd;

    if (buffer->data_fd < 0) return NULL;
    if ((fd = dup(buffer->data_fd)) < 0) return NULL;

    if (wayland_hwnd_dmabuf_desc_is_shm(&buffer->desc))
        wl_buffer = wayland_hwnd_dmabuf_create_shm_wl_buffer(buffer->surface, &buffer->desc, fd);
    else
        wl_buffer = wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(buffer->surface, &buffer->desc, fd, NULL);
    close(fd);
    return wl_buffer;
}

static void wayland_hwnd_dmabuf_slice_destroy(struct wayland_hwnd_dmabuf_slice *slice)
{
    struct wayland_hwnd_dmabuf_buffer *buffer;

    wl_list_remove(&slice->link);
    if (slice->wl_subsurface) wl_subsurface_destroy(slice->wl_subsurface);
    if (slice->explicit_sync)
        zwp_linux_surface_synchronization_v1_destroy(slice->explicit_sync);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&slice->syncobj_surface);
    wl_list_for_each(buffer, &slice->surface->buffers, link)
        wayland_syncobj_buffer_remove_surface(buffer->syncobj, slice->wl_surface);
    wayland_hwnd_dmabuf_color_surface_destroy(slice->color_surface);
    if (slice->wp_alpha_modifier_surface_v1)
        wp_alpha_modifier_surface_v1_destroy(slice->wp_alpha_modifier_surface_v1);
    if (slice->wp_viewport) wp_viewport_destroy(slice->wp_viewport);
    if (slice->wl_surface) wl_surface_destroy(slice->wl_surface);
    free(slice);
}

static void wayland_hwnd_dmabuf_surface_clear_slices(struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_slice *slice, *next;

    wl_list_for_each_safe(slice, next, &surface->slices, link)
        wayland_hwnd_dmabuf_slice_destroy(slice);
    surface->sliced = FALSE;
    surface->slice_count = 0;
    surface->stack_bottom = surface->wl_surface;
    surface->slice_layout_sibling = NULL;
    free(surface->slice_source_rects);
    free(surface->slice_cover_rects);
    surface->slice_source_rects = surface->slice_cover_rects = NULL;
}

static BOOL wayland_hwnd_dmabuf_surface_slice_layout_matches(
        struct wayland_hwnd_dmabuf_surface *surface, struct wl_surface *sibling,
        const struct wayland_hwnd_dmabuf_slice_geometry *layout, unsigned int count)
{
    struct wayland_hwnd_dmabuf_slice *slice;
    unsigned int i = 0;

    if (!surface->sliced || surface->slice_count != count ||
        surface->slice_layout_sibling != sibling)
        return FALSE;

    wl_list_for_each(slice, &surface->slices, link)
    {
        if (i >= count || !slice->geometry_valid ||
            memcmp(&slice->geometry, &layout[i], sizeof(layout[i])))
            return FALSE;
        i++;
    }

    return i == count;
}

#define WAYLAND_DMABUF_COVER_MAX_RECTS 1024
#define WAYLAND_DMABUF_COVER_MAX_CELLS (1024 * 1024)

static int compare_long(const void *a, const void *b)
{
    LONG x = *(const LONG *)a, y = *(const LONG *)b;

    return (x > y) - (x < y);
}

static unsigned int sort_unique_longs(LONG *values, unsigned int count)
{
    unsigned int i, out = 0;

    qsort(values, count, sizeof(*values), compare_long);
    for (i = 0; i < count; i++)
    {
        if (out && values[out - 1] == values[i]) continue;
        values[out++] = values[i];
    }
    return out;
}

static int find_long_index(const LONG *values, unsigned int count, LONG value)
{
    unsigned int low = 0, high = count;

    while (low < high)
    {
        unsigned int mid = low + (high - low) / 2;

        if (values[mid] == value) return mid;
        if (values[mid] < value) low = mid + 1;
        else high = mid;
    }
    return -1;
}

static RECT *wayland_hwnd_dmabuf_cover_slice_rects(const RECT *rects, unsigned int count,
                                                   unsigned int *covered_count)
{
    unsigned int i, j, x_count, y_count, x_cells, y_cells, out_count = 0;
    unsigned int remaining = 0, edge_count = count * 2;
    LONG *x_edges = NULL, *y_edges = NULL;
    RECT *out = NULL;
    unsigned char *cells = NULL;
    size_t cell_count;

    *covered_count = 0;
    if (!count || count > WAYLAND_DMABUF_COVER_MAX_RECTS) return NULL;
    if (!(x_edges = malloc(edge_count * sizeof(*x_edges)))) goto failed;
    if (!(y_edges = malloc(edge_count * sizeof(*y_edges)))) goto failed;

    for (i = 0; i < count; i++)
    {
        x_edges[i * 2] = rects[i].left;
        x_edges[i * 2 + 1] = rects[i].right;
        y_edges[i * 2] = rects[i].top;
        y_edges[i * 2 + 1] = rects[i].bottom;
    }
    x_count = sort_unique_longs(x_edges, edge_count);
    y_count = sort_unique_longs(y_edges, edge_count);
    if (x_count < 2 || y_count < 2) goto failed;

    x_cells = x_count - 1;
    y_cells = y_count - 1;
    if (x_cells && y_cells > ~(size_t)0 / x_cells) goto failed;
    cell_count = (size_t)x_cells * y_cells;
    if (cell_count > WAYLAND_DMABUF_COVER_MAX_CELLS) goto failed;
    if (!(cells = calloc(cell_count, sizeof(*cells)))) goto failed;
    if (!(out = calloc(WAYLAND_DMABUF_MAX_SLICES, sizeof(*out)))) goto failed;

    for (i = 0; i < count; i++)
    {
        int left = find_long_index(x_edges, x_count, rects[i].left);
        int right = find_long_index(x_edges, x_count, rects[i].right);
        int top = find_long_index(y_edges, y_count, rects[i].top);
        int bottom = find_long_index(y_edges, y_count, rects[i].bottom);
        int x, y;

        if (left < 0 || right < 0 || top < 0 || bottom < 0) goto failed;
        for (y = top; y < bottom; y++)
            for (x = left; x < right; x++)
            {
                size_t idx = (size_t)y * x_cells + x;

                if (cells[idx]) continue;
                cells[idx] = 1;
                remaining++;
            }
    }

    while (remaining)
    {
        unsigned int start_x = 0, start_y = 0, width, best_width = 1, best_height = 1;
        unsigned int best_area = 1;
        BOOL found = FALSE;

        for (i = 0; i < y_cells && !found; i++)
            for (j = 0; j < x_cells; j++)
                if (cells[(size_t)i * x_cells + j])
                {
                    start_y = i;
                    start_x = j;
                    found = TRUE;
                    break;
                }
        if (!found) break;

        for (width = 0; start_x + width < x_cells &&
             cells[(size_t)start_y * x_cells + start_x + width]; width++)
            ;

        for (i = start_y; i < y_cells && width; i++)
        {
            unsigned int row_width = 0, height = i - start_y + 1;
            unsigned int area;

            while (row_width < width && cells[(size_t)i * x_cells + start_x + row_width])
                row_width++;
            width = row_width;
            if (!width) break;
            area = width * height;
            if (area > best_area)
            {
                best_area = area;
                best_width = width;
                best_height = height;
            }
        }

        if (out_count == WAYLAND_DMABUF_MAX_SLICES) goto failed;
        out[out_count].left = x_edges[start_x];
        out[out_count].right = x_edges[start_x + best_width];
        out[out_count].top = y_edges[start_y];
        out[out_count].bottom = y_edges[start_y + best_height];
        out_count++;

        for (i = start_y; i < start_y + best_height; i++)
            for (j = start_x; j < start_x + best_width; j++)
            {
                size_t idx = (size_t)i * x_cells + j;

                if (!cells[idx]) continue;
                cells[idx] = 0;
                remaining--;
            }
    }

    free(cells);
    free(x_edges);
    free(y_edges);
    *covered_count = out_count;
    return out;

failed:
    free(out);
    free(cells);
    free(x_edges);
    free(y_edges);
    return NULL;
}

static RECT *wayland_hwnd_dmabuf_try_cover_slice_rects(const RECT *rects,
                                                       unsigned int *count)
{
    RECT *covered_rects;
    unsigned int covered_count;

    if (*count <= 1) return NULL;
    if (!(covered_rects = wayland_hwnd_dmabuf_cover_slice_rects(rects, *count,
                                                                &covered_count)))
        return NULL;
    if (covered_count && covered_count < *count)
    {
        *count = covered_count;
        return covered_rects;
    }
    free(covered_rects);
    return NULL;
}

/* Cache the pure region reduction, including cases where it cannot reduce the
 * input. Clipping happens before this and viewport mapping still happens after
 * it, so geometry and buffer-size changes cannot leave stale mapped slices.
 * The returned rectangles are borrowed from the input or the surface. */
static RECT *wayland_hwnd_dmabuf_surface_get_slice_rects(
        struct wayland_hwnd_dmabuf_surface *surface, RECT *rects, unsigned int *count)
{
    size_t size = *count * sizeof(*rects);

    if (*count <= 1 || *count > WAYLAND_DMABUF_COVER_MAX_RECTS) return rects;
    if (!surface->slice_source_rects || surface->slice_source_count != *count ||
        memcmp(surface->slice_source_rects, rects, size))
    {
        free(surface->slice_source_rects);
        free(surface->slice_cover_rects);
        surface->slice_source_rects = malloc(size);
        if (surface->slice_source_rects) memcpy(surface->slice_source_rects, rects, size);
        surface->slice_source_count = surface->slice_cover_count = *count;
        surface->slice_cover_rects = wayland_hwnd_dmabuf_try_cover_slice_rects(
                rects, &surface->slice_cover_count);
    }

    *count = surface->slice_cover_count;
    return surface->slice_cover_rects ? surface->slice_cover_rects : rects;
}

static UINT32 wayland_hwnd_dmabuf_surface_alpha_multiplier(
        const struct wayland_hwnd_dmabuf_surface *surface)
{
    if (surface->host_surface && surface->gdi_overlay &&
        (!surface->current ||
         !(surface->current->desc.flags & HWND_DMABUF_FLAG_ALPHA_MODIFIER)))
        return UINT32_MAX;
    return surface->effective_alpha_multiplier;
}

static BOOL wayland_hwnd_dmabuf_sync_alpha_modifier(
        struct wl_surface *wl_surface,
        struct wp_alpha_modifier_surface_v1 **modifier,
        UINT32 *current, UINT32 multiplier)
{
    if (!process_wayland.wp_alpha_modifier_v1 || *current == multiplier) return FALSE;
    if (!*modifier)
    {
        if (multiplier == UINT32_MAX)
        {
            *current = multiplier;
            return FALSE;
        }
        *modifier = wp_alpha_modifier_v1_get_surface(process_wayland.wp_alpha_modifier_v1,
                                                     wl_surface);
        if (!*modifier) return FALSE;
    }
    wp_alpha_modifier_surface_v1_set_multiplier(*modifier, multiplier);
    *current = multiplier;
    return TRUE;
}

static BOOL wayland_hwnd_dmabuf_surface_apply_slice_layout(
        struct wayland_hwnd_dmabuf_surface *surface,
        const struct wayland_hwnd_dmabuf_slice_geometry *layout, unsigned int count,
        struct wl_surface *sibling)
{
    struct wayland_hwnd_dmabuf_slice *slice;
    struct wl_list *cursor = surface->slices.next;
    struct wl_surface *initial_sibling = sibling;
    unsigned int i;

    for (i = 0; i < count; i++)
    {
        if (cursor == &surface->slices)
        {
            if (!(slice = wayland_hwnd_dmabuf_slice_create(surface))) return FALSE;
        }
        else
        {
            slice = wl_container_of(cursor, slice, link);
            cursor = cursor->next;
        }

        wl_subsurface_set_position(slice->wl_subsurface, layout[i].x, layout[i].y);
        wl_subsurface_place_below(slice->wl_subsurface, sibling);
        wp_viewport_set_source(slice->wp_viewport, layout[i].source_x, layout[i].source_y,
                               layout[i].source_width, layout[i].source_height);
        wp_viewport_set_destination(slice->wp_viewport, layout[i].width, layout[i].height);
        slice->geometry = layout[i];
        slice->geometry_valid = TRUE;
        sibling = slice->wl_surface;
    }

    while (cursor != &surface->slices)
    {
        struct wl_list *next = cursor->next;

        slice = wl_container_of(cursor, slice, link);
        wayland_hwnd_dmabuf_slice_destroy(slice);
        cursor = next;
    }

    surface->sliced = TRUE;
    surface->slice_count = count;
    surface->slice_layout_sibling = initial_sibling;
    surface->stack_bottom = sibling;
    wayland_surface_mark_pending_commit(surface->parent);
    return TRUE;
}

static struct wayland_hwnd_dmabuf_slice *wayland_hwnd_dmabuf_slice_create(
        struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_slice *slice;
    struct wl_region *empty_region;
    struct wl_surface *wl_parent;

    if (!(slice = calloc(1, sizeof(*slice)))) return NULL;
    wl_list_init(&slice->link);
    slice->surface = surface;
    slice->alpha_multiplier = UINT32_MAX;
    if (!(slice->wl_surface = wl_compositor_create_surface(process_wayland.wl_compositor))) goto err;
    if (!(empty_region = wl_compositor_create_region(process_wayland.wl_compositor))) goto err;
    wl_surface_set_input_region(slice->wl_surface, empty_region);
    wl_region_destroy(empty_region);
    if (!(slice->wp_viewport = wp_viewporter_get_viewport(process_wayland.wp_viewporter,
                                                          slice->wl_surface))) goto err;
    wl_parent = surface->container ? surface->container->wl_surface :
                                    surface->parent->wl_surface;
    if (!(slice->wl_subsurface = wl_subcompositor_get_subsurface(process_wayland.wl_subcompositor,
                                                                 slice->wl_surface,
                                                                 wl_parent))) goto err;
    wl_subsurface_set_desync(slice->wl_subsurface);
    wayland_hwnd_dmabuf_sync_alpha_modifier(
            slice->wl_surface, &slice->wp_alpha_modifier_surface_v1,
            &slice->alpha_multiplier,
            wayland_hwnd_dmabuf_surface_alpha_multiplier(surface));
    wl_list_insert(surface->slices.prev, &slice->link);
    return slice;

err:
    if (slice->wl_subsurface) wl_subsurface_destroy(slice->wl_subsurface);
    if (slice->explicit_sync)
        zwp_linux_surface_synchronization_v1_destroy(slice->explicit_sync);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&slice->syncobj_surface);
    if (slice->wp_alpha_modifier_surface_v1)
        wp_alpha_modifier_surface_v1_destroy(slice->wp_alpha_modifier_surface_v1);
    if (slice->wp_viewport) wp_viewport_destroy(slice->wp_viewport);
    if (slice->wl_surface) wl_surface_destroy(slice->wl_surface);
    free(slice);
    return NULL;
}

static BOOL wayland_hwnd_dmabuf_surface_attach_slices(
        struct wayland_hwnd_dmabuf_surface *surface, BOOL request_feedback,
        struct wayland_hwnd_dmabuf_frame_sync *frame_sync)
{
    struct wayland_hwnd_dmabuf_slice_commit
    {
        struct wayland_hwnd_dmabuf_slice *slice;
        struct wayland_hwnd_dmabuf_slice_buffer *slice_buffer;
        struct wayland_hwnd_dmabuf_commit_sync sync;
        struct wl_buffer *wl_buffer;
    } *commits;
    struct wayland_hwnd_dmabuf_frame_sync local_sync;
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;
    struct wayland_hwnd_dmabuf_slice *slice;
    struct wl_surface *feedback_surfaces[WAYLAND_DMABUF_MAX_SLICES] = {0};
    unsigned int count = 0, i;
    BOOL ret = FALSE;

    if (!buffer) return FALSE;
    if (!frame_sync)
    {
        /* Geometry-only reattachment of an already committed frame. */
        frame_sync = &local_sync;
        if (!wayland_hwnd_dmabuf_prepare_frame_sync(surface, frame_sync)) return FALSE;
    }
    if (!(commits = calloc(surface->slice_count, sizeof(*commits)))) return FALSE;

    wl_list_for_each(slice, &surface->slices, link)
    {
        struct wayland_hwnd_dmabuf_slice_commit *commit;

        if (count == surface->slice_count) goto done;
        commit = &commits[count++];
        commit->slice = slice;
        feedback_surfaces[count - 1] = slice->wl_surface;
        wayland_hwnd_dmabuf_color_surface_sync(
            &slice->color_surface, slice->wl_surface, &buffer->desc);
        if (frame_sync->backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
        {
            /* Explicit releases are per surface commit, not per wl_buffer.
             * Share the retained import without sharing release points. */
            if (!(commit->wl_buffer = buffer->wl_buffer)) goto done;
        }
        else
        {
            if (!(commit->wl_buffer = wayland_hwnd_dmabuf_buffer_create_slice_wl_buffer(buffer)))
                goto done;
            if (!(commit->slice_buffer = calloc(1, sizeof(*commit->slice_buffer))))
                goto done;
        }
        if (!wayland_hwnd_dmabuf_prepare_commit_sync(
                frame_sync, slice->wl_surface, &slice->syncobj_surface,
                &slice->explicit_sync, &commit->sync))
        {
            if (frame_sync->backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
                wayland_hwnd_dmabuf_surface_disable_syncobj(surface, TRUE);
            goto done;
        }
    }

    if (count != surface->slice_count) goto done;

    for (i = 0; i < count; i++)
        if (!wayland_hwnd_dmabuf_stage_commit_sync(&commits[i].sync))
        {
            wayland_hwnd_dmabuf_surface_disable_syncobj(surface, TRUE);
            goto done;
        }

    if (request_feedback)
        wayland_hwnd_dmabuf_prepare_presentation(surface, feedback_surfaces, count);

    /* Account for every slice before the compositor can release the first one. */
    for (i = 0; i < count; i++)
    {
        struct wayland_hwnd_dmabuf_slice_commit *commit = &commits[i];

        if (commit->slice_buffer)
        {
            commit->slice_buffer->buffer = buffer;
            wayland_hwnd_dmabuf_buffer_add_commit_ref(buffer);
            wl_buffer_add_listener(commit->wl_buffer,
                                   &wayland_hwnd_dmabuf_slice_buffer_listener,
                                   commit->slice_buffer);
            commit->slice_buffer = NULL;
        }
        else
            wayland_hwnd_dmabuf_commit_sync(&commit->sync);
    }

    for (i = 0; i < count; i++)
    {
        struct wayland_hwnd_dmabuf_slice_commit *commit = &commits[i];

        wl_surface_attach(commit->slice->wl_surface, commit->wl_buffer, 0, 0);
        wl_surface_damage_buffer(commit->slice->wl_surface, 0, 0,
                                 buffer->width, buffer->height);
        wayland_hwnd_dmabuf_color_surface_take_pending_commit(commit->slice->color_surface);
        wl_surface_commit(commit->slice->wl_surface);
        commit->wl_buffer = NULL;
    }

    wayland_hwnd_dmabuf_consume_acquire_fence(buffer);
    ret = count == surface->slice_count && count;
    if (ret && request_feedback)
        TRACE_(dmabuf)("commit-slices hwnd=%p producer=%s frame=%u parts=%u\n",
                       surface->hwnd, wine_dbgstr_longlong(buffer->desc.producer_unique_id),
                       buffer->desc.frame_seq, count);

done:
    for (i = 0; i < count; i++)
    {
        wayland_hwnd_dmabuf_cancel_commit_sync(&commits[i].sync);
        free(commits[i].slice_buffer);
        if (commits[i].wl_buffer && frame_sync->backend != WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
            wl_buffer_destroy(commits[i].wl_buffer);
    }
    free(commits);
    return ret;
}

static void wayland_hwnd_dmabuf_surface_destroy(struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *child;
    struct wayland_hwnd_dmabuf_buffer *buffer, *buffer_next;

    while (!wl_list_empty(&surface->children))
    {
        child = wl_container_of(surface->children.next, child, child_link);
        wayland_hwnd_dmabuf_surface_destroy(child);
    }

    pthread_mutex_lock(&hwnd_dmabuf_input_mutex);
    if (surface->host_surface)
        wl_list_remove(&surface->input_link);
    pthread_mutex_unlock(&hwnd_dmabuf_input_mutex);

    if (surface->host_surface)
    {
        pthread_mutex_lock(&process_wayland.pointer.mutex);
        if (process_wayland.pointer.focused_wl_surface == surface->wl_surface)
            wayland_pointer_clear_focus();
        pthread_mutex_unlock(&process_wayland.pointer.mutex);
    }

    if (surface->current && !surface->current_committed)
        wayland_hwnd_dmabuf_discard_presentation_desc(surface, &surface->current->desc);
    wl_list_for_each_safe(buffer, buffer_next, &surface->buffers, link)
        wayland_hwnd_dmabuf_buffer_reap(buffer);
    wayland_hwnd_dmabuf_surface_clear_slices(surface);
    if (surface->explicit_sync)
        zwp_linux_surface_synchronization_v1_destroy(surface->explicit_sync);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(
            wayland_hwnd_dmabuf_syncobj_slot(surface));

    if (surface->parent && surface->parent->direct_dmabuf_surface == surface)
        surface->parent->direct_dmabuf_surface = NULL;
    if (!surface->direct)
    {
        wl_list_remove(&surface->child_link);
        wl_list_remove(&surface->link);
    }
    if (surface->wl_subsurface) wl_subsurface_destroy(surface->wl_subsurface);
    wayland_hwnd_dmabuf_surface_reset_color(surface);
    if (surface->wp_alpha_modifier_surface_v1)
        wp_alpha_modifier_surface_v1_destroy(surface->wp_alpha_modifier_surface_v1);
    if (!surface->direct && surface->wp_viewport) wp_viewport_destroy(surface->wp_viewport);
    if (!surface->direct && surface->wl_surface) wl_surface_destroy(surface->wl_surface);
    if (surface->channel_fd >= 0)
    {
        if (surface->consumer_state != WAYLAND_HWNDDMABUF_CONSUMER_SUSPENDED)
            wayland_dmabuf_channel_suspend(surface->channel_fd);
        wayland_surface_unmonitor_fd(surface->channel_fd);
        close(surface->channel_fd);
    }
    free(surface);
}

static void wayland_surface_destroy_dmabuf_surfaces(struct wayland_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface;

    while (!wl_list_empty(&surface->hwnd_dmabuf_surfaces))
    {
        dmabuf_surface = wl_container_of(surface->hwnd_dmabuf_surfaces.next,
                                         dmabuf_surface, link);
        wayland_hwnd_dmabuf_surface_destroy(dmabuf_surface);
    }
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

static BOOL wayland_surface_repaint_suspended(struct wayland_surface *surface)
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

static void wayland_surface_clear_child_surfaces(struct wayland_surface *surface)
{
    wayland_surface_clear_direct_dmabuf(surface, NULL);
    wayland_surface_destroy_dmabuf_surfaces(surface);
    surface->dmabuf_bottom = NULL;
}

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

static struct wl_surface *wayland_surface_dmabuf_stack_bottom(struct wayland_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface;

    if (!surface->dmabuf_bottom) return NULL;

    wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
    {
        if (dmabuf_surface->stack_bottom == surface->dmabuf_bottom && dmabuf_surface->current)
            return surface->dmabuf_bottom;
    }

    surface->dmabuf_bottom = NULL;
    return NULL;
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

static void wayland_surface_invalidate_direct_toplevel(struct wayland_surface *surface,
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

static void wayland_surface_clear_carrier(struct wayland_surface *surface)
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
    wayland_surface_clear_child_surfaces(surface);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&surface->direct_dmabuf_syncobj_surface);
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
static BOOL wayland_surface_client_fills_window(struct wayland_surface *surface)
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
static RECT wayland_surface_map_child_rect(struct wayland_surface *surface, RECT rect)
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

static RECT wayland_surface_get_child_bounds(struct wayland_surface *surface)
{
    const struct wayland_window_config *window = &surface->window;
    RECT rect = {0, 0, window->client_rect.right - window->client_rect.left,
                       window->client_rect.bottom - window->client_rect.top};

    if (window->virtual_size.cx && window->virtual_size.cy)
    {
        rect.right = window->virtual_size.cx;
        rect.bottom = window->virtual_size.cy;
    }
    return rect;
}

static void wayland_surface_map_child_geometry(struct wayland_surface *surface, RECT rect,
                                                int *x, int *y, int *width, int *height)
{
    if (!surface->window.virtual_size.cx || !surface->window.virtual_size.cy)
    {
        /* Preserve ordinary presentation's position/size rounding. */
        wayland_surface_coords_from_window(surface, rect.left, rect.top, x, y);
        wayland_surface_coords_from_window(surface, rect.right - rect.left,
                                           rect.bottom - rect.top, width, height);
        return;
    }

    rect = wayland_surface_map_child_rect(surface, rect);
    *x = rect.left;
    *y = rect.top;
    *width = rect.right - rect.left;
    *height = rect.bottom - rect.top;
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

static struct wayland_hwnd_dmabuf_surface *wayland_hwnd_dmabuf_surface_get(
        struct wayland_surface *parent, HWND hwnd, BOOL gdi_overlay, BOOL host_surface,
        struct wayland_hwnd_dmabuf_surface *container)
{
    struct wayland_hwnd_dmabuf_surface *surface;

    wl_list_for_each(surface, &parent->hwnd_dmabuf_surfaces, link)
        if (surface->hwnd == hwnd && surface->gdi_overlay == gdi_overlay &&
            surface->host_surface == host_surface && surface->container == container)
            return surface;
    return NULL;
}

static struct wayland_hwnd_dmabuf_surface *wayland_hwnd_dmabuf_host_surface_get(
        struct wayland_surface *parent, HWND hwnd)
{
    struct wayland_hwnd_dmabuf_surface *surface, *host = NULL;

    /* Descendants belong to the GDI carrier above the GPU client. */
    wl_list_for_each(surface, &parent->hwnd_dmabuf_surfaces, link)
    {
        if (surface->hwnd != hwnd || !surface->host_surface || !surface->seen) continue;
        if (surface->gdi_overlay) return surface;
        host = surface;
    }
    return host;
}

static BOOL wayland_hwnd_dmabuf_container_is_valid(
        struct wayland_surface *parent, struct wayland_hwnd_dmabuf_surface *container,
        HWND hwnd)
{
    struct wayland_hwnd_dmabuf_surface *ancestor;

    for (ancestor = container; ancestor; ancestor = ancestor->container)
        if (ancestor->parent != parent || ancestor->hwnd == hwnd) return FALSE;
    return TRUE;
}

static struct wayland_hwnd_dmabuf_surface *wayland_hwnd_dmabuf_surface_create(
        struct wayland_surface *parent, HWND hwnd, BOOL gdi_overlay, BOOL host_surface,
        struct wayland_hwnd_dmabuf_surface *container, struct wl_surface *wl_parent)
{
    struct wayland_hwnd_dmabuf_surface *surface;
    struct wl_region *empty_region;

    if (!(surface = calloc(1, sizeof(*surface)))) return NULL;
    surface->hwnd = hwnd;
    surface->parent = parent;
    surface->container = container;
    surface->gdi_overlay = gdi_overlay;
    surface->host_surface = host_surface;
    surface->channel_fd = -1;
    surface->effective_alpha_multiplier = UINT32_MAX;
    surface->alpha_multiplier = UINT32_MAX;
    wl_list_init(&surface->buffers);
    wl_list_init(&surface->slices);
    wl_list_init(&surface->link);
    wl_list_init(&surface->child_link);
    wl_list_init(&surface->children);
    wl_list_init(&surface->input_link);

    if (!(surface->wl_surface = wl_compositor_create_surface(process_wayland.wl_compositor))) goto err;
    wl_surface_set_user_data(surface->wl_surface, hwnd);

    empty_region = wl_compositor_create_region(process_wayland.wl_compositor);
    if (!empty_region) goto err;
    wl_surface_set_input_region(surface->wl_surface, empty_region);
    wl_region_destroy(empty_region);
    surface->input_transparent = TRUE;

    if (!(surface->wp_viewport = wp_viewporter_get_viewport(process_wayland.wp_viewporter,
                                                            surface->wl_surface))) goto err;

    if (!(surface->wl_subsurface = wl_subcompositor_get_subsurface(process_wayland.wl_subcompositor,
                                                                   surface->wl_surface,
                                                                   wl_parent))) goto err;
    wl_subsurface_set_desync(surface->wl_subsurface);

    wl_list_insert(parent->hwnd_dmabuf_surfaces.prev, &surface->link);
    if (container) wl_list_insert(container->children.prev, &surface->child_link);
    if (host_surface)
    {
        pthread_mutex_lock(&hwnd_dmabuf_input_mutex);
        wl_list_insert(hwnd_dmabuf_input_surfaces.prev, &surface->input_link);
        pthread_mutex_unlock(&hwnd_dmabuf_input_mutex);
    }
    return surface;

err:
    if (surface->wl_subsurface) wl_subsurface_destroy(surface->wl_subsurface);
    if (surface->wp_viewport) wp_viewport_destroy(surface->wp_viewport);
    if (surface->wl_surface) wl_surface_destroy(surface->wl_surface);
    free(surface);
    return NULL;
}

static struct wayland_hwnd_dmabuf_surface *wayland_hwnd_dmabuf_surface_create_direct(
        struct wayland_surface *parent, HWND hwnd)
{
    struct wayland_hwnd_dmabuf_surface *surface;

    if (!(surface = calloc(1, sizeof(*surface)))) return NULL;
    surface->hwnd = hwnd;
    surface->parent = parent;
    surface->wl_surface = parent->wl_surface;
    surface->wp_viewport = parent->wp_viewport;
    surface->channel_fd = -1;
    surface->effective_alpha_multiplier = UINT32_MAX;
    surface->alpha_multiplier = UINT32_MAX;
    surface->direct = TRUE;
    wl_list_init(&surface->buffers);
    wl_list_init(&surface->slices);
    wl_list_init(&surface->link);
    wl_list_init(&surface->child_link);
    wl_list_init(&surface->children);

    parent->direct_dmabuf_surface = surface;
    TRACE("hwnd=%p using direct parent dmabuf\n", hwnd);
    return surface;
}

static void wayland_hwnd_dmabuf_surface_set_opaque(struct wayland_hwnd_dmabuf_surface *surface,
                                                   int width, int height)
{
    struct wl_region *region = NULL;

    if (surface->current && surface->current->alpha_mode == HWND_DMABUF_ALPHA_MODE_IGNORE &&
        wayland_hwnd_dmabuf_surface_alpha_multiplier(surface) == UINT32_MAX &&
        (region = wl_compositor_create_region(process_wayland.wl_compositor)))
    {
        wl_region_add(region, 0, 0, width, height);
        wl_surface_set_opaque_region(surface->wl_surface, region);
        wl_region_destroy(region);
    }
    else wl_surface_set_opaque_region(surface->wl_surface, NULL);
}

struct wayland_hwnd_dmabuf_geometry
{
    double source_x, source_y;
    double source_width, source_height;
    int x, y;
    int width, height;
    RECT host_visible_rect;
};

static RECT wayland_hwnd_dmabuf_surface_frame_rect(
        const struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info)
{
    return wine_server_get_rect(surface->host_surface && surface->gdi_overlay ?
                                info->window : info->client);
}

static void wayland_surface_classify_child_visibility(struct wayland_surface *surface,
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

static void wayland_surface_update_child_visibility(const RECT *dst,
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

static BOOL wayland_hwnd_dmabuf_surface_compute_geometry(struct wayland_surface *parent,
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_info_t *info,
        struct wayland_hwnd_dmabuf_geometry *geometry)
{
    RECT rect = wayland_hwnd_dmabuf_surface_frame_rect(surface, info);
    RECT clipped, client;
    RECT dst;
    struct wayland_child_visibility_info visibility;
    double source_width, source_height;
    int rect_width, rect_height;

    if (surface->gdi_overlay && !surface->host_surface)
    {
        int width = parent->window.rect.right - parent->window.rect.left;
        int height = parent->window.rect.bottom - parent->window.rect.top;

        if (width <= 0 || height <= 0) return FALSE;
        SetRect(&rect, 0, 0, width, height);
        /* Overlay pixels share the parent's logical SHM crop, not its presentation size. */
        if (parent->window.virtual_size.cx && parent->window.virtual_size.cy)
            rect = parent->window.shm_source;
        rect.left = max(0, min(rect.left, surface->current->width - 1));
        rect.top = max(0, min(rect.top, surface->current->height - 1));
        rect.right = max(rect.left + 1, min(rect.right, surface->current->width));
        rect.bottom = max(rect.top + 1, min(rect.bottom, surface->current->height));
        geometry->source_x = rect.left;
        geometry->source_y = rect.top;
        geometry->source_width = rect.right - rect.left;
        geometry->source_height = rect.bottom - rect.top;
        wayland_surface_coords_from_window(parent, 0, 0, &geometry->x, &geometry->y);
        wayland_surface_coords_from_window(parent, width, height,
                                           &geometry->width, &geometry->height);
        geometry->width = max(1, geometry->width);
        geometry->height = max(1, geometry->height);
        return TRUE;
    }

    rect_width = rect.right - rect.left;
    rect_height = rect.bottom - rect.top;
    if (rect_width <= 0 || rect_height <= 0) return FALSE;

    client = wayland_surface_get_child_bounds(parent);

    clipped.left = max(rect.left, client.left);
    clipped.top = max(rect.top, client.top);
    clipped.right = min(rect.right, client.right);
    clipped.bottom = min(rect.bottom, client.bottom);
    if (IsRectEmpty(&clipped)) return FALSE;

    dst = clipped;
    OffsetRect(&dst, parent->window.client_rect.left - parent->window.rect.left,
               parent->window.client_rect.top - parent->window.rect.top);

    wayland_surface_classify_child_visibility(parent, &dst, &visibility);
    wayland_surface_update_child_visibility(&dst, &visibility, &surface->visual_constraint);

    if (visibility.visibility == WAYLAND_CHILD_VISIBILITY_CROPPED)
        dst = visibility.rect;

    clipped = dst;
    OffsetRect(&clipped, parent->window.rect.left - parent->window.client_rect.left,
               parent->window.rect.top - parent->window.client_rect.top);

    source_width = surface->current->width;
    source_height = surface->current->height;
    if (surface->host_surface && surface->gdi_overlay)
    {
        source_width = min(source_width, rect_width);
        source_height = min(source_height, rect_height);
    }
    geometry->source_x = (double)(clipped.left - rect.left) * source_width / rect_width;
    geometry->source_y = (double)(clipped.top - rect.top) * source_height / rect_height;
    geometry->source_width = (double)(clipped.right - clipped.left) * source_width / rect_width;
    geometry->source_height = (double)(clipped.bottom - clipped.top) * source_height / rect_height;

    if (surface->host_surface)
    {
        geometry->host_visible_rect = clipped;
        OffsetRect(&geometry->host_visible_rect, -rect.left, -rect.top);
        if (!surface->gdi_overlay)
        {
            RECT window = wine_server_get_rect(info->window);
            RECT client = wine_server_get_rect(info->client);

            OffsetRect(&geometry->host_visible_rect,
                       client.left - window.left, client.top - window.top);
        }
    }

    wayland_surface_map_child_geometry(parent, dst, &geometry->x, &geometry->y,
                                       &geometry->width, &geometry->height);
    geometry->width = max(1, geometry->width);
    geometry->height = max(1, geometry->height);

    return TRUE;
}

/* Keep in sync with the server's hwnd_dmabuf_visible_region_flags. */
static DWORD wayland_hwnd_dmabuf_visible_region_flags(HWND hwnd, DWORD style)
{
    HWND parent = NtUserGetAncestor(hwnd, GA_PARENT);
    DWORD flags = 0, parent_style;

    if (style & WS_CLIPSIBLINGS) flags |= DCX_CLIPSIBLINGS;
    if (NtUserGetClassLongW(hwnd, GCL_STYLE) & CS_PARENTDC)
        flags |= DCX_PARENTCLIP;
    if ((style & WS_CLIPCHILDREN) && !(style & WS_MINIMIZE))
        flags |= DCX_CLIPCHILDREN;

    if (!parent || parent == NtUserGetDesktopWindow())
        flags = (flags & ~DCX_PARENTCLIP) | DCX_CLIPSIBLINGS;
    if (flags & (DCX_CLIPSIBLINGS | DCX_CLIPCHILDREN))
        flags &= ~DCX_PARENTCLIP;

    if ((flags & DCX_PARENTCLIP) &&
        (style & WS_VISIBLE) &&
        ((parent_style = NtUserGetWindowLongW(parent, GWL_STYLE)) & WS_VISIBLE))
    {
        flags &= ~DCX_CLIPCHILDREN;
        if (parent_style & WS_CLIPSIBLINGS) flags |= DCX_CLIPSIBLINGS;
    }
    if (flags & DCX_PARENTCLIP) flags &= ~DCX_CLIPSIBLINGS;
    return flags;
}

static HRGN wayland_hwnd_dmabuf_get_visible_region(
        const hwnd_dmabuf_frame_info_t *info)
{
    HWND hwnd = (HWND)(UINT_PTR)info->hwnd;
    NTSTATUS status = STATUS_BUFFER_OVERFLOW;
    size_t size = 256;
    RECT win_rect = {0};
    HRGN region = 0;

    do
    {
        RGNDATA *data;

        if (!(data = malloc(FIELD_OFFSET(RGNDATA, Buffer) + size))) return 0;
        SERVER_START_REQ(get_visible_region)
        {
            req->window = wine_server_user_handle(hwnd);
            req->flags = wayland_hwnd_dmabuf_visible_region_flags(hwnd, info->style);
            wine_server_set_reply(req, data->Buffer, size);
            if (!(status = wine_server_call(req)))
            {
                size_t reply_size = wine_server_reply_size(reply);

                data->rdh.dwSize = sizeof(data->rdh);
                data->rdh.iType = RDH_RECTANGLES;
                data->rdh.nCount = reply_size / sizeof(RECT);
                data->rdh.nRgnSize = reply_size;
                region = NtGdiExtCreateRegion(NULL,
                        data->rdh.dwSize + data->rdh.nRgnSize, data);
                win_rect = wine_server_get_rect(reply->win_rect);
            }
            else
                size = reply->total_size;
        }
        SERVER_END_REQ;
        free(data);
    } while (status == STATUS_BUFFER_OVERFLOW);

    if (status || !region) return 0;
    if (NtGdiOffsetRgn(region, -win_rect.left, -win_rect.top) == ERROR)
    {
        NtGdiDeleteObjectApp(region);
        return 0;
    }
    return region;
}

static void wayland_hwnd_dmabuf_map_hosted_rect(
        const struct wayland_hwnd_dmabuf_surface *container,
        const RECT *frame, const RECT *visible, int source_width, int source_height,
        struct wayland_hwnd_dmabuf_geometry *geometry)
{
    int frame_width = frame->right - frame->left;
    int frame_height = frame->bottom - frame->top;
    int host_width = container->host_visible_rect.right - container->host_visible_rect.left;
    int host_height = container->host_visible_rect.bottom - container->host_visible_rect.top;
    int dest_right, dest_bottom;
    double right, bottom;

    geometry->source_x = (double)(visible->left - frame->left) * source_width / frame_width;
    geometry->source_y = (double)(visible->top - frame->top) * source_height / frame_height;
    geometry->source_width = (double)(visible->right - visible->left) * source_width / frame_width;
    geometry->source_height = (double)(visible->bottom - visible->top) * source_height / frame_height;

    geometry->x = (double)(visible->left - container->host_visible_rect.left) *
                  container->host_dest_width / host_width;
    geometry->y = (double)(visible->top - container->host_visible_rect.top) *
                  container->host_dest_height / host_height;
    right = (double)(visible->right - container->host_visible_rect.left) *
            container->host_dest_width / host_width;
    bottom = (double)(visible->bottom - container->host_visible_rect.top) *
             container->host_dest_height / host_height;
    dest_right = right;
    dest_bottom = bottom;
    if (dest_right < right) dest_right++;
    if (dest_bottom < bottom) dest_bottom++;
    geometry->width = max(1, dest_right - geometry->x);
    geometry->height = max(1, dest_bottom - geometry->y);
}

static BOOL wayland_hwnd_dmabuf_surface_compute_hosted_geometry(
        struct wayland_hwnd_dmabuf_surface *container,
        struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info,
        struct wayland_hwnd_dmabuf_geometry *geometry)
{
    RECT rect = wayland_hwnd_dmabuf_surface_frame_rect(surface, info);
    RECT clipped;
    int source_width, source_height;
    int rect_width = rect.right - rect.left;
    int rect_height = rect.bottom - rect.top;

    if (!surface->current || rect_width <= 0 || rect_height <= 0 ||
        IsRectEmpty(&container->host_visible_rect) ||
        container->host_dest_width <= 0 || container->host_dest_height <= 0)
        return FALSE;

    OffsetRect(&rect, container->host_client_x, container->host_client_y);
    if (!intersect_rect(&clipped, &rect, &container->host_visible_rect)) return FALSE;

    source_width = surface->current->width;
    source_height = surface->current->height;
    if (surface->host_surface && surface->gdi_overlay)
    {
        source_width = min(source_width, rect_width);
        source_height = min(source_height, rect_height);
    }
    wayland_hwnd_dmabuf_map_hosted_rect(container, &rect, &clipped,
                                        source_width, source_height, geometry);

    if (surface->host_surface)
    {
        geometry->host_visible_rect = clipped;
        OffsetRect(&geometry->host_visible_rect, -rect.left, -rect.top);
        if (!surface->gdi_overlay)
        {
            RECT window = wine_server_get_rect(info->window);
            RECT client = wine_server_get_rect(info->client);

            OffsetRect(&geometry->host_visible_rect,
                       client.left - window.left, client.top - window.top);
        }
    }
    return TRUE;
}

static BOOL wayland_hwnd_dmabuf_surface_sync_input_region(
        struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info)
{
    BOOL transparent = (info->ex_style & WS_EX_TRANSPARENT) &&
                       (info->ex_style & WS_EX_LAYERED);
    struct wl_region *region;

    if (surface->input_transparent == transparent) return FALSE;
    if (transparent)
    {
        if (!(region = wl_compositor_create_region(process_wayland.wl_compositor))) return FALSE;
        wl_surface_set_input_region(surface->wl_surface, region);
        wl_region_destroy(region);
    }
    else wl_surface_set_input_region(surface->wl_surface, NULL);
    surface->input_transparent = transparent;
    return TRUE;
}

static void wayland_hwnd_dmabuf_surface_place(struct wayland_hwnd_dmabuf_surface *surface,
                                             const struct wayland_hwnd_dmabuf_geometry *geometry,
                                             struct wl_surface *sibling)
{
    wayland_hwnd_dmabuf_surface_clear_slices(surface);
    wl_subsurface_set_position(surface->wl_subsurface, geometry->x, geometry->y);
    if (surface->host_surface)
    {
        struct wayland_hwnd_dmabuf_surface *overlay;

        wl_subsurface_place_above(surface->wl_subsurface, sibling);
        if (!surface->gdi_overlay &&
            (overlay = wayland_hwnd_dmabuf_surface_get(surface->parent, surface->hwnd,
                                                       TRUE, TRUE, surface->container)) && overlay->seen)
            wl_subsurface_place_above(overlay->wl_subsurface, surface->wl_surface);
    }
    else
        wl_subsurface_place_below(surface->wl_subsurface, sibling);
    wayland_surface_mark_pending_commit(surface->parent);
}

static enum wayland_hwnd_dmabuf_configure_result
wayland_hwnd_dmabuf_surface_apply_slices(struct wayland_hwnd_dmabuf_surface *surface,
        struct wl_surface *sibling, const struct wayland_hwnd_dmabuf_slice_geometry *layout,
        unsigned int count, BOOL attach_frame, struct wayland_hwnd_dmabuf_frame_sync *frame_sync)
{
    BOOL layout_matches = wayland_hwnd_dmabuf_surface_slice_layout_matches(
            surface, sibling, layout, count);

    if (layout_matches)
    {
        struct wayland_hwnd_dmabuf_slice *slice =
                wl_container_of(surface->slices.prev, slice, link);

        surface->stack_bottom = slice->wl_surface;
    }
    if (layout_matches && !attach_frame) return WAYLAND_HWNDDMABUF_CONFIGURE_NOOP;

    if (!layout_matches &&
        !wayland_hwnd_dmabuf_surface_apply_slice_layout(surface, layout, count, sibling))
        goto failed;

    if (attach_frame || !layout_matches)
    {
        wl_surface_attach(surface->wl_surface, NULL, 0, 0);
        wl_surface_commit(surface->wl_surface);
        if (!wayland_hwnd_dmabuf_surface_attach_slices(surface, attach_frame, frame_sync)) goto failed;
    }
    return WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED;

failed:
    wayland_hwnd_dmabuf_surface_clear_slices(surface);
    return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;
}

static enum wayland_hwnd_dmabuf_configure_result wayland_hwnd_dmabuf_surface_configure_slices(
        struct wayland_surface *parent, struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info, struct wl_surface *sibling, BOOL attach_frame,
        struct wayland_hwnd_dmabuf_frame_sync *frame_sync)
{
    RECT child_rect = wine_server_get_rect(info->client), clipped, client, dst;
    struct wayland_hwnd_dmabuf_slice_geometry layout[WAYLAND_DMABUF_MAX_SLICES];
    RECT *visible_rects;
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;
    struct wayland_child_visibility_info visibility;
    RGNDATA *data;
    RECT *rect, *end;
    int child_width, child_height;
    unsigned int count = 0, i;

    if (surface->gdi_overlay || surface->direct || !buffer || !parent->child_region)
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    child_width = child_rect.right - child_rect.left;
    child_height = child_rect.bottom - child_rect.top;
    if (child_width <= 0 || child_height <= 0) return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    client = wayland_surface_get_child_bounds(parent);

    clipped.left = max(child_rect.left, client.left);
    clipped.top = max(child_rect.top, client.top);
    clipped.right = min(child_rect.right, client.right);
    clipped.bottom = min(child_rect.bottom, client.bottom);
    if (IsRectEmpty(&clipped)) return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    dst = clipped;
    OffsetRect(&dst, parent->window.client_rect.left - parent->window.rect.left,
               parent->window.client_rect.top - parent->window.rect.top);

    wayland_surface_classify_child_visibility(parent, &dst, &visibility);
    wayland_surface_update_child_visibility(&dst, &visibility, &surface->visual_constraint);
    if (visibility.visibility != WAYLAND_CHILD_VISIBILITY_UNMASKABLE)
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    if (!(data = get_region_data(parent->child_region)))
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    rect = (RECT *)data->Buffer;
    end = rect + data->rdh.nCount;
    visible_rects = rect;
    for (; rect < end; rect++)
    {
        RECT visible = *rect;

        visible.left = max(visible.left, dst.left);
        visible.top = max(visible.top, dst.top);
        visible.right = min(visible.right, dst.right);
        visible.bottom = min(visible.bottom, dst.bottom);
        if (IsRectEmpty(&visible)) continue;
        visible_rects[count++] = visible;
    }

    if (!count)
    {
        free(data);
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;
    }
    visible_rects = wayland_hwnd_dmabuf_surface_get_slice_rects(surface, visible_rects, &count);
    if (count > WAYLAND_DMABUF_MAX_SLICES)
    {
        free(data);
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;
    }

    for (i = 0; i < count; i++)
    {
        RECT *visible = &visible_rects[i], source_rect = *visible;
        double sx, sy, sw, sh;

        OffsetRect(&source_rect, parent->window.rect.left - parent->window.client_rect.left,
                   parent->window.rect.top - parent->window.client_rect.top);

        sx = (double)(source_rect.left - child_rect.left) * buffer->width / child_width;
        sy = (double)(source_rect.top - child_rect.top) * buffer->height / child_height;
        sw = (double)(source_rect.right - source_rect.left) * buffer->width / child_width;
        sh = (double)(source_rect.bottom - source_rect.top) * buffer->height / child_height;

        wayland_surface_map_child_geometry(parent, *visible, &layout[i].x, &layout[i].y,
                                           &layout[i].width, &layout[i].height);
        layout[i].width = max(1, layout[i].width);
        layout[i].height = max(1, layout[i].height);
        layout[i].source_x = wl_fixed_from_double(sx);
        layout[i].source_y = wl_fixed_from_double(sy);
        layout[i].source_width = wl_fixed_from_double(sw);
        layout[i].source_height = wl_fixed_from_double(sh);
    }
    free(data);

    return wayland_hwnd_dmabuf_surface_apply_slices(
            surface, sibling, layout, count, attach_frame, frame_sync);
}

static enum wayland_hwnd_dmabuf_configure_result
wayland_hwnd_dmabuf_surface_configure_hosted_slices(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_surface *container,
        const hwnd_dmabuf_frame_info_t *info, struct wl_surface *sibling,
        BOOL attach_frame, struct wayland_hwnd_dmabuf_frame_sync *frame_sync)
{
    struct wayland_hwnd_dmabuf_slice_geometry layout[WAYLAND_DMABUF_MAX_SLICES];
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;
    RECT child_rect = wine_server_get_rect(info->client);
    RECT child_bounds, child_frame, container_visible;
    RECT *visible_rects = NULL, *rect, *end;
    HRGN visible_region = 0;
    RGNDATA *data = NULL;
    int child_width, child_height;
    int child_x, child_y;
    unsigned int count = 0, i;
    enum wayland_hwnd_dmabuf_configure_result result =
            WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    if (!container || surface->host_surface || surface->direct || !buffer)
        return WAYLAND_HWNDDMABUF_CONFIGURE_NOT_APPLICABLE;
    container_visible = container->host_visible_rect;

    child_width = child_rect.right - child_rect.left;
    child_height = child_rect.bottom - child_rect.top;
    if (child_width <= 0 || child_height <= 0 ||
        IsRectEmpty(&container_visible) ||
        container->host_dest_width <= 0 || container->host_dest_height <= 0)
        return result;

    child_bounds.left = child_bounds.top = 0;
    child_bounds.right = child_width;
    child_bounds.bottom = child_height;
    if (info->opened & HWND_DMABUF_FRAME_FULLY_VISIBLE) goto fully_visible;
    if (!(visible_region = wayland_hwnd_dmabuf_get_visible_region(info)) ||
        !(data = get_region_data(visible_region)))
        goto done;

    child_x = child_rect.left + container->host_client_x;
    child_y = child_rect.top + container->host_client_y;
    child_frame = child_rect;
    OffsetRect(&child_frame, container->host_client_x, container->host_client_y);
    rect = (RECT *)data->Buffer;
    end = rect + data->rdh.nCount;
    visible_rects = rect;
    for (; rect < end; rect++)
    {
        RECT visible, hosted;

        if (!intersect_rect(&visible, rect, &child_bounds)) continue;
        hosted = visible;
        OffsetRect(&hosted, child_x, child_y);
        if (!intersect_rect(&hosted, &hosted, &container_visible)) continue;
        visible_rects[count++] = hosted;
    }
    if (!count) goto done;

    visible_rects = wayland_hwnd_dmabuf_surface_get_slice_rects(surface, visible_rects, &count);
    if (count == 1)
    {
        RECT local = visible_rects[0];

        OffsetRect(&local, -child_x, -child_y);
        if (EqualRect(&local, &child_bounds)) goto fully_visible;
    }
    if (count > WAYLAND_DMABUF_MAX_SLICES) goto done;

    for (i = 0; i < count; i++)
    {
        struct wayland_hwnd_dmabuf_geometry geometry;

        wayland_hwnd_dmabuf_map_hosted_rect(container, &child_frame, &visible_rects[i],
                                            buffer->width, buffer->height, &geometry);
        layout[i].x = geometry.x;
        layout[i].y = geometry.y;
        layout[i].width = geometry.width;
        layout[i].height = geometry.height;
        layout[i].source_x = wl_fixed_from_double(geometry.source_x);
        layout[i].source_y = wl_fixed_from_double(geometry.source_y);
        layout[i].source_width = wl_fixed_from_double(geometry.source_width);
        layout[i].source_height = wl_fixed_from_double(geometry.source_height);
    }

    result = wayland_hwnd_dmabuf_surface_apply_slices(
            surface, sibling, layout, count, attach_frame, frame_sync);
    goto done;

fully_visible:
    result = surface->sliced && !attach_frame ?
             WAYLAND_HWNDDMABUF_CONFIGURE_NOOP :
             WAYLAND_HWNDDMABUF_CONFIGURE_NOT_APPLICABLE;

done:
    free(data);
    if (visible_region) NtGdiDeleteObjectApp(visible_region);
    return result;
}

static void wayland_hwnd_dmabuf_surface_update_effective_alpha(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_surface *container,
        const hwnd_dmabuf_frame_info_t *info)
{
    UINT32 multiplier = wayland_alpha_multiplier(info->alpha & 0xff, LWA_ALPHA);

    if (!surface->host_surface && container)
        multiplier = ((UINT64)multiplier * container->effective_alpha_multiplier +
                      UINT32_MAX / 2) / UINT32_MAX;
    surface->effective_alpha_multiplier = multiplier;
}

static BOOL wayland_hwnd_dmabuf_surface_sync_alpha(
        struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_slice *slice;
    UINT32 multiplier = wayland_hwnd_dmabuf_surface_alpha_multiplier(surface);
    BOOL changed;

    if (surface->direct || (!surface->host_surface && !surface->container)) return FALSE;
    changed = wayland_hwnd_dmabuf_sync_alpha_modifier(
            surface->wl_surface, &surface->wp_alpha_modifier_surface_v1,
            &surface->alpha_multiplier, multiplier);
    wl_list_for_each(slice, &surface->slices, link)
        if (wayland_hwnd_dmabuf_sync_alpha_modifier(
                slice->wl_surface, &slice->wp_alpha_modifier_surface_v1,
                &slice->alpha_multiplier, multiplier))
        {
            wl_surface_commit(slice->wl_surface);
            changed = TRUE;
        }
    return changed;
}

static enum wayland_hwnd_dmabuf_configure_result wayland_hwnd_dmabuf_surface_configure(
        struct wayland_surface *parent, struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_surface *container,
        const hwnd_dmabuf_frame_info_t *info, struct wl_surface *sibling, BOOL attach_frame,
        struct wayland_hwnd_dmabuf_frame_sync *frame_sync)
{
    struct wayland_hwnd_dmabuf_geometry geometry;
    struct wayland_hwnd_dmabuf_source source;
    enum wayland_hwnd_dmabuf_configure_result ret;
    UINT32 old_alpha = surface->effective_alpha_multiplier;
    BOOL alpha_changed;
    BOOL slicing = window_slicing_enabled();

    wayland_hwnd_dmabuf_surface_update_effective_alpha(surface, container, info);
    alpha_changed = wayland_hwnd_dmabuf_surface_sync_alpha(surface);

    /* With slicing disabled, use the existing single-surface geometry path. */
    if (slicing && container)
    {
        ret = wayland_hwnd_dmabuf_surface_configure_hosted_slices(
                surface, container, info, sibling, attach_frame, frame_sync);
        if (ret != WAYLAND_HWNDDMABUF_CONFIGURE_NOT_APPLICABLE)
        {
            if (alpha_changed && ret == WAYLAND_HWNDDMABUF_CONFIGURE_NOOP)
                ret = WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED;
            return ret;
        }
    }

    /* A host surface is also the parent of its producer surfaces, so it must
     * remain a single wl_surface. */
    if (slicing && !container && !surface->host_surface)
    {
        ret = wayland_hwnd_dmabuf_surface_configure_slices(parent, surface, info, sibling,
                                                           attach_frame, frame_sync);
        if (ret != WAYLAND_HWNDDMABUF_CONFIGURE_FAILED)
        {
            if (alpha_changed && ret == WAYLAND_HWNDDMABUF_CONFIGURE_NOOP)
                ret = WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED;
            return ret;
        }
    }

    if (container ?
        !wayland_hwnd_dmabuf_surface_compute_hosted_geometry(container, surface, info, &geometry) :
        !wayland_hwnd_dmabuf_surface_compute_geometry(parent, surface, info, &geometry))
        return WAYLAND_HWNDDMABUF_CONFIGURE_FAILED;

    wayland_hwnd_dmabuf_surface_place(surface, &geometry, sibling);
    source.x = wl_fixed_from_double(geometry.source_x);
    source.y = wl_fixed_from_double(geometry.source_y);
    source.width = wl_fixed_from_double(geometry.source_width);
    source.height = wl_fixed_from_double(geometry.source_height);
    if (surface->host_surface)
    {
        RECT window = wine_server_get_rect(info->window);
        RECT client = wine_server_get_rect(info->client);
        BOOL input_changed = wayland_hwnd_dmabuf_surface_sync_input_region(surface, info);
        BOOL viewport_changed = memcmp(&surface->host_source, &source, sizeof(source)) ||
                                surface->host_dest_width != geometry.width ||
                                surface->host_dest_height != geometry.height;

        pthread_mutex_lock(&hwnd_dmabuf_input_mutex);
        surface->host_visible_rect = geometry.host_visible_rect;
        surface->host_source = source;
        surface->host_dest_width = geometry.width;
        surface->host_dest_height = geometry.height;
        surface->input_dpi = info->dpi;
        pthread_mutex_unlock(&hwnd_dmabuf_input_mutex);
        surface->host_client_x = client.left - window.left;
        surface->host_client_y = client.top - window.top;

        /* The parent commits position and stacking. Recommitting an unchanged
         * popup can discard feedback for its last buffer. A popup with children
         * still needs to latch their placement. */
        if (!attach_frame && surface->current_committed && wl_list_empty(&surface->children) &&
            !viewport_changed && !input_changed && !alpha_changed &&
            old_alpha == surface->effective_alpha_multiplier)
            return WAYLAND_HWNDDMABUF_CONFIGURE_PARENT_ONLY;
    }
    wp_viewport_set_source(surface->wp_viewport, source.x, source.y, source.width, source.height);
    wp_viewport_set_destination(surface->wp_viewport, geometry.width, geometry.height);
    wayland_hwnd_dmabuf_surface_set_opaque(surface, geometry.width, geometry.height);
    return WAYLAND_HWNDDMABUF_CONFIGURE_UPDATED;
}

/* Claim this child's consumer channel end once. The producer mints it lazily. Retry. */
static void wayland_hwnd_dmabuf_surface_claim_channel(struct wayland_hwnd_dmabuf_surface *surface)
{
    HANDLE handle = 0;
    int fd = -1;

    if (surface->channel_fd >= 0) return;
    if (surface->gdi_overlay)
    {
        if (wine_hwnd_dmabuf_claim_gdi_overlay_channel(surface->hwnd, &handle) != HWND_DMABUF_OK || !handle)
            return;
    }
    else if (wine_hwnd_dmabuf_claim_channel(surface->hwnd, &handle) != HWND_DMABUF_OK || !handle)
        return;
    if (wine_server_handle_to_fd(handle, FILE_READ_DATA | FILE_WRITE_DATA, &fd, NULL))
        fd = -1;
    NtClose(handle);
    if (fd >= 0 && !wayland_surface_monitor_fd(surface->parent, fd))
    {
        close(fd);
        fd = -1;
    }
    surface->channel_fd = fd;
    if (fd >= 0) TRACE("hwnd=%p claimed %s socket channel fd %d\n", surface->hwnd,
                       surface->gdi_overlay ? "gdi overlay" : "dmabuf", fd);
}

static BOOL wayland_hwnd_dmabuf_desc_is_shm(const hwnd_dmabuf_frame_desc_t *desc)
{
    return (desc->flags & HWND_DMABUF_FLAG_SHM) != 0;
}

static BOOL wayland_hwnd_shm_format_from_fourcc(unsigned int fourcc, uint32_t *format)
{
    switch (fourcc)
    {
    case HWND_DMABUF_SHM_FORMAT_XRGB8888:
        if (format) *format = WL_SHM_FORMAT_XRGB8888;
        return TRUE;
    case HWND_DMABUF_SHM_FORMAT_ARGB8888:
        if (format) *format = WL_SHM_FORMAT_ARGB8888;
        return TRUE;
    default:
        if (!wayland_shm_supports_fourcc(fourcc)) return FALSE;
        if (format) *format = fourcc;
        return TRUE;
    }
}

static struct wl_buffer *wayland_hwnd_dmabuf_create_shm_wl_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc, int fd)
{
    struct wl_shm_pool *pool;
    struct wl_buffer *wl_buffer;
    struct stat st;
    uint32_t format;
    UINT64 size;

    if (!process_wayland.wl_shm || fd < 0) return NULL;
    if (!wayland_hwnd_shm_format_from_fourcc(desc->fourcc, &format)) return NULL;
    if (!desc->stride || desc->height > (UINT_MAX - desc->offset) / desc->stride) return NULL;
    size = desc->offset + (UINT64)desc->stride * desc->height;
    if (!size || size > INT_MAX) return NULL;

    /* A pool larger than the producer's file can disconnect the host. */
    if (fstat(fd, &st) < 0 || st.st_size < (off_t)size) return NULL;

    if (!(pool = wl_shm_create_pool(process_wayland.wl_shm, fd, (int)size)))
        return NULL;
    wl_buffer = wl_shm_pool_create_buffer(pool, desc->offset, desc->width, desc->height,
                                          desc->stride, format);
    wl_shm_pool_destroy(pool);
    if (!wl_buffer)
        WARN("hwnd=%p failed to create shm buffer size=%ux%u stride=%u fourcc=%#x format=%#x\n",
             surface->hwnd, desc->width, desc->height, desc->stride, desc->fourcc, format);
    return wl_buffer;
}

struct dmabuf_import
{
    struct wl_buffer *buffer;
    BOOL done;
};

static void dmabuf_import_created(void *data, struct zwp_linux_buffer_params_v1 *params, struct wl_buffer *buffer)
{
    struct dmabuf_import *import = data;
    import->buffer = buffer;
    import->done = TRUE;
}

static void dmabuf_import_failed(void *data, struct zwp_linux_buffer_params_v1 *params)
{
    struct dmabuf_import *import = data;
    import->done = TRUE;
}

static const struct zwp_linux_buffer_params_v1_listener dmabuf_import_listener =
{
    dmabuf_import_created,
    dmabuf_import_failed,
};

static struct wl_buffer *wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc, int fd, BOOL *rejected)
{
    struct dmabuf_import import = {0};
    struct zwp_linux_dmabuf_v1 *wrapper;
    struct zwp_linux_buffer_params_v1 *params;
    struct wl_event_queue *queue;
    unsigned int i, plane_count = desc->plane_count;

    if (!process_wayland.zwp_linux_dmabuf_v1 || fd < 0) return NULL;

    if (plane_count < 1) plane_count = 1;
    if (plane_count > HWND_DMABUF_MAX_PLANES) plane_count = HWND_DMABUF_MAX_PLANES;

    /* Import is fallible even for an advertised format. Dispatch only the
     * import reply here: the caller may hold the surface lock. */
    if (!(queue = wl_display_create_queue(process_wayland.wl_display))) return NULL;
    if (!(wrapper = wl_proxy_create_wrapper(process_wayland.zwp_linux_dmabuf_v1))) goto done;
    wl_proxy_set_queue((struct wl_proxy *)wrapper, queue);
    params = zwp_linux_dmabuf_v1_create_params(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    if (!params) goto done;
    zwp_linux_buffer_params_v1_add_listener(params, &dmabuf_import_listener, &import);
    /* all planes share the one exported memory fd */
    for (i = 0; i < plane_count; i++)
        zwp_linux_buffer_params_v1_add(params, fd, i, desc->plane_offsets[i], desc->plane_strides[i],
                                       desc->modifier >> 32, desc->modifier & 0xffffffff);
    if ((desc->flags & HWND_DMABUF_FLAG_SAMPLING_DEVICE) &&
        zwp_linux_buffer_params_v1_get_version(params) >= ZWP_LINUX_BUFFER_PARAMS_V1_SET_SAMPLING_DEVICE_SINCE_VERSION)
    {
        dev_t target = desc->sampling_device;
        struct wl_array device = {.size = sizeof(target), .data = &target};
        zwp_linux_buffer_params_v1_set_sampling_device(params, &device);
    }
    zwp_linux_buffer_params_v1_create(params, desc->width, desc->height, desc->fourcc, 0);
    while (!import.done && wl_display_dispatch_queue(process_wayland.wl_display, queue) >= 0) {}
    if (rejected && import.done && !import.buffer) *rejected = TRUE;
    if (import.buffer) wl_proxy_set_queue((struct wl_proxy *)import.buffer, process_wayland.wl_event_queue);
    zwp_linux_buffer_params_v1_destroy(params);
done:
    wl_event_queue_destroy(queue);
    if (!import.buffer)
        WARN("hwnd=%p failed to create dmabuf buffer size=%ux%u fourcc=%#x "
             "modifier=0x%08x%08x stride=%u alpha=%u\n",
             surface->hwnd, desc->width, desc->height, desc->fourcc,
             (unsigned int)(desc->modifier >> 32), (unsigned int)desc->modifier,
             desc->stride, desc->alpha_mode);
    return import.buffer;
}

/* Build a wl_buffer wrapping the producer fd plus its tracking buffer, cached on the
 * surface. Does not close fd (caller owns it). Returns NULL on failure. */
static struct wayland_hwnd_dmabuf_buffer *wayland_hwnd_dmabuf_create_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc,
        int fd, BOOL stable_slot, BOOL *rejected)
{
    struct wayland_hwnd_dmabuf_buffer *buffer;
    struct wl_buffer *wl_buffer;
    int data_fd;

    if (fd < 0) return NULL;
    if ((data_fd = dup(fd)) < 0) return NULL;

    if (wayland_hwnd_dmabuf_desc_is_shm(desc))
        wl_buffer = wayland_hwnd_dmabuf_create_shm_wl_buffer(surface, desc, fd);
    else
        wl_buffer = wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(surface, desc, fd, rejected);
    if (!wl_buffer)
    {
        close(data_fd);
        return NULL;
    }

    if (!(buffer = calloc(1, sizeof(*buffer))))
    {
        close(data_fd);
        wl_buffer_destroy(wl_buffer);
        return NULL;
    }
    buffer->channel_fd = -1;
    buffer->data_fd = data_fd;
    buffer->acquire_fd = -1;
    buffer->wl_buffer = wl_buffer;
    buffer->ref = 1;  /* owner ref. A compositor ref is added per attach in the update loop */
    buffer->surface = surface;
    buffer->producer_unique_id = desc->producer_unique_id;
    buffer->image_id = desc->image_id;
    buffer->ring_generation = desc->ring_generation;
    buffer->desc = *desc;
    buffer->fourcc = desc->fourcc;
    buffer->stride = desc->stride;
    buffer->offset = desc->offset;
    buffer->modifier = desc->modifier;
    buffer->width = desc->width;
    buffer->height = desc->height;
    buffer->stable_slot = stable_slot;
    buffer->cache_valid = stable_slot ? TRUE : FALSE;
    buffer->release_flags = HWND_DMABUF_RELEASE_ORPHANED;
    buffer->channel_fd = surface->channel_fd >= 0 ? dup(surface->channel_fd) : -1;
    wl_list_insert(surface->buffers.prev, &buffer->link);
    wl_buffer_add_listener(buffer->wl_buffer, &wayland_hwnd_dmabuf_buffer_listener, buffer);
    return buffer;
}

static BOOL wayland_hwnd_dmabuf_buffer_enable_wl_release(
        struct wayland_hwnd_dmabuf_buffer *buffer)
{
    struct wl_buffer *wl_buffer;
    int fd;

    if (!ReadAcquire(&buffer->ignore_wl_release)) return TRUE;
    if (InterlockedCompareExchange(&buffer->commit_refs, 0, 0) ||
        InterlockedCompareExchange(&buffer->syncobj_refs, 0, 0))
        return FALSE;
    wayland_syncobj_buffer_destroy_wayland(buffer->syncobj);
    wayland_syncobj_buffer_destroy(buffer->syncobj);
    buffer->syncobj = NULL;
    if ((fd = dup(buffer->data_fd)) < 0) return FALSE;
    if (wayland_hwnd_dmabuf_desc_is_shm(&buffer->desc))
        wl_buffer = wayland_hwnd_dmabuf_create_shm_wl_buffer(buffer->surface, &buffer->desc, fd);
    else
        wl_buffer = wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(buffer->surface, &buffer->desc, fd, NULL);
    close(fd);
    if (!wl_buffer) return FALSE;

    if (buffer->wl_buffer) wl_buffer_destroy(buffer->wl_buffer);
    buffer->wl_buffer = wl_buffer;
    InterlockedExchange(&buffer->ignore_wl_release, FALSE);
    wl_buffer_add_listener(buffer->wl_buffer, &wayland_hwnd_dmabuf_buffer_listener, buffer);
    return TRUE;
}

/* The compositor/implicit-sync paths normally consume the acquire fence.
 * If neither can, wait for fd readiness without blocking event dispatch. */
static BOOL wayland_hwnd_dmabuf_acquire_ready(struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;
    struct pollfd pfd = {buffer->acquire_fd, POLLIN};
    int ret;

    do ret = poll(&pfd, 1, 0);
    while (ret < 0 && errno == EINTR);
    if (!ret)
    {
        if (!buffer->acquire_monitored)
            buffer->acquire_monitored = wayland_surface_monitor_fd(surface->parent, buffer->acquire_fd);
        return FALSE;
    }
    if (buffer->acquire_monitored) wayland_surface_unmonitor_fd(buffer->acquire_fd);
    buffer->acquire_monitored = FALSE;
    return ret > 0 && (pfd.revents & POLLIN) && !(pfd.revents & (POLLERR | POLLNVAL));
}

static BOOL wayland_hwnd_dmabuf_prepare_frame_sync(
        struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_frame_sync *sync)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;

    memset(sync, 0, sizeof(*sync));
    if (!buffer) return FALSE;
    sync->buffer = buffer;

    if (!wayland_hwnd_dmabuf_desc_is_shm(&buffer->desc) &&
        wayland_syncobj_available() && !surface->syncobj_failed)
    {
        if ((!buffer->syncobj &&
             !(buffer->syncobj = wayland_syncobj_buffer_create())) ||
            !wayland_syncobj_prepare_acquire(buffer->syncobj, buffer->acquire_fd,
                                             &sync->acquire_point))
        {
            if (buffer->syncobj)
            {
                wayland_syncobj_buffer_destroy_wayland(buffer->syncobj);
                wayland_syncobj_buffer_destroy(buffer->syncobj);
                buffer->syncobj = NULL;
            }
            wayland_hwnd_dmabuf_surface_disable_syncobj(surface, TRUE);
        }
        else
        {
            sync->backend = WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ;
            return TRUE;
        }
    }

    wayland_hwnd_dmabuf_surface_disable_syncobj(surface, FALSE);
    if (!wayland_hwnd_dmabuf_buffer_enable_wl_release(buffer)) return FALSE;
    if (!wayland_hwnd_dmabuf_desc_is_shm(&buffer->desc) &&
        process_wayland.zwp_linux_explicit_synchronization_v1)
    {
        sync->backend = WAYLAND_HWNDDMABUF_SYNC_LEGACY;
        return TRUE;
    }

    sync->backend = WAYLAND_HWNDDMABUF_SYNC_IMPLICIT;
    if (buffer->acquire_fd < 0) return TRUE;
    if (!wayland_hwnd_dmabuf_desc_is_shm(&buffer->desc) &&
        wayland_dmabuf_import_sync_file(buffer->data_fd, buffer->acquire_fd))
        return TRUE;
    return wayland_hwnd_dmabuf_acquire_ready(surface);
}

static BOOL wayland_hwnd_dmabuf_prepare_commit_sync(
        struct wayland_hwnd_dmabuf_frame_sync *frame, struct wl_surface *wl_surface,
        struct wp_linux_drm_syncobj_surface_v1 **syncobj_surface,
        struct zwp_linux_surface_synchronization_v1 **legacy_surface,
        struct wayland_hwnd_dmabuf_commit_sync *sync)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = frame->buffer;

    memset(sync, 0, sizeof(*sync));
    sync->frame = frame;
    sync->wl_surface = wl_surface;
    sync->syncobj_surface = syncobj_surface;
    sync->legacy_surface = legacy_surface;
    sync->legacy_fd = -1;

    if (frame->backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
    {
        if (*legacy_surface)
        {
            zwp_linux_surface_synchronization_v1_destroy(*legacy_surface);
            *legacy_surface = NULL;
        }
        if (!(sync->release = wayland_syncobj_prepare_release(
                buffer->syncobj, wl_surface,
                wayland_hwnd_dmabuf_buffer_handle_syncobj_release, buffer)))
            return FALSE;
        wayland_hwnd_dmabuf_buffer_prepare_syncobj_ref(buffer);
    }
    else if (frame->backend == WAYLAND_HWNDDMABUF_SYNC_LEGACY)
    {
        wayland_hwnd_dmabuf_destroy_syncobj_surface(syncobj_surface);
        if (!wayland_hwnd_dmabuf_ensure_legacy_sync(wl_surface, legacy_surface)) return FALSE;
        if (buffer->acquire_fd >= 0 && (sync->legacy_fd = dup(buffer->acquire_fd)) < 0)
            return FALSE;
    }
    else
        wayland_hwnd_dmabuf_destroy_syncobj_surface(syncobj_surface);
    return TRUE;
}

static BOOL wayland_hwnd_dmabuf_stage_commit_sync(
        struct wayland_hwnd_dmabuf_commit_sync *sync)
{
    if (sync->frame->backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
        return wayland_syncobj_surface_set_points(
                sync->syncobj_surface, sync->wl_surface, sync->frame->buffer->syncobj,
                sync->frame->acquire_point, sync->release);
    if (sync->legacy_fd >= 0)
    {
        zwp_linux_surface_synchronization_v1_set_acquire_fence(
                *sync->legacy_surface, sync->legacy_fd);
        close(sync->legacy_fd);
        sync->legacy_fd = -1;
    }
    return TRUE;
}

static void wayland_hwnd_dmabuf_commit_sync(struct wayland_hwnd_dmabuf_commit_sync *sync)
{
    if (!sync->release) return;
    wayland_hwnd_dmabuf_buffer_commit_syncobj_ref(sync->frame->buffer);
    wayland_syncobj_release_commit(sync->release);
    sync->release = NULL;
}

static void wayland_hwnd_dmabuf_cancel_commit_sync(struct wayland_hwnd_dmabuf_commit_sync *sync)
{
    if (sync->legacy_fd >= 0) close(sync->legacy_fd);
    if (sync->release) wayland_syncobj_release_cancel(sync->release);
    sync->legacy_fd = -1;
    sync->release = NULL;
}

/* Make buffer the surface's current frame. Publishing is separate so direct
 * parent mode can validate the frame before it attaches anything. */
static void wayland_hwnd_dmabuf_set_frame(struct wayland_hwnd_dmabuf_surface *surface,
        struct wayland_hwnd_dmabuf_buffer *buffer, const hwnd_dmabuf_frame_desc_t *desc,
        int acquire_fd)
{
    if (wayland_hwnd_dmabuf_buffer_exchange_release_token(buffer, desc->release_token))
        WARN("hwnd=%p slot=%u overwrote an unreleased token\n", surface->hwnd, desc->image_id);
    buffer->alpha_mode = desc->alpha_mode;
    buffer->desc.flags &= ~(HWND_DMABUF_FLAG_COLOR_SPACE |
                            HWND_DMABUF_FLAG_LAYERED_COMPOSITE |
                            HWND_DMABUF_FLAG_ALPHA_MODIFIER |
                            HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK);
    buffer->desc.flags |= desc->flags & (HWND_DMABUF_FLAG_COLOR_SPACE |
                                         HWND_DMABUF_FLAG_LAYERED_COMPOSITE |
                                         HWND_DMABUF_FLAG_ALPHA_MODIFIER |
                                         HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK);
    buffer->desc.frame_seq = desc->frame_seq;
    buffer->desc.release_token = desc->release_token;
    buffer->desc.producer_unique_id = desc->producer_unique_id;
    buffer->desc.image_id = desc->image_id;
    buffer->desc.ring_generation = desc->ring_generation;
    buffer->desc.color_space = desc->color_space;
    buffer->dirty_count = min(desc->dirty_count, HWND_DMABUF_MAX_DIRTY_RECTS);
    memcpy(buffer->dirty_rects, desc->dirty_rects, sizeof(buffer->dirty_rects));
    buffer->release_flags = HWND_DMABUF_RELEASE_ORPHANED;
    wayland_hwnd_dmabuf_consume_acquire_fence(buffer);
    buffer->acquire_fd = acquire_fd;
    surface->current = buffer;
    surface->frame_seq = desc->frame_seq;
    surface->layered_composite =
            (desc->flags & HWND_DMABUF_FLAG_LAYERED_COMPOSITE) != 0;
    surface->current_committed = FALSE;
}

static void wayland_hwnd_dmabuf_attach_current(struct wayland_hwnd_dmabuf_surface *surface)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;

    if (!buffer) return;
    if (!surface->logged_first_attach)
    {
        TRACE("hwnd=%p attaching producer slot=%u size=%dx%d fourcc=%#x alpha=%u\n",
              surface->hwnd, buffer->image_id, buffer->width, buffer->height,
              buffer->fourcc, buffer->alpha_mode);
        surface->logged_first_attach = TRUE;
    }
    buffer->release_flags = HWND_DMABUF_RELEASE_PRESENTED;
    surface->stack_bottom = surface->wl_surface;
    wl_surface_attach(surface->wl_surface, buffer->wl_buffer, 0, 0);
    if (surface->gdi_overlay && buffer->dirty_count)
    {
        unsigned int i;

        for (i = 0; i < buffer->dirty_count; i++)
        {
            int left = buffer->dirty_rects[i][0], top = buffer->dirty_rects[i][1];
            int right = buffer->dirty_rects[i][2], bottom = buffer->dirty_rects[i][3];

            if (right <= left || bottom <= top) continue;
            wl_surface_damage_buffer(surface->wl_surface, left, top, right - left, bottom - top);
        }
    }
    else
        wl_surface_damage_buffer(surface->wl_surface, 0, 0, buffer->width, buffer->height);
    if (!surface->gdi_overlay)
        wp_viewport_set_source(surface->wp_viewport, 0, 0,
                               wl_fixed_from_int(buffer->width), wl_fixed_from_int(buffer->height));
}

static void wayland_hwnd_dmabuf_drop_current_frame(struct wayland_hwnd_dmabuf_surface *surface,
                                                   unsigned int flags)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = surface->current;

    if (!buffer) return;
    if (!surface->current_committed)
        wayland_hwnd_dmabuf_discard_presentation_desc(surface, &buffer->desc);
    wayland_hwnd_dmabuf_consume_acquire_fence(buffer);
    wayland_hwnd_dmabuf_buffer_send_release(buffer, flags, buffer->stable_slot);
    surface->current = NULL;
    surface->current_committed = FALSE;
    wayland_hwnd_dmabuf_surface_clear_slices(surface);
    if (!buffer->stable_slot) wayland_hwnd_dmabuf_buffer_reap(buffer);
}

static BOOL wayland_hwnd_dmabuf_container_composites_children(
        struct wayland_hwnd_dmabuf_surface *container)
{
    for (; container; container = container->container)
        if (container->layered_composite) return TRUE;
    return FALSE;
}

static BOOL wayland_hwnd_dmabuf_surface_set_suppressed(
        struct wayland_hwnd_dmabuf_surface *surface, BOOL suppressed)
{
    BOOL changed = surface->suppressed != suppressed;
    BOOL had_content = surface->current || surface->sliced;

    surface->suppressed = suppressed;
    if (!suppressed) return changed;

    if (surface->current && !surface->current_committed)
        wayland_hwnd_dmabuf_drop_current_frame(surface, HWND_DMABUF_RELEASE_DROPPED);
    else
    {
        surface->current = NULL;
        surface->current_committed = FALSE;
        wayland_hwnd_dmabuf_surface_clear_slices(surface);
    }

    if (!changed && !had_content) return FALSE;
    wl_surface_attach(surface->wl_surface, NULL, 0, 0);
    wl_surface_set_opaque_region(surface->wl_surface, NULL);
    wl_surface_commit(surface->wl_surface);
    surface->stack_bottom = surface->wl_surface;
    return TRUE;
}

/* Stable-slot path (HWND_DMABUF_FLAG_STABLE_SLOT): ensure this slot is imported and cached
 * (no attach). The producer may send a slot fd once, then fd-less references:
 *  - cache hit (exact layout match): reuse the cached wl_buffer.
 *  - fd-bearing miss: import and cache it.
 *  - fd-less miss: the slot is not cached -> return NULL. The failed release clears the
 *    producer's cache state so it resends the fd.
 * Stale slots (new producer/ring generation or a changed layout) are reaped first. */
static struct wayland_hwnd_dmabuf_buffer *wayland_hwnd_dmabuf_cache_slot(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc,
        int fd, BOOL *rejected)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = NULL, *it, *it_next;

    wl_list_for_each_safe(it, it_next, &surface->buffers, link)
        if (it->producer_unique_id != desc->producer_unique_id ||
            it->ring_generation != desc->ring_generation)
        {
            TRACE("hwnd=%p cache-drop stale producer/gen slot=%u gen %u->%u\n",
                  surface->hwnd, it->image_id, it->ring_generation, desc->ring_generation);
            wayland_hwnd_dmabuf_buffer_reap(it);
        }

    wl_list_for_each_safe(it, it_next, &surface->buffers, link)
    {
        if (it->image_id != desc->image_id) continue;
        if (it->width == (int)desc->width && it->height == (int)desc->height &&
            it->fourcc == desc->fourcc && it->modifier == desc->modifier &&
            !((it->desc.flags ^ desc->flags) & (HWND_DMABUF_FLAG_SHM | HWND_DMABUF_FLAG_SAMPLING_DEVICE)) &&
            (!(desc->flags & HWND_DMABUF_FLAG_SAMPLING_DEVICE) || it->desc.sampling_device == desc->sampling_device) &&
            it->stride == desc->stride && it->offset == desc->offset)
            buffer = it;
        else
        {
            TRACE("hwnd=%p cache-drop layout-mismatch slot=%u\n", surface->hwnd, it->image_id);
            wayland_hwnd_dmabuf_buffer_reap(it);
        }
        break;
    }

    if (buffer)
        return buffer;
    if (fd < 0)
    {
        TRACE("hwnd=%p cache-miss-no-fd slot=%u (awaiting fd resend)\n",
              surface->hwnd, desc->image_id);
        return NULL;
    }
    if (!(buffer = wayland_hwnd_dmabuf_create_buffer(surface, desc, fd, TRUE, rejected))) return NULL;
    TRACE("hwnd=%p cache-miss import slot=%u gen=%u frame_seq=%u\n",
          surface->hwnd, desc->image_id, desc->ring_generation, desc->frame_seq);
    return buffer;
}

/* A queued frame superseded by a newer one. For a stable slot, still import/cache it so a
 * later reference resolves. Then release the present so the producer can recycle the slot.
 * Uncached frames are simply dropped (each is a fresh dmabuf, nothing to keep). */
static void wayland_hwnd_dmabuf_retire_frame(struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_desc_t *desc, int fd)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = NULL;
    unsigned int flags = HWND_DMABUF_RELEASE_DROPPED;
    BOOL rejected = FALSE;

    if (desc->flags & HWND_DMABUF_FLAG_STABLE_SLOT)
    {
        buffer = wayland_hwnd_dmabuf_cache_slot(surface, desc, fd, &rejected);
        if (buffer) flags |= HWND_DMABUF_RELEASE_CACHED;
        else flags = HWND_DMABUF_RELEASE_FAILED | (rejected ? HWND_DMABUF_RELEASE_IMPORT_FAILED : 0);
    }
    if (fd >= 0) close(fd);
    wayland_hwnd_dmabuf_discard_presentation_desc(surface, desc);
    wayland_hwnd_dmabuf_send_release(surface, desc->producer_unique_id, desc->release_token,
                                     flags, desc->image_id, desc->ring_generation);
}

static BOOL wayland_hwnd_dmabuf_desc_is_valid(const hwnd_dmabuf_frame_desc_t *desc)
{
    return desc->version == HWND_DMABUF_DESC_VERSION_V1 && desc->width && desc->height &&
           desc->stride && desc->fourcc && desc->release_token &&
           (desc->sync_fd_kind == HWND_DMABUF_SYNC_NONE ||
            desc->sync_fd_kind == HWND_DMABUF_SYNC_FILE);
}

static BOOL wayland_hwnd_dmabuf_desc_format_supported(const hwnd_dmabuf_frame_desc_t *desc)
{
    if (wayland_hwnd_dmabuf_desc_is_shm(desc))
        return process_wayland.wl_shm && wayland_hwnd_shm_format_from_fourcc(desc->fourcc, NULL);
    return process_wayland.zwp_linux_dmabuf_v1 &&
           wayland_dmabuf_format_supported(desc->fourcc, desc->modifier);
}

/* Drain the channel, importing every fd-bearing slot so none is lost, then show the newest
 * frame. Stable-slot producers send a slot's fd once and fd-less references after. The fd
 * is dup'd + passed via SCM_RIGHTS once per slot, not once per frame. attached_frame reports
 * whether a frame was published. */
static struct wayland_hwnd_dmabuf_buffer *wayland_hwnd_dmabuf_surface_import_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_info_t *info,
        BOOL *attached_frame)
{
    struct wayland_hwnd_dmabuf_buffer *buffer = NULL;
    hwnd_dmabuf_frame_desc_t pdesc, desc;
    BOOL have_pending = FALSE, rejected = FALSE;
    BOOL retried = FALSE;
    int pfd = -1, psync_fd = -1, fd, sync_fd, r;

    /* A frame deferred for an acquire fence still needs its first commit. */
    *attached_frame = surface->current && !surface->current_committed;
    memset(&pdesc, 0, sizeof(pdesc));

retry:
    wayland_hwnd_dmabuf_surface_claim_channel(surface);
    if (surface->channel_fd < 0) return surface->current;
    if (surface->consumer_state != WAYLAND_HWNDDMABUF_CONSUMER_ACTIVE &&
        !wayland_hwnd_dmabuf_surface_send_consumer_state(surface,
                HWND_DMABUF_RELEASE_CONSUMER_ACTIVE))
        surface->consumer_state = WAYLAND_HWNDDMABUF_CONSUMER_ACTIVE;

    while ((r = wayland_dmabuf_channel_recv(surface->channel_fd, &desc, &fd, &sync_fd)) > 0)
    {
        BOOL desc_valid = wayland_hwnd_dmabuf_desc_is_valid(&desc);
        BOOL format_supported = desc_valid &&
                ((fd < 0 && (desc.flags & HWND_DMABUF_FLAG_STABLE_SLOT)) ||
                 wayland_hwnd_dmabuf_desc_format_supported(&desc));
        BOOL overlay_frame = (desc.flags & HWND_DMABUF_FLAG_GDI_OVERLAY) != 0;
        BOOL host_frame = (desc.flags & HWND_DMABUF_FLAG_HOST_SURFACE) != 0;
        BOOL expect_host_frame = surface->gdi_overlay && surface->host_surface;

        /* The frame list already reflects the visibility change. */
        if (desc.flags == HWND_DMABUF_FLAG_REFRESH && desc.version == HWND_DMABUF_DESC_VERSION_V1 &&
            fd < 0 && sync_fd < 0 && !desc.release_token) continue;

        TRACE_(dmabuf)("receive hwnd=%p producer=%s frame=%u\n", surface->hwnd,
                       wine_dbgstr_longlong(desc.producer_unique_id), desc.frame_seq);
        /* Placement comes from frame info; only GDI carriers encode it here. */
        if (!desc_valid || !format_supported || overlay_frame != surface->gdi_overlay ||
            host_frame != expect_host_frame)
        {
            WARN("hwnd=%p import rejected info_seq=%u desc_seq=%u version=%u "
                 "size=%ux%u stride=%u offset=%u fourcc=%#x (%c%c%c%c) "
                 "modifier=0x%08x%08x token=0x%08x%08x supported=%u\n",
                 surface->hwnd, info->frame_seq, desc.frame_seq, desc.version,
                 desc.width, desc.height, desc.stride, desc.offset, desc.fourcc,
                 desc.fourcc & 0xff, (desc.fourcc >> 8) & 0xff,
                 (desc.fourcc >> 16) & 0xff, (desc.fourcc >> 24) & 0xff,
                 (unsigned int)(desc.modifier >> 32), (unsigned int)desc.modifier,
                 (unsigned int)(desc.release_token >> 32),
                 (unsigned int)desc.release_token, format_supported);
            if (fd >= 0) close(fd);
            if (sync_fd >= 0) close(sync_fd);
            if (desc.release_token)
            {
                wayland_hwnd_dmabuf_discard_presentation_desc(surface, &desc);
                wayland_hwnd_dmabuf_send_release(surface, desc.producer_unique_id, desc.release_token,
                                                 HWND_DMABUF_RELEASE_FAILED | (desc_valid && !format_supported ?
                                                 HWND_DMABUF_RELEASE_IMPORT_FAILED : 0),
                                                 desc.image_id, desc.ring_generation);
            }
            continue;
        }
        /* Retire an uncommitted frame before importing any newer slots: a
         * producer/generation change can evict its buffer from the cache. */
        if (surface->current && !surface->current_committed)
        {
            wayland_hwnd_dmabuf_drop_current_frame(surface, HWND_DMABUF_RELEASE_DROPPED);
            *attached_frame = FALSE;
        }
        if (have_pending)
        {
            wayland_hwnd_dmabuf_retire_frame(surface, &pdesc, pfd);
            if (psync_fd >= 0) close(psync_fd);
        }
        pdesc = desc;
        pfd = fd;
        psync_fd = sync_fd;
        have_pending = TRUE;
    }
    if (r < 0)
    {
        wayland_surface_unmonitor_fd(surface->channel_fd);
        close(surface->channel_fd);
        surface->channel_fd = -1;
        surface->consumer_state = WAYLAND_HWNDDMABUF_CONSUMER_UNKNOWN;
        if (!have_pending && !retried)
        {
            retried = TRUE;
            goto retry;
        }
    }

    if (!have_pending) return surface->current;

    /* Show the newest drained frame. */
    if (pdesc.flags & HWND_DMABUF_FLAG_STABLE_SLOT)
        buffer = wayland_hwnd_dmabuf_cache_slot(surface, &pdesc, pfd, &rejected);
    else if ((buffer = wayland_hwnd_dmabuf_create_buffer(surface, &pdesc, pfd, FALSE, &rejected)))
    {
        if (!surface->logged_first_import)
        {
            TRACE("hwnd=%p imported %s seq=%u slot=%u size=%ux%u "
                  "fourcc=%#x modifier=0x%08x%08x alpha=%u flags=%#x\n",
                  surface->hwnd, wayland_hwnd_dmabuf_desc_is_shm(&pdesc) ? "shm" : "dmabuf",
                  pdesc.frame_seq, pdesc.image_id,
                  pdesc.width, pdesc.height, pdesc.fourcc,
                  (unsigned int)(pdesc.modifier >> 32),
                  (unsigned int)pdesc.modifier, pdesc.alpha_mode, pdesc.flags);
            surface->logged_first_import = TRUE;
        }
    }

    if (pfd >= 0) close(pfd);

    if (!buffer)
    {
        wayland_hwnd_dmabuf_discard_presentation_desc(surface, &pdesc);
        wayland_hwnd_dmabuf_send_release(surface, pdesc.producer_unique_id, pdesc.release_token,
                                         HWND_DMABUF_RELEASE_FAILED | (rejected ? HWND_DMABUF_RELEASE_IMPORT_FAILED : 0),
                                         pdesc.image_id, pdesc.ring_generation);
        if (psync_fd >= 0) close(psync_fd);
        return surface->current;
    }
    wayland_hwnd_dmabuf_set_frame(surface, buffer, &pdesc, psync_fd);
    *attached_frame = TRUE;
    return buffer;
}

static BOOL wayland_hwnd_dmabuf_frame_covers_client(struct wayland_surface *surface,
                                                    const hwnd_dmabuf_frame_info_t *info)
{
    RECT rect = wine_server_get_rect(info->client);
    int width = surface->window.client_rect.right - surface->window.client_rect.left;
    int height = surface->window.client_rect.bottom - surface->window.client_rect.top;

    return width > 0 && height > 0 &&
           rect.left <= 0 && rect.top <= 0 &&
           rect.right >= width && rect.bottom >= height;
}

static BOOL wayland_surface_direct_dmabuf_candidate(struct wayland_surface *surface,
                                                    struct wayland_win_data *data,
                                                    const hwnd_dmabuf_frame_info_t *frames,
                                                    unsigned int count)
{
    if (count != 1) return FALSE;
    if (!wayland_surface_is_toplevel(surface)) return FALSE;
    if (frames[0].opened & (HWND_DMABUF_FRAME_GDI_OVERLAY |
                            HWND_DMABUF_FRAME_HOST_SURFACE |
                            HWND_DMABUF_FRAME_CLOAKED)) return FALSE;
    if (!data || data->client_surface) return FALSE;
    if (data->window_contents) return FALSE;
    if (data->content_over_producer) return FALSE;
    if (surface->shaped ||
        (surface->occlusion_clipped &&
         surface->clip_producer != (HWND)(UINT_PTR)frames[0].hwnd))
    {
        TRACE("hwnd=%p direct parent dmabuf rejected for visual constraints\n", surface->hwnd);
        return FALSE;
    }
    if (!wayland_surface_client_fills_window(surface)) return FALSE;
    if (!wayland_hwnd_dmabuf_frame_covers_client(surface, &frames[0])) return FALSE;
    return TRUE;
}

static BOOL wayland_surface_replace_direct_dmabuf_with_shm(struct wayland_surface *surface,
                                                           struct wayland_win_data *data)
{
    struct wayland_hwnd_dmabuf_surface *direct = surface->direct_dmabuf_surface;

    if (wayland_surface_has_external_commit_owner(surface) ||
        !direct || !data || !data->window_contents || !wayland_surface_reconfigure(surface))
        return FALSE;

    wayland_hwnd_dmabuf_surface_reset_color(direct);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&surface->direct_dmabuf_syncobj_surface);
    wl_surface_set_opaque_region(surface->wl_surface, NULL);
    wayland_surface_commit_shm(surface, data->window_contents,
                               data->window_contents->damage_region);
    wayland_hwnd_dmabuf_surface_destroy(direct);
    return TRUE;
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

static BOOL wayland_surface_replace_direct_dmabuf_with_transparent_shm(struct wayland_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *direct = surface->direct_dmabuf_surface;

    if (!direct) return FALSE;

    /* Keep a pure-dmabuf toplevel mapped when it leaves direct mode before any
     * real GDI buffer exists; do not leave the stale producer frame as base. */
    wayland_hwnd_dmabuf_surface_reset_color(direct);
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&surface->direct_dmabuf_syncobj_surface);
    if (!wayland_surface_attach_transparent_carrier(surface)) return FALSE;

    wayland_hwnd_dmabuf_surface_destroy(direct);
    return TRUE;
}

static void wayland_surface_clear_direct_dmabuf(struct wayland_surface *surface,
                                                struct wayland_win_data *data)
{
    if (surface->direct_dmabuf_surface)
    {
        struct wayland_hwnd_dmabuf_surface *direct = surface->direct_dmabuf_surface;

        if (!surface->wl_surface)
        {
            wayland_hwnd_dmabuf_surface_destroy(direct);
            return;
        }
        if (wayland_surface_replace_direct_dmabuf_with_shm(surface, data))
            return;
        if (data && direct->current_committed &&
            wayland_surface_replace_direct_dmabuf_with_transparent_shm(surface))
            return;

        wl_surface_set_opaque_region(surface->wl_surface, NULL);
        wayland_hwnd_dmabuf_surface_destroy(direct);
    }
}

void wayland_surface_prepare_direct_dmabuf_shm_commit(struct wayland_surface *surface)
{
    if (surface->direct_dmabuf_surface)
    {
        wayland_hwnd_dmabuf_surface_reset_color(surface->direct_dmabuf_surface);
        wayland_hwnd_dmabuf_destroy_syncobj_surface(
                &surface->direct_dmabuf_syncobj_surface);
        wl_surface_set_opaque_region(surface->wl_surface, NULL);
    }
}

void wayland_surface_finish_direct_dmabuf_shm_commit(struct wayland_surface *surface)
{
    if (surface->direct_dmabuf_surface)
        wayland_hwnd_dmabuf_surface_destroy(surface->direct_dmabuf_surface);
}

static BOOL wayland_surface_update_direct_dmabuf(struct wayland_surface *surface,
                                                 struct wayland_win_data *data,
                                                 const hwnd_dmabuf_frame_info_t *frames,
                                                 unsigned int count,
                                                 unsigned long long now)
{
    struct wayland_hwnd_dmabuf_surface *direct;
    struct wayland_hwnd_dmabuf_buffer *buffer, *buffer_next;
    struct wayland_hwnd_dmabuf_frame_sync frame_sync = {0};
    struct wayland_hwnd_dmabuf_commit_sync commit_sync = {.legacy_fd = -1};
    BOOL attached_frame = FALSE;
    BOOL have_commit_sync = FALSE;
    int width, height;

    if (wayland_surface_has_external_commit_owner(surface)) return FALSE;

    /* Keep an established child presenter instead of replacing its consumer
     * just because direct presentation became possible. In particular, an
     * opened replacement producer may not have submitted a frame yet. */
    if (!surface->direct_dmabuf_surface && !wl_list_empty(&surface->hwnd_dmabuf_surfaces))
        return FALSE;

    if (!process_wayland.zwp_linux_dmabuf_v1)
    {
        wayland_surface_clear_direct_dmabuf(surface, data);
        return FALSE;
    }

    if (!wayland_surface_direct_dmabuf_candidate(surface, data, frames, count))
    {
        wayland_surface_clear_direct_dmabuf(surface, data);
        return FALSE;
    }

    if (!frames[0].opened)
    {
        if ((direct = surface->direct_dmabuf_surface) && direct->current)
        {
            if (!direct->current_committed) return TRUE;
            direct->seen = TRUE;
            direct->last_seen_ms = now;
            goto commit_current;
        }
        wayland_surface_clear_direct_dmabuf(surface, data);
        return FALSE;
    }

    if (!(direct = surface->direct_dmabuf_surface) &&
        !(direct = wayland_hwnd_dmabuf_surface_create_direct(surface, (HWND)(UINT_PTR)frames[0].hwnd)))
        return FALSE;

    direct->seen = TRUE;
    direct->last_seen_ms = now;

    wl_list_for_each_safe(buffer, buffer_next, &direct->buffers, link)
        if (buffer->released)
            wayland_hwnd_dmabuf_buffer_reap(buffer);

    wayland_hwnd_dmabuf_surface_import_buffer(direct, &frames[0], &attached_frame);
    assert(!attached_frame || !direct->current_committed);
    if (!direct->current) return TRUE;

commit_current:
    if (direct->current->alpha_mode != HWND_DMABUF_ALPHA_MODE_IGNORE)
    {
        wayland_hwnd_dmabuf_drop_current_frame(direct, HWND_DMABUF_RELEASE_DROPPED);
        wayland_surface_clear_direct_dmabuf(surface, data);
        return FALSE;
    }

    if (!wayland_surface_reconfigure(surface))
    {
        if (!direct->current_committed)
        {
            wayland_surface_clear_direct_dmabuf(surface, data);
            return FALSE;
        }
        return TRUE;
    }

    wayland_surface_coords_from_window(surface,
                                       surface->window.rect.right - surface->window.rect.left,
                                       surface->window.rect.bottom - surface->window.rect.top,
                                       &width, &height);
    width = max(1, width);
    height = max(1, height);

    if (!attached_frame && direct->current_committed &&
        direct->committed_width == width && direct->committed_height == height &&
        !wayland_hwnd_dmabuf_color_surface_needs_commit(direct->color_surface))
        return TRUE;

    if (!direct->current_committed)
    {
        if (!wayland_hwnd_dmabuf_prepare_frame_sync(direct, &frame_sync))
        {
            if (direct->current->acquire_monitored) return TRUE;
            wayland_hwnd_dmabuf_drop_current_frame(direct, HWND_DMABUF_RELEASE_FAILED);
            wayland_surface_clear_direct_dmabuf(surface, data);
            return FALSE;
        }
        if (!wayland_hwnd_dmabuf_prepare_commit_sync(
                    &frame_sync, surface->wl_surface,
                    wayland_hwnd_dmabuf_syncobj_slot(direct),
                    &direct->explicit_sync, &commit_sync) ||
            !wayland_hwnd_dmabuf_stage_commit_sync(&commit_sync))
        {
            wayland_hwnd_dmabuf_cancel_commit_sync(&commit_sync);
            if (frame_sync.backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
                wayland_hwnd_dmabuf_surface_disable_syncobj(direct, TRUE);
            wayland_hwnd_dmabuf_drop_current_frame(direct, HWND_DMABUF_RELEASE_FAILED);
            wayland_surface_clear_direct_dmabuf(surface, data);
            return FALSE;
        }
        have_commit_sync = TRUE;
        wayland_hwnd_dmabuf_attach_current(direct);
    }
    wayland_surface_clear_carrier(surface);
    wayland_hwnd_dmabuf_surface_set_opaque(direct, width, height);
    wayland_hwnd_dmabuf_color_surface_sync(
        &direct->color_surface, surface->wl_surface, &direct->current->desc);
    wayland_hwnd_dmabuf_color_surface_take_pending_commit(direct->color_surface);
    if (have_commit_sync) wayland_hwnd_dmabuf_commit_sync(&commit_sync);
    if (have_commit_sync)
    {
        struct wl_surface *wl_surface = surface->wl_surface;
        wayland_hwnd_dmabuf_prepare_presentation(direct, &wl_surface, 1);
    }
    wayland_surface_commit(surface);
    if (!direct->current_committed)
    {
        TRACE_(dmabuf)("commit-direct hwnd=%p producer=%s frame=%u\n",
                       direct->hwnd, wine_dbgstr_longlong(direct->current->desc.producer_unique_id),
                       direct->current->desc.frame_seq);
        wayland_hwnd_dmabuf_consume_acquire_fence(direct->current);
        if (frame_sync.backend != WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
            wayland_hwnd_dmabuf_buffer_add_commit_ref(direct->current);
        direct->current_committed = TRUE;
    }
    direct->committed_width = width;
    direct->committed_height = height;
    surface->content_width = surface->window.rect.right - surface->window.rect.left;
    surface->content_height = surface->window.rect.bottom - surface->window.rect.top;
    return TRUE;
}

BOOL wayland_surface_has_hwnd_dmabuf_content(struct wayland_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface;

    if (surface->direct_dmabuf_surface && surface->direct_dmabuf_surface->current_committed)
        return TRUE;
    wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
        if ((!dmabuf_surface->gdi_overlay || dmabuf_surface->host_surface) &&
            dmabuf_surface->current_committed)
            return TRUE;
    return FALSE;
}

BOOL wayland_surface_has_direct_dmabuf_content(struct wayland_surface *surface)
{
    return surface->direct_dmabuf_surface &&
           surface->direct_dmabuf_surface->current_committed;
}

static BOOL wayland_surface_try_direct_dmabuf(HWND hwnd)
{
    hwnd_dmabuf_frame_info_t stack_frames[16], *frames = stack_frames;
    unsigned int total = 0, count = 0;
    enum hwnd_dmabuf_status status;
    struct wayland_win_data *data;
    BOOL had_direct = FALSE, may_try = FALSE, ret = FALSE;

    if (!process_wayland.zwp_linux_dmabuf_v1) return FALSE;

    if ((data = wayland_win_data_get(hwnd)))
    {
        struct wayland_surface *surface = data->wayland_surface;

        if (surface && surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL &&
            (surface->window.minimized || wayland_surface_repaint_suspended(surface)))
        {
            wayland_win_data_release(data);
            return FALSE;
        }

        had_direct = surface && surface->direct_dmabuf_surface;
        may_try = surface && (had_direct ||
                              (wayland_surface_is_toplevel(surface) &&
                               !data->window_contents &&
                               !data->client_surface &&
                               wayland_surface_client_fills_window(surface)));
        wayland_win_data_release(data);
    }
    if (!may_try) return FALSE;

    if (had_direct)
    {
        if ((data = wayland_win_data_get(hwnd)))
        {
            if (data->wayland_surface)
            {
                wayland_surface_update_hwnd_dmabufs(data->wayland_surface);
                ret = wayland_surface_has_hwnd_dmabuf_content(data->wayland_surface);
            }
            wayland_win_data_release(data);
        }
        if (ret) wl_display_flush(process_wayland.wl_display);
        return ret;
    }

    status = wine_hwnd_dmabuf_list(hwnd, frames, ARRAY_SIZE(stack_frames), &total, &count);
    if (status != HWND_DMABUF_OK) return FALSE;
    if (total > count)
    {
        if (!(frames = calloc(total, sizeof(*frames)))) return FALSE;
        status = wine_hwnd_dmabuf_list(hwnd, frames, total, &total, &count);
        if (status != HWND_DMABUF_OK) count = 0;
    }

    if ((data = wayland_win_data_get(hwnd)))
    {
        if (data->wayland_surface)
            ret = wayland_surface_update_direct_dmabuf(data->wayland_surface, data, frames, count,
                                                       wayland_time_ms());
        wayland_win_data_release(data);
    }
    if (frames != stack_frames) free(frames);
    if (ret) wl_display_flush(process_wayland.wl_display);
    return ret;
}

void wayland_surface_reannounce_hwnd_dmabuf_consumers(struct wayland_surface *surface)
{
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface;

    wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
        dmabuf_surface->consumer_state = WAYLAND_HWNDDMABUF_CONSUMER_UNKNOWN;
    if (surface->direct_dmabuf_surface)
        surface->direct_dmabuf_surface->consumer_state = WAYLAND_HWNDDMABUF_CONSUMER_UNKNOWN;
}

static void wayland_surface_set_hwnd_dmabuf_consumer_state(
        struct wayland_surface *surface, enum wayland_hwnd_dmabuf_consumer_state state,
        unsigned int flags)
{
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface;

    wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
        if (dmabuf_surface->consumer_state != state &&
            !wayland_hwnd_dmabuf_surface_send_consumer_state(dmabuf_surface, flags))
            dmabuf_surface->consumer_state = state;

    if ((dmabuf_surface = surface->direct_dmabuf_surface) &&
        dmabuf_surface->consumer_state != state &&
        !wayland_hwnd_dmabuf_surface_send_consumer_state(dmabuf_surface, flags))
        dmabuf_surface->consumer_state = state;
}

/* Stop producer updates while new frames cannot be displayed. */
static void wayland_surface_suspend_hwnd_dmabuf_consumers(struct wayland_surface *surface)
{
    wayland_surface_set_hwnd_dmabuf_consumer_state(
            surface, WAYLAND_HWNDDMABUF_CONSUMER_SUSPENDED,
            HWND_DMABUF_RELEASE_CONSUMER_SUSPENDED);
}

static void wayland_surface_activate_hwnd_dmabuf_consumers(struct wayland_surface *surface)
{
    wayland_surface_set_hwnd_dmabuf_consumer_state(
            surface, WAYLAND_HWNDDMABUF_CONSUMER_ACTIVE,
            HWND_DMABUF_RELEASE_CONSUMER_ACTIVE);
}

static void wayland_surface_commit_dmabuf_children(struct wayland_surface *surface,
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

void wayland_surface_update_hwnd_dmabufs(struct wayland_surface *surface)
{
    hwnd_dmabuf_frame_info_t stack_frames[16], *frames = stack_frames;
    unsigned int total = 0, count = 0, i;
    struct wayland_hwnd_dmabuf_buffer *buffer, *buffer_next;
    struct wayland_hwnd_dmabuf_surface *dmabuf_surface, *next;
    enum hwnd_dmabuf_status status;
    enum wayland_dmabuf_update_mode update_mode;
    struct wayland_win_data *data;
    struct wl_surface *sibling, *bottom = NULL;
    unsigned long long now = wayland_time_ms();
    BOOL reconfigured, any_new = FALSE;

    /* Producer children are composited by every live presentation surface. */
    if (!wayland_surface_is_toplevel(surface) && !wayland_surface_is_popup(surface) &&
        !wayland_surface_is_layer(surface) &&
        !(surface->role == WAYLAND_SURFACE_ROLE_SUBSURFACE && surface->wl_subsurface))
    {
        wayland_surface_suspend_hwnd_dmabuf_consumers(surface);
        return;
    }
    if (surface->role == WAYLAND_SURFACE_ROLE_TOPLEVEL)
    {
        if (surface->window.minimized || wayland_surface_repaint_suspended(surface))
        {
            wayland_surface_suspend_hwnd_dmabuf_consumers(surface);
            return;
        }
        wayland_surface_activate_hwnd_dmabuf_consumers(surface);
    }

    /* Import is driven by readable producer channels at the producer's
     * self-paced rate, regardless of whether our toplevel is presented. We do not pace
     * to a frame callback on our surface: the compositor stops firing it when the surface
     * is not in front, stalling delivery while another window (e.g. a game) is active. */

    wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
    {
        dmabuf_surface->seen = FALSE;
        if (dmabuf_surface->host_surface)
            dmabuf_surface->stack_bottom = dmabuf_surface->wl_surface;
    }

    status = wine_hwnd_dmabuf_list(surface->hwnd, frames, ARRAY_SIZE(stack_frames), &total, &count);
    if (status != HWND_DMABUF_OK)
    {
        TRACE("hwnd=%p wine_hwnd_dmabuf_list status=%u\n", surface->hwnd, status);
        return;
    }
    if (total > count)
    {
        if (!(frames = calloc(total, sizeof(*frames)))) return;
        status = wine_hwnd_dmabuf_list(surface->hwnd, frames, total, &total, &count);
        if (status != HWND_DMABUF_OK) count = 0;
    }

    if (wayland_surface_has_external_commit_owner(surface))
    {
        for (i = 0; i < count; i++)
        {
            if ((frames[i].opened & HWND_DMABUF_FRAME_HOST_SURFACE) ||
                (frames[i].opened & HWND_DMABUF_FRAME_OPENED))
            {
                wayland_surface_invalidate_direct_toplevel(surface,
                                                           "cross-process content appeared");
                if (frames != stack_frames) free(frames);
                return;
            }
        }
    }

    /* Top-level geometry and child-buffer delivery have separate lifetimes.
     * A resize callback can wait for a child present before the window thread
     * handles our configure. In that interval, commit the child buffers under
     * the existing parent geometry without acknowledging the pending serial
     * or replacing the parent's buffer/viewport. */
    reconfigured = wayland_surface_has_external_commit_owner(surface) || wayland_surface_reconfigure(surface);
    update_mode = wayland_dmabuf_get_update_mode(reconfigured,
            wayland_surface_is_toplevel(surface) && surface->xdg_surface &&
                surface->current.serial && !IsRectEmpty(&surface->geometry),
            !!surface->direct_dmabuf_surface);
    if (update_mode == WAYLAND_DMABUF_UPDATE_BLOCKED)
    {
        if (frames != stack_frames) free(frames);
        return;
    }

    data = wayland_win_data_get_nolock(surface->hwnd);
    if (update_mode == WAYLAND_DMABUF_UPDATE_ALL &&
        wayland_surface_update_direct_dmabuf(surface, data, frames, count, now))
    {
        if (frames != stack_frames) free(frames);
        return;
    }

    /* Self-presenting children are stacked below the GDI surface; server order
     * is top-to-bottom, matching place_below chaining. */
    sibling = surface->wl_surface;

    for (i = 0; i < count; i++)
    {
        HWND hwnd = (HWND)(UINT_PTR)frames[i].hwnd;
        HWND host_hwnd = (HWND)(UINT_PTR)frames[i].host_hwnd;
        struct wayland_hwnd_dmabuf_commit_sync commit_sync = {.legacy_fd = -1};
        struct wayland_hwnd_dmabuf_frame_sync frame_sync = {0};
        struct wayland_hwnd_dmabuf_surface *container = NULL;
        struct wl_surface *wl_parent, *frame_sibling;
        BOOL gdi_overlay = (frames[i].opened & HWND_DMABUF_FRAME_GDI_OVERLAY) != 0;
        BOOL host_surface = (frames[i].opened & HWND_DMABUF_FRAME_HOST_SURFACE) != 0;
        BOOL channel_opened = frames[i].opened & (HWND_DMABUF_FRAME_OPENED |
                                                  HWND_DMABUF_FRAME_GDI_OVERLAY |
                                                  HWND_DMABUF_FRAME_HOST_SURFACE);
        BOOL attached_frame;
        BOOL have_commit_sync = FALSE;
        enum wayland_hwnd_dmabuf_configure_result configure_result;

        if (host_hwnd && host_hwnd != surface->hwnd)
        {
            if (!(container = wayland_hwnd_dmabuf_host_surface_get(surface, host_hwnd)))
                continue;
            if (!wayland_hwnd_dmabuf_container_is_valid(surface, container, hwnd))
            {
                WARN("rejecting cyclic HWND dma-buf container %p for hwnd %p\n",
                     container->hwnd, hwnd);
                continue;
            }
            wl_parent = container->wl_surface;
            frame_sibling = host_surface ? container->wl_surface : container->stack_bottom;
            if (!frame_sibling) continue;
        }
        else
        {
            wl_parent = surface->wl_surface;
            frame_sibling = host_surface ? surface->wl_surface : sibling;
        }

        if (!channel_opened)
        {
            if ((dmabuf_surface = wayland_hwnd_dmabuf_surface_get(surface, hwnd, FALSE,
                                                                  host_surface, container)))
            {
                dmabuf_surface->seen = TRUE;
                dmabuf_surface->last_seen_ms = now;
                if (wayland_hwnd_dmabuf_surface_set_suppressed(
                        dmabuf_surface,
                        (frames[i].opened & HWND_DMABUF_FRAME_CLOAKED) ||
                        wayland_hwnd_dmabuf_container_composites_children(container)))
                    any_new = TRUE;
                if (dmabuf_surface->suppressed) continue;
                if (dmabuf_surface->current && dmabuf_surface->current_committed &&
                    (configure_result = wayland_hwnd_dmabuf_surface_configure(
                            surface, dmabuf_surface, container, &frames[i], frame_sibling,
                            FALSE, NULL)) !=
                    WAYLAND_HWNDDMABUF_CONFIGURE_FAILED)
                {
                    wayland_hwnd_dmabuf_surface_commit_configuration(dmabuf_surface, configure_result);
                    if (configure_result != WAYLAND_HWNDDMABUF_CONFIGURE_NOOP) any_new = TRUE;
                    if (container && !host_surface)
                        container->stack_bottom = dmabuf_surface->stack_bottom;
                    else if (!host_surface)
                        bottom = sibling = dmabuf_surface->stack_bottom;
                }
            }
            continue;
        }

        if (!(dmabuf_surface = wayland_hwnd_dmabuf_surface_get(surface, hwnd, gdi_overlay,
                                                               host_surface, container)) &&
            !(dmabuf_surface = wayland_hwnd_dmabuf_surface_create(surface, hwnd, gdi_overlay,
                                                                  host_surface, container,
                                                                  wl_parent)))
            continue;

        dmabuf_surface->seen = TRUE;
        dmabuf_surface->last_seen_ms = now;
        /* Reap uncached buffers the compositor has released. Cached stable-slot
         * buffers set no released flag and stay cached for reuse. */
        wl_list_for_each_safe(buffer, buffer_next, &dmabuf_surface->buffers, link)
            if (buffer->released)
                wayland_hwnd_dmabuf_buffer_reap(buffer);

        wayland_hwnd_dmabuf_surface_import_buffer(dmabuf_surface, &frames[i],
                                                  &attached_frame);
        assert(!attached_frame || !dmabuf_surface->current_committed);
        if (attached_frame) any_new = TRUE;
        /* GDI can apply opacity in software. On hosts without an alpha
         * modifier, hide the GPU surface too when the window fades out. */
        if (wayland_hwnd_dmabuf_surface_set_suppressed(
                dmabuf_surface,
                (frames[i].opened & HWND_DMABUF_FRAME_CLOAKED) ||
                (host_surface && !gdi_overlay && !frames[i].alpha && !process_wayland.wp_alpha_modifier_v1) ||
                wayland_hwnd_dmabuf_container_composites_children(container)))
            any_new = TRUE;
        if (dmabuf_surface->suppressed) continue;
        if (!dmabuf_surface->current) continue;
        if (attached_frame && !wayland_hwnd_dmabuf_prepare_frame_sync(dmabuf_surface, &frame_sync))
        {
            if (!dmabuf_surface->current->acquire_monitored)
                wayland_hwnd_dmabuf_drop_current_frame(dmabuf_surface, HWND_DMABUF_RELEASE_FAILED);
            continue;
        }
        if (attached_frame) wayland_hwnd_dmabuf_attach_current(dmabuf_surface);
        if ((configure_result = wayland_hwnd_dmabuf_surface_configure(
                surface, dmabuf_surface, container, &frames[i], frame_sibling,
                attached_frame, attached_frame ? &frame_sync : NULL)) ==
            WAYLAND_HWNDDMABUF_CONFIGURE_FAILED)
        {
            TRACE("hwnd=%p child=%p configure failed frame_seq=%u\n",
                  surface->hwnd, hwnd, frames[i].frame_seq);
            wayland_hwnd_dmabuf_drop_current_frame(dmabuf_surface, HWND_DMABUF_RELEASE_DROPPED);
            if (dmabuf_surface->wl_surface)
            {
                wl_surface_attach(dmabuf_surface->wl_surface, NULL, 0, 0);
                wl_surface_commit(dmabuf_surface->wl_surface);
            }
            continue;
        }

        if (configure_result != WAYLAND_HWNDDMABUF_CONFIGURE_NOOP)
        {
            if (attached_frame && !dmabuf_surface->sliced)
            {
                if (!wayland_hwnd_dmabuf_prepare_commit_sync(
                            &frame_sync, dmabuf_surface->wl_surface,
                            &dmabuf_surface->syncobj_surface,
                            &dmabuf_surface->explicit_sync, &commit_sync) ||
                    !wayland_hwnd_dmabuf_stage_commit_sync(&commit_sync))
                {
                    wayland_hwnd_dmabuf_cancel_commit_sync(&commit_sync);
                    if (frame_sync.backend == WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
                        wayland_hwnd_dmabuf_surface_disable_syncobj(dmabuf_surface, TRUE);
                    wayland_hwnd_dmabuf_drop_current_frame(
                            dmabuf_surface, HWND_DMABUF_RELEASE_FAILED);
                    wl_surface_attach(dmabuf_surface->wl_surface, NULL, 0, 0);
                    wl_surface_commit(dmabuf_surface->wl_surface);
                    continue;
                }
                have_commit_sync = TRUE;
            }
            if (!dmabuf_surface->sliced)
                wayland_hwnd_dmabuf_color_surface_sync(
                    &dmabuf_surface->color_surface, dmabuf_surface->wl_surface,
                    &dmabuf_surface->current->desc);
            if (have_commit_sync) wayland_hwnd_dmabuf_commit_sync(&commit_sync);
            if (attached_frame && !dmabuf_surface->sliced)
            {
                struct wl_surface *wl_surface = dmabuf_surface->wl_surface;
                wayland_hwnd_dmabuf_prepare_presentation(
                    dmabuf_surface, &wl_surface, 1);
            }
            any_new = TRUE;
        }
        wayland_hwnd_dmabuf_surface_commit_configuration(dmabuf_surface, configure_result);
        if (attached_frame)
        {
            if (!dmabuf_surface->sliced)
            {
                TRACE_(dmabuf)("commit-child hwnd=%p producer=%s frame=%u\n",
                               dmabuf_surface->hwnd,
                               wine_dbgstr_longlong(dmabuf_surface->current->desc.producer_unique_id),
                               dmabuf_surface->current->desc.frame_seq);
                wayland_hwnd_dmabuf_consume_acquire_fence(dmabuf_surface->current);
                if (frame_sync.backend != WAYLAND_HWNDDMABUF_SYNC_SYNCOBJ)
                    wayland_hwnd_dmabuf_buffer_add_commit_ref(dmabuf_surface->current);
            }
            dmabuf_surface->current_committed = TRUE;
        }
        if (container && !host_surface)
            container->stack_bottom = dmabuf_surface->stack_bottom;
        else if (!host_surface)
            bottom = sibling = dmabuf_surface->stack_bottom;
    }

    surface->dmabuf_bottom = bottom;

    for (;;)
    {
        struct wayland_hwnd_dmabuf_surface *stale = NULL;

        wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
        {
            BOOL hosted = dmabuf_surface->host_surface || dmabuf_surface->container;

            if (dmabuf_surface->seen ||
                (!hosted && !dmabuf_surface->gdi_overlay &&
                 now - dmabuf_surface->last_seen_ms <= WAYLAND_DMABUF_SURFACE_GRACE_MS) ||
                !wl_list_empty(&dmabuf_surface->children))
                continue;
            stale = dmabuf_surface;
            break;
        }
        if (!stale) break;
        /* A change of host can replace a surface without changing the
         * producer channel. Don't suspend the new consumer on eviction. */
        wl_list_for_each(dmabuf_surface, &surface->hwnd_dmabuf_surfaces, link)
            if (dmabuf_surface->seen && dmabuf_surface->hwnd == stale->hwnd &&
                dmabuf_surface->gdi_overlay == stale->gdi_overlay &&
                dmabuf_surface->consumer_state == WAYLAND_HWNDDMABUF_CONSUMER_ACTIVE)
            {
                stale->consumer_state = WAYLAND_HWNDDMABUF_CONSUMER_SUSPENDED;
                break;
            }
        wayland_hwnd_dmabuf_surface_destroy(stale);
        any_new = TRUE;
    }

    /* Hide ordinary children immediately, but retain their import cache briefly. */
    wl_list_for_each_safe(dmabuf_surface, next, &surface->hwnd_dmabuf_surfaces, link)
    {
        if (!dmabuf_surface->seen && !dmabuf_surface->gdi_overlay &&
            !dmabuf_surface->host_surface && !dmabuf_surface->container &&
            dmabuf_surface->current)
        {
            wayland_hwnd_dmabuf_surface_clear_slices(dmabuf_surface);
            wl_surface_attach(dmabuf_surface->wl_surface, NULL, 0, 0);
            wl_surface_commit(dmabuf_surface->wl_surface);
            dmabuf_surface->current = NULL;
            dmabuf_surface->current_committed = FALSE;
            any_new = TRUE;
        }
    }

    wayland_surface_commit_dmabuf_children(surface, data, update_mode, any_new);
    if (frames != stack_frames) free(frames);
}

/* Frame delivery must make progress even when the window thread is inside an
 * application callback waiting for its renderer. Only access driver state here;
 * do not enter the window_surface flush path or send application messages. */
void wayland_surface_dispatch_dmabuf(HWND hwnd, UINT32 serial)
{
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    BOOL had_content, refresh_state = FALSE;

    if (!(data = wayland_win_data_get(hwnd))) return;
    if ((surface = data->wayland_surface) && (UINT32)surface->serial == serial)
    {
        had_content = wayland_surface_has_hwnd_dmabuf_content(surface);
        wayland_surface_update_hwnd_dmabufs(surface);
        refresh_state = had_content != wayland_surface_has_hwnd_dmabuf_content(surface);
    }
    wayland_win_data_release(data);
    if (refresh_state) NtUserPostMessage(hwnd, WM_WINE_UPDATEWINDOWSTATE, 0, 0);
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

/**********************************************************************
 *          wayland_shm_buffer_ref
 *
 * Increases the reference count of a SHM buffer.
 */
void wayland_shm_buffer_ref(struct wayland_shm_buffer *shm_buffer)
{
    InterlockedIncrement(&shm_buffer->ref);
}

/**********************************************************************
 *          wayland_shm_buffer_unref
 *
 * Decreases the reference count of a SHM buffer (and may destroy it).
 */
void wayland_shm_buffer_unref(struct wayland_shm_buffer *shm_buffer)
{
    if (InterlockedDecrement(&shm_buffer->ref) > 0) return;

    TRACE("destroying %p map=%p\n", shm_buffer, shm_buffer->map_data);

    if (shm_buffer->wl_buffer)
        wl_buffer_destroy(shm_buffer->wl_buffer);
    if (shm_buffer->map_data)
        NtUnmapViewOfSection(GetCurrentProcess(), shm_buffer->map_data);
    if (shm_buffer->damage_region)
        NtGdiDeleteObjectApp(shm_buffer->damage_region);
    if (shm_buffer->client_paint_region)
        NtGdiDeleteObjectApp(shm_buffer->client_paint_region);

    free(shm_buffer);
}

/**********************************************************************
 *          wayland_shm_buffer_create
 *
 * Creates a SHM buffer with the specified width, height and format.
 */
struct wayland_shm_buffer *wayland_shm_buffer_create(int width, int height,
                                                     enum wl_shm_format format)
{
    struct wayland_shm_buffer *shm_buffer = NULL;
    HANDLE handle = 0;
    int fd = -1;
    SIZE_T view_size = 0;
    LARGE_INTEGER section_size;
    NTSTATUS status;
    struct wl_shm_pool *pool;
    int stride, size;

    if (width <= 0 || height <= 0 || width > INT_MAX / WINEWAYLAND_BYTES_PER_PIXEL / height)
    {
        ERR("Invalid shm_buffer size %dx%d\n", width, height);
        goto err;
    }
    stride = width * WINEWAYLAND_BYTES_PER_PIXEL;
    size = stride * height;

    shm_buffer = calloc(1, sizeof(*shm_buffer));
    if (!shm_buffer)
    {
        ERR("Failed to allocate space for SHM buffer\n");
        goto err;
    }

    TRACE("%p %dx%d format=%d size=%d\n", shm_buffer, width, height, format, size);

    shm_buffer->ref = 1;
    shm_buffer->width = width;
    shm_buffer->height = height;
    shm_buffer->format = format;
    shm_buffer->map_size = size;

    shm_buffer->damage_region = NtGdiCreateRectRgn(0, 0, width, height);
    if (!shm_buffer->damage_region)
    {
        ERR("Failed to create buffer damage region\n");
        goto err;
    }

    section_size.QuadPart = size;
    status = NtCreateSection(&handle,
                             GENERIC_READ | SECTION_MAP_READ | SECTION_MAP_WRITE,
                             NULL, &section_size, PAGE_READWRITE, SEC_COMMIT, 0);
    if (status)
    {
        ERR("Failed to create SHM section status=0x%x\n", status);
        goto err;
    }

    status = NtMapViewOfSection(handle, GetCurrentProcess(),
                                (PVOID)&shm_buffer->map_data, 0, 0, NULL,
                                &view_size, ViewUnmap, 0, PAGE_READWRITE);
    if (status)
    {
        shm_buffer->map_data = NULL;
        ERR("Failed to create map SHM handle status=0x%x\n", status);
        goto err;
    }

    status = wine_server_handle_to_fd(handle, FILE_READ_DATA, &fd, NULL);
    if (status)
    {
        ERR("Failed to get fd from SHM handle status=0x%x\n", status);
        goto err;
    }

    pool = wl_shm_create_pool(process_wayland.wl_shm, fd, size);
    if (!pool)
    {
        ERR("Failed to create SHM pool fd=%d size=%d\n", fd, size);
        goto err;
    }
    shm_buffer->wl_buffer = wl_shm_pool_create_buffer(pool, 0, width, height,
                                                      stride, format);
    wl_shm_pool_destroy(pool);
    if (!shm_buffer->wl_buffer)
    {
        ERR("Failed to create SHM buffer %dx%d\n", width, height);
        goto err;
    }

    close(fd);
    NtClose(handle);

    TRACE("=> map=%p\n", shm_buffer->map_data);

    return shm_buffer;

err:
    if (fd >= 0) close(fd);
    if (handle) NtClose(handle);
    if (shm_buffer) wayland_shm_buffer_unref(shm_buffer);
    return NULL;
}

/***********************************************************************
 *           copy_rectangle_into_center_of_square
 *
 * Copies non-square rectangle src to the center of square dest.
 */
static void copy_rectangle_into_center_of_square(const unsigned int *src,
                                                 int src_w, int src_h,
                                                 unsigned int *dest)
{
    int dest_length;

    if (src_w > src_h)
    {
        dest += src_w * (src_w - src_h) / 2;
        dest_length = src_w;
    }
    else
    {
        dest += (src_h - src_w) / 2;
        dest_length = src_h;
    }

    for (int h = 0; h < src_h; h++, dest += dest_length, src += src_w)
        memcpy(dest, src, src_w * 4);
}

/***********************************************************************
 *           wayland_shm_buffer_from_color_bitmaps
 *
 * Create a wayland_shm_buffer for a color bitmap.
 *
 * Adapted from wineandroid.drv code.
 */
struct wayland_shm_buffer *wayland_shm_buffer_from_color_bitmaps(HDC hdc, HBITMAP color,
                                                                 HBITMAP mask,
                                                                 BOOL allow_padding)
{
    struct wayland_shm_buffer *shm_buffer = NULL;
    char buffer[FIELD_OFFSET(BITMAPINFO, bmiColors[256])];
    BITMAPINFO *info = (BITMAPINFO *)buffer;
    BITMAP bm;
    unsigned int *ptr, *bits = NULL;
    unsigned char *mask_bits = NULL;
    int i, j, square_length;
    BOOL has_alpha = FALSE, use_padding = FALSE;

    if (!NtGdiExtGetObjectW(color, sizeof(bm), &bm)) goto failed;

    info->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info->bmiHeader.biWidth = bm.bmWidth;
    info->bmiHeader.biHeight = -bm.bmHeight;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biBitCount = 32;
    info->bmiHeader.biCompression = BI_RGB;
    info->bmiHeader.biSizeImage = bm.bmWidth * bm.bmHeight * 4;
    info->bmiHeader.biXPelsPerMeter = 0;
    info->bmiHeader.biYPelsPerMeter = 0;
    info->bmiHeader.biClrUsed = 0;
    info->bmiHeader.biClrImportant = 0;

    use_padding = allow_padding && bm.bmWidth != bm.bmHeight;

    if (use_padding)
    {
        square_length = max(bm.bmWidth, bm.bmHeight);
        shm_buffer = wayland_shm_buffer_create(square_length, square_length,
                                               WL_SHM_FORMAT_ARGB8888);
        if (!shm_buffer) goto failed;
        if (!(bits = malloc(info->bmiHeader.biSizeImage))) goto failed;
    }
    else
    {
        shm_buffer = wayland_shm_buffer_create(bm.bmWidth, bm.bmHeight,
                                               WL_SHM_FORMAT_ARGB8888);
        if (!shm_buffer) goto failed;
        bits = shm_buffer->map_data;
    }

    if (!NtGdiGetDIBitsInternal(hdc, color, 0, bm.bmHeight, bits, info,
                                DIB_RGB_COLORS, 0, 0))
        goto failed;

    for (i = 0; i < bm.bmWidth * bm.bmHeight; i++)
        if ((has_alpha = (bits[i] & 0xff000000) != 0)) break;

    if (!has_alpha)
    {
        unsigned int width_bytes = (bm.bmWidth + 31) / 32 * 4;
        /* generate alpha channel from the mask */
        info->bmiHeader.biBitCount = 1;
        info->bmiHeader.biSizeImage = width_bytes * bm.bmHeight;
        if (!(mask_bits = malloc(info->bmiHeader.biSizeImage))) goto failed;
        if (!NtGdiGetDIBitsInternal(hdc, mask, 0, bm.bmHeight, mask_bits,
                                    info, DIB_RGB_COLORS, 0, 0))
            goto failed;
        ptr = bits;
        for (i = 0; i < bm.bmHeight; i++)
        {
            for (j = 0; j < bm.bmWidth; j++, ptr++)
            {
                if (!((mask_bits[i * width_bytes + j / 8] << (j % 8)) & 0x80))
                    *ptr |= 0xff000000;
            }
        }
        free(mask_bits);
    }

    if (use_padding)
    {
        copy_rectangle_into_center_of_square(bits, bm.bmWidth,
                                             bm.bmHeight, shm_buffer->map_data);
        free(bits);
        bits = shm_buffer->map_data;
    }

    /* Wayland requires pre-multiplied alpha values */
    for (ptr = bits, i = 0; i < shm_buffer->width * shm_buffer->height; ptr++, i++)
    {
        unsigned char alpha = *ptr >> 24;
        if (alpha == 0)
        {
            *ptr = 0;
        }
        else if (alpha != 255)
        {
            *ptr = (alpha << 24) |
                   (((BYTE)(*ptr >> 16) * alpha / 255) << 16) |
                   (((BYTE)(*ptr >> 8) * alpha / 255) << 8) |
                   (((BYTE)*ptr * alpha / 255));
        }
    }

    return shm_buffer;

failed:
    if (shm_buffer) wayland_shm_buffer_unref(shm_buffer);
    if (use_padding) free(bits);
    free(mask_bits);
    return NULL;
}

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

BOOL wayland_hwnd_dmabuf_surface_coords_to_screen(struct wl_surface *wl_surface,
                                                   double surface_x, double surface_y,
                                                   POINT *screen, RECT *input_rect, BOOL floor_coords)
{
    struct wayland_hwnd_dmabuf_surface *surface;
    RECT visible_rect = {0}, window_rect;
    double x, y;
    int dest_width = 0, dest_height = 0;
    UINT dpi = 0;
    HWND hwnd = NULL;

    if (!wl_surface || !screen || !input_rect) return FALSE;

    pthread_mutex_lock(&hwnd_dmabuf_input_mutex);
    wl_list_for_each(surface, &hwnd_dmabuf_input_surfaces, input_link)
    {
        if (surface->wl_surface != wl_surface) continue;
        hwnd = surface->hwnd;
        visible_rect = surface->host_visible_rect;
        dest_width = surface->host_dest_width;
        dest_height = surface->host_dest_height;
        dpi = surface->input_dpi;
        break;
    }
    pthread_mutex_unlock(&hwnd_dmabuf_input_mutex);

    if (!hwnd || dest_width <= 0 || dest_height <= 0 || IsRectEmpty(&visible_rect))
        return FALSE;
    if (!dpi) dpi = NtUserGetDpiForWindow(hwnd);
    if (!NtUserGetWindowRect(hwnd, &window_rect, dpi)) return FALSE;

    *input_rect = visible_rect;
    OffsetRect(input_rect, window_rect.left, window_rect.top);
    x = surface_x * (visible_rect.right - visible_rect.left) / dest_width;
    y = surface_y * (visible_rect.bottom - visible_rect.top) / dest_height;
    screen->x = input_rect->left + (floor_coords ? floor(x) : round(x));
    screen->y = input_rect->top + (floor_coords ? floor(y) : round(y));
    if (screen->x >= input_rect->right) screen->x = input_rect->right - 1;
    else if (screen->x < input_rect->left) screen->x = input_rect->left;
    if (screen->y >= input_rect->bottom) screen->y = input_rect->bottom - 1;
    else if (screen->y < input_rect->top) screen->y = input_rect->top;
    return TRUE;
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

static UINT64 wayland_timespec_to_ns(const struct timespec *time)
{
    return (UINT64)time->tv_sec * 1000000000 + time->tv_nsec;
}

static BOOL wayland_presentation_time_to_monotonic(UINT64 source_ns, UINT64 *monotonic_ns)
{
    struct timespec source_now, monotonic_now;
    INT64 offset;
    clockid_t clock_id;

    if (!ReadAcquire(&process_wayland.presentation_clock_valid)) return FALSE;
    clock_id = process_wayland.presentation_clock_id;
    if (clock_id == CLOCK_MONOTONIC)
    {
        *monotonic_ns = source_ns;
        return TRUE;
    }
    if (clock_gettime(clock_id, &source_now) ||
        clock_gettime(CLOCK_MONOTONIC, &monotonic_now))
        return FALSE;

    offset = (INT64)wayland_timespec_to_ns(&monotonic_now) -
             (INT64)wayland_timespec_to_ns(&source_now);
    if (offset < 0 && source_ns < (UINT64)-offset) return FALSE;
    *monotonic_ns = source_ns + offset;
    return TRUE;
}

static BOOL wayland_presentation_feedback_claim(
        struct client_surface *client, struct wp_presentation_feedback *feedback)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);

    return InterlockedCompareExchangePointer(
            (void **)&surface->presentation_feedback, NULL, feedback) == feedback;
}

static void presentation_feedback_handle_sync_output(
        void *data, struct wp_presentation_feedback *feedback, struct wl_output *wl_output)
{
}

static void presentation_feedback_handle_presented(
        void *data, struct wp_presentation_feedback *feedback,
        uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec,
        uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo, uint32_t flags)
{
    struct client_surface *client = data;
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    UINT64 source_ns, presented_ns, refresh_count;
    UINT presentation_flags = 0;

    if (!wayland_presentation_feedback_claim(client, feedback)) return;
    source_ns = (((UINT64)tv_sec_hi << 32) | tv_sec_lo) * 1000000000 + tv_nsec;
    refresh_count = ((UINT64)seq_hi << 32) | seq_lo;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_VSYNC;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_HW_CLOCK;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_HW_COMPLETION;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_ZERO_COPY;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_FIXED_RATE)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_FIXED_RATE;
    if (flags & WP_PRESENTATION_FEEDBACK_KIND_VARIABLE_RATE)
        presentation_flags |= CLIENT_SURFACE_PRESENTATION_VARIABLE_RATE;
    if (wayland_presentation_time_to_monotonic(source_ns, &presented_ns))
    {
        client_surface_set_presentation_timing(client, presented_ns, refresh,
                                               refresh_count, presentation_flags);
        TRACE("%s presented at %s ns, refresh %u ns, flags %#x\n",
              debugstr_client_surface(client), wine_dbgstr_longlong(presented_ns),
              refresh, flags);
    }
    wp_presentation_feedback_destroy(feedback);
    InterlockedExchange(&surface->presentation_feedback_pending, FALSE);
    client_surface_release(client);
}

static void presentation_feedback_handle_discarded(
        void *data, struct wp_presentation_feedback *feedback)
{
    struct client_surface *client = data;
    struct wayland_client_surface *surface = impl_from_client_surface(client);

    if (!wayland_presentation_feedback_claim(client, feedback)) return;
    wp_presentation_feedback_destroy(feedback);
    InterlockedExchange(&surface->presentation_feedback_pending, FALSE);
    client_surface_release(client);
}

static const struct wp_presentation_feedback_listener presentation_feedback_listener =
{
    presentation_feedback_handle_sync_output,
    presentation_feedback_handle_presented,
    presentation_feedback_handle_discarded,
};

static BOOL wayland_client_surface_prepare_presentation_feedback(
        struct client_surface *client)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wp_presentation_feedback *feedback;
    struct wl_surface *wl_surface;

    if (!process_wayland.wp_presentation) return FALSE;
    if (InterlockedCompareExchange(&surface->presentation_feedback_pending,
                                   TRUE, FALSE))
        return FALSE;

    wl_surface = ReadAcquire(&surface->direct_toplevel) ?
                 surface->direct_wl_surface : surface->wl_surface;
    if (!wl_surface)
    {
        InterlockedExchange(&surface->presentation_feedback_pending, FALSE);
        return FALSE;
    }

    client_surface_add_ref(client);
    feedback = wp_presentation_feedback(process_wayland.wp_presentation, wl_surface);
    if (!feedback ||
        wp_presentation_feedback_add_listener(feedback,
                                              &presentation_feedback_listener, client))
    {
        if (feedback) wp_presentation_feedback_destroy(feedback);
        InterlockedExchange(&surface->presentation_feedback_pending, FALSE);
        client_surface_release(client);
        return FALSE;
    }
    InterlockedExchangePointer((void **)&surface->presentation_feedback, feedback);
    return TRUE;
}

static void wayland_client_surface_finish_presentation_feedback(
        struct client_surface *client, BOOL submitted)
{
    struct wayland_client_surface *surface = impl_from_client_surface(client);
    struct wp_presentation_feedback *feedback;

    if (submitted) return;
    feedback = InterlockedExchangePointer((void **)&surface->presentation_feedback, NULL);
    if (!feedback) return;

    /* The request may already have been flushed by another thread. Libwayland
     * keeps a zombie proxy to absorb any event that crossed this destroy. */
    wp_presentation_feedback_destroy(feedback);
    InterlockedExchange(&surface->presentation_feedback_pending, FALSE);
    client_surface_release(client);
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
