/*
 * Wayland cross-process surface geometry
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

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "wayland_dmabuf_private.h"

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

static RECT wayland_hwnd_dmabuf_surface_frame_rect(
        const struct wayland_hwnd_dmabuf_surface *surface,
        const hwnd_dmabuf_frame_info_t *info)
{
    return wine_server_get_rect(surface->host_surface && surface->gdi_overlay ?
                                info->window : info->client);
}

BOOL wayland_hwnd_dmabuf_surface_compute_geometry(struct wayland_surface *parent,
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

BOOL wayland_hwnd_dmabuf_surface_compute_hosted_geometry(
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

enum wayland_hwnd_dmabuf_configure_result wayland_hwnd_dmabuf_surface_configure_slices(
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

enum wayland_hwnd_dmabuf_configure_result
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
