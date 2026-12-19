/*
 * Wayland text input handling
 *
 * Copyright 2025 Attila Fidan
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
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "waylanddrv.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(imm);

static void post_ime_update(HWND hwnd, UINT cursor_pos, WCHAR *comp_str, WCHAR *result_str)
{
    /* Windows uses an empty string to clear the composition string. */
    if (!comp_str && !result_str) comp_str = (WCHAR *)L"";

    NtUserMessageCall(hwnd, WINE_IME_POST_UPDATE, cursor_pos, (LPARAM)comp_str, result_str,
            NtUserImeDriverCall, FALSE);
}

static WCHAR *strdupUtoW(const char *str)
{
    WCHAR *ret = NULL;
    size_t len;
    DWORD reslen;

    if (!str) return ret;
    len = strlen(str);
    ret = malloc((len + 1) * sizeof(WCHAR));
    if (ret)
    {
        RtlUTF8ToUnicodeN(ret, len * sizeof(WCHAR), &reslen, str, len);
        reslen /= sizeof(WCHAR);
        ret[reslen] = 0;
    }
    return ret;
}

/* Only inspect standard edits on their owning GUI thread. Window procedures
 * may call back into the driver, so never send messages under a driver lock. */
static LRESULT edit_message(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    return NtUserMessageCall(hwnd, msg, wp, lp, NULL, NtUserSendMessage, FALSE);
}

static HWND focused_edit(HWND toplevel)
{
    static const WCHAR editW[] = {'E','d','i','t',0};
    GUITHREADINFO info = {.cbSize = sizeof(info)};
    WCHAR class[32];
    UNICODE_STRING name = {.Buffer = class, .MaximumLength = sizeof(class)};

    if (!NtUserGetGUIThreadInfo(GetCurrentThreadId(), &info) || !info.hwndFocus ||
        NtUserGetWindowThread(info.hwndFocus, NULL) != GetCurrentThreadId() ||
        NtUserGetAncestor(info.hwndFocus, GA_ROOT) != toplevel ||
        NtUserGetClassName(info.hwndFocus, FALSE, &name) != 4 ||
        memcmp(class, editW, 4 * sizeof(WCHAR))) return NULL;
    return info.hwndFocus;
}

static WCHAR *read_edit(HWND hwnd, DWORD *start, DWORD *end, DWORD *length)
{
    WCHAR *text;
    LRESULT len;

    *start = *end = 0;
    if ((NtUserGetWindowLongW(hwnd, GWL_STYLE) & ES_PASSWORD) ||
        edit_message(hwnd, EM_GETPASSWORDCHAR, 0, 0)) return NULL;
    edit_message(hwnd, EM_GETSEL, (WPARAM)start, (LPARAM)end);
    len = edit_message(hwnd, WM_GETTEXTLENGTH, 0, 0);
    /* Do not copy entire documents on each caret move. */
    if (len < 0 || len > 65535 || *start > *end || *end > len) return NULL;
    if (!(text = malloc((len + 1) * sizeof(*text)))) return NULL;
    if (edit_message(hwnd, WM_GETTEXT, len + 1, (LPARAM)text) != len)
    {
        free(text);
        return NULL;
    }
    *length = len;
    return text;
}

char *wayland_edit_selection(HWND hwnd)
{
    HWND edit = focused_edit(hwnd);
    DWORD start = 0, end = 0, len, bytes;
    WCHAR *text;
    char *result = NULL;

    if (!edit || (NtUserGetWindowLongW(edit, GWL_STYLE) & ES_PASSWORD)) return NULL;
    edit_message(edit, EM_GETSEL, (WPARAM)&start, (LPARAM)&end);
    if (start >= end) return NULL;
    if (!(text = read_edit(edit, &start, &end, &len))) return NULL;
    if (start < end && (result = malloc(3 * (end - start) + 1)))
    {
        if (RtlUnicodeToUTF8N(result, 3 * (end - start), &bytes, text + start, (end - start) * sizeof(WCHAR)))
        {
            free(result);
            result = NULL;
        }
        else result[bytes] = 0;
    }
    free(text);
    return result;
}

