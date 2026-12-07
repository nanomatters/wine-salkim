/*
 * Wayland output handling
 *
 * Copyright (c) 2020 Alexandros Frantzis for Collabora Ltd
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

#include "waylanddrv.h"

#include "wine/debug.h"

#include <math.h>
#include <stdlib.h>
#include <unistd.h>

WINE_DEFAULT_DEBUG_CHANNEL(waylanddrv);

static const int32_t default_refresh = 60000;
static uint32_t next_output_id = 0;
/* Owned by the desktop process's Wayland event reader. */
static UINT64 hdr_recheck_deadline;

#define WAYLAND_OUTPUT_CHANGED_MODES        0x01
#define WAYLAND_OUTPUT_CHANGED_NAME         0x02
#define WAYLAND_OUTPUT_CHANGED_LOGICAL_XY   0x04
#define WAYLAND_OUTPUT_CHANGED_LOGICAL_WH   0x08
#define WAYLAND_OUTPUT_CHANGED_GEOMETRY     0x10
#define WAYLAND_OUTPUT_CHANGED_PRIMARIES    0x20
#define WAYLAND_OUTPUT_CHANGED_FALL         0x40
#define WAYLAND_OUTPUT_CHANGED_CLL          0x80
#define WAYLAND_OUTPUT_CHANGED_REF_L        0x100
#define WAYLAND_OUTPUT_CHANGED_MAX_TARGET_L 0x200
#define WAYLAND_OUTPUT_CHANGED_COLOR        0x400
#define WAYLAND_OUTPUT_CHANGED_NAMED_PRIM   0x800
#define WAYLAND_OUTPUT_CHANGED_TF_NAMED      0x1000

#define WAYLAND_OUTPUT_COLOR_FLAGS (WAYLAND_OUTPUT_CHANGED_PRIMARIES | WAYLAND_OUTPUT_CHANGED_FALL | \
                                   WAYLAND_OUTPUT_CHANGED_CLL | WAYLAND_OUTPUT_CHANGED_REF_L | \
                                   WAYLAND_OUTPUT_CHANGED_MAX_TARGET_L | \
                                   WAYLAND_OUTPUT_CHANGED_NAMED_PRIM | WAYLAND_OUTPUT_CHANGED_TF_NAMED)

/**********************************************************************
 *          Output handling
 */

/* Compare a mode rb_tree key with the provided mode rb_entry and return -1 if
 * the key compares less than the entry, 0 if the key compares equal to the
 * entry, and 1 if the key compares greater than the entry.
 *
 * The comparison is based on comparing the width, height and refresh in that
 * order. */
static int wayland_output_mode_cmp_rb(const void *key,
                                      const struct rb_entry *entry)
{
    const struct wayland_output_mode *key_mode = key;
    const struct wayland_output_mode *entry_mode =
        RB_ENTRY_VALUE(entry, const struct wayland_output_mode, entry);

    if (key_mode->width < entry_mode->width) return -1;
    if (key_mode->width > entry_mode->width) return 1;
    if (key_mode->height < entry_mode->height) return -1;
    if (key_mode->height > entry_mode->height) return 1;
    if (key_mode->refresh < entry_mode->refresh) return -1;
    if (key_mode->refresh > entry_mode->refresh) return 1;

    return 0;
}

static void wayland_output_state_add_mode(struct wayland_output_state *state,
                                          int32_t width, int32_t height,
                                          int32_t refresh, BOOL current)
{
    struct rb_entry *mode_entry;
    struct wayland_output_mode *mode;
    struct wayland_output_mode key =
    {
        .width = width,
        .height = height,
        .refresh = refresh,
    };

    mode_entry = rb_get(&state->modes, &key);
    if (mode_entry)
    {
        mode = RB_ENTRY_VALUE(mode_entry, struct wayland_output_mode, entry);
    }
    else
    {
        mode = calloc(1, sizeof(*mode));
        if (!mode)
        {
            ERR("Failed to allocate space for wayland_output_mode\n");
            return;
        }
        mode->width = width;
        mode->height = height;
        mode->refresh = refresh;
        rb_put(&state->modes, mode, &mode->entry);
        state->modes_count++;
    }

    if (current) state->current_mode = mode;
}

static HWND get_display_devices_window(void)
{
    DWORD desktop_pid = 0;
    HWND hwnd;

    /* Initial registry round trips precede desktop creation. */
    if (!process_wayland.initialized) return NULL;
    hwnd = NtUserGetDesktopWindow();
    NtUserGetWindowThread(hwnd, &desktop_pid);
    return GetCurrentProcessId() == desktop_pid ? hwnd : NULL;
}

