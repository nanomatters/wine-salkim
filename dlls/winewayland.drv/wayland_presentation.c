/*
 * Wayland presentation feedback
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
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "wayland_surface.h"
#include "dmabuf.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);
WINE_DECLARE_DEBUG_CHANNEL(dmabuf);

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

BOOL wayland_client_surface_prepare_presentation_feedback(struct client_surface *client)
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

void wayland_client_surface_finish_presentation_feedback(struct client_surface *client, BOOL submitted)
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

void wayland_hwnd_dmabuf_discard_presentation_desc(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc)
{
    if (!(desc->flags & HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK)) return;
    wayland_hwnd_dmabuf_send_presentation_result(
        channel_fd, desc->producer_unique_id, desc->release_token,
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

void wayland_hwnd_dmabuf_prepare_presentation(int channel_fd, const hwnd_dmabuf_frame_desc_t *desc,
                                              struct wl_surface *const *wl_surfaces, unsigned int count)
{
    struct wayland_hwnd_dmabuf_presentation *presentation;
    size_t size;
    unsigned int i;
    int feedback_fd;

    if (!(desc->flags & HWND_DMABUF_FLAG_PRESENTATION_FEEDBACK))
        return;
    if (!count || !process_wayland.wp_presentation || channel_fd < 0 ||
        (feedback_fd = dup(channel_fd)) < 0)
    {
        wayland_hwnd_dmabuf_discard_presentation_desc(channel_fd, desc);
        return;
    }

    size = offsetof(struct wayland_hwnd_dmabuf_presentation, parts) +
           count * sizeof(presentation->parts[0]);
    if (!(presentation = calloc(1, size)))
    {
        close(feedback_fd);
        wayland_hwnd_dmabuf_discard_presentation_desc(channel_fd, desc);
        return;
    }
    presentation->channel_fd = feedback_fd;
    presentation->producer_unique_id = desc->producer_unique_id;
    presentation->release_token = desc->release_token;
    presentation->frame_seq = desc->frame_seq;
    presentation->image_id = desc->image_id;
    presentation->ring_generation = desc->ring_generation;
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
            return;
        }
    }
}