HWND wayland_edit_paste_target(HWND hwnd)
{
    HWND edit = focused_edit(hwnd);
    POINT pt;

    if (!edit || !NtUserGetCursorPos(&pt) || NtUserWindowFromPoint(pt.x, pt.y) != edit ||
        (NtUserGetWindowLongW(edit, GWL_STYLE) & (ES_READONLY | ES_PASSWORD | WS_DISABLED)) ||
        edit_message(edit, EM_GETPASSWORDCHAR, 0, 0)) return NULL;
    return edit;
}

void wayland_edit_paste(HWND edit, const char *bytes, size_t size)
{
    DWORD count;
    WCHAR *text;
    POINT pt;

    if (memchr(bytes, 0, size) || !NtUserGetCursorPos(&pt) ||
        !(text = malloc((size + 1) * sizeof(WCHAR)))) return;
    if (!RtlUTF8ToUnicodeN(text, size * sizeof(WCHAR), &count, bytes, size))
    {
        LRESULT index;
        text[count / sizeof(WCHAR)] = 0;
        NtUserMapWindowPoints(0, edit, &pt, 1, 0);
        index = edit_message(edit, EM_CHARFROMPOS, 0, MAKELPARAM(pt.x, pt.y));
        if (index != -1)
        {
            edit_message(edit, EM_SETSEL, LOWORD(index), LOWORD(index));
            edit_message(edit, EM_REPLACESEL, TRUE, (LPARAM)text);
        }
    }
    free(text);
}

static BOOL edit_context(struct wayland_edit_context *ctx, const WCHAR *text, DWORD len)
{
    DWORD anchor, selected, bytes, begin, end;
    char *utf8;

    if (RtlUnicodeToUTF8N(NULL, 0, &anchor, text, ctx->start * sizeof(WCHAR)) ||
        RtlUnicodeToUTF8N(NULL, 0, &selected, text + ctx->start, (ctx->end - ctx->start) * sizeof(WCHAR)) ||
        selected > 4000) return FALSE;
    if (!(utf8 = malloc(len * 3 + 1))) return FALSE;
    if (RtlUnicodeToUTF8N(utf8, len * 3, &bytes, text, len * sizeof(WCHAR)))
    {
        free(utf8);
        return FALSE;
    }

    /* Fit a complete selection and as much context as possible into the
     * protocol's 4000-byte limit. Neither edge may split a code point. */
    begin = anchor - min(anchor, (4000 - selected) / 2);
    end = min(begin + 4000, bytes);
    begin = end - min(end, 4000);
    while (begin && (utf8[begin] & 0xc0) == 0x80) ++begin;
    while (end < bytes && (utf8[end] & 0xc0) == 0x80) --end;
    ctx->anchor = anchor - begin;
    ctx->cursor = ctx->anchor + selected;
    memcpy(ctx->text, utf8 + begin, end - begin);
    ctx->text[end - begin] = 0;
    free(utf8);
    return TRUE;
}

static BOOL delete_range(const struct wayland_edit_context *ctx, UINT before, UINT after,
                         DWORD *start, DWORD *end)
{
    DWORD left, right;

    if (before > ctx->anchor || after > strlen(ctx->text) - ctx->cursor) return FALSE;
    if (RtlUTF8ToUnicodeN(NULL, 0, &left, ctx->text + ctx->anchor - before, before) ||
        RtlUTF8ToUnicodeN(NULL, 0, &right, ctx->text + ctx->cursor, after)) return FALSE;
    *start = ctx->start - left / sizeof(WCHAR);
    *end = ctx->end + right / sizeof(WCHAR);
    return TRUE;
}