static void schedule_hdr_recheck(struct wayland_output *output)
{
    output->recheck_hdr = output->current.current_mode && wayland_output_uses_drm_hdr(&output->current);
    /* A compositor can publish the description before committing the new KMS
     * metadata. Recheck once after the last output change settles. */
    if (output->recheck_hdr) hdr_recheck_deadline = wayland_time_ms() + 500;
}

void wayland_output_init_hdr_recheck(void)
{
    struct wayland_output *output;

    if (!get_display_devices_window()) return;

    /* Initial descriptions arrived before the reader knew its desktop. */
    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_list_for_each(output, &process_wayland.output_list, link)
        schedule_hdr_recheck(output);
    pthread_mutex_unlock(&process_wayland.output_mutex);
}

static void maybe_init_display_devices(struct wayland_output *changed)
{
    HWND hwnd = get_display_devices_window();
    if (!hwnd) return;
    if (changed) schedule_hdr_recheck(changed);
    NtUserPostMessage(hwnd, WM_WAYLAND_INIT_DISPLAY_DEVICES, 0, 0);
}

int wayland_output_dispatch_timeout(int timeout)
{
    UINT64 now;
    int remaining;

    if (!hdr_recheck_deadline) return timeout;
    now = wayland_time_ms();
    remaining = now < hdr_recheck_deadline ? hdr_recheck_deadline - now : 0;
    return timeout < 0 || remaining < timeout ? remaining : timeout;
}

void wayland_output_recheck_hdr(void)
{
    struct wayland_output *output;
    enum wayland_hdr_state hdr;
    BOOL changed = FALSE;

    if (!hdr_recheck_deadline || wayland_time_ms() < hdr_recheck_deadline) return;
    hdr_recheck_deadline = 0;

    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_list_for_each(output, &process_wayland.output_list, link)
    {
        if (!output->recheck_hdr) continue;
        output->recheck_hdr = FALSE;
        wayland_output_get_edid_and_hdr_state(&output->current, NULL, &hdr);
        if (hdr != WAYLAND_HDR_UNKNOWN && hdr != output->current.published_drm_hdr) changed = TRUE;
    }
    pthread_mutex_unlock(&process_wayland.output_mutex);
    if (changed) maybe_init_display_devices(NULL);
}

static void wayland_output_mode_free_rb(struct rb_entry *entry, void *ctx)
{
    free(RB_ENTRY_VALUE(entry, struct wayland_output_mode, entry));
}

