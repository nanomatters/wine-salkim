/*
 * Wayland clipboard and drag formats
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

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "waylanddrv.h"
#include "shlobj.h"

static int hex_value(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Only local absolute file URIs have a meaning in the current prefix. */
static BOOL decode_file_uri(const char *p, const char *end, char *out)
{
    if (end - p < 6 || strncasecmp(p, "file:/", 6)) return FALSE;
    p += 5;
    if (end - p >= 2 && p[1] == '/')
    {
        p += 2;
        if (end - p >= 10 && !strncasecmp(p, "localhost/", 10)) p += 9;
        if (p == end || *p != '/') return FALSE;
    }
    while (p < end)
    {
        char c = *p++;
        if (c == '?' || c == '#') return FALSE;
        if (c == '%')
        {
            int hi, lo;
            if (end - p < 2 || (hi = hex_value(p[0])) < 0 || (lo = hex_value(p[1])) < 0)
                return FALSE;
            c = hi * 16 + lo;
            p += 2;
        }
        if (!c || c == '\\') return FALSE;
        *out++ = c;
    }
    *out = 0;
    return TRUE;
}

void *wayland_import_files(void *data, size_t size, size_t *ret_size)
{
    const char *p = data, *end = p + size, *line;
    struct wl_array files;
    DROPFILES *drop;
    char *path;
    WCHAR *dst;

    if (!size || size > INT_MAX || !(path = malloc(size + 1))) return NULL;
    wl_array_init(&files);
    if (!wl_array_add(&files, sizeof(*drop))) goto failed;
    while (p < end)
    {
        WCHAR *dos = NULL;
        size_t bytes;

        line = p;
        while (p < end && *p != '\n' && *p != '\r') p++;
        if (decode_file_uri(line, p, path) && !ntdll_get_dos_file_name(path, &dos, FILE_OPEN))
        {
            bytes = (lstrlenW(dos) + 1) * sizeof(WCHAR);
            if (bytes > INT_MAX - files.size || !(dst = wl_array_add(&files, bytes)))
            {
                free(dos);
                goto failed;
            }
            memcpy(dst, dos, bytes);
        }
        free(dos);
        while (p < end && (*p == '\n' || *p == '\r')) p++;
    }
    if (files.size == sizeof(*drop) || !(dst = wl_array_add(&files, sizeof(*dst)))) goto failed;
    *dst = 0;
    drop = files.data;
    *drop = (DROPFILES){.pFiles = sizeof(*drop), .fWide = TRUE};
    *ret_size = files.size;
    free(path);
    return drop;

failed:
    wl_array_release(&files);
    free(path);
    return NULL;
}

static BOOL append_file_uri(struct wl_array *uris, const char *path)
{
    static const char hex[] = "0123456789ABCDEF";
    const unsigned char *p;
    size_t len = strlen(path);
    char *dst, *start;

    if (uris->size > INT_MAX - 9 || len > (INT_MAX - 9 - uris->size) / 3) return FALSE;
    if (!(start = wl_array_add(uris, 9 + len * 3))) return FALSE;
    memcpy(start, "file://", 7);
    dst = start + 7;
    for (p = (const unsigned char *)path; *p; p++)
    {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || strchr("/-._~", *p)) *dst++ = *p;
        else
        {
            *dst++ = '%';
            *dst++ = hex[*p >> 4];
            *dst++ = hex[*p & 15];
        }
    }
    *dst++ = '\r';
    *dst++ = '\n';
    uris->size -= 9 + len * 3 - (dst - start);
    return TRUE;
}

void *wayland_export_files(void *data, size_t size, size_t *ret_size)
{
    const DROPFILES *drop = data;
    const WCHAR *p, *end;
    WCHAR *wide = NULL;
    struct wl_array uris;

    if (size < sizeof(*drop) || size > INT_MAX || drop->pFiles < sizeof(*drop) ||
        drop->pFiles >= size) return NULL;
    size -= drop->pFiles;
    data = (char *)data + drop->pFiles;
    if (drop->fWide)
    {
        if (drop->pFiles % sizeof(WCHAR)) return NULL;
        p = data;
    }
    else
    {
        void *table = NtCurrentTeb()->Peb->AnsiCodePageData;
        CPTABLEINFO cp;
        DWORD bytes;

        if (!(wide = malloc(size * sizeof(WCHAR)))) return NULL;
        if (table) RtlInitCodePageTable(table, &cp);
        if (!table || cp.CodePage == CP_UTF8)
            RtlUTF8ToUnicodeN(wide, size * sizeof(WCHAR), &bytes, data, size);
        else
            RtlCustomCPToUnicodeN(&cp, wide, size * sizeof(WCHAR), &bytes, data, size);
        size = bytes;
        p = wide;
    }
    end = p + size / sizeof(WCHAR);
    wl_array_init(&uris);
    while (p < end && *p)
    {
        const WCHAR *name = p;
        char *path = NULL;

        while (p < end && *p) ++p;
        if (p == end) break;
        if (!ntdll_get_unix_file_name(name, &path, FILE_OPEN) && path[0] == '/' &&
            !append_file_uri(&uris, path))
        {
            free(path);
            goto failed;
        }
        free(path);
        p++;
    }
    if (p == end || !uris.size) goto failed;
    free(wide);
    *ret_size = uris.size;
    return uris.data;

failed:
    wl_array_release(&uris);
    free(wide);
    return NULL;
}