static BOOL same_context(const struct wayland_edit_context *a, const struct wayland_edit_context *b)
{
    return a->hwnd == b->hwnd && a->start == b->start && a->end == b->end &&
           a->cursor == b->cursor && a->anchor == b->anchor && !strcmp(a->text, b->text);
}

static void queue_edit_context(struct wayland_text_input *input)
{
    if (!input->context_pending)
        input->context_pending = NtUserPostMessage(input->focused_hwnd, WM_WAYLAND_EDIT_CONTEXT, 0, 0);
}

void wayland_text_input_context(HWND hwnd, UINT generation, UINT lengths)
{
    struct wayland_text_input *input = &process_wayland.text_input;
    struct wayland_edit_context ctx = {0};
    DWORD len, start, end, hints = 0, purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
    WCHAR *text = NULL;
    HWND edit;

    pthread_mutex_lock(&input->mutex);
    if (!input->enabled || input->focused_hwnd != hwnd) goto done;
    if (!lengths) input->context_pending = FALSE;
    pthread_mutex_unlock(&input->mutex);

    if ((edit = focused_edit(hwnd)))
    {
        DWORD style = NtUserGetWindowLongW(edit, GWL_STYLE);
        if ((style & ES_PASSWORD) || edit_message(edit, EM_GETPASSWORDCHAR, 0, 0))
        {
            hints = ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA;
            purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
        }
        else if (!(style & ES_READONLY))
        {
            if (style & ES_NUMBER) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_DIGITS;
            if (style & ES_MULTILINE) hints |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_MULTILINE;
            if ((text = read_edit(edit, &ctx.start, &ctx.end, &len)) && edit_context(&ctx, text, len))
                ctx.hwnd = edit;
        }
    }

    pthread_mutex_lock(&input->mutex);
    if (!input->enabled || input->focused_hwnd != hwnd) goto done;
    if (lengths)
    {
        /* A delayed deletion must still refer to the same selection and
         * surrounding text. Preserve the selection for the following commit. */
        if (!ctx.hwnd || generation != input->generation ||
            !same_context(&ctx, &input->context) ||
            !delete_range(&ctx, LOWORD(lengths), HIWORD(lengths), &start, &end)) goto done;
        ++input->generation;
        pthread_mutex_unlock(&input->mutex);
        text[ctx.end] = 0;
        edit_message(edit, EM_SETSEL, start, end);
        edit_message(edit, EM_REPLACESEL, TRUE, (LPARAM)(text + ctx.start));
        edit_message(edit, EM_SETSEL, start, start + ctx.end - ctx.start);
        free(text);
        return;
    }
    if (same_context(&ctx, &input->context) && input->hints == hints &&
        input->purpose == purpose) goto done;
    if (ctx.hwnd || input->context.hwnd)
        zwp_text_input_v3_set_surrounding_text(input->zwp_text_input_v3, ctx.text, ctx.cursor, ctx.anchor);
    zwp_text_input_v3_set_content_type(input->zwp_text_input_v3, hints, purpose);
    input->hints = hints;
    input->purpose = purpose;
    input->context = ctx;
    ++input->generation;
    zwp_text_input_v3_commit(input->zwp_text_input_v3);
    wl_display_flush(process_wayland.wl_display);
done:
    pthread_mutex_unlock(&input->mutex);
    free(text);
}

static void wayland_text_input_reset_pending_state(struct wayland_text_input *text_input)
{
    text_input->delete_before = text_input->delete_after = 0;
    free(text_input->preedit.string);
    text_input->preedit.string = NULL;
    text_input->preedit.cursor_pos = 0;
    free(text_input->commit_string);
    text_input->commit_string = NULL;
}