static void wayland_output_done(struct wayland_output *output)
{
    static BOOL warned_no_bt2100;
    struct wayland_output_mode *mode;
    BOOL recheck = output->pending_flags & (WAYLAND_OUTPUT_CHANGED_COLOR | WAYLAND_OUTPUT_CHANGED_NAME |
                                            WAYLAND_OUTPUT_CHANGED_MODES | WAYLAND_OUTPUT_CHANGED_GEOMETRY);

    /* Update current state from pending state. */
    pthread_mutex_lock(&process_wayland.output_mutex);

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_GEOMETRY)
    {
        free(output->current.make);
        free(output->current.model);
        output->current.transform = output->pending.transform;
        output->current.physical_w = output->pending.physical_w;
        output->current.physical_h = output->pending.physical_h;
        output->current.make = output->pending.make;
        output->current.model = output->pending.model;
    }

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_MODES)
    {
        RB_FOR_EACH_ENTRY(mode, &output->pending.modes, struct wayland_output_mode, entry)
        {
            /* Need to flip w,h when the output is transformed by 90 or 270 degrees */
            if (output->current.transform & WL_OUTPUT_TRANSFORM_90)
            {
                const int32_t temp = mode->width;
                mode->width = mode->height;
                mode->height = temp;
            }
            wayland_output_state_add_mode(&output->current,
                                          mode->width, mode->height, mode->refresh,
                                          mode == output->pending.current_mode);
        }
        rb_destroy(&output->pending.modes, wayland_output_mode_free_rb, NULL);
        rb_init(&output->pending.modes, wayland_output_mode_cmp_rb);
        output->pending.modes_count = 0;
    }

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_NAME)
    {
        free(output->current.name);
        output->current.name = output->pending.name;
        output->pending.name = NULL;
    }

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_LOGICAL_XY)
    {
        output->current.logical_x = output->pending.logical_x;
        output->current.logical_y = output->pending.logical_y;
    }

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_LOGICAL_WH)
    {
        output->current.logical_w = output->pending.logical_w;
        output->current.logical_h = output->pending.logical_h;
    }

    if (output->pending_flags & WAYLAND_OUTPUT_CHANGED_COLOR)
    {
        /* Image descriptions are complete snapshots. Clear fields absent from
         * the new description, including parametric fields for ICC profiles. */
        output->current.primaries = output->pending_flags & WAYLAND_OUTPUT_CHANGED_PRIMARIES ?
                output->pending.primaries : (struct wayland_primaries){0};
        output->current.max_fall = output->pending_flags & WAYLAND_OUTPUT_CHANGED_FALL ?
                output->pending.max_fall : 0;
        output->current.max_cll = output->pending_flags & WAYLAND_OUTPUT_CHANGED_CLL ?
                output->pending.max_cll : 0;
        output->current.max_target_lum = output->pending_flags & WAYLAND_OUTPUT_CHANGED_MAX_TARGET_L ?
                output->pending.max_target_lum : 0;
        output->current.ref_lum = output->pending_flags & WAYLAND_OUTPUT_CHANGED_REF_L ?
                output->pending.ref_lum : 0;
        output->current.primaries_named = output->pending_flags & WAYLAND_OUTPUT_CHANGED_NAMED_PRIM ?
                output->pending.primaries_named : 0;
        output->current.tf_named = output->pending_flags & WAYLAND_OUTPUT_CHANGED_TF_NAMED ?
                output->pending.tf_named : 0;
        output->pending_flags &= ~WAYLAND_OUTPUT_COLOR_FLAGS;
    }

    /* HDR encodings remain a positive signal when SDR white reaches the peak.
     * Retain headroom detection for linear or gamma-encoded compositor output. */
    output->current.supports_hdr = output->current.tf_named == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ ||
                                  output->current.tf_named == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG ||
                                  (output->current.ref_lum &&
                                   output->current.max_target_lum > output->current.ref_lum);
    if (output->current.supports_hdr && !wayland_color_manager_can_present_bt2100() &&
        !warned_no_bt2100)
    {
        warned_no_bt2100 = TRUE;
        WARN("Compositor cannot present Windows BT.2100, HDR10 ST2084 may look broken\n");
    }

    /* wl_output.done may arrive while image description events are pending. */
    output->pending_flags &= WAYLAND_OUTPUT_COLOR_FLAGS;

    /* Ensure the logical dimensions have sane values. */
    if ((!output->current.logical_w || !output->current.logical_h) &&
        output->current.current_mode)
    {
        output->current.logical_w = output->current.current_mode->width;
        output->current.logical_h = output->current.current_mode->height;
    }

    /* update the process output info array since pUpdateDisplayDevices
     * is only called on desktop window process */
    output_info_array_update();

    pthread_mutex_unlock(&process_wayland.output_mutex);

    TRACE("name=%s logical=%d,%d+%dx%d hdr=%u\n",
          output->current.name, output->current.logical_x, output->current.logical_y,
          output->current.logical_w, output->current.logical_h,
          output->current.supports_hdr);

    RB_FOR_EACH_ENTRY(mode, &output->current.modes, struct wayland_output_mode, entry)
    {
        TRACE("mode %dx%d @ %d %s\n",
              mode->width, mode->height, mode->refresh,
              output->current.current_mode == mode ? "*" : "");
    }

    maybe_init_display_devices(recheck ? output : NULL);
    wayland_window_update_outputs();
}

static void output_handle_geometry(void *data, struct wl_output *wl_output,
                                   int32_t x, int32_t y,
                                   int32_t physical_width, int32_t physical_height,
                                   int32_t subpixel,
                                   const char *make, const char *model,
                                   int32_t output_transform)
{
    struct wayland_output *output = data;

    output->pending.transform = output_transform;
    output->pending.physical_w = physical_width;
    output->pending.physical_h = physical_height;
    output->pending.model = strdup(model);
    output->pending.make = strdup(make);

    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_GEOMETRY;
}

static void output_handle_mode(void *data, struct wl_output *wl_output,
                               uint32_t flags, int32_t width, int32_t height,
                               int32_t refresh)
{
    struct wayland_output *output = data;

    /* Windows apps don't expect a zero refresh rate, so use a default value. */
    if (refresh == 0) refresh = default_refresh;

    wayland_output_state_add_mode(&output->pending, width, height, refresh,
                                  (flags & WL_OUTPUT_MODE_CURRENT));

    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_MODES;
}

