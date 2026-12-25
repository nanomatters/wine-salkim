/*
 * Wayland cross-process surface consumer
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
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "wayland_surface.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);
WINE_DECLARE_DEBUG_CHANNEL(dmabuf);

static pthread_mutex_t hwnd_dmabuf_input_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct wl_list hwnd_dmabuf_input_surfaces =
{
    &hwnd_dmabuf_input_surfaces,
    &hwnd_dmabuf_input_surfaces,
};

struct wayland_hwnd_dmabuf_surface;
struct wayland_hwnd_dmabuf_color_surface;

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

static struct wl_buffer *wayland_hwnd_dmabuf_reimport_wl_buffer(
        const struct wayland_hwnd_dmabuf_buffer *buffer);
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
            if (!(commit->wl_buffer = wayland_hwnd_dmabuf_reimport_wl_buffer(buffer)))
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
        wayland_hwnd_dmabuf_prepare_presentation(surface->channel_fd, &buffer->desc, feedback_surfaces, count);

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
        wayland_hwnd_dmabuf_discard_presentation_desc(surface->channel_fd, &surface->current->desc);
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

struct wl_surface *wayland_surface_dmabuf_stack_bottom(struct wayland_surface *surface)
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
    if (wayland_hwnd_dmabuf_surface_slice_layout_matches(surface, sibling, layout, count))
    {
        struct wayland_hwnd_dmabuf_slice *slice =
                wl_container_of(surface->slices.prev, slice, link);

        surface->stack_bottom = slice->wl_surface;
        if (!attach_frame) return WAYLAND_HWNDDMABUF_CONFIGURE_NOOP;
    }
    else if (!wayland_hwnd_dmabuf_surface_apply_slice_layout(surface, layout, count, sibling))
        goto failed;

    wl_surface_attach(surface->wl_surface, NULL, 0, 0);
    wl_surface_commit(surface->wl_surface);
    if (!wayland_hwnd_dmabuf_surface_attach_slices(surface, attach_frame, frame_sync)) goto failed;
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
    BOOL slicing = wayland_window_slicing_enabled();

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

static struct wl_buffer *wayland_hwnd_dmabuf_create_wl_buffer(
        struct wayland_hwnd_dmabuf_surface *surface, const hwnd_dmabuf_frame_desc_t *desc, int fd, BOOL *rejected)
{
    if (wayland_hwnd_dmabuf_desc_is_shm(desc))
        return wayland_hwnd_dmabuf_create_shm_wl_buffer(surface, desc, fd);
    return wayland_hwnd_dmabuf_create_dmabuf_wl_buffer(surface, desc, fd, rejected);
}

static struct wl_buffer *wayland_hwnd_dmabuf_reimport_wl_buffer(
        const struct wayland_hwnd_dmabuf_buffer *buffer)
{
    struct wl_buffer *wl_buffer;
    int fd;

    if (buffer->data_fd < 0 || (fd = dup(buffer->data_fd)) < 0) return NULL;
    wl_buffer = wayland_hwnd_dmabuf_create_wl_buffer(buffer->surface, &buffer->desc, fd, NULL);
    close(fd);
    return wl_buffer;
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

    if (!(wl_buffer = wayland_hwnd_dmabuf_create_wl_buffer(surface, desc, fd, rejected)))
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

    if (!ReadAcquire(&buffer->ignore_wl_release)) return TRUE;
    if (InterlockedCompareExchange(&buffer->commit_refs, 0, 0) ||
        InterlockedCompareExchange(&buffer->syncobj_refs, 0, 0))
        return FALSE;
    wayland_syncobj_buffer_destroy_wayland(buffer->syncobj);
    wayland_syncobj_buffer_destroy(buffer->syncobj);
    buffer->syncobj = NULL;
    if (!(wl_buffer = wayland_hwnd_dmabuf_reimport_wl_buffer(buffer))) return FALSE;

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
        wayland_hwnd_dmabuf_discard_presentation_desc(surface->channel_fd, &buffer->desc);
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
    wayland_hwnd_dmabuf_discard_presentation_desc(surface->channel_fd, desc);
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
                wayland_hwnd_dmabuf_discard_presentation_desc(surface->channel_fd, &desc);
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
        wayland_hwnd_dmabuf_discard_presentation_desc(surface->channel_fd, &pdesc);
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

void wayland_surface_clear_dmabufs(struct wayland_surface *surface)
{
    wayland_surface_clear_direct_dmabuf(surface, NULL);
    wayland_surface_destroy_dmabuf_surfaces(surface);
    surface->dmabuf_bottom = NULL;
    wayland_hwnd_dmabuf_destroy_syncobj_surface(&surface->direct_dmabuf_syncobj_surface);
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
        wayland_hwnd_dmabuf_prepare_presentation(direct->channel_fd, &direct->current->desc, &wl_surface, 1);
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

BOOL wayland_surface_try_direct_dmabuf(HWND hwnd)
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
                    dmabuf_surface->channel_fd, &dmabuf_surface->current->desc, &wl_surface, 1);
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