static void wayland_text_input_reset_all_state(struct wayland_text_input *text_input)
{
    text_input->context = (struct wayland_edit_context){0};
    text_input->hints = text_input->purpose = 0;
    text_input->context_pending = FALSE;
    ++text_input->generation;
    free(text_input->current_preedit.string);
    text_input->current_preedit.string = NULL;
    text_input->current_preedit.cursor_pos = 0;
    wayland_text_input_reset_pending_state(text_input);
}

static void wayland_text_input_ime_enable(struct wayland_text_input *text_input)
{
    TRACE("text_input->enabled %u\n", text_input->enabled);

    if (!text_input->enabled)
    {
        zwp_text_input_v3_enable(text_input->zwp_text_input_v3);
        zwp_text_input_v3_set_content_type(text_input->zwp_text_input_v3,
                ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
        zwp_text_input_v3_set_cursor_rectangle(text_input->zwp_text_input_v3, 0, 0, 0, 0);
        zwp_text_input_v3_commit(text_input->zwp_text_input_v3);
        text_input->enabled = TRUE;
        queue_edit_context(text_input);
    }
}

static void wayland_text_input_ime_disable(struct wayland_text_input *text_input)
{
    TRACE("text_input->enabled %u\n", text_input->enabled);

    if (text_input->enabled)
    {
        zwp_text_input_v3_disable(text_input->zwp_text_input_v3);
        zwp_text_input_v3_commit(text_input->zwp_text_input_v3);
        wayland_text_input_reset_all_state(text_input);
        text_input->enabled = FALSE;
    }
}

static void text_input_enter(void *data, struct zwp_text_input_v3 *zwp_text_input_v3,
        struct wl_surface *surface)
{
    struct wayland_text_input *text_input = data;
    struct wayland_win_data *win;
    HWND hwnd;

    if (!surface) return;

    hwnd = wl_surface_get_user_data(surface);
    TRACE("data %p, text_input %p, hwnd %p.\n", data, zwp_text_input_v3, hwnd);

    if (!(win = wayland_win_data_get(hwnd))) return;

    pthread_mutex_lock(&text_input->mutex);
    text_input->focused_hwnd = hwnd;
    if (win->num_ime_children) wayland_text_input_ime_enable(text_input);
    pthread_mutex_unlock(&text_input->mutex);

    wayland_win_data_release(win);
}

static void text_input_leave(void *data, struct zwp_text_input_v3 *zwp_text_input_v3,
        struct wl_surface *surface)
{
    struct wayland_text_input *text_input = data;
    TRACE("data %p, text_input %p.\n", data, zwp_text_input_v3);

    pthread_mutex_lock(&text_input->mutex);
    if (text_input->focused_hwnd)
    {
        if (text_input->enabled)
            post_ime_update(text_input->focused_hwnd, 0, NULL, NULL);
        text_input->focused_hwnd = NULL;
    }
    wayland_text_input_ime_disable(text_input);
    pthread_mutex_unlock(&text_input->mutex);
}

static void text_input_preedit_string(void *data, struct zwp_text_input_v3 *zwp_text_input_v3,
        const char *text, int32_t cursor_begin, int32_t cursor_end)
{
    struct wayland_text_input *text_input = data;
    DWORD begin = 0, end = 0;
    WCHAR *textW;

    TRACE("data %p, text_input %p, text %s, cursor %d - %d.\n", data, zwp_text_input_v3,
            debugstr_a(text), cursor_begin, cursor_end);

    if ((textW = strdupUtoW(text)))
    {
        if (cursor_begin > 0 && cursor_begin <= strlen(text)) RtlUTF8ToUnicodeN(NULL, 0, &begin, text, cursor_begin);
        if (cursor_end > 0 && cursor_end <= strlen(text)) RtlUTF8ToUnicodeN(NULL, 0, &end, text, cursor_end);
    }

    pthread_mutex_lock(&text_input->mutex);
    free(text_input->preedit.string);
    text_input->preedit.string = textW;
    text_input->preedit.cursor_pos = MAKELONG(begin / sizeof(WCHAR), end / sizeof(WCHAR));
    pthread_mutex_unlock(&text_input->mutex);
}

static void text_input_commit_string(void *data, struct zwp_text_input_v3 *zwp_text_input_v3,
        const char *text)
{
    struct wayland_text_input *text_input = data;
    TRACE("data %p, text_input %p, text %s.\n", data, zwp_text_input_v3, debugstr_a(text));

    pthread_mutex_lock(&text_input->mutex);
    free(text_input->commit_string);
    text_input->commit_string = strdupUtoW(text);
    pthread_mutex_unlock(&text_input->mutex);
}

static void text_input_delete_surrounding_text(void *data,
        struct zwp_text_input_v3 *zwp_text_input_v3, uint32_t before_length, uint32_t after_length)
{
    struct wayland_text_input *input = data;

    pthread_mutex_lock(&input->mutex);
    input->delete_before = before_length;
    input->delete_after = after_length;
    pthread_mutex_unlock(&input->mutex);
}

static void text_input_done(void *data, struct zwp_text_input_v3 *zwp_text_input_v3,
        uint32_t serial)
{
    struct wayland_text_input *text_input = data;
    TRACE("data %p, text_input %p, serial %u.\n", data, zwp_text_input_v3, serial);

    pthread_mutex_lock(&text_input->mutex);
    if (text_input->enabled && text_input->context.hwnd &&
        (text_input->delete_before || text_input->delete_after) &&
        text_input->delete_before <= 4000 && text_input->delete_after <= 4000)
        NtUserPostMessage(text_input->focused_hwnd, WM_WAYLAND_EDIT_CONTEXT, text_input->generation,
                          MAKELONG(text_input->delete_before, text_input->delete_after));
    /* Some compositors will send a done event for every commit, regardless of
     * the focus state of the text input. This behavior is arguably out of spec,
     * but otherwise harmless, so just ignore the new state in such cases.
     * Additionally ignore done events that don't actually modify the state. */
    if (text_input->focused_hwnd &&
        (text_input->commit_string ||
         text_input->preedit.cursor_pos != text_input->current_preedit.cursor_pos ||
         !!text_input->preedit.string != !!text_input->current_preedit.string ||
         (text_input->preedit.string && text_input->current_preedit.string &&
          wcscmp(text_input->preedit.string, text_input->current_preedit.string))))
    {
        post_ime_update(text_input->focused_hwnd, text_input->preedit.cursor_pos,
                text_input->preedit.string, text_input->commit_string);
    }
    free(text_input->current_preedit.string);
    text_input->current_preedit = text_input->preedit;
    text_input->preedit.string = NULL;
    wayland_text_input_reset_pending_state(text_input);
    pthread_mutex_unlock(&text_input->mutex);
}

static const struct zwp_text_input_v3_listener text_input_listener =
{
    text_input_enter,
    text_input_leave,
    text_input_preedit_string,
    text_input_commit_string,
    text_input_delete_surrounding_text,
    text_input_done,
};

void wayland_text_input_init(void)
{
    struct wayland_text_input *text_input = &process_wayland.text_input;

    pthread_mutex_lock(&text_input->mutex);
    text_input->zwp_text_input_v3 = zwp_text_input_manager_v3_get_text_input(
            process_wayland.zwp_text_input_manager_v3, process_wayland.seat.wl_seat);
    zwp_text_input_v3_add_listener(text_input->zwp_text_input_v3, &text_input_listener, text_input);
    text_input->enabled = FALSE;
    pthread_mutex_unlock(&text_input->mutex);
};

void wayland_text_input_deinit(void)
{
    struct wayland_text_input *text_input = &process_wayland.text_input;

    pthread_mutex_lock(&text_input->mutex);
    zwp_text_input_v3_destroy(text_input->zwp_text_input_v3);
    text_input->zwp_text_input_v3 = NULL;
    text_input->focused_hwnd = NULL;
    text_input->enabled = FALSE;
    wayland_text_input_reset_all_state(text_input);
    pthread_mutex_unlock(&text_input->mutex);
};

/***********************************************************************
 *      SetIMECompositionRect (WAYLANDDRV.@)
 */
BOOL WAYLAND_SetIMECompositionRect(HWND hwnd, RECT rect)
{
    struct wayland_text_input *text_input = &process_wayland.text_input;
    struct wayland_win_data *data;
    struct wayland_surface *surface;
    RECT surface_rect;
    double left, top, right, bottom;

    TRACE("hwnd %p, rect %s.\n", hwnd, wine_dbgstr_rect(&rect));

    if (process_wayland.primary_manager) wayland_primary_queue(hwnd);

    /* win_data_mutex before text_input->mutex, matching text_input_enter.
     * The reverse order deadlocks against the event thread. */
    if (!(data = wayland_win_data_get(hwnd)))
        return FALSE;

    pthread_mutex_lock(&text_input->mutex);

    if (!text_input->zwp_text_input_v3 || !text_input->enabled || hwnd != text_input->focused_hwnd)
        goto err;

    if (!(surface = data->wayland_surface) || !data->num_ime_children)
        goto err;

    wayland_surface_coords_from_screen(surface, data, rect.left, rect.top, &left, &top);
    wayland_surface_coords_from_screen(surface, data, rect.right, rect.bottom, &right, &bottom);
    SetRect(&surface_rect, round(left), round(top), round(right), round(bottom));

    queue_edit_context(text_input);
    zwp_text_input_v3_set_cursor_rectangle(text_input->zwp_text_input_v3,
            surface_rect.left, surface_rect.top, surface_rect.right - surface_rect.left,
            surface_rect.bottom - surface_rect.top);
    zwp_text_input_v3_commit(text_input->zwp_text_input_v3);

    pthread_mutex_unlock(&text_input->mutex);
    wayland_win_data_release(data);
    return TRUE;

err:
    pthread_mutex_unlock(&text_input->mutex);
    wayland_win_data_release(data);
    return FALSE;
}

BOOL WAYLAND_SetIMEEnabled(HWND hwnd, BOOL enabled)
{
    struct wayland_text_input *text_input = &process_wayland.text_input;
    struct wayland_win_data *hwnd_data, *toplevel_data;
    HWND toplevel;

    toplevel = NtUserGetAncestor(hwnd, GA_ROOT);
    TRACE("hwnd %p, toplevel hwnd %p, enabled %u.\n", hwnd, toplevel, enabled);

    /* win_data_mutex before text_input->mutex, matching text_input_enter.
     * The reverse order deadlocks against the event thread. */
    if (!(hwnd_data = wayland_win_data_get(hwnd)))
        return FALSE;

    if (!(toplevel_data = wayland_win_data_get(toplevel)))
    {
        wayland_win_data_release(hwnd_data);
        return FALSE;
    }

    pthread_mutex_lock(&text_input->mutex);

    if (!text_input->zwp_text_input_v3)
        goto err;

    if (!hwnd_data->ime_enabled && enabled) toplevel_data->num_ime_children++;
    else if (hwnd_data->ime_enabled && !enabled) toplevel_data->num_ime_children--;
    hwnd_data->ime_enabled = enabled;

    if (text_input->focused_hwnd == toplevel)
    {
        if (toplevel_data->num_ime_children) wayland_text_input_ime_enable(text_input);
        else wayland_text_input_ime_disable(text_input);
    }

    pthread_mutex_unlock(&text_input->mutex);
    wayland_win_data_release(toplevel_data);
    wayland_win_data_release(hwnd_data);
    return TRUE;

err:
    pthread_mutex_unlock(&text_input->mutex);
    wayland_win_data_release(toplevel_data);
    wayland_win_data_release(hwnd_data);
    return FALSE;
}