static void output_handle_done(void *data, struct wl_output *wl_output)
{
    struct wayland_output *output = data;

    if (!output->zxdg_output_v1 ||
        zxdg_output_v1_get_version(output->zxdg_output_v1) >= 3)
    {
        wayland_output_done(output);
    }
}

static void output_handle_scale(void *data, struct wl_output *wl_output,
                                int32_t scale)
{
}

static const struct wl_output_listener output_listener = {
    output_handle_geometry,
    output_handle_mode,
    output_handle_done,
    output_handle_scale
};

static void zxdg_output_v1_handle_logical_position(void *data,
                                                   struct zxdg_output_v1 *zxdg_output_v1,
                                                   int32_t x,
                                                   int32_t y)
{
    struct wayland_output *output = data;
    TRACE("logical_x=%d logical_y=%d\n", x, y);
    output->pending.logical_x = x;
    output->pending.logical_y = y;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_LOGICAL_XY;
}

static void zxdg_output_v1_handle_logical_size(void *data,
                                               struct zxdg_output_v1 *zxdg_output_v1,
                                               int32_t width,
                                               int32_t height)
{
    struct wayland_output *output = data;
    TRACE("logical_w=%d logical_h=%d\n", width, height);
    output->pending.logical_w = width;
    output->pending.logical_h = height;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_LOGICAL_WH;
}

static void zxdg_output_v1_handle_done(void *data,
                                       struct zxdg_output_v1 *zxdg_output_v1)
{
    if (zxdg_output_v1_get_version(zxdg_output_v1) < 3)
    {
        struct wayland_output *output = data;
        wayland_output_done(output);
    }
}

static void zxdg_output_v1_handle_name(void *data,
                                       struct zxdg_output_v1 *zxdg_output_v1,
                                       const char *name)
{
    struct wayland_output *output = data;

    free(output->pending.name);
    output->pending.name = strdup(name);
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_NAME;
}

static void zxdg_output_v1_handle_description(void *data,
                                              struct zxdg_output_v1 *zxdg_output_v1,
                                              const char *description)
{
}

static const struct zxdg_output_v1_listener zxdg_output_v1_listener = {
    zxdg_output_v1_handle_logical_position,
    zxdg_output_v1_handle_logical_size,
    zxdg_output_v1_handle_done,
    zxdg_output_v1_handle_name,
    zxdg_output_v1_handle_description,
};

static void wayland_image_description_info_v1_done(void *data,
                                              struct wp_image_description_info_v1 *info)
{
    struct wayland_output *output = data;

    wp_image_description_info_v1_destroy(info);
    output->wp_image_description_info_v1 = NULL;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_COLOR;
    wayland_output_done(output);
}

static void wayland_image_description_info_v1_icc_file(void *data,
                                                  struct wp_image_description_info_v1 *info,
                                                  int32_t icc, uint32_t icc_size)
{
    /* ICC profiles are not parsed yet. Release the supplied descriptor. */
    close(icc);
}

static void wayland_image_description_info_v1_primaries_named(void *data,
				            struct wp_image_description_info_v1 *info,
				            uint32_t primaries)
{
    struct wayland_output *output = data;

    TRACE("container primaries: %u\n", primaries);
    output->pending.primaries_named = primaries;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_NAMED_PRIM;
}

static void wayland_image_description_info_v1_tfpower(void *data,
				            struct wp_image_description_info_v1 *info,
				            uint32_t power)
{
}

static void wayland_image_description_info_v1_tfnamed(void *data,
				            struct wp_image_description_info_v1 *info,
				            uint32_t named)
{
    struct wayland_output *output = data;

    TRACE("transfer function: %u\n", named);
    output->pending.tf_named = named;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_TF_NAMED;
}

static void wayland_image_description_info_v1_luminance(void *data,
                            struct wp_image_description_info_v1 *info,
                            uint32_t min, uint32_t max, uint32_t ref)
{
    struct wayland_output *output = data;

    TRACE("luminance: min=%u/10000 max=%u reference=%u\n", min, max, ref);

    output->pending.ref_lum = ref;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_REF_L;
}

static void wayland_image_description_info_v1_primaries(void *data,
                                                   struct wp_image_description_info_v1 *info,
                                                   int32_t r_x, int32_t r_y, int32_t g_x,
                                                   int32_t g_y, int32_t b_x, int32_t b_y,
                                                   int32_t w_x, int32_t w_y)
{
    struct wayland_output *output = data;

    if (!(output->pending_flags & WAYLAND_OUTPUT_CHANGED_PRIMARIES))
    {
#define COPY(name) output->pending.primaries.name = round((name * 1e-6) * 1024)
        COPY(r_x);
        COPY(r_y);
        COPY(g_x);
        COPY(g_y);
        COPY(b_x);
        COPY(b_y);
        COPY(w_x);
        COPY(w_y);
#undef COPY

        TRACE("primaries: {%lf, %lf, %lf, %lf, %lf, %lf, %lf, %lf}\n",
            r_x * 1e-6, r_y * 1e-6, g_x * 1e-6, g_y * 1e-6,
            b_x * 1e-6, b_y * 1e-6, w_x * 1e-6, w_y * 1e-6);

        output->pending_flags |= WAYLAND_OUTPUT_CHANGED_PRIMARIES;
    }
}

static void wayland_image_description_info_v1_target_primaries(void *data,
				 struct wp_image_description_info_v1 *info,
				 int32_t r_x, int32_t r_y,
				 int32_t g_x, int32_t g_y,
				 int32_t b_x, int32_t b_y,
				 int32_t w_x, int32_t w_y)
{
    struct wayland_output *output = data;

#define COPY(name) output->pending.primaries.name = round((name * 1e-6) * 1024)
    COPY(r_x);
    COPY(r_y);
    COPY(g_x);
    COPY(g_y);
    COPY(b_x);
    COPY(b_y);
    COPY(w_x);
    COPY(w_y);
#undef COPY

    TRACE("primaries: {%lf, %lf, %lf, %lf, %lf, %lf, %lf, %lf}\n",
            r_x * 1e-6, r_y * 1e-6, g_x * 1e-6, g_y * 1e-6,
            b_x * 1e-6, b_y * 1e-6, w_x * 1e-6, w_y * 1e-6);

    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_PRIMARIES;
}

static void wayland_image_description_info_v1_target_luminance(void *data,
                            struct wp_image_description_info_v1 *info,
                            uint32_t min, uint32_t max)
{
    struct wayland_output *output = data;

    TRACE("max target luminance: %u\n", max);

    output->pending.max_target_lum = max;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_MAX_TARGET_L;
}

static void wayland_image_description_info_v1_target_max_cll(void *data,
				            struct wp_image_description_info_v1 *info,
				            uint32_t max)
{
    struct wayland_output *output = data;

    TRACE("Max CLL: %u\n", max);

    output->pending.max_cll = max;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_CLL;
}

static void wayland_image_description_info_v1_target_max_fall(void *data,
				            struct wp_image_description_info_v1 *info,
				            uint32_t max)
{
    struct wayland_output *output = data;
    TRACE("Max FALL: %u\n", max);

    output->pending.max_fall = max;
    output->pending_flags |= WAYLAND_OUTPUT_CHANGED_FALL;
}

static const struct wp_image_description_info_v1_listener image_description_info_listener = {
    wayland_image_description_info_v1_done,
    wayland_image_description_info_v1_icc_file,
    wayland_image_description_info_v1_primaries,
    wayland_image_description_info_v1_primaries_named,
    wayland_image_description_info_v1_tfpower,
    wayland_image_description_info_v1_tfnamed,
    wayland_image_description_info_v1_luminance,
    wayland_image_description_info_v1_target_primaries,
    wayland_image_description_info_v1_target_luminance,
    wayland_image_description_info_v1_target_max_cll,
    wayland_image_description_info_v1_target_max_fall
};

static void wayland_image_description_v1_failed(void *user_data,
                    struct wp_image_description_v1 *wp_image_description_v1,
                    uint32_t cause, const char *msg)
{
    struct wayland_output *output = user_data;
    ERR("cause=%u msg=%s\n", cause, debugstr_a(msg));

    wp_image_description_v1_destroy(output->wp_image_description_v1);
    output->wp_image_description_v1 = NULL;
}

static void wayland_image_description_v1_ready2(void *user_data,
                    struct wp_image_description_v1 *wp_image_description_v1,
                    uint32_t identity_hi, uint32_t identity_lo)
{
    struct wayland_output *output = user_data;
    TRACE("id=%#x%x\n", identity_hi, identity_lo);

    output->wp_image_description_info_v1 =
        wp_image_description_v1_get_information(
            output->wp_image_description_v1);
    if (!output->wp_image_description_info_v1)
    {
        ERR("Failed to allocate image description info object!\n");
        return;
    }
    output->pending_flags &= ~WAYLAND_OUTPUT_COLOR_FLAGS;
    wp_image_description_info_v1_add_listener(
        output->wp_image_description_info_v1,
        &image_description_info_listener, output);
}

static void wayland_image_description_v1_ready(void *user_data,
                    struct wp_image_description_v1 *wp_image_description_v1,
                    uint32_t identity)
{
    wayland_image_description_v1_ready2(user_data, wp_image_description_v1, 0, identity);
}

static const struct wp_image_description_v1_listener image_description_listener = {
    wayland_image_description_v1_failed,
    wayland_image_description_v1_ready,
    wayland_image_description_v1_ready2
};

static void wayland_color_management_output_image_description_changed(void *user_data,
                struct wp_color_management_output_v1 *wp_color_management_output_v1)
{
    struct wayland_output *output = user_data;

    if (output->wp_image_description_v1)
    {
        wp_image_description_v1_destroy(output->wp_image_description_v1);
        output->wp_image_description_v1 = NULL;
    }

    if (output->wp_image_description_info_v1)
    {
        wp_image_description_info_v1_destroy(output->wp_image_description_info_v1);
        output->wp_image_description_info_v1 = NULL;
    }

    wayland_output_use_image_description(output);
}

static const struct wp_color_management_output_v1_listener color_management_output_listener = {
    wayland_color_management_output_image_description_changed
};

void wayland_output_use_image_description(struct wayland_output *output)
{
    if (!output->wp_color_management_output_v1)
    {
        output->wp_color_management_output_v1 =
            wp_color_manager_v1_get_output(
                        process_wayland.wp_color_manager_v1,
                                    output->wl_output);
        wp_color_management_output_v1_add_listener(
            output->wp_color_management_output_v1,
            &color_management_output_listener, output);
        if (!output->wp_color_management_output_v1)
        {
            ERR("Failed to allocate color management output object!\n");
            return;
        }
    }
    if (output->wp_image_description_v1) return;
    output->wp_image_description_v1 =
        wp_color_management_output_v1_get_image_description(
            output->wp_color_management_output_v1);
    if (!output->wp_image_description_v1)
    {
        ERR("Failed to allocate image description object!\n");
        return;
    }
    wp_image_description_v1_add_listener(
        output->wp_image_description_v1,
        &image_description_listener, output);
}

/**********************************************************************
 *          wayland_output_create
 *
 *  Creates a wayland_output and adds it to the output list.
 */
BOOL wayland_output_create(uint32_t id, uint32_t version)
{
    struct wayland_output *output = calloc(1, sizeof(*output));
    int name_len;

    if (!output)
    {
        ERR("Failed to allocate space for wayland_output\n");
        goto err;
    }

    output->wl_output = wl_registry_bind(process_wayland.wl_registry, id,
                                         &wl_output_interface,
                                         version < 2 ? version : 2);
    output->global_id = id;
    wl_output_add_listener(output->wl_output, &output_listener, output);

    wl_list_init(&output->link);
    rb_init(&output->pending.modes, wayland_output_mode_cmp_rb);
    output->pending.modes_count = 0;
    rb_init(&output->current.modes, wayland_output_mode_cmp_rb);
    output->current.modes_count = 0;

    /* Have a fallback while we don't have compositor given name. */
    name_len = snprintf(NULL, 0, "WaylandOutput%d", next_output_id);
    output->current.name = malloc(name_len + 1);
    if (output->current.name)
    {
        snprintf(output->current.name, name_len + 1, "WaylandOutput%d", next_output_id++);
    }
    else
    {
        ERR("Couldn't allocate space for output name\n");
        goto err;
    }

    if (!(output->current.model = strdup("Monitor")))
    {
        ERR("Couldn't allocate space for output model\n");
        goto err;
    }

    if (!(output->current.make = strdup("Wine")))
    {
        ERR("Couldn't allocate space for output make\n");
        goto err;
    }

    if (process_wayland.zxdg_output_manager_v1)
        wayland_output_use_xdg_extension(output);

    if (process_wayland.wp_color_manager_v1)
        wayland_output_use_image_description(output);

    output->ref = 1;

    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_list_insert(process_wayland.output_list.prev, &output->link);
    pthread_mutex_unlock(&process_wayland.output_mutex);

    return TRUE;

err:
    if (output) wayland_output_release(output);
    return FALSE;
}

static void wayland_output_state_deinit(struct wayland_output_state *state)
{
    rb_destroy(&state->modes, wayland_output_mode_free_rb, NULL);
    free(state->name);
}

/**********************************************************************
 *          wayland_output_remove
 *
 *  Drops ref of wayland output from the output list, and updates display devices.
 */
void wayland_output_remove(struct wayland_output *output)
{
    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_list_remove(&output->link);
    output_info_array_update();
    pthread_mutex_unlock(&process_wayland.output_mutex);

    /* Surface membership takes win_data_mutex before output_mutex. */
    wayland_window_remove_output(output->wl_output);
    wayland_output_release(output);

    maybe_init_display_devices(NULL);
}

void wayland_output_add_ref(struct wayland_output *output)
{
    InterlockedIncrement(&output->ref);
}

struct wayland_output *wayland_output_get(struct wl_output *wl_output)
{
    struct wayland_output *output, *found = NULL;

    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_list_for_each(output, &process_wayland.output_list, link)
    {
        if (output->wl_output != wl_output) continue;
        wayland_output_add_ref(output);
        found = output;
        break;
    }
    pthread_mutex_unlock(&process_wayland.output_mutex);
    return found;
}

/**********************************************************************
 *          wayland_output_destroy
 *
 *  Destroys a wayland_output.
 */
void wayland_output_release(struct wayland_output *output)
{
    if (InterlockedDecrement(&output->ref)) return;

    wayland_output_state_deinit(&output->pending);
    wayland_output_state_deinit(&output->current);
    if (output->wp_color_management_output_v1)
        wp_color_management_output_v1_destroy(output->wp_color_management_output_v1);
    if (output->wp_image_description_info_v1)
        wp_image_description_info_v1_destroy(output->wp_image_description_info_v1);
    if (output->wp_image_description_v1)
        wp_image_description_v1_destroy(output->wp_image_description_v1);
    if (output->zxdg_output_v1)
        zxdg_output_v1_destroy(output->zxdg_output_v1);
    wl_output_destroy(output->wl_output);
    free(output);
}

/**********************************************************************
 *          output_info_for_rect
 */
static struct output_info *output_info_for_rect(const RECT *window_rect,
                                                RECT *output_rect, BOOL *have_outputs,
                                                BOOL trace_outputs)
{
    struct output_info *best = NULL, *output_info;
    UINT64 best_area = 0;

    if (output_rect) SetRectEmpty(output_rect);
    *have_outputs = FALSE;

    wl_array_for_each(output_info, &process_wayland.output_info_array)
    {
        RECT intersect, rect;
        UINT64 area;

        *have_outputs = TRUE;
        SetRect(&rect, 0, 0,
                output_info->output->current_mode->width,
                output_info->output->current_mode->height);
        OffsetRect(&rect, output_info->x, output_info->y);

        if (trace_outputs)
            TRACE("output %s: %s\n",
                  debugstr_a(output_info->output->name),
                  wine_dbgstr_rect(&rect));

        if (!intersect_rect(&intersect, window_rect, &rect)) continue;
        area = (UINT64)(intersect.right - intersect.left) *
               (intersect.bottom - intersect.top);
        if (!best || area > best_area)
        {
            best = output_info;
            best_area = area;
            if (output_rect) *output_rect = rect;
        }
    }

    return best;
}

static double output_info_get_scale(const struct output_info *output_info)
{
    const struct wayland_output_state *output = output_info->output;
    double scale;

    if (!output->current_mode || output->logical_w <= 0 || output->logical_h <= 0)
        return 1.0;

    scale = (double)output->current_mode->width / output->logical_w;
    return round(scale * 120.0) / 120.0;
}

/**********************************************************************
 *          wayland_output_for_rect
 */
struct wayland_output *wayland_output_for_rect(const RECT *window_rect, RECT *output_rect,
                                               double *output_scale)
{
    struct wayland_output *output = NULL;
    struct output_info *output_info;
    BOOL have_outputs;

    TRACE("window %s\n", wine_dbgstr_rect(window_rect));

    if (output_scale) *output_scale = 1.0;
    pthread_mutex_lock(&process_wayland.output_mutex);
    if ((output_info = output_info_for_rect(window_rect, output_rect, &have_outputs, TRUE)))
    {
        output = CONTAINING_RECORD(output_info->output, struct wayland_output, current);
        if (output_scale) *output_scale = output_info_get_scale(output_info);
        wayland_output_add_ref(output);
    }
    pthread_mutex_unlock(&process_wayland.output_mutex);

    if (!output) WARN("Could not find output for rect %s!\n", wine_dbgstr_rect(window_rect));

    return output;
}

BOOL wayland_output_get_layout_rect(const struct wl_output *wl_output, RECT *rect)
{
    struct output_info *output_info;
    BOOL found = FALSE;

    if (!wl_output) return FALSE;

    pthread_mutex_lock(&process_wayland.output_mutex);
    wl_array_for_each(output_info, &process_wayland.output_info_array)
    {
        struct wayland_output *output =
            CONTAINING_RECORD(output_info->output, struct wayland_output, current);

        if (output->wl_output != wl_output) continue;
        if (rect)
        {
            SetRect(rect, output_info->x, output_info->y,
                    output_info->x + output_info->output->current_mode->width,
                    output_info->y + output_info->output->current_mode->height);
        }
        found = TRUE;
        break;
    }
    pthread_mutex_unlock(&process_wayland.output_mutex);

    return found;
}

BOOL wayland_output_get_primary_rect(RECT *rect)
{
    const struct output_info *info;
    BOOL found = FALSE;

    pthread_mutex_lock(&process_wayland.output_mutex);
    /* The output array is ordered with the configured primary first. */
    if (process_wayland.output_info_array.size)
    {
        info = process_wayland.output_info_array.data;
        SetRect(rect, info->x, info->y, info->x + info->output->current_mode->width,
                info->y + info->output->current_mode->height);
        found = TRUE;
    }
    pthread_mutex_unlock(&process_wayland.output_mutex);
    return found;
}

/**********************************************************************
 *          wayland_output_layout_intersects_rect
 */
BOOL wayland_output_layout_intersects_rect(const RECT *rect)
{
    struct output_info *output_info;
    BOOL have_outputs, intersects;

    pthread_mutex_lock(&process_wayland.output_mutex);
    output_info = output_info_for_rect(rect, NULL, &have_outputs, FALSE);
    intersects = output_info != NULL;
    pthread_mutex_unlock(&process_wayland.output_mutex);

    return !have_outputs || intersects;
}

BOOL wayland_color_manager_may_support_hdr(void)
{
    return process_wayland.supports_extended_volume &&
           process_wayland.supports_pq &&
           process_wayland.supports_win_scrgb;
}

BOOL wayland_color_manager_can_present_bt2100(void)
{
    if (!process_wayland.wp_color_manager_v1)
        return FALSE;

    if (process_wayland.supports_windows_bt2100)
        return TRUE;

    return process_wayland.supports_parametric &&
           process_wayland.supports_pq &&
           (process_wayland.supports_bt2020_primaries ||
            process_wayland.supports_set_primaries);
}

struct wp_image_description_v1 *wayland_color_manager_create_windows_bt2100(void)
{
    struct wp_image_description_creator_params_v1 *params;
    struct wp_image_description_v1 *description;

    if (!process_wayland.wp_color_manager_v1)
        return NULL;

    if (process_wayland.supports_windows_bt2100)
        return wp_color_manager_v1_create_windows_bt2100(process_wayland.wp_color_manager_v1);

    if (!wayland_color_manager_can_present_bt2100())
        return NULL;

    params = wp_color_manager_v1_create_parametric_creator(process_wayland.wp_color_manager_v1);
    if (!params)
        return NULL;

    wp_image_description_creator_params_v1_set_tf_named(
        params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);

    if (process_wayland.supports_bt2020_primaries)
    {
        wp_image_description_creator_params_v1_set_primaries_named(
            params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    }
    else
    {
        wp_image_description_creator_params_v1_set_primaries(
            params, 708000, 292000, 170000, 797000,
            131000, 46000, 312700, 329000);
    }

    if (process_wayland.supports_set_luminances &&
        process_wayland.supports_extended_volume)
        wp_image_description_creator_params_v1_set_luminances(params, 0, 10000, 203);

    description = wp_image_description_creator_params_v1_create(params);
    if (description)
        TRACE("Using parametric Windows BT.2100 image description.\n");

    return description;
}

/**********************************************************************
 *          wayland_output_use_xdg_extension
 *
 *  Use the zxdg_output_v1 extension to get output information.
 */
void wayland_output_use_xdg_extension(struct wayland_output *output)
{
    if (output->zxdg_output_v1) return;
    output->zxdg_output_v1 =
        zxdg_output_manager_v1_get_xdg_output(process_wayland.zxdg_output_manager_v1,
                                              output->wl_output);
    zxdg_output_v1_add_listener(output->zxdg_output_v1, &zxdg_output_v1_listener,
                                output);
}
