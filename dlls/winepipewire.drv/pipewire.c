/*
 * PipeWire audio driver for Wine
 *
 * Copyright 2026 M0n7y5
 * Copyright 2026 Erhan Bilgili
 *
 * The WASAPI ring-buffer, timer, clock, volume and packet mechanics in this
 * file are transplanted from Wine's winepulse.drv (pulse.c) and remain under
 * its notice:
 *   Copyright 2011-2012 Maarten Lankhorst
 *   Copyright 2010-2011 Maarten Lankhorst for CodeWeavers
 *   Copyright 2011 Andrew Eikum for CodeWeavers
 *   Copyright 2022 Huw Davies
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
#undef _TIME_BITS /* PipeWire's timespec ABI follows the host library. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE  /* dladdr() */
#endif

#include <stdarg.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <ctype.h>
#include <sys/stat.h>

#ifdef HAVE_UDEV
#include <libudev.h>
#endif

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/json.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"

#include "mmdeviceapi.h"
#include "initguid.h"
#include "audioclient.h"
#include "devpkey.h"

#include "wine/debug.h"
#include "wine/list.h"
#include "wine/unixlib.h"

#include "../mmdevapi/unixlib.h"

#include "mult.h"
#include "surround.h"

WINE_DEFAULT_DEBUG_CHANNEL(pipewire);

#define PW_CHANNELS_MAX 64

/* Constrains driver allocations to the 32-bit address space for WoW64
 * callers; left 0 for native 64-bit processes. */
static ULONG_PTR zero_bits = 0;

/* ExitProcess kills Wine threads before DLL detach, possibly with a PipeWire
 * lock held or its objects partly updated. Leave them for process teardown. */
static BOOL pipewire_is_exiting(HRESULT *result)
{
    if (!ntdll_process_is_exiting()) return FALSE;
    *result = AUDCLNT_E_DEVICE_INVALIDATED;
    return TRUE;
}

/* ----------------------------------------------------------------------
 * Stream and device structures (struct pulse_stream transplant)
 * ---------------------------------------------------------------------- */

struct pipewire_stream
{
    EDataFlow dataflow;

    struct pw_stream *pw;
    struct spa_hook stream_listener;
    struct spa_audio_info_raw info;
    struct surround *surround;
    UINT32 frame_size;
    BOOL pcm_24_in_32; /* Windows stores the valid bits at the high end of S32. */
    UINT32 rate_connected; /* negotiated stream rate; SPA_PROP_rate is absolute vs this */
    char last_error[128]; /* set on ERROR callback; emitted once from Wine path */
    BOOL pending_error;
    BOOL initial_mute_set;
    BOOL invalidated;

    DWORD flags;
    AUDCLNT_SHAREMODE share;
    HANDLE event;
    float vol[PW_CHANNELS_MAX];

    REFERENCE_TIME def_period;
    REFERENCE_TIME duration;
    REFERENCE_TIME latency; /* Fixed at initialization, including frame rounding. */

    INT64 locked; /* Render bytes (negative for wrapping) or capture frames. */
    BOOL started;
    SIZE_T bufsize_frames, real_bufsize_bytes, period_bytes;
    /* render ring bookkeeping: lcl_offs/held track the application side,
     * pa_offs/pa_held track the process-callback reader (field names kept
     * from the pulse.c transplant for diffability).  Both sides run under
     * the pw_thread_loop lock today (process callbacks are dispatched on
     * that loop), so the counters are not concurrently accessed; the
     * atomics on pa_held_bytes are retained only as future-proofing if an
     * RT_PROCESS path returns.  pa_offs_bytes stays plain. */
    SIZE_T lcl_offs_bytes, pa_offs_bytes;
    SIZE_T tmp_buffer_bytes, held_bytes, pa_held_bytes;
    UINT32 render_request_bytes, last_render_request_bytes, failed_render_capacity;
    BYTE *local_buffer, *tmp_buffer;
    void *locked_ptr;
    UINT64 mmdev_period_usec;

    /* capture staging ring: the analogue of PulseAudio's internal record
     * buffer.  The pw_stream process callback (on the main loop thread,
     * lock held) appends raw bytes here; the Wine timer thread slices
     * period-sized ACPackets out of it with QPC timestamps.  Both sides
     * take the loop lock, so cap_held_bytes is not concurrently accessed;
     * the atomics are retained only as future-proofing for RT_PROCESS.
     * cap_read_offs stays plain. */
    BYTE *capture_ring;
    SIZE_T capture_ring_size, cap_read_offs, cap_held_bytes;
    UINT64 capture_written;

    UINT64 clock_lastpos; /* Cached in bytes, independently of the requested clock interface. */
    INT64 clock_written;
    UINT32 underrun_count, overrun_count, bad_buffer_count;
    BOOL underrun_logged, overrun_logged, bad_buffer_logged;

    struct list packet_free_head;
    struct list packet_filled_head;

    char *device;
    struct list entry;          /* g_streams */
    struct list period_entry;
    struct pipewire_period *period;
};

typedef struct _ACPacket
{
    struct list entry;
    UINT64 qpcpos;
    BYTE *data;
    UINT64 devpos;
} ACPacket;

static BOOL capture_packet_offset(SIZE_T buffer_bytes, SIZE_T *offset)
{
    const SIZE_T alignment = TYPE_ALIGNMENT(ACPacket);

    if (buffer_bytes > SIZE_MAX - (alignment - 1)) return FALSE;
    *offset = (buffer_bytes + alignment - 1) & ~(alignment - 1);
    return TRUE;
}

struct pw_phys_device
{
    struct list entry;
    WCHAR *display;
    EndpointFormFactor form;
    UINT channel_mask;
    REFERENCE_TIME min_period, def_period;
    WAVEFORMATEXTENSIBLE fmt;
    unsigned int bus;
    uint16_t vendor, product;
    GUID container;
    char pw_name[];
};

enum { DEVICE_BUS_UNKNOWN, DEVICE_BUS_USB, DEVICE_BUS_PCI };

struct pipewire_period
{
    struct list entry;
    char *device;
    UINT64 period_usec;
    struct list streams;
    HANDLE timer_thread;
    LONG please_quit; /* atomic: release_stream store-release, timer load-acquire */
    struct pipewire_stream *timer_stream;
    UINT64 last_time;
    BOOL grid_valid;
};

/* ----------------------------------------------------------------------
 * Globals
 * ---------------------------------------------------------------------- */

static struct pw_thread_loop *pw_loop_global;
static struct pw_context *pw_ctx;
static struct pw_core *pw_core_global;
static struct spa_hook core_listener;
static BOOL core_listener_added;
static BOOL core_dead;
static int core_last_res;
static char core_last_message[128];
static BOOL core_error_logged;

static struct list g_streams = LIST_INIT(g_streams); /* loop-lock protected */

static pthread_mutex_t pw_init_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t device_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

static NTSTATUS pipewire_stop_endpoint_notifications(void *args);
static void invalidate_removed_streams(void);

static struct list g_render_devices = LIST_INIT(g_render_devices);
static struct list g_capture_devices = LIST_INIT(g_capture_devices);
static struct list active_periods = LIST_INIT(active_periods);
static char g_default_sink[256];
static char g_default_source[256];

/* ----------------------------------------------------------------------
 * Small helpers
 * ---------------------------------------------------------------------- */

/* Safe for TEB-less PW callback threads (no ntdll). */
static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    size_t i;

    if (!dst_size)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    for (i = 0; i + 1 < dst_size && src[i]; i++)
        dst[i] = src[i];
    dst[i] = '\0';
}

static BOOL parse_unsigned(const char *text, unsigned int base, UINT64 limit, UINT64 *value)
{
    char *end;
    unsigned long long parsed;

    if (!text || !isxdigit((unsigned char)*text)) return FALSE;
    errno = 0;
    parsed = strtoull(text, &end, base);
    if (errno || *end || parsed > limit) return FALSE;
    *value = parsed;
    return TRUE;
}

/* frames = round(period * rate / denom); bytes = frames * frame_size.
 * period/rate/denom are unsigned so callers can pass REFERENCE_TIME (hns)
 * or usec without intermediate int narrowing. */
static BOOL calc_period_bytes(UINT64 period, UINT32 rate, UINT32 denom,
                              UINT32 frame_size, SIZE_T *out_bytes)
{
    UINT64 frames;

    if (!period || !rate || !denom || !frame_size)
        return FALSE;
    if (period > (UINT64_MAX - denom / 2) / rate)
        return FALSE;

    frames = (period * (UINT64)rate + denom / 2) / denom;
    if (!frames || frames > (UINT64)SIZE_MAX / frame_size)
        return FALSE;

    *out_bytes = (SIZE_T)(frames * frame_size);
    return TRUE;
}

static char *wstr_to_str(const WCHAR *wstr)
{
    const int len = wcslen(wstr);
    char *str = malloc(len * 3 + 1);
    if (!str) return NULL;
    ntdll_wcstoumbs(wstr, len + 1, str, len * 3 + 1, FALSE);
    return str;
}

/* Validate before UTF-8 conversion; non-ASCII names must not depend on char signedness. */
static char *app_name_from_wstr(const WCHAR *appname)
{
    const WCHAR *w;

    if (!appname)
        return NULL;
    for (w = appname; *w; w++)
        if (*w > ' ')
            return wstr_to_str(appname);
    return NULL;
}

static WCHAR *utf8_to_wstr(const char *s)
{
    size_t len = strlen(s);
    WCHAR *w = malloc((len + 1) * sizeof(WCHAR));
    DWORD n;

    if (!w) return NULL;
    n = ntdll_umbstowcs(s, len, w, len);
    w[n] = '\0';
    return w;
}

/* Like winepulse, prefer shorter labels for games with small device-name buffers. */
static void shorten_device_display(struct pw_phys_device *device, const char *nickname, const char *node_name)
{
    const char *suffix = strrchr(node_name, '.');
    const char *alternatives[] = { nickname, suffix && suffix[1] ? suffix + 1 : node_name };
    WCHAR *display;
    unsigned int i;

    if (!device || wcslen(device->display) <= 62) return;
    for (i = 0; i < ARRAY_SIZE(alternatives); i++)
    {
        if (!alternatives[i] || !*alternatives[i] || !(display = utf8_to_wstr(alternatives[i]))) continue;
        if (wcslen(display) <= 62)
        {
            free(device->display);
            device->display = display;
            return;
        }
        free(display);
    }
}

static struct pipewire_stream *handle_get_stream(stream_handle h)
{
    return (struct pipewire_stream *)(UINT_PTR)h;
}

static UINT spa_format_bytes(enum spa_audio_format f)
{
    switch (f)
    {
    case SPA_AUDIO_FORMAT_U8:
    case SPA_AUDIO_FORMAT_S8:
    case SPA_AUDIO_FORMAT_ULAW:
    case SPA_AUDIO_FORMAT_ALAW:
        return 1;
    case SPA_AUDIO_FORMAT_S16_LE:
        return 2;
    case SPA_AUDIO_FORMAT_S24_LE:
        return 3;
    case SPA_AUDIO_FORMAT_S32_LE:
    case SPA_AUDIO_FORMAT_S24_32_LE:
    case SPA_AUDIO_FORMAT_F32_LE:
        return 4;
    default:
        return 0;
    }
}

static void silence_buffer(enum spa_audio_format format, BYTE *buffer, UINT32 bytes)
{
    BYTE silence;

    switch (format)
    {
    case SPA_AUDIO_FORMAT_U8:   silence = 0x80; break;
    case SPA_AUDIO_FORMAT_ULAW: silence = 0xff; break;
    case SPA_AUDIO_FORMAT_ALAW: silence = 0xd5; break;
    default:                   silence = 0; break;
    }
    memset(buffer, silence, bytes);
}

/* Keep the unused low byte zero in Windows' little-endian 24-in-32 PCM. */
static void clear_unused_sample_bits(const struct pipewire_stream *stream, BYTE *buffer, SIZE_T bytes)
{
    SIZE_T i;

    if (stream->pcm_24_in_32)
        for (i = 0; i < bytes; i += sizeof(INT32))
            buffer[i] = 0;
}

/* copy n bytes out of a byte ring starting at offs, wrapping at ring_size */
static void copy_from_ring(BYTE *dst, const BYTE *ring, SIZE_T ring_size, SIZE_T offs, SIZE_T n)
{
    SIZE_T first = min(n, ring_size - offs);
    memcpy(dst, ring + offs, first);
    if (n > first)
        memcpy(dst + first, ring, n - first);
}

/* Parse {"name":"<value>"} metadata values.  spa_json_str_object_find needs
 * PipeWire 1.4; this uses only the stable spa_json core (verified in 1.0.0). */
static int parse_json_str_field(const char *json, const char *field, char *dst, size_t maxlen)
{
    struct spa_json it[2];
    char key[64];
    const char *val;
    int len, result = -1;
    BOOL matches;

    spa_json_init(&it[0], json, strlen(json));
    if (spa_json_enter_object(&it[0], &it[1]) <= 0)
        return -1;
    while ((len = spa_json_next(&it[1], &val)) > 0)
    {
        if (!spa_json_is_string(val, len))
            return -1;
        matches = spa_json_parse_stringn(val, len, key, sizeof(key)) > 0 && !strcmp(key, field);
        if ((len = spa_json_next(&it[1], &val)) <= 0)
            return -1;
        if (matches)
        {
            if (!spa_json_is_string(val, len) || spa_json_parse_stringn(val, len, dst, maxlen) <= 0)
                return -1;
            result = 0;
        }
        else if (spa_json_is_container(val, len) && spa_json_container_len(&it[1], val, len) <= 0)
            return -1;
    }
    if (len < 0 || it[1].cur == it[1].end || *it[1].cur != '}' || spa_json_next(&it[0], &val))
        return -1;
    return result;
}

/* SPA channel position -> WASAPI speaker bit */
static UINT spa_position_to_mask_bit(uint32_t pos)
{
    switch (pos)
    {
    case SPA_AUDIO_CHANNEL_MONO:
    case SPA_AUDIO_CHANNEL_FC:   return SPEAKER_FRONT_CENTER;
    case SPA_AUDIO_CHANNEL_FL:   return SPEAKER_FRONT_LEFT;
    case SPA_AUDIO_CHANNEL_FR:   return SPEAKER_FRONT_RIGHT;
    case SPA_AUDIO_CHANNEL_LFE:  return SPEAKER_LOW_FREQUENCY;
    case SPA_AUDIO_CHANNEL_RL:   return SPEAKER_BACK_LEFT;
    case SPA_AUDIO_CHANNEL_RR:   return SPEAKER_BACK_RIGHT;
    case SPA_AUDIO_CHANNEL_FLC:  return SPEAKER_FRONT_LEFT_OF_CENTER;
    case SPA_AUDIO_CHANNEL_FRC:  return SPEAKER_FRONT_RIGHT_OF_CENTER;
    case SPA_AUDIO_CHANNEL_RC:   return SPEAKER_BACK_CENTER;
    case SPA_AUDIO_CHANNEL_SL:   return SPEAKER_SIDE_LEFT;
    case SPA_AUDIO_CHANNEL_SR:   return SPEAKER_SIDE_RIGHT;
    case SPA_AUDIO_CHANNEL_TC:   return SPEAKER_TOP_CENTER;
    case SPA_AUDIO_CHANNEL_TFL:  return SPEAKER_TOP_FRONT_LEFT;
    case SPA_AUDIO_CHANNEL_TFC:  return SPEAKER_TOP_FRONT_CENTER;
    case SPA_AUDIO_CHANNEL_TFR:  return SPEAKER_TOP_FRONT_RIGHT;
    case SPA_AUDIO_CHANNEL_TRL:  return SPEAKER_TOP_BACK_LEFT;
    case SPA_AUDIO_CHANNEL_TRC:  return SPEAKER_TOP_BACK_CENTER;
    case SPA_AUDIO_CHANNEL_TRR:  return SPEAKER_TOP_BACK_RIGHT;
    default:                     return 0;
    }
}

static UINT positions_to_mask(const uint32_t *pos, uint32_t channels)
{
    UINT mask = 0, i;
    for (i = 0; i < channels; i++)
        mask |= spa_position_to_mask_bit(pos[i]);
    return mask;
}

/* WASAPI speaker bit index -> SPA channel position (inverse table) */
static const uint32_t spa_pos_from_wfx[] = {
    SPA_AUDIO_CHANNEL_FL,   /* SPEAKER_FRONT_LEFT */
    SPA_AUDIO_CHANNEL_FR,   /* SPEAKER_FRONT_RIGHT */
    SPA_AUDIO_CHANNEL_FC,   /* SPEAKER_FRONT_CENTER */
    SPA_AUDIO_CHANNEL_LFE,  /* SPEAKER_LOW_FREQUENCY */
    SPA_AUDIO_CHANNEL_RL,   /* SPEAKER_BACK_LEFT */
    SPA_AUDIO_CHANNEL_RR,   /* SPEAKER_BACK_RIGHT */
    SPA_AUDIO_CHANNEL_FLC,  /* SPEAKER_FRONT_LEFT_OF_CENTER */
    SPA_AUDIO_CHANNEL_FRC,  /* SPEAKER_FRONT_RIGHT_OF_CENTER */
    SPA_AUDIO_CHANNEL_RC,   /* SPEAKER_BACK_CENTER */
    SPA_AUDIO_CHANNEL_SL,   /* SPEAKER_SIDE_LEFT */
    SPA_AUDIO_CHANNEL_SR,   /* SPEAKER_SIDE_RIGHT */
    SPA_AUDIO_CHANNEL_TC,   /* SPEAKER_TOP_CENTER */
    SPA_AUDIO_CHANNEL_TFL,  /* SPEAKER_TOP_FRONT_LEFT */
    SPA_AUDIO_CHANNEL_TFC,  /* SPEAKER_TOP_FRONT_CENTER */
    SPA_AUDIO_CHANNEL_TFR,  /* SPEAKER_TOP_FRONT_RIGHT */
    SPA_AUDIO_CHANNEL_TRL,  /* SPEAKER_TOP_BACK_LEFT */
    SPA_AUDIO_CHANNEL_TRC,  /* SPEAKER_TOP_BACK_CENTER */
    SPA_AUDIO_CHANNEL_TRR,  /* SPEAKER_TOP_BACK_RIGHT */
};

static UINT get_channel_mask(unsigned int channels)
{
    switch (channels)
    {
    case 0:  return 0;
    case 1:  return KSAUDIO_SPEAKER_MONO;
    case 2:  return KSAUDIO_SPEAKER_STEREO;
    case 3:  return KSAUDIO_SPEAKER_STEREO | SPEAKER_LOW_FREQUENCY;
    case 4:  return KSAUDIO_SPEAKER_QUAD;
    case 5:  return KSAUDIO_SPEAKER_QUAD | SPEAKER_LOW_FREQUENCY;
    case 6:  return KSAUDIO_SPEAKER_5POINT1;
    case 7:  return KSAUDIO_SPEAKER_5POINT1 | SPEAKER_BACK_CENTER;
    case 8:  return KSAUDIO_SPEAKER_7POINT1_SURROUND;
    }
    FIXME("Unknown speaker configuration: %u\n", channels);
    return 0;
}

/* find the nearest Windows-reportable channel configuration that is a
 * superset of the given speakers (transplant of pulse convert_channel_map) */
static void convert_channel_map(uint32_t channels, UINT mask, WAVEFORMATEXTENSIBLE *fmt)
{
    if (channels == 1)
    {
        fmt->Format.nChannels = 1;
        fmt->dwChannelMask = mask;
        return;
    }
    if (channels <= 2 && (mask & ~KSAUDIO_SPEAKER_STEREO) == 0)
    {
        fmt->Format.nChannels = 2;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_STEREO;
        return;
    }
    if (channels <= 4 && (mask & ~KSAUDIO_SPEAKER_QUAD) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_QUAD;
        return;
    }
    if (channels <= 4 && (mask & ~KSAUDIO_SPEAKER_SURROUND) == 0)
    {
        fmt->Format.nChannels = 4;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_SURROUND;
        return;
    }
    if (channels <= 6 && (mask & ~KSAUDIO_SPEAKER_5POINT1) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
        return;
    }
    if (channels <= 6 && (mask & ~KSAUDIO_SPEAKER_5POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 6;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_5POINT1_SURROUND;
        return;
    }
    if (channels <= 8 && (mask & ~KSAUDIO_SPEAKER_7POINT1) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1;
        return;
    }
    if (channels <= 8 && (mask & ~KSAUDIO_SPEAKER_7POINT1_SURROUND) == 0)
    {
        fmt->Format.nChannels = 8;
        fmt->dwChannelMask = KSAUDIO_SPEAKER_7POINT1_SURROUND;
        return;
    }
    fmt->Format.nChannels = channels;
    fmt->dwChannelMask = mask;
}

static BOOL build_format(WAVEFORMATEXTENSIBLE *fmt, uint32_t rate, uint32_t channels, UINT mask)
{
    WAVEFORMATEX *wfx = &fmt->Format;

    wfx->wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wfx->cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    convert_channel_map(channels, mask, fmt);
    wfx->wBitsPerSample = 32;
    wfx->nSamplesPerSec = rate ? rate : 48000;
    wfx->nBlockAlign = wfx->nChannels * wfx->wBitsPerSample / 8;
    if (!wfx->nBlockAlign || wfx->nSamplesPerSec > UINT32_MAX / wfx->nBlockAlign)
        return FALSE;
    wfx->nAvgBytesPerSec = wfx->nSamplesPerSec * wfx->nBlockAlign;
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return TRUE;
}

static struct pw_phys_device *add_device(struct list *list, const char *pw_name, const char *display,
                                         EndpointFormFactor form, uint32_t rate, uint32_t channels, UINT mask,
                                         REFERENCE_TIME def_period, REFERENCE_TIME min_period)
{
    size_t len = strlen(pw_name);
    struct pw_phys_device *dev;

    LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
        if (!strcmp(dev->pw_name, pw_name)) return NULL;
    dev = calloc(1, sizeof(*dev) + len + 1);
    if (!dev)
        return NULL;
    if (!(dev->display = utf8_to_wstr(display)))
    {
        free(dev);
        return NULL;
    }
    dev->form = form;
    if (!build_format(&dev->fmt, rate, channels, mask))
    {
        free(dev->display);
        free(dev);
        return NULL;
    }
    dev->channel_mask = dev->fmt.dwChannelMask;
    dev->def_period = def_period;
    dev->min_period = min_period;
    memcpy(dev->pw_name, pw_name, len + 1);
    list_add_tail(list, &dev->entry);
    TRACE("%s (%s) channels=%u mask=%#x\n", debugstr_w(dev->display), pw_name,
          dev->fmt.Format.nChannels, dev->channel_mask);
    return dev;
}

static void free_device_list(struct list *list)
{
    struct pw_phys_device *dev, *next;

    LIST_FOR_EACH_ENTRY_SAFE(dev, next, list, struct pw_phys_device, entry)
    {
        list_remove(&dev->entry);
        free(dev->display);
        free(dev);
    }
}

static void free_device_lists(void)
{
    pthread_mutex_lock(&device_cache_mutex);
    free_device_list(&g_render_devices);
    free_device_list(&g_capture_devices);
    pthread_mutex_unlock(&device_cache_mutex);
}

/* ----------------------------------------------------------------------
 * Process attach / detach
 * ---------------------------------------------------------------------- */

static BOOL plugin_file_usable(const char *path)
{
    unsigned char ident[5];
    struct stat st;
    int fd, n;

    if ((fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK)) < 0)
        return FALSE;
    n = !fstat(fd, &st) && S_ISREG(st.st_mode) ? read(fd, ident, sizeof(ident)) : -1;
    close(fd);
    if (n != (int)sizeof(ident) || memcmp(ident, "\x7f""ELF", 4))
        return FALSE;
    return ident[4] == (sizeof(void *) == 8 ? 2 : 1); /* ELFCLASS64 : ELFCLASS32 */
}

static BOOL plugin_dir_usable(const char *dir, const char *plugin)
{
    char path[PATH_MAX + 64];
    int len;

    len = snprintf(path, sizeof(path), "%s/%s", dir, plugin);
    if (len < 0 || len >= (int)sizeof(path))
        return FALSE;
    return plugin_file_usable(path);
}

static BOOL plugin_paths_usable(const char *paths, const char *plugin)
{
    char dir[PATH_MAX];
    size_t len;

    while (paths && *paths)
    {
        len = strcspn(paths, ":");
        if (len && len < sizeof(dir))
        {
            memcpy(dir, paths, len);
            dir[len] = 0;
            if (plugin_dir_usable(dir, plugin)) return TRUE;
        }
        paths += len;
        if (*paths) ++paths;
    }
    return FALSE;
}

/* SPA and module overrides both accept colon-separated search paths. */
static BOOL spa_plugin_dir_usable(const char *paths)
{
    return plugin_paths_usable(paths, "support/libspa-support.so");
}

/* Containers (Steam pressure-vessel) import libpipewire from the host but its
 * compiled-in SPA plugin path does not exist inside the container, so
 * pw_loop_new() fails with "can't make support.system handle".  The plugins
 * live in the same libdir as the loaded library and match its architecture, so
 * derive the path from the loaded object.  A different-architecture parent (a
 * 32-bit launcher spawning a 64-bit game) also leaks its own SPA_PLUGIN_DIR
 * through the environment; drop such an inherited value and re-derive ours. */
static void pipewire_set_plugin_dirs(void)
{
    Dl_info info;
    char libdir[PATH_MAX], path[PATH_MAX + 64], *sep;
    const char *existing = getenv("SPA_PLUGIN_DIR");
    BOOL keep_spa = FALSE;

    if (existing)
    {
        if (spa_plugin_dir_usable(existing))
        {
            TRACE("keeping SPA_PLUGIN_DIR %s\n", existing);
            keep_spa = TRUE;
        }
        else
        {
            WARN("inherited SPA_PLUGIN_DIR %s is not loadable by this process; re-deriving\n", existing);
            unsetenv("SPA_PLUGIN_DIR");
        }
    }

    if (!dladdr((void *)pw_init, &info) || !info.dli_fname)
    {
        WARN("cannot locate the loaded libpipewire; leaving SPA_PLUGIN_DIR unset\n");
        return;
    }
    if (!realpath(info.dli_fname, libdir))
    {
        WARN("cannot resolve libpipewire path %s; leaving SPA_PLUGIN_DIR unset\n", info.dli_fname);
        return;
    }
    if (!(sep = strrchr(libdir, '/')))
        return;
    *sep = 0;

    if (!keep_spa)
    {
        snprintf(path, sizeof(path), "%s/spa-0.2", libdir);
        if (!spa_plugin_dir_usable(path))
        {
            WARN("no SPA support plugin at %s; leaving SPA_PLUGIN_DIR unset\n", path);
            return;
        }
        setenv("SPA_PLUGIN_DIR", path, 1);
    }
    existing = getenv("PIPEWIRE_MODULE_DIR");
    snprintf(path, sizeof(path), "%s/pipewire-0.3", libdir);
    if ((!existing || !plugin_paths_usable(existing, "libpipewire-module-protocol-native.so")) &&
        plugin_dir_usable(path, "libpipewire-module-protocol-native.so"))
        setenv("PIPEWIRE_MODULE_DIR", path, 1);
    TRACE("derived SPA plugin dir from %s\n", libdir);
}

static NTSTATUS pipewire_process_attach(void *args)
{
    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pthread_mutex_lock(&pw_init_mutex);
    pipewire_set_plugin_dirs();
    pw_init(NULL, NULL);
    pthread_mutex_unlock(&pw_init_mutex);
    TRACE("PipeWire %s, header %s\n", pw_get_library_version(), pw_get_headers_version());
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_process_detach(void *args)
{
    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pipewire_stop_endpoint_notifications(NULL);
    /* main_loop_stop tears down the library after stopping the native loop.
     * Do not unload PipeWire modules while that thread is still running. */
    free_device_lists();
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Connection / main loop
 * ---------------------------------------------------------------------- */

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    /* Runs on the PipeWire loop thread: pw API only, no ntdll/Wine calls. */
    if (id == PW_ID_CORE)
    {
        core_dead = TRUE;
        core_last_res = res;
        copy_cstr(core_last_message, sizeof(core_last_message), message);
        core_error_logged = FALSE;
        if (pw_loop_global)
            pw_thread_loop_signal(pw_loop_global, false);
    }
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

/* Called with the loop lock held. */
static HRESULT pipewire_connect(const WCHAR *appname)
{
    struct pw_properties *props = NULL;
    char *app;

    if (pw_core_global && !core_dead)
        return S_OK;

    if (pw_core_global)
    {
        /* Existing streams still hold pw_stream objects on this core.
         * Destroy those objects under the loop lock and mark the Wine-side
         * streams invalidated so a fresh core can be opened for new clients.
         * The app recovers by releasing the old IAudioClient after creating
         * its replacement (standard device-lost order). */
        if (!list_empty(&g_streams))
        {
            struct pipewire_stream *stream;
            unsigned int n = 0;

            LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
                n++;
            if (!core_error_logged)
            {
                WARN("core dead (res %d: %s): invalidating %u live stream(s) and reconnecting.\n",
                     core_last_res, debugstr_a(core_last_message[0] ? core_last_message : NULL),
                     n);
                core_error_logged = TRUE;
            }
            LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
            {
                if (!stream->pw)
                    continue;
                spa_hook_remove(&stream->stream_listener);
                pw_stream_destroy(stream->pw);
                stream->pw = NULL;
                copy_cstr(stream->last_error, sizeof(stream->last_error), "core connection lost");
                stream->pending_error = TRUE;
            }
        }
        else if (!core_error_logged && core_dead)
        {
            WARN("reconnecting after core error (res %d: %s).\n",
                 core_last_res, debugstr_a(core_last_message[0] ? core_last_message : NULL));
            core_error_logged = TRUE;
        }

        if (core_listener_added)
        {
            spa_hook_remove(&core_listener);
            core_listener_added = FALSE;
        }
        pw_core_disconnect(pw_core_global);
        pw_core_global = NULL;
    }
    core_dead = FALSE;
    core_last_res = 0;
    core_last_message[0] = '\0';
    core_error_logged = FALSE;

    if ((app = app_name_from_wstr(appname)))
    {
        props = pw_properties_new(PW_KEY_APP_NAME, app, NULL);
        free(app);
    }
    if (!(pw_core_global = pw_context_connect(pw_ctx, props, 0)))
    {
        WARN("pw_context_connect failed\n");
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }
    pw_core_add_listener(pw_core_global, &core_listener, &core_events, NULL);
    core_listener_added = TRUE;
    return S_OK;
}

static NTSTATUS pipewire_main_loop_start(void *args)
{
    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pthread_mutex_lock(&pw_init_mutex);
    if (pw_loop_global)
        goto out;

    if (!(pw_loop_global = pw_thread_loop_new("winepipewire", NULL)))
    {
        ERR("pw_thread_loop_new failed; SPA plugins may be missing "
            "(set SPA_PLUGIN_DIR to the directory containing spa-0.2).\n");
        goto out;
    }
    if (!(pw_ctx = pw_context_new(pw_thread_loop_get_loop(pw_loop_global), NULL, 0)))
    {
        ERR("pw_context_new failed\n");
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
        goto out;
    }
    if (pw_thread_loop_start(pw_loop_global) < 0)
    {
        ERR("pw_thread_loop_start failed\n");
        pw_context_destroy(pw_ctx);
        pw_ctx = NULL;
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
    }

out:
    pthread_mutex_unlock(&pw_init_mutex);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_main_loop_stop(void *args)
{
    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pipewire_stop_endpoint_notifications(NULL);
    pthread_mutex_lock(&pw_init_mutex);
    if (pw_loop_global)
    {
        pw_thread_loop_lock(pw_loop_global);
        if (pw_core_global)
        {
            if (core_listener_added)
            {
                spa_hook_remove(&core_listener);
                core_listener_added = FALSE;
            }
            pw_core_disconnect(pw_core_global);
            pw_core_global = NULL;
        }
        pw_thread_loop_unlock(pw_loop_global);
        pw_thread_loop_stop(pw_loop_global);
        if (pw_ctx)
        {
            pw_context_destroy(pw_ctx);
            pw_ctx = NULL;
        }
        pw_thread_loop_destroy(pw_loop_global);
        pw_loop_global = NULL;
    }
    pw_deinit();
    pthread_mutex_unlock(&pw_init_mutex);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Probe: device enumeration, defaults, formats (test_connect)
 *
 * All registry / node / metadata / core callbacks below run on the probe
 * thread loop's own (foreign) thread.  They may only call libc, spa and pw
 * APIs -- never ntdll/Wine (no TRACE).  Strings are kept as UTF-8 and
 * converted to UTF-16 later, on the unix-call thread.
 * ---------------------------------------------------------------------- */

struct probe_node
{
    struct probe *probe;
    struct list entry;
    uint32_t id;
    EDataFlow flow;
    char *node_name;
    char *display;
    char *nickname;
    struct pw_node *proxy;
    struct spa_hook listener;
    uint32_t channels;
    uint32_t position[SPA_AUDIO_MAX_CHANNELS];
    int have_format;
    struct spa_audio_info_raw active_format;
    uint32_t device_id;
};

struct probe_device
{
    struct probe *probe;
    struct list entry;
    uint32_t id;
    struct pw_device *proxy;
    struct spa_hook listener;
    struct pw_device_info *info;
};

struct probe
{
    struct pw_thread_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_listener;
    struct spa_hook registry_listener;
    int sync_seq;
    BOOL sync_done;
    struct list nodes;
    struct list devices;
    struct pw_metadata *meta_default;
    struct pw_metadata *meta_settings;
    uint32_t meta_default_id, meta_settings_id;
    struct spa_hook meta_default_listener;
    struct spa_hook meta_settings_listener;
    char default_sink[256];
    char default_source[256];
    uint32_t clock_rate;
    uint32_t force_rate;
    uint32_t min_quantum;
    uint32_t force_quantum;
    BOOL core_error;
    BOOL watching, stopped, loop_started, disconnected, incomplete, interrupted;
    unsigned int changes, waiters;
};

static pthread_mutex_t endpoint_monitor_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct probe *endpoint_monitor;

static void probe_changed(struct probe *p, unsigned int changes)
{
    if (!p || !p->watching) return;
    p->changes |= changes;
    pw_thread_loop_signal(p->loop, false);
}

static void update_probe_string(struct probe_node *node, char **target, const char *value)
{
    char *copy;

    if (!value || (*target && !strcmp(*target, value))) return;
    if (!(copy = strdup(value)))
    {
        if (node->probe) node->probe->incomplete = TRUE;
        probe_changed(node->probe, ENDPOINT_CHANGE_DEVICES);
        return;
    }
    free(*target);
    *target = copy;
    probe_changed(node->probe, ENDPOINT_CHANGE_DEVICES);
}

static void on_probe_node_param(void *data, int seq, uint32_t id, uint32_t index,
                                uint32_t next, const struct spa_pod *param)
{
    struct probe_node *pn = data;
    struct spa_audio_info_raw info;
    uint32_t media_type, media_subtype;

    if (id != SPA_PARAM_EnumFormat && id != SPA_PARAM_Format)
        return;
    if (id == SPA_PARAM_Format)
    {
        spa_zero(pn->active_format);
        probe_changed(pn->probe, ENDPOINT_CHANGE_DEVICES);
    }
    if (!param) return;
    if (id == SPA_PARAM_Format && (spa_format_parse(param, &media_type, &media_subtype) < 0 ||
                                   media_type != SPA_MEDIA_TYPE_audio || media_subtype != SPA_MEDIA_SUBTYPE_raw))
        return;
    spa_zero(info);
    if (spa_format_audio_raw_parse(param, &info) < 0)
        return;
    if (info.channels < 1 || info.channels > SPA_AUDIO_MAX_CHANNELS)
        return;
    if (id == SPA_PARAM_Format)
    {
        WAVEFORMATEXTENSIBLE format;

        /* The running configuration is stronger evidence than advertised
         * surround capabilities. Keep EnumFormat separately for idle nodes. */
        if (info.rate > INT_MAX || (info.rate && !build_format(&format, info.rate, info.channels,
                                                              positions_to_mask(info.position, info.channels))))
            info.rate = 0;
        pn->active_format = info;
        return;
    }
    /* Keep the configuration with the most channels: best surround coverage. */
    if (!pn->have_format || info.channels > pn->channels)
    {
        pn->channels = info.channels;
        memcpy(pn->position, info.position, sizeof(info.position));
        pn->have_format = 1;
        probe_changed(pn->probe, ENDPOINT_CHANGE_DEVICES);
    }
}

static void on_probe_node_info(void *data, const struct pw_node_info *info)
{
    struct probe_node *pn = data;
    unsigned int i;

    if ((info->change_mask & PW_NODE_CHANGE_MASK_PROPS) && info->props)
    {
        update_probe_string(pn, &pn->node_name, spa_dict_lookup(info->props, PW_KEY_NODE_NAME));
        update_probe_string(pn, &pn->display, spa_dict_lookup(info->props, PW_KEY_NODE_DESCRIPTION));
        update_probe_string(pn, &pn->nickname, spa_dict_lookup(info->props, PW_KEY_NODE_NICK));
    }
    if (!(info->change_mask & PW_NODE_CHANGE_MASK_PARAMS)) return;
    for (i = 0; i < info->n_params; ++i)
    {
        if (info->params[i].id != SPA_PARAM_Format || !(info->params[i].flags & SPA_PARAM_INFO_READ))
            continue;
        /* Do not query unsupported parameters: not every node exposes Format. */
        if (pw_node_enum_params(pn->proxy, 0, SPA_PARAM_Format, 0, UINT32_MAX, NULL) >= 0)
            return;
        break;
    }
    if (pn->active_format.channels)
    {
        spa_zero(pn->active_format);
        probe_changed(pn->probe, ENDPOINT_CHANGE_DEVICES);
    }
}

static const struct pw_node_events probe_node_events = {
    PW_VERSION_NODE_EVENTS,
    .info = on_probe_node_info,
    .param = on_probe_node_param,
};

static void on_probe_device_info(void *data, const struct pw_device_info *info)
{
    struct probe_device *device = data;

    device->info = pw_device_info_update(device->info, info);
    if (info->change_mask & PW_DEVICE_CHANGE_MASK_PROPS)
        probe_changed(device->probe, ENDPOINT_CHANGE_DEVICES);
}

static const struct pw_device_events probe_device_events = {
    PW_VERSION_DEVICE_EVENTS,
    .info = on_probe_device_info,
};

static void release_probe_device(struct probe_device *device)
{
    if (device->proxy)
    {
        spa_hook_remove(&device->listener);
        pw_proxy_destroy((struct pw_proxy *)device->proxy);
    }
    if (device->info) pw_device_info_free(device->info);
    list_remove(&device->entry);
    free(device);
}

static void release_probe_node(struct probe_node *node)
{
    if (node->proxy)
    {
        spa_hook_remove(&node->listener);
        pw_proxy_destroy((struct pw_proxy *)node->proxy);
    }
    list_remove(&node->entry);
    free(node->node_name);
    free(node->display);
    free(node->nickname);
    free(node);
}

static int on_probe_metadata_property(void *data, uint32_t subject, const char *key,
                                      const char *type, const char *value)
{
    struct probe *p = data;
    char old[sizeof(p->default_sink)];
    char *dst;
    unsigned int change;

    if (subject != PW_ID_CORE)
        return 0;
    if (!key)
    {
        change = (p->default_sink[0] ? ENDPOINT_CHANGE_DEFAULT_RENDER : 0) |
                 (p->default_source[0] ? ENDPOINT_CHANGE_DEFAULT_CAPTURE : 0);
        p->default_sink[0] = p->default_source[0] = 0;
        if (change) probe_changed(p, change);
        return 0;
    }
    if (!strcmp(key, "default.audio.sink"))
        dst = p->default_sink;
    else if (!strcmp(key, "default.audio.source"))
        dst = p->default_source;
    else
        return 0;
    copy_cstr(old, sizeof(old), dst);
    if (!value || parse_json_str_field(value, "name", dst, sizeof(p->default_sink)) < 0)
        dst[0] = 0;
    if (strcmp(old, dst))
        probe_changed(p, dst == p->default_sink ? ENDPOINT_CHANGE_DEFAULT_RENDER : ENDPOINT_CHANGE_DEFAULT_CAPTURE);
    return 0;
}

static const struct pw_metadata_events probe_metadata_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_probe_metadata_property,
};

static int on_probe_settings_property(void *data, uint32_t subject, const char *key,
                                      const char *type, const char *value)
{
    struct probe *p = data;
    uint32_t *setting;
    UINT64 value64;
    UINT64 limit;

    if (subject != PW_ID_CORE)
        return 0;
    if (!key)
    {
        if (p->clock_rate || p->force_rate || p->min_quantum || p->force_quantum)
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
        p->clock_rate = p->force_rate = p->min_quantum = p->force_quantum = 0;
        return 0;
    }
    if (!strcmp(key, "clock.force-rate")) setting = &p->force_rate;
    else if (!strcmp(key, "clock.rate")) setting = &p->clock_rate;
    else if (!strcmp(key, "clock.force-quantum")) setting = &p->force_quantum;
    else if (!strcmp(key, "clock.min-quantum")) setting = &p->min_quantum;
    else return 0;

    /* SPA raw format rates are represented by signed integer pods. */
    limit = setting == &p->clock_rate || setting == &p->force_rate ? INT32_MAX : UINT32_MAX;
    value64 = parse_unsigned(value, 10, limit, &value64) ? value64 : 0;
    if (*setting != value64) probe_changed(p, ENDPOINT_CHANGE_DEVICES);
    *setting = value64;
    return 0;
}

static const struct pw_metadata_events probe_settings_events = {
    PW_VERSION_METADATA_EVENTS,
    .property = on_probe_settings_property,
};

static BOOL get_node_flow(const char *media_class, EDataFlow *flow)
{
    if (!media_class) return FALSE;
    if (!strcmp(media_class, "Audio/Sink")) *flow = eRender;
    else if (!strcmp(media_class, "Audio/Source") || !strcmp(media_class, "Audio/Source/Virtual"))
        *flow = eCapture;
    else if (!strcmp(media_class, "Audio/Duplex")) *flow = eAll;
    else return FALSE;
    return TRUE;
}

static void on_probe_registry_global(void *data, uint32_t id, uint32_t permissions,
                                      const char *type, uint32_t version,
                                      const struct spa_dict *props)
{
    struct probe *p = data;

    if (!type || !props)
        return;

    if (!strcmp(type, PW_TYPE_INTERFACE_Node))
    {
        const char *media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char *node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
        struct probe_node *pn;
        EDataFlow flow;
        UINT64 device_id;

        if (!get_node_flow(media_class, &flow) || !node_name || !node_name[0])
            return;

        if (!(pn = calloc(1, sizeof(*pn))))
        {
            p->incomplete = TRUE;
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
            return;
        }
        pn->probe = p;
        pn->id = id;
        pn->device_id = parse_unsigned(spa_dict_lookup(props, PW_KEY_DEVICE_ID), 10, UINT32_MAX,
                                       &device_id) ? device_id : SPA_ID_INVALID;
        pn->flow = flow;
        pn->node_name = strdup(node_name);
        pn->display = strdup(desc ? desc : (nick ? nick : node_name));
        pn->nickname = nick ? strdup(nick) : NULL;
        if (!pn->node_name || !pn->display)
        {
            free(pn->node_name);
            free(pn->display);
            free(pn->nickname);
            free(pn);
            p->incomplete = TRUE;
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
            return;
        }
        list_add_tail(&p->nodes, &pn->entry);
        probe_changed(p, ENDPOINT_CHANGE_DEVICES);

        /* Bind the node and ask for its supported formats so we can report
         * the real channel layout.  The param events arrive during the sync
         * round-trips below. */
        pn->proxy = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0);
        if (pn->proxy)
        {
            pw_node_add_listener(pn->proxy, &pn->listener, &probe_node_events, pn);
            pw_node_enum_params(pn->proxy, 0, SPA_PARAM_EnumFormat, 0, UINT32_MAX, NULL);
        }
    }
    else if (!strcmp(type, PW_TYPE_INTERFACE_Device))
    {
        struct probe_device *device;

        if (!(device = calloc(1, sizeof(*device))))
        {
            p->incomplete = TRUE;
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
            return;
        }
        device->probe = p;
        device->id = id;
        list_add_tail(&p->devices, &device->entry);
        device->proxy = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Device,
                                         min(version, PW_VERSION_DEVICE), 0);
        if (device->proxy)
            pw_device_add_listener(device->proxy, &device->listener, &probe_device_events, device);
    }
    else if (!strcmp(type, PW_TYPE_INTERFACE_Metadata))
    {
        const char *name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
        if (!name)
            return;
        if (!strcmp(name, "default") && !p->meta_default)
        {
            p->meta_default = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Metadata,
                                               PW_VERSION_METADATA, 0);
            if (p->meta_default)
            {
                p->meta_default_id = id;
                pw_metadata_add_listener(p->meta_default, &p->meta_default_listener,
                                         &probe_metadata_events, p);
            }
        }
        else if (!strcmp(name, "settings") && !p->meta_settings)
        {
            p->meta_settings = pw_registry_bind(p->registry, id, PW_TYPE_INTERFACE_Metadata,
                                                PW_VERSION_METADATA, 0);
            if (p->meta_settings)
            {
                p->meta_settings_id = id;
                pw_metadata_add_listener(p->meta_settings, &p->meta_settings_listener,
                                         &probe_settings_events, p);
            }
        }
    }
}

static void on_probe_registry_global_remove(void *data, uint32_t id)
{
    struct probe *p = data;
    struct probe_node *node;
    struct probe_device *device;

    LIST_FOR_EACH_ENTRY(node, &p->nodes, struct probe_node, entry)
        if (node->id == id)
        {
            release_probe_node(node);
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
            break;
        }
    LIST_FOR_EACH_ENTRY(device, &p->devices, struct probe_device, entry)
        if (device->id == id)
        {
            release_probe_device(device);
            probe_changed(p, ENDPOINT_CHANGE_DEVICES);
            break;
        }
    if (p->meta_default && p->meta_default_id == id)
    {
        spa_hook_remove(&p->meta_default_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_default);
        p->meta_default = NULL;
        on_probe_metadata_property(p, PW_ID_CORE, NULL, NULL, NULL);
    }
    if (p->meta_settings && p->meta_settings_id == id)
    {
        spa_hook_remove(&p->meta_settings_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_settings);
        p->meta_settings = NULL;
        on_probe_settings_property(p, PW_ID_CORE, NULL, NULL, NULL);
    }
}

static const struct pw_registry_events probe_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_probe_registry_global,
    .global_remove = on_probe_registry_global_remove,
};

static void on_probe_core_done(void *data, uint32_t id, int seq)
{
    struct probe *p = data;
    if (id == PW_ID_CORE && seq == p->sync_seq)
    {
        p->sync_done = TRUE;
        pw_thread_loop_signal(p->loop, false);
    }
}

static void on_probe_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    /* Runs on the PipeWire loop thread: pw API only, no ntdll/Wine calls. */
    struct probe *p = data;
    if (id == PW_ID_CORE)
    {
        p->core_error = TRUE;
        pw_thread_loop_signal(p->loop, false);
    }
}

static const struct pw_core_events probe_core_events = {
    PW_VERSION_CORE_EVENTS,
    .done = on_probe_core_done,
    .error = on_probe_core_error,
};

/* Round-trip the core; must be called with the loop lock held. */
static BOOL probe_roundtrip(struct probe *p)
{
    struct timespec deadline;

    if (p->core_error) return FALSE;
    p->sync_done = FALSE;
    p->sync_seq = pw_core_sync(p->core, PW_ID_CORE, p->sync_seq);
    if (p->sync_seq < 0 || pw_thread_loop_get_time(p->loop, &deadline, 2 * SPA_NSEC_PER_SEC) < 0)
        return FALSE;
    while (!p->sync_done && !p->core_error)
        if (pw_thread_loop_timed_wait_full(p->loop, &deadline) < 0) return FALSE;
    return !p->core_error;
}

/* Synthetic default endpoint (empty pw_name -> session manager
 * default routing).  When the default node is known, mirror its format so
 * the default endpoint advertises the real speaker layout. */
static const char surround_device[] = "winepipewire:virtual-surround";

static BOOL add_default_device(struct list *list, EndpointFormFactor form, const char *match,
                               uint32_t rate, REFERENCE_TIME def_period, REFERENCE_TIME min_period)
{
    struct pw_phys_device *dev, *def_src = NULL, *def;

    if (match[0])
    {
        LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
            if (!strcmp(dev->pw_name, match)) { def_src = dev; break; }
    }
    if (!(def = calloc(1, sizeof(*def) + 1)))
        return FALSE;
    if (!(def->display = utf8_to_wstr(form == Speakers ? "PipeWire Output" : "PipeWire Input")))
    {
        free(def);
        return FALSE;
    }
    def->pw_name[0] = '\0';
    def->form = form;
    def->def_period = def_period;
    def->min_period = min_period;
    if (def_src)
    {
        def->fmt = def_src->fmt;
        def->channel_mask = def_src->channel_mask;
    }
    else
    {
        if (!build_format(&def->fmt, rate, 2, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT))
        {
            free(def->display);
            free(def);
            return FALSE;
        }
        def->channel_mask = def->fmt.dwChannelMask;
    }
    list_add_head(list, &def->entry);

    /* A separate endpoint keeps the stereo alias, its saved speaker mask and
     * all named hardware devices unchanged for other clients in this prefix. */
    if (form == Speakers && def_src && def_src->channel_mask == KSAUDIO_SPEAKER_STEREO)
    {
        const char *enabled = getenv("WINE_PIPEWIRE_VIRTUAL_SURROUND");

        if (enabled && !strcmp(enabled, "1"))
        {
            dev = add_device(list, surround_device, "PipeWire Headphones (Virtual 7.1)", Headphones,
                             48000, 8, KSAUDIO_SPEAKER_7POINT1_SURROUND, def_period, min_period);
            if (dev)
            {
                list_remove(&dev->entry);
                list_add_head(list, &dev->entry);
            }
        }
    }
    return TRUE;
}

/* Use winebus's USB-parent identity so the audio and HID siblings share a container. */
static void get_usb_container(const char *path, GUID *container)
{
#ifdef HAVE_UDEV
    struct udev *context;
    struct udev_device *audio, *usb;
    char syspath[PATH_MAX];
    const char *product;
    unsigned int vid, pid, revision;
    UINT64 initialized = 0, bus = 0, address = 0;

    if (!path) return;
    if (strncmp(path, "/sys/", 5))
    {
        if (strncmp(path, "/devices/", 9) || snprintf(syspath, sizeof(syspath), "/sys%s", path)
                >= (int)sizeof(syspath)) return;
        path = syspath;
    }
    if (!(context = udev_new())) return;
    if ((audio = udev_device_new_from_syspath(context, path)))
    {
        usb = udev_device_get_parent_with_subsystem_devtype(audio, "usb", "usb_device");
        if (usb && (product = udev_device_get_property_value(usb, "PRODUCT"))
                && sscanf(product, "%x/%x/%x", &vid, &pid, &revision) == 3
                && vid <= UINT16_MAX && pid <= UINT16_MAX)
        {
            parse_unsigned(udev_device_get_property_value(usb, "USEC_INITIALIZED"), 10,
                           UINT64_MAX, &initialized);
            parse_unsigned(udev_device_get_property_value(usb, "BUSNUM"), 10, UINT8_MAX, &bus);
            parse_unsigned(udev_device_get_property_value(usb, "DEVNUM"), 10, UINT8_MAX, &address);
            container->Data1 = vid | pid << 16;
            container->Data2 = bus;
            container->Data3 = address;
            memcpy(container->Data4, &initialized, sizeof(container->Data4));
        }
        udev_device_unref(audio);
    }
    udev_unref(context);
#endif
}

static void set_device_identity(struct pw_phys_device *dev, struct probe *p, uint32_t device_id)
{
    struct probe_device *device;
    const struct spa_dict *props;
    const char *bus;
    UINT64 value;

    if (!dev || device_id == SPA_ID_INVALID) return;
    LIST_FOR_EACH_ENTRY(device, &p->devices, struct probe_device, entry)
    {
        if (device->id != device_id || !device->info || !(props = device->info->props)) continue;
        bus = spa_dict_lookup(props, PW_KEY_DEVICE_BUS);
        if (bus && !strcmp(bus, "usb")) dev->bus = DEVICE_BUS_USB;
        else if (bus && !strcmp(bus, "pci")) dev->bus = DEVICE_BUS_PCI;
        if (parse_unsigned(spa_dict_lookup(props, PW_KEY_DEVICE_VENDOR_ID), 16, UINT16_MAX, &value))
            dev->vendor = value;
        if (parse_unsigned(spa_dict_lookup(props, PW_KEY_DEVICE_PRODUCT_ID), 16, UINT16_MAX, &value))
            dev->product = value;
        if (dev->bus == DEVICE_BUS_USB)
        {
            get_usb_container(spa_dict_lookup(props, PW_KEY_DEVICE_SYSFS_PATH), &dev->container);
            if (dev->container.Data1)
            {
                dev->vendor = dev->container.Data1;
                dev->product = dev->container.Data1 >> 16;
            }
        }
        break;
    }
}

/* Below one frame per 100ns, floor division round-trips through mmdevapi's
 * frame-count ceiling. Otherwise round up so the minimum is not understated. */
static BOOL quantum_to_period(uint32_t quantum, uint32_t rate, REFERENCE_TIME *period)
{
    UINT64 scaled = (UINT64)quantum * 10000000;

    if (!quantum || !rate) return FALSE;
    *period = max((REFERENCE_TIME)1, scaled / rate + (rate > 10000000 && scaled % rate != 0));
    /* Both products fit in UINT64 because their operands originate as UINT32. */
    return ((UINT64)*period * rate + 9999999) / 10000000 <= UINT32_MAX;
}

static BOOL get_probe_periods(const struct probe *p, uint32_t *rate, REFERENCE_TIME *def, REFERENCE_TIME *minimum)
{
    uint32_t min_quantum = p->force_quantum ? p->force_quantum : p->min_quantum;

    *rate = p->force_rate ? p->force_rate : (p->clock_rate ? p->clock_rate : 48000);
    *minimum = 30000;
    *def = 100000;
    /* Preserve our shared-engine policy: a 10 ms default and at least 128
     * frames when graph settings are known. The graph's ordinary quantum
     * is not a minimum. Clients can request a shorter cycle. */
    if (min_quantum && !quantum_to_period(max(min_quantum, 128), *rate, minimum))
        return FALSE;
    *def = max(*def, *minimum);
    return TRUE;
}

static BOOL build_device_cache(struct probe *p)
{
    struct probe_node *pn;
    uint32_t rate;
    REFERENCE_TIME def_period, min_period;
    struct pw_phys_device *dev;
    struct list render = LIST_INIT(render), capture = LIST_INIT(capture);
    struct list *lists[] = {&render, &capture};

    if (!get_probe_periods(p, &rate, &def_period, &min_period))
        return FALSE;

    LIST_FOR_EACH_ENTRY(pn, &p->nodes, struct probe_node, entry)
    {
        EDataFlow flow;
        uint32_t node_rate = rate, channels = pn->have_format ? pn->channels : 2;
        UINT mask = pn->have_format ? positions_to_mask(pn->position, pn->channels)
                                    : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);

        if (pn->active_format.channels)
        {
            channels = pn->active_format.channels;
            mask = positions_to_mask(pn->active_format.position, channels);
            if (pn->active_format.rate) node_rate = pn->active_format.rate;
        }

        for (flow = eRender; flow <= eCapture; ++flow)
        {
            struct list *list = lists[flow];
            EndpointFormFactor form = flow == eRender ? Speakers : Microphone;

            if (pn->flow != flow && pn->flow != eAll) continue;
            LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
                if (!strcmp(dev->pw_name, pn->node_name)) break;
            if (&dev->entry != list) continue;
            dev = add_device(list, pn->node_name, pn->display, form, node_rate, channels, mask, def_period, min_period);
            if (!dev) goto failed;
            shorten_device_display(dev, pn->nickname, pn->node_name);
            set_device_identity(dev, p, pn->device_id);
        }
    }

    if (!add_default_device(&render, Speakers, p->default_sink, rate, def_period, min_period) ||
        !add_default_device(&capture, Microphone, p->default_source, rate, def_period, min_period)) goto failed;

    /* Publish both flows together, and never expose a partial allocation. */
    pthread_mutex_lock(&device_cache_mutex);
    free_device_list(&g_render_devices);
    free_device_list(&g_capture_devices);
    list_move_tail(&g_render_devices, &render);
    list_move_tail(&g_capture_devices, &capture);
    copy_cstr(g_default_sink, sizeof(g_default_sink), p->default_sink);
    copy_cstr(g_default_source, sizeof(g_default_source), p->default_source);
    pthread_mutex_unlock(&device_cache_mutex);
    return TRUE;

failed:
    free_device_list(&render);
    free_device_list(&capture);
    return FALSE;
}

static void probe_teardown(struct probe *p)
{
    struct probe_node *pn;
    struct probe_device *device;

    LIST_FOR_EACH_ENTRY(pn, &p->nodes, struct probe_node, entry)
    {
        if (pn->proxy)
        {
            spa_hook_remove(&pn->listener);
            pw_proxy_destroy((struct pw_proxy *)pn->proxy);
            pn->proxy = NULL;
        }
    }
    LIST_FOR_EACH_ENTRY(device, &p->devices, struct probe_device, entry)
    {
        if (device->proxy)
        {
            spa_hook_remove(&device->listener);
            pw_proxy_destroy((struct pw_proxy *)device->proxy);
            device->proxy = NULL;
        }
    }
    if (p->meta_default)
    {
        spa_hook_remove(&p->meta_default_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_default);
        p->meta_default = NULL;
    }
    if (p->meta_settings)
    {
        spa_hook_remove(&p->meta_settings_listener);
        pw_proxy_destroy((struct pw_proxy *)p->meta_settings);
        p->meta_settings = NULL;
    }
    if (p->registry)
    {
        spa_hook_remove(&p->registry_listener);
        pw_proxy_destroy((struct pw_proxy *)p->registry);
        p->registry = NULL;
    }
    if (p->core)
    {
        spa_hook_remove(&p->core_listener);
        pw_core_disconnect(p->core);
        p->core = NULL;
    }
}

static NTSTATUS pipewire_test_connect(void *args)
{
    struct test_connect_params *params = args;
    struct probe p;
    struct probe_node *pn, *next;
    struct probe_device *device, *device_next;

    params->priority = Priority_Unavailable;
    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    free_device_lists();
    list_init(&g_render_devices);
    list_init(&g_capture_devices);
    g_default_sink[0] = g_default_source[0] = '\0';

    memset(&p, 0, sizeof(p));
    list_init(&p.nodes);
    list_init(&p.devices);

    if (!(p.loop = pw_thread_loop_new("winepipewire-probe", NULL)))
    {
        ERR("Failed to create PipeWire probe loop; SPA plugins may be missing "
            "(set SPA_PLUGIN_DIR to the directory containing spa-0.2).\n");
        return STATUS_SUCCESS;
    }
    if (!(p.context = pw_context_new(pw_thread_loop_get_loop(p.loop), NULL, 0)))
    {
        ERR("Failed to create PipeWire probe context\n");
        pw_thread_loop_destroy(p.loop);
        return STATUS_SUCCESS;
    }

    if (pw_thread_loop_start(p.loop) < 0)
    {
        ERR("Failed to start PipeWire probe loop\n");
        pw_context_destroy(p.context);
        pw_thread_loop_destroy(p.loop);
        return STATUS_SUCCESS;
    }
    pw_thread_loop_lock(p.loop);

    if (!(p.core = pw_context_connect(p.context, NULL, 0)))
    {
        ERR("pw_context_connect failed during probe.\n");
        pw_thread_loop_unlock(p.loop);
        pw_thread_loop_stop(p.loop);
        pw_context_destroy(p.context);
        pw_thread_loop_destroy(p.loop);
        return STATUS_SUCCESS;
    }

    pw_core_add_listener(p.core, &p.core_listener, &probe_core_events, &p);
    p.registry = pw_core_get_registry(p.core, PW_VERSION_REGISTRY, 0);
    if (p.registry)
        pw_registry_add_listener(p.registry, &p.registry_listener, &probe_registry_events, &p);

    /* Discover globals, receive node info and advertised parameters, then
     * receive active formats requested by the node-info callbacks. */
    if (probe_roundtrip(&p) && probe_roundtrip(&p)) probe_roundtrip(&p);

    probe_teardown(&p);
    pw_thread_loop_unlock(p.loop);
    pw_thread_loop_stop(p.loop);
    pw_context_destroy(p.context);
    pw_thread_loop_destroy(p.loop);

    if (p.core_error && list_empty(&p.nodes))
    {
        WARN("PipeWire core reported an error during the probe\n");
    }
    else
        /* The pw loop is fully stopped: safe to do Wine string conversion. */
        build_device_cache(&p);

    LIST_FOR_EACH_ENTRY_SAFE(pn, next, &p.nodes, struct probe_node, entry)
        release_probe_node(pn);
    LIST_FOR_EACH_ENTRY_SAFE(device, device_next, &p.devices, struct probe_device, entry)
        release_probe_device(device);

    if (list_empty(&g_render_devices) && (p.core_error || list_empty(&g_capture_devices))) return STATUS_SUCCESS;

    TRACE("probe for %s: %u sinks default=%s, %u sources default=%s, rate=%u\n",
          debugstr_w(params->name), list_count(&g_render_devices), debugstr_a(g_default_sink),
          list_count(&g_capture_devices), debugstr_a(g_default_source), p.force_rate ? p.force_rate : p.clock_rate);

    params->priority = Priority_Preferred;
    params->endpoint_notifications = TRUE;
    return STATUS_SUCCESS;
}

static void destroy_endpoint_monitor(struct probe *p)
{
    struct probe_node *node, *next;
    struct probe_device *device, *device_next;

    if (p->loop_started) pw_thread_loop_lock(p->loop);
    probe_teardown(p);
    if (p->loop_started)
    {
        pw_thread_loop_unlock(p->loop);
        pw_thread_loop_stop(p->loop);
    }
    LIST_FOR_EACH_ENTRY_SAFE(node, next, &p->nodes, struct probe_node, entry)
        release_probe_node(node);
    LIST_FOR_EACH_ENTRY_SAFE(device, device_next, &p->devices, struct probe_device, entry)
        release_probe_device(device);
    if (p->context) pw_context_destroy(p->context);
    if (p->loop) pw_thread_loop_destroy(p->loop);
    free(p);
}

static void block_monitor_termination(sigset_t *old_mask)
{
    sigset_t mask;

    /* PipeWire may load or unload plugins here. Wine's SIGQUIT handler exits
     * the calling thread, which must not abandon the native loader lock.
     * Restore the mask only after releasing all monitor locks. */
    sigemptyset(&mask);
    sigaddset(&mask, SIGQUIT);
    pthread_sigmask(SIG_BLOCK, &mask, old_mask);
}

static NTSTATUS pipewire_start_endpoint_notifications(void *args)
{
    struct probe *p;
    sigset_t old_mask;
    NTSTATUS status = STATUS_DEVICE_NOT_CONNECTED;

    if (ntdll_process_is_exiting()) return STATUS_CANCELLED;
    block_monitor_termination(&old_mask);
    pthread_mutex_lock(&endpoint_monitor_mutex);
    if (endpoint_monitor)
    {
        status = STATUS_SUCCESS;
        goto done;
    }
    if (!(p = calloc(1, sizeof(*p))))
    {
        status = STATUS_NO_MEMORY;
        goto done;
    }
    list_init(&p->nodes);
    list_init(&p->devices);
    if (!(p->loop = pw_thread_loop_new("winepipewire-devices", NULL))) goto failed;
    if (!(p->context = pw_context_new(pw_thread_loop_get_loop(p->loop), NULL, 0))) goto failed;
    if (pw_thread_loop_start(p->loop) < 0) goto failed;
    p->loop_started = TRUE;
    pw_thread_loop_lock(p->loop);
    p->core = pw_context_connect(p->context, NULL, 0);
    if (p->core)
    {
        if (pw_core_add_listener(p->core, &p->core_listener, &probe_core_events, p) < 0)
        {
            pw_thread_loop_unlock(p->loop);
            goto failed;
        }
        p->registry = pw_core_get_registry(p->core, PW_VERSION_REGISTRY, 0);
        if (p->registry)
        {
            p->watching = TRUE;
            if (pw_registry_add_listener(p->registry, &p->registry_listener, &probe_registry_events, p) >= 0 &&
                probe_roundtrip(p) && probe_roundtrip(p) && probe_roundtrip(p) && !p->incomplete)
                status = STATUS_SUCCESS;
        }
    }
    /* Initial reconciliation closes the gap after the driver's startup probe. */
    p->changes = ENDPOINT_CHANGE_DEVICES;
    pthread_mutex_lock(&device_cache_mutex);
    if (strcmp(g_default_sink, p->default_sink)) p->changes |= ENDPOINT_CHANGE_DEFAULT_RENDER;
    if (strcmp(g_default_source, p->default_source)) p->changes |= ENDPOINT_CHANGE_DEFAULT_CAPTURE;
    pthread_mutex_unlock(&device_cache_mutex);
    pw_thread_loop_unlock(p->loop);
    if (status) goto failed;
    endpoint_monitor = p;
    goto done;

failed:
    destroy_endpoint_monitor(p);
done:
    pthread_mutex_unlock(&endpoint_monitor_mutex);
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    return status;
}

static NTSTATUS pipewire_wait_endpoint_changes(void *args)
{
    struct endpoint_changes_params *params = args;
    struct probe empty, *p;
    NTSTATUS status = STATUS_SUCCESS;

    params->changes = 0;
    params->disconnected = FALSE;
    if (ntdll_process_is_exiting()) return STATUS_CANCELLED;
    pthread_mutex_lock(&endpoint_monitor_mutex);
    if (!(p = endpoint_monitor))
    {
        pthread_mutex_unlock(&endpoint_monitor_mutex);
        return STATUS_CANCELLED;
    }
    pw_thread_loop_lock(p->loop);
    ++p->waiters;
    pthread_mutex_unlock(&endpoint_monitor_mutex);
    while (!params->refresh && !p->changes && !p->core_error && !p->stopped && !p->interrupted)
        pw_thread_loop_wait(p->loop);
    if (p->stopped) status = STATUS_CANCELLED;
    else if (p->interrupted && !params->refresh)
    {
        p->interrupted = FALSE;
        status = STATUS_ALERTED;
    }
    else if (p->core_error) goto disconnected;
    else if (p->incomplete) status = STATUS_RETRY;
    else if (!probe_roundtrip(p) || !probe_roundtrip(p) || !probe_roundtrip(p))
    {
        if (p->core_error) goto disconnected;
        status = STATUS_DEVICE_NOT_CONNECTED;
    }
    else if (p->incomplete) status = STATUS_RETRY;
    else if (!build_device_cache(p)) status = STATUS_NO_MEMORY;
    else
    {
        params->changes = p->changes;
        p->changes = 0;
    }
    goto done;

disconnected:
    {
        params->disconnected = TRUE;
        if (p->disconnected) status = STATUS_DEVICE_NOT_CONNECTED;
        else
        {
            memset(&empty, 0, sizeof(empty));
            list_init(&empty.nodes);
            if (!build_device_cache(&empty)) status = STATUS_NO_MEMORY;
            else
            {
                params->changes = ENDPOINT_CHANGE_DEVICES | ENDPOINT_CHANGE_DEFAULT_RENDER |
                                  ENDPOINT_CHANGE_DEFAULT_CAPTURE;
                p->disconnected = TRUE;
                if (params->refresh) status = STATUS_DEVICE_NOT_CONNECTED;
            }
        }
    }
done:
    --p->waiters;
    pw_thread_loop_signal(p->loop, false);
    pw_thread_loop_unlock(p->loop);
    if (!status) invalidate_removed_streams();
    return status;
}

static NTSTATUS pipewire_stop_endpoint_notifications(void *args)
{
    struct probe *p;
    sigset_t old_mask;

    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    block_monitor_termination(&old_mask);
    pthread_mutex_lock(&endpoint_monitor_mutex);
    if ((p = endpoint_monitor))
    {
        pw_thread_loop_lock(p->loop);
        p->stopped = TRUE;
        pw_thread_loop_signal(p->loop, false);
        while (p->waiters) pw_thread_loop_wait(p->loop);
        pw_thread_loop_unlock(p->loop);
        endpoint_monitor = NULL;
        destroy_endpoint_monitor(p);
    }
    pthread_mutex_unlock(&endpoint_monitor_mutex);
    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_interrupt_endpoint_notifications(void *args)
{
    struct probe *p;

    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pthread_mutex_lock(&endpoint_monitor_mutex);
    if ((p = endpoint_monitor))
    {
        pw_thread_loop_lock(p->loop);
        p->interrupted = TRUE;
        pw_thread_loop_signal(p->loop, false);
        pw_thread_loop_unlock(p->loop);
    }
    pthread_mutex_unlock(&endpoint_monitor_mutex);
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Endpoint enumeration / formats / periods / props
 * ---------------------------------------------------------------------- */

static NTSTATUS pipewire_get_endpoint_ids(void *args)
{
    struct get_endpoint_ids_params *params = args;
    struct list *list = (params->flow == eRender) ? &g_render_devices : &g_capture_devices;
    struct endpoint *endpoint = params->endpoints;
    size_t len, name_len, needed;
    unsigned int offset;
    struct pw_phys_device *dev;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pthread_mutex_lock(&device_cache_mutex);
    params->num = list_count(list);
    offset = needed = params->num * sizeof(*params->endpoints);

    LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
    {
        name_len = lstrlenW(dev->display) + 1;
        len = strlen(dev->pw_name) + 1;
        needed += name_len * sizeof(WCHAR) + ((len + 1) & ~1);

        if (needed <= params->size)
        {
            endpoint->name = offset;
            memcpy((char *)params->endpoints + offset, dev->display, name_len * sizeof(WCHAR));
            offset += name_len * sizeof(WCHAR);
            endpoint->device = offset;
            memcpy((char *)params->endpoints + offset, dev->pw_name, len);
            offset += (len + 1) & ~1;
            endpoint++;
        }
    }
    params->default_idx = 0;

    if (needed > params->size)
    {
        params->size = needed;
        params->result = HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    else
        params->result = S_OK;
    pthread_mutex_unlock(&device_cache_mutex);
    return STATUS_SUCCESS;
}

/* Resolve a device string to its cache entry.  A loopback capture targets a
 * render sink, so an eCapture lookup that misses the capture list falls back
 * to the render list (the sink's format/period describe the loopback). */
static struct pw_phys_device *find_device(EDataFlow flow, const char *name)
{
    struct list *list = (flow == eRender) ? &g_render_devices : &g_capture_devices;
    struct pw_phys_device *dev;

    LIST_FOR_EACH_ENTRY(dev, list, struct pw_phys_device, entry)
        if (!strcmp(name, dev->pw_name))
            return dev;
    if (flow == eCapture)
    {
        LIST_FOR_EACH_ENTRY(dev, &g_render_devices, struct pw_phys_device, entry)
            if (!strcmp(name, dev->pw_name))
                return dev;
    }
    return NULL;
}

static BOOL is_surround_device(const char *name)
{
    struct pw_phys_device *dev;
    BOOL result;

    if (!name || strcmp(name, surround_device)) return FALSE;
    pthread_mutex_lock(&device_cache_mutex);
    dev = find_device(eRender, name);
    result = dev && dev->form == Headphones;
    pthread_mutex_unlock(&device_cache_mutex);
    return result;
}

static BOOL stream_endpoint_present(const struct pipewire_stream *stream)
{
    struct pw_phys_device *device;
    struct list *devices;
    BOOL found = FALSE;

    if (!stream->device || !stream->device[0]) return TRUE;
    devices = stream->dataflow == eRender || (stream->flags & AUDCLNT_STREAMFLAGS_LOOPBACK)
            ? &g_render_devices : &g_capture_devices;
    pthread_mutex_lock(&device_cache_mutex);
    LIST_FOR_EACH_ENTRY(device, devices, struct pw_phys_device, entry)
        if (!strcmp(stream->device, device->pw_name)) { found = TRUE; break; }
    pthread_mutex_unlock(&device_cache_mutex);
    return found;
}

static void invalidate_removed_streams(void)
{
    struct pipewire_stream *stream;

    /* A removed, explicitly selected endpoint must not silently migrate or
     * revive an old WASAPI stream when another node appears with its name. */
    pthread_mutex_lock(&pw_init_mutex);
    if (pw_loop_global)
    {
        pw_thread_loop_lock(pw_loop_global);
        LIST_FOR_EACH_ENTRY(stream, &g_streams, struct pipewire_stream, entry)
        {
            if (!stream->invalidated && !stream_endpoint_present(stream))
            {
                stream->invalidated = TRUE;
                if (stream->event) NtSetEvent(stream->event, NULL);
            }
        }
        pw_thread_loop_unlock(pw_loop_global);
    }
    pthread_mutex_unlock(&pw_init_mutex);
}

static NTSTATUS pipewire_get_mix_format(void *args)
{
    struct get_mix_format_params *params = args;
    struct pw_phys_device *dev;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pthread_mutex_lock(&device_cache_mutex);
    dev = find_device(params->flow, params->device);
    if (dev)
    {
        *params->fmt = dev->fmt;
        params->result = S_OK;
    }
    else
    {
        WARN("device not found: flow %d %s.\n", params->flow, debugstr_a(params->device));
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    }
    pthread_mutex_unlock(&device_cache_mutex);
    return STATUS_SUCCESS;
}

static HRESULT get_device_period_helper(EDataFlow flow, const char *pw_name,
                                        REFERENCE_TIME *def, REFERENCE_TIME *min)
{
    struct pw_phys_device *dev;

    if (!def && !min)
        return E_POINTER;

    pthread_mutex_lock(&device_cache_mutex);
    if (!(dev = find_device(flow, pw_name)))
    {
        pthread_mutex_unlock(&device_cache_mutex);
        return AUDCLNT_E_DEVICE_INVALIDATED;
    }
    if (def)
        *def = dev->def_period;
    if (min)
        *min = dev->min_period;
    pthread_mutex_unlock(&device_cache_mutex);
    return S_OK;
}

static NTSTATUS pipewire_get_device_period(void *args)
{
    struct get_device_period_params *params = args;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    params->result = get_device_period_helper(params->flow, params->device,
                                               params->def_period, params->min_period);
    return STATUS_SUCCESS;
}

static void get_device_path(const struct pw_phys_device *device, struct get_prop_value_params *params)
{
    const GUID *guid = params->guid;
    char path[128], instance[39];
    unsigned int count, i;

    /* Enumeration order and USB addresses can change on reconnect. Use the
     * persistent endpoint identity, including all its bits, for the devnode. */
    snprintf(instance, sizeof(instance), "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             guid->Data1, guid->Data2, guid->Data3, guid->Data4[0], guid->Data4[1],
             guid->Data4[2], guid->Data4[3], guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7]);
    switch (device->bus)
    {
    case DEVICE_BUS_USB:
        count = snprintf(path, sizeof(path), "{1}.USB\\VID_%04X&PID_%04X\\%s",
                         device->vendor, device->product, instance);
        break;
    case DEVICE_BUS_PCI:
        count = snprintf(path, sizeof(path), "{1}.HDAUDIO\\FUNC_01&VEN_%04X&DEV_%04X\\%s",
                         device->vendor, device->product, instance);
        break;
    default:
        count = snprintf(path, sizeof(path), "{1}.ROOT\\MEDIA\\%s", instance);
        break;
    }
    count++;
    if (!params->buffer || *params->buffer_size < count * sizeof(WCHAR))
    {
        *params->buffer_size = count * sizeof(WCHAR);
        params->result = E_NOT_SUFFICIENT_BUFFER;
        return;
    }
    params->value->vt = VT_LPWSTR;
    params->value->pwszVal = params->buffer;
    for (i = 0; i < count; i++) params->value->pwszVal[i] = (unsigned char)path[i];
    params->result = S_OK;
}

static NTSTATUS pipewire_get_prop_value(void *args)
{
    static const GUID PKEY_AudioEndpoint_GUID = {
        0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}
    };
    static const PROPERTYKEY devicepath_key = {
        {0xb3f8fa53, 0x0004, 0x438e, {0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc}}, 2
    };
    struct get_prop_value_params *params = args;
    struct pw_phys_device copy;
    struct pw_phys_device *dev;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pthread_mutex_lock(&device_cache_mutex);
    dev = find_device(params->flow, params->device);
    if (dev) copy = *dev;
    pthread_mutex_unlock(&device_cache_mutex);
    if (!dev)
    {
        params->result = E_FAIL;
        return STATUS_SUCCESS;
    }
    dev = &copy;
    if (IsEqualPropertyKey(*params->prop, devicepath_key))
    {
        get_device_path(dev, params);
        return STATUS_SUCCESS;
    }
    if (IsEqualPropertyKey(*params->prop, *(const PROPERTYKEY *)&DEVPKEY_Device_ContainerId))
    {
        if (!params->buffer || *params->buffer_size < sizeof(dev->container))
        {
            *params->buffer_size = sizeof(dev->container);
            params->result = E_NOT_SUFFICIENT_BUFFER;
        }
        else
        {
            memcpy(params->buffer, &dev->container, sizeof(dev->container));
            params->value->vt = VT_CLSID;
            params->value->puuid = params->buffer;
            params->result = S_OK;
        }
        return STATUS_SUCCESS;
    }
    if (IsEqualGUID(&params->prop->fmtid, &PKEY_AudioEndpoint_GUID))
    {
        switch (params->prop->pid)
        {
        case 0:   /* FormFactor */
            params->value->vt = VT_UI4;
            params->value->ulVal = dev->form;
            params->result = S_OK;
            return STATUS_SUCCESS;
        case 3:   /* PhysicalSpeakers */
            if (dev->channel_mask)
            {
                params->value->vt = VT_UI4;
                params->value->ulVal = dev->channel_mask;
                params->result = S_OK;
            }
            else
                params->result = E_FAIL;
            return STATUS_SUCCESS;
        }
    }
    params->result = E_NOTIMPL;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Format mapping (pulse_spec_from_waveformat transplant)
 * ---------------------------------------------------------------------- */

static HRESULT pipewire_info_from_waveformat(struct pipewire_stream *stream, const WAVEFORMATEX *fmt)
{
    struct spa_audio_info_raw *info = &stream->info;
    enum spa_audio_format spafmt = SPA_AUDIO_FORMAT_UNKNOWN;
    UINT mask = 0, i = 0, j;

    memset(info, 0, sizeof(*info));
    stream->pcm_24_in_32 = FALSE;

    /* SPA serializes the rate as a signed integer, not a DWORD. */
    if (!fmt->nSamplesPerSec || fmt->nSamplesPerSec > INT32_MAX ||
        !fmt->nChannels || fmt->nChannels > ARRAY_SIZE(info->position))
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    info->rate = fmt->nSamplesPerSec;

    switch (fmt->wFormatTag)
    {
    case WAVE_FORMAT_IEEE_FLOAT:
        if (!fmt->nChannels || fmt->nChannels > 2 || fmt->wBitsPerSample != 32)
            break;
        spafmt = SPA_AUDIO_FORMAT_F32_LE;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    case WAVE_FORMAT_PCM:
        if (!fmt->nChannels || fmt->nChannels > 2)
            break;
        if (fmt->wBitsPerSample == 8)
            spafmt = SPA_AUDIO_FORMAT_U8;
        else if (fmt->wBitsPerSample == 16)
            spafmt = SPA_AUDIO_FORMAT_S16_LE;
        else if (fmt->wBitsPerSample == 24)
            spafmt = SPA_AUDIO_FORMAT_S24_LE;
        else if (fmt->wBitsPerSample == 32)
            spafmt = SPA_AUDIO_FORMAT_S32_LE;
        else
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    case WAVE_FORMAT_EXTENSIBLE:
    {
        WAVEFORMATEXTENSIBLE *wfe = (WAVEFORMATEXTENSIBLE *)fmt;
        if (fmt->cbSize < sizeof(*wfe) - sizeof(*fmt))
            break;
        mask = wfe->dwChannelMask;
        if (IsEqualGUID(&wfe->SubFormat, &KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) &&
            (!wfe->Samples.wValidBitsPerSample || wfe->Samples.wValidBitsPerSample == 32) &&
            fmt->wBitsPerSample == 32)
            spafmt = SPA_AUDIO_FORMAT_F32_LE;
        else if (IsEqualGUID(&wfe->SubFormat, &KSDATAFORMAT_SUBTYPE_PCM))
        {
            DWORD valid = wfe->Samples.wValidBitsPerSample;
            if (!valid)
                valid = fmt->wBitsPerSample;
            if (!valid || valid > fmt->wBitsPerSample)
                break;
            switch (fmt->wBitsPerSample)
            {
            case 8:  if (valid == 8) spafmt = SPA_AUDIO_FORMAT_U8; break;
            case 16: if (valid == 16) spafmt = SPA_AUDIO_FORMAT_S16_LE; break;
            case 24: if (valid == 24) spafmt = SPA_AUDIO_FORMAT_S24_LE; break;
            case 32:
                if (valid == 32 || valid == 24)
                {
                    /* SPA's S24_32 stores the sample in the low 24 bits,
                     * unlike WAVEFORMATEXTENSIBLE's left-aligned sample. */
                    spafmt = SPA_AUDIO_FORMAT_S32_LE;
                    stream->pcm_24_in_32 = valid == 24;
                }
                break;
            default:
                WARN("Unsupported PCM container %u valid %lu.\n",
                     fmt->wBitsPerSample, (unsigned long)valid);
                return AUDCLNT_E_UNSUPPORTED_FORMAT;
            }
        }
        info->channels = fmt->nChannels;
        if (!mask || (mask & (SPEAKER_ALL | SPEAKER_RESERVED)))
            mask = get_channel_mask(fmt->nChannels);
        for (j = 0; j < ARRAY_SIZE(spa_pos_from_wfx) && i < fmt->nChannels; ++j)
            if (mask & (1u << j))
                info->position[i++] = spa_pos_from_wfx[j];
        if (mask == SPEAKER_FRONT_CENTER)
            info->position[0] = SPA_AUDIO_CHANNEL_MONO;
        if (i < fmt->nChannels || (mask & SPEAKER_RESERVED))
        {
            ERR("Invalid channel mask: %u/%u and %#x\n", i, fmt->nChannels, mask);
            spafmt = SPA_AUDIO_FORMAT_UNKNOWN;
        }
        if (spafmt == SPA_AUDIO_FORMAT_UNKNOWN)
        {
            WARN("Unsupported extensible format: tag=%u ch=%u rate=%u bits=%u mask=%#x.\n",
                 fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec,
                 fmt->wBitsPerSample, mask);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        info->format = spafmt;
        return S_OK;
    }
    case WAVE_FORMAT_ALAW:
    case WAVE_FORMAT_MULAW:
        if (fmt->wBitsPerSample != 8)
        {
            FIXME("Unsupported bpp %u for LAW\n", fmt->wBitsPerSample);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        if (fmt->nChannels != 1 && fmt->nChannels != 2)
        {
            FIXME("Unsupported channels %u for LAW\n", fmt->nChannels);
            return AUDCLNT_E_UNSUPPORTED_FORMAT;
        }
        spafmt = fmt->wFormatTag == WAVE_FORMAT_MULAW ? SPA_AUDIO_FORMAT_ULAW : SPA_AUDIO_FORMAT_ALAW;
        info->channels = fmt->nChannels;
        mask = get_channel_mask(fmt->nChannels);
        break;
    default:
        WARN("Unhandled tag %#x ch=%u rate=%u bits=%u.\n",
             fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    if (spafmt == SPA_AUDIO_FORMAT_UNKNOWN || !info->channels)
    {
        WARN("Rejected format: tag=%#x ch=%u rate=%u bits=%u mask=%#x.\n",
             fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample, mask);
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    info->format = spafmt;
    for (j = 0; j < ARRAY_SIZE(spa_pos_from_wfx) && i < info->channels; ++j)
        if (mask & (1u << j))
            info->position[i++] = spa_pos_from_wfx[j];
    if (mask == SPEAKER_FRONT_CENTER)
        info->position[0] = SPA_AUDIO_CHANNEL_MONO;
    return S_OK;
}

static NTSTATUS pipewire_is_format_supported(void *args)
{
    struct is_format_supported_params *params = args;
    struct pipewire_stream stream;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
        params->result = AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
    else if (FAILED(pipewire_info_from_waveformat(&stream, params->fmt_in)) ||
             (params->flow == eRender && stream.info.channels > 2 && is_surround_device(params->device) &&
              !surround_supported(&stream.info)))
        params->result = S_FALSE; /* mmdevapi supplies the device mix format. */
    else
        params->result = S_OK;

    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * pw_stream callbacks (foreign thread, loop lock held: no ntdll/TRACE)
 * ---------------------------------------------------------------------- */

static void apply_volume(const struct pipewire_stream *stream, BYTE *buffer, UINT32 bytes)
{
    const float *vol = stream->vol;
    UINT32 i, channels = stream->info.channels, mute = 0;
    BOOL adjust = FALSE;
    BYTE *end;

    if (!bytes)
        return;

    clear_unused_sample_bits(stream, buffer, bytes);

    for (i = 0; i < channels; i++)
    {
        adjust |= vol[i] != 1.0f;
        if (vol[i] == 0.0f)
            mute++;
    }
    if (mute == channels)
    {
        silence_buffer(stream->info.format, buffer, bytes);
        return;
    }
    if (!adjust)
        return;

    end = buffer + bytes;
    switch (stream->info.format)
    {
#ifndef WORDS_BIGENDIAN
#define PROCESS_BUFFER(type) do         \
{                                       \
    type *p = (type *)buffer;           \
    do                                  \
    {                                   \
        for (i = 0; i < channels; i++)  \
            p[i] = p[i] * vol[i];       \
        p += i;                         \
    } while ((BYTE *)p != end);         \
} while (0)
    case SPA_AUDIO_FORMAT_S16_LE:
        PROCESS_BUFFER(INT16);
        break;
    case SPA_AUDIO_FORMAT_S32_LE:
        PROCESS_BUFFER(INT32);
        break;
    case SPA_AUDIO_FORMAT_F32_LE:
        PROCESS_BUFFER(float);
        break;
#undef PROCESS_BUFFER
    case SPA_AUDIO_FORMAT_S24_32_LE:
    {
        UINT32 *p = (UINT32 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
            {
                p[i] = (INT32)((INT32)(p[i] << 8) * vol[i]);
                p[i] >>= 8;
            }
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    case SPA_AUDIO_FORMAT_S24_LE:
    {
        UINT32 *q = (UINT32 *)buffer;
        BYTE *p;

        i = 0;
        while (end - (BYTE *)q >= 12)
        {
            UINT32 v[4], k;
            v[0] = q[0] << 8;
            v[1] = q[1] << 16 | (q[0] >> 16 & ~0xff);
            v[2] = q[2] << 24 | (q[1] >> 8  & ~0xff);
            v[3] = q[2] & ~0xff;
            for (k = 0; k < 4; k++)
            {
                v[k] = (INT32)((INT32)v[k] * vol[i]);
                if (++i == channels) i = 0;
            }
            *q++ = v[0] >> 8  | (v[1] & ~0xff) << 16;
            *q++ = v[1] >> 16 | (v[2] & ~0xff) << 8;
            *q++ = v[2] >> 24 | (v[3] & ~0xff);
        }
        p = (BYTE *)q;
        while (p != end)
        {
            UINT32 v = (INT32)((INT32)(p[0] << 8 | p[1] << 16 | p[2] << 24) * vol[i]);
            *p++ = v >> 8  & 0xff;
            *p++ = v >> 16 & 0xff;
            *p++ = v >> 24;
            if (++i == channels) i = 0;
        }
        break;
    }
#endif
    case SPA_AUDIO_FORMAT_U8:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = (int)((p[i] - 128) * vol[i]) + 128;
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    case SPA_AUDIO_FORMAT_ALAW:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = mult_alaw_sample(p[i], vol[i]);
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    case SPA_AUDIO_FORMAT_ULAW:
    {
        UINT8 *p = (UINT8 *)buffer;
        do
        {
            for (i = 0; i < channels; i++)
                p[i] = mult_ulaw_sample(p[i], vol[i]);
            p += i;
        } while ((BYTE *)p != end);
        break;
    }
    default:
        break;
    }
    clear_unused_sample_bits(stream, buffer, bytes);
}

static void on_stream_state_changed(void *data, enum pw_stream_state old,
                                    enum pw_stream_state state, const char *error)
{
    struct pipewire_stream *stream = data;

    /* PW loop thread, lock held: record only, no Wine logging. */
    if (state == PW_STREAM_STATE_ERROR)
    {
        copy_cstr(stream->last_error, sizeof(stream->last_error), error);
        stream->pending_error = TRUE;
    }
    if (pw_loop_global)
        pw_thread_loop_signal(pw_loop_global, false);
}

static void on_stream_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    struct pipewire_stream *stream = data;
    float mute = 0.0f;

    if (id != SPA_PARAM_Format || !param || stream->initial_mute_set)
        return;

    /* Match PA_STREAM_START_UNMUTED. Like pipewire-pulse, wait for the
     * negotiated format so the session manager has restored stream state.
     * Later format changes must preserve mute changes made by the user. */
    stream->initial_mute_set = TRUE;
    if (pw_stream_set_control(stream->pw, SPA_PROP_mute, 1, &mute, 0) < 0)
        stream->initial_mute_set = FALSE;
}

static void render_surround(struct pipewire_stream *stream, float *output, UINT32 bytes, UINT32 frames)
{
    /* The WASAPI ring and both readers stay in the application format.
     * Apply each channel's volume before folding it into the two ears. */
    UINT32 input[32 * SURROUND_MAX_CHANNELS];
    SIZE_T offset = stream->pa_offs_bytes;

    while (bytes)
    {
        UINT32 size = min(bytes, 32 * stream->frame_size);
        UINT32 count = size / stream->frame_size;

        copy_from_ring((BYTE *)input, stream->local_buffer, stream->real_bufsize_bytes, offset, size);
        apply_volume(stream, (BYTE *)input, size);
        surround_process(stream->surround, (BYTE *)input, output, count);
        output += 2 * count;
        frames -= count;
        offset = ((UINT64)offset + size) % stream->real_bufsize_bytes;
        bytes -= size;
    }
    if (frames) surround_process(stream->surround, NULL, output, frames);
}

static void on_stream_process(void *data)
{
    struct pipewire_stream *stream = data;
    struct pw_buffer *b;
    struct spa_buffer *buf;
    struct spa_data *d;

    if (!(b = pw_stream_dequeue_buffer(stream->pw)))
        return;
    buf = b->buffer;
    if (!buf || !buf->n_datas || !buf->datas ||
        !(d = &buf->datas[0])->data || !d->chunk || !d->maxsize)
    {
        stream->bad_buffer_count++;
        pw_stream_queue_buffer(stream->pw, b);
        return;
    }

    if (stream->dataflow == eRender)
    {
        UINT32 stride = stream->surround ? 2 * sizeof(float) : stream->frame_size;
        UINT32 capacity = min(d->maxsize / stride, UINT32_MAX / stream->frame_size);
        UINT32 req_frames, need_bytes, n;

        if (!b->requested || b->requested > capacity)
            req_frames = capacity;
        else
            req_frames = (UINT32)b->requested;
        need_bytes = req_frames * stream->frame_size;
        stream->render_request_bytes = need_bytes;

        if (stream->started)
        {
            n = min(need_bytes, __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE));
            if (stream->surround)
                render_surround(stream, d->data, n, req_frames);
            else
            {
                copy_from_ring(d->data, stream->local_buffer, stream->real_bufsize_bytes,
                               stream->pa_offs_bytes, n);
                apply_volume(stream, d->data, n);
                if (n < need_bytes)
                    silence_buffer(stream->info.format, (BYTE *)d->data + n, need_bytes - n);
            }
            if (n < need_bytes) stream->underrun_count++;
            stream->pa_offs_bytes = ((UINT64)stream->pa_offs_bytes + n) % stream->real_bufsize_bytes;
            __atomic_sub_fetch(&stream->pa_held_bytes, n, __ATOMIC_RELEASE);
        }
        else if (stream->surround)
            memset(d->data, 0, req_frames * stride);
        else
            silence_buffer(stream->info.format, d->data, need_bytes);

        d->chunk->offset = 0;
        d->chunk->stride = stride;
        d->chunk->size = req_frames * stride;
        b->size = req_frames;
    }
    else /* eCapture */
    {
        if (stream->started && stream->capture_ring)
        {
            UINT32 offs = d->chunk->offset % d->maxsize;
            UINT32 avail = min(d->chunk->size, d->maxsize);
            SIZE_T n = avail - avail % stream->frame_size, cap_held;

            /* Count all captured frames, including any lost before packetization. */
            stream->capture_written += n;

            if (n > stream->capture_ring_size)
            {
                offs = ((UINT64)offs + n - stream->capture_ring_size) % d->maxsize;
                n = stream->capture_ring_size;
                stream->overrun_count++;
            }
            cap_held = __atomic_load_n(&stream->cap_held_bytes, __ATOMIC_ACQUIRE);
            if (cap_held > stream->capture_ring_size - n)
            {
                SIZE_T drop = cap_held - (stream->capture_ring_size - n);
                stream->cap_read_offs = ((UINT64)stream->cap_read_offs + drop) % stream->capture_ring_size;
                __atomic_sub_fetch(&stream->cap_held_bytes, drop, __ATOMIC_RELEASE);
                stream->overrun_count++;
            }
            if (n)
            {
                SIZE_T woff = ((UINT64)stream->cap_read_offs + stream->cap_held_bytes) % stream->capture_ring_size;
                SIZE_T first = min(n, stream->capture_ring_size - woff);
                copy_from_ring(stream->capture_ring + woff, d->data, d->maxsize, offs, first);
                if (n > first)
                    copy_from_ring(stream->capture_ring, d->data, d->maxsize,
                                   ((UINT64)offs + first) % d->maxsize, n - first);
                __atomic_add_fetch(&stream->cap_held_bytes, n, __ATOMIC_RELEASE);
            }
        }
    }

    pw_stream_queue_buffer(stream->pw, b);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .param_changed = on_stream_param_changed,
    .process = on_stream_process,
};

/* ----------------------------------------------------------------------
 * Stream creation / release
 * ---------------------------------------------------------------------- */

/* Called with the loop lock held. Emits one WARN per pending ERROR episode. */
static BOOL stream_valid(struct pipewire_stream *stream)
{
    enum pw_stream_state st;

    if (!stream || stream->invalidated)
        return FALSE;
    if (stream->pending_error)
    {
        if (stream->pw)
            st = pw_stream_get_state(stream->pw, NULL);
        else
            st = PW_STREAM_STATE_ERROR;
        WARN("stream %p saw error (now %s): %s.\n", stream,
             pw_stream_state_as_string(st),
             debugstr_a(stream->last_error[0] ? stream->last_error : NULL));
        stream->pending_error = FALSE;
    }
    if (!stream->pw)
        return FALSE;
    st = pw_stream_get_state(stream->pw, NULL);
    return st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING;
}

static BOOL device_is_sink(const char *device)
{
    struct pw_phys_device *dev;
    BOOL found = FALSE;

    pthread_mutex_lock(&device_cache_mutex);
    LIST_FOR_EACH_ENTRY(dev, &g_render_devices, struct pw_phys_device, entry)
        if (!strcmp(device, dev->pw_name))
        {
            found = TRUE;
            break;
        }
    pthread_mutex_unlock(&device_cache_mutex);
    return found;
}

/* Called with the loop lock held. */
static HRESULT pipewire_stream_connect(struct pipewire_stream *stream, const char *device,
                                       const WCHAR *appname)
{
    const struct spa_audio_info_raw stereo = {
        .format = SPA_AUDIO_FORMAT_F32_LE, .rate = stream->info.rate, .channels = 2,
        .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR},
    };
    struct pw_properties *props;
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    uint32_t period_frames = stream->period_bytes / stream->frame_size;
    enum pw_stream_state st;
    enum pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                 PW_STREAM_FLAG_INACTIVE;
    char *app;
    int tries;

    props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
                              PW_KEY_MEDIA_CATEGORY,
                              stream->dataflow == eRender ? "Playback" : "Capture",
                              NULL);
    if (!props)
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;

    app = app_name_from_wstr(appname);
    if (app)
    {
        pw_properties_set(props, PW_KEY_APP_NAME, app);
        pw_properties_set(props, PW_KEY_NODE_NAME, app);
        pw_properties_set(props, PW_KEY_NODE_DESCRIPTION, app);
    }
    else
        pw_properties_set(props, PW_KEY_NODE_NAME, "winepipewire");
    pw_properties_setf(props, PW_KEY_NODE_LATENCY, "%u/%u", period_frames, stream->info.rate);
    if (device && device[0])
    {
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, device);
        /* Match pipewire-pulse's translation of PA_STREAM_DONT_MOVE for
         * an explicitly selected endpoint. Default streams remain movable. */
        flags |= PW_STREAM_FLAG_DONT_RECONNECT;
    }
    if (stream->dataflow == eCapture && (stream->flags & AUDCLNT_STREAMFLAGS_LOOPBACK))
        pw_properties_set(props, PW_KEY_STREAM_CAPTURE_SINK, "true");

    stream->pw = pw_stream_new(pw_core_global, app ? app : "winepipewire", props);
    free(app);
    if (!stream->pw)
    {
        WARN("pw_stream_new failed.\n");
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }

    pw_stream_add_listener(stream->pw, &stream->stream_listener, &stream_events, stream);

    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, stream->surround ? &stereo : &stream->info);
    if (!params[0])
    {
        WARN("spa_format_audio_raw_build overflowed for stream %p.\n", stream);
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }

    {
        int rc = pw_stream_connect(stream->pw,
                          stream->dataflow == eRender ? PW_DIRECTION_OUTPUT : PW_DIRECTION_INPUT,
                          PW_ID_ANY,
                          flags,
                          params, 1);
        if (rc < 0)
        {
            WARN("pw_stream_connect failed for stream %p: %d.\n", stream, rc);
            return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        }
    }

    for (tries = 0; tries < 10; tries++)
    {
        st = pw_stream_get_state(stream->pw, NULL);
        if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING)
            return S_OK;
        if (st == PW_STREAM_STATE_ERROR || st == PW_STREAM_STATE_UNCONNECTED)
        {
            const char *error = NULL;
            pw_stream_get_state(stream->pw, &error);
            WARN("stream %p connect failed: %s.\n", stream, debugstr_a(error));
            return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        }
        if (pw_thread_loop_timed_wait(pw_loop_global, 1) != 0)
            break;
    }
    st = pw_stream_get_state(stream->pw, NULL);
    if (st == PW_STREAM_STATE_PAUSED || st == PW_STREAM_STATE_STREAMING)
        return S_OK;
    {
        const char *error = NULL;
        st = pw_stream_get_state(stream->pw, &error);
        WARN("stream %p connect timed out in state %d: %s.\n", stream, st, debugstr_a(error));
        return AUDCLNT_E_ENDPOINT_CREATE_FAILED;
    }
}

static BOOL calc_buffer_size(struct pipewire_stream *stream, SIZE_T *size, SIZE_T *packet_offset)
{
    UINT64 frames, bytes, packets;

    if (stream->duration <= 0 || !stream->info.rate || !stream->frame_size ||
        !stream->period_bytes || stream->period_bytes > UINT32_MAX)
        return FALSE;
    if ((UINT64)stream->duration > (UINT64_MAX - 9999999) / stream->info.rate)
        return FALSE;

    frames = ((UINT64)stream->duration * stream->info.rate + 9999999) / 10000000;
    if (!frames || frames > UINT32_MAX) return FALSE;
    bytes = frames * stream->frame_size;

    if (stream->dataflow == eRender)
    {
        /* The callback, ring offsets and buffer operations use UINT32 bytes. */
        if (bytes > UINT32_MAX / 2) return FALSE;
        *packet_offset = 0;
        bytes *= 2;
        *size = bytes;
    }
    else
    {
        packets = bytes / stream->period_bytes + !!(bytes % stream->period_bytes);
        bytes = packets * stream->period_bytes;
        if (bytes > UINT32_MAX || !capture_packet_offset(bytes, packet_offset)) return FALSE;
        if (packets > (SIZE_MAX - *packet_offset) / sizeof(ACPacket)) return FALSE;
        frames = bytes / stream->frame_size;
        *size = *packet_offset + packets * sizeof(ACPacket);
    }

    stream->bufsize_frames = frames;
    stream->real_bufsize_bytes = bytes;
    return TRUE;
}

static NTSTATUS pipewire_create_stream(void *args)
{
    struct create_stream_params *params = args;
    struct pipewire_stream *stream;
    SIZE_T size, packet_offset;
    UINT32 i;
    HRESULT hr;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("flow %d share %#x flags %#x period %lld dur %lld fmt %uch/%uHz/%ubit dev %s name %s.\n",
          params->flow, params->share, params->flags, (long long)params->period,
          (long long)params->duration, params->fmt->nChannels, params->fmt->nSamplesPerSec,
          params->fmt->wBitsPerSample, debugstr_a(params->device), debugstr_w(params->name));
    if (!pw_loop_global)
    {
        WARN("PipeWire main loop not running.\n");
        params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
        return STATUS_SUCCESS;
    }

    if (params->share == AUDCLNT_SHAREMODE_EXCLUSIVE)
    {
        TRACE("Exclusive mode not supported.\n");
        params->result = AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
        return STATUS_SUCCESS;
    }

    pw_thread_loop_lock(pw_loop_global);

    if (FAILED(hr = pipewire_connect(params->name)))
    {
        params->result = hr;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    if (!(stream = calloc(1, sizeof(*stream))))
    {
        WARN("Out of memory allocating stream.\n");
        params->result = E_OUTOFMEMORY;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    stream->dataflow = params->flow;
    for (i = 0; i < ARRAY_SIZE(stream->vol); ++i)
        stream->vol[i] = 1.f;

    hr = pipewire_info_from_waveformat(stream, params->fmt);
    TRACE("Obtaining format returns %08x\n", (unsigned)hr);
    if (FAILED(hr))
        goto exit;

    stream->frame_size = spa_format_bytes(stream->info.format) * stream->info.channels;
    if (!stream->frame_size)
    {
        hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        goto exit;
    }

    stream->def_period = params->period;
    stream->duration = params->duration;
    stream->flags = params->flags;
    stream->share = params->share;
    stream->mmdev_period_usec = params->period / 10;

    if (!(stream->device = strdup(params->device ? params->device : "")))
    {
        WARN("Out of memory duplicating device name.\n");
        hr = E_OUTOFMEMORY;
        goto exit;
    }

    if (!calc_period_bytes(params->period, stream->info.rate, 10000000,
                           stream->frame_size, &stream->period_bytes))
    {
        WARN("Invalid period: %lld hns at %u Hz.\n", (long long)params->period, stream->info.rate);
        hr = E_INVALIDARG;
        goto exit;
    }

    if (!calc_buffer_size(stream, &size, &packet_offset))
    {
        WARN("Invalid buffer duration %lld at %u Hz.\n", (long long)params->duration, stream->info.rate);
        hr = E_INVALIDARG;
        goto exit;
    }

    if (params->flow == eRender && is_surround_device(stream->device))
    {
        if (stream->info.channels > 2)
        {
            if (!surround_supported(&stream->info)) { hr = AUDCLNT_E_UNSUPPORTED_FORMAT; goto exit; }
            if (!(stream->surround = surround_create(&stream->info))) { hr = E_OUTOFMEMORY; goto exit; }
        }
        hr = pipewire_stream_connect(stream, NULL, params->name);
    }
    else hr = pipewire_stream_connect(stream, params->device, params->name);
    if (FAILED(hr))
        goto exit;
    /* Connecting can release the loop lock. Catch a removal which was already
     * reconciled before this stream could be added to g_streams. A later
     * removal will see it in the list and invalidate it in the usual way. */
    if (!stream_endpoint_present(stream))
    {
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
        goto exit;
    }

    stream->rate_connected = stream->info.rate;
    stream->latency = (REFERENCE_TIME)(stream->period_bytes / stream->frame_size)
                     * 10000000 / stream->info.rate + stream->def_period;

    list_init(&stream->packet_free_head);
    list_init(&stream->packet_filled_head);
    if (stream->dataflow == eRender)
    {
        if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer,
                                    zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
        {
            WARN("Out of memory allocating render buffer (%lu bytes).\n", (unsigned long)size);
            hr = E_OUTOFMEMORY;
        }
    }
    else
    {
        UINT32 capture_packets = stream->real_bufsize_bytes / stream->period_bytes;
        if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer,
                                    zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
        {
            WARN("Out of memory allocating capture buffer (%lu bytes).\n", (unsigned long)size);
            hr = E_OUTOFMEMORY;
        }
        else
        {
            ACPacket *cur_packet = (ACPacket *)((char *)stream->local_buffer + packet_offset);
            BYTE *data = stream->local_buffer;
            silence_buffer(stream->info.format, stream->local_buffer, stream->real_bufsize_bytes);
            for (i = 0; i < capture_packets; ++i, ++cur_packet)
            {
                list_add_tail(&stream->packet_free_head, &cur_packet->entry);
                cur_packet->data = data;
                data += stream->period_bytes;
            }

            /* staging ring fed by the process callback */
            size = stream->capture_ring_size = stream->real_bufsize_bytes;
            if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->capture_ring,
                                        zero_bits, &size, MEM_COMMIT, PAGE_READWRITE))
            {
                WARN("Out of memory allocating capture ring (%lu bytes).\n", (unsigned long)size);
                hr = E_OUTOFMEMORY;
            }
        }
    }

exit:
    if (FAILED(params->result = hr))
    {
        if (stream->pw)
        {
            pw_stream_destroy(stream->pw);
            stream->pw = NULL;
        }
        if (stream->local_buffer)
        {
            size = 0;
            NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
        }
        if (stream->capture_ring)
        {
            size = 0;
            NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->capture_ring, &size, MEM_RELEASE);
        }
        free(stream->surround);
        free(stream->device);
        free(stream);
    }

    if (SUCCEEDED(hr))
    {
        list_add_tail(&g_streams, &stream->entry);
        *params->channel_count = stream->info.channels;
        *params->stream = (stream_handle)(UINT_PTR)stream;
        TRACE("created stream %p, %u channels.\n", stream, stream->info.channels);
    }
    else
        WARN("failed: %#x.\n", (unsigned)hr);
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_release_stream(void *args)
{
    struct release_stream_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    struct pipewire_period *dead_period = NULL;
    SIZE_T size;

    if (ntdll_process_is_exiting())
    {
        params->result = S_OK;
        return STATUS_SUCCESS;
    }
    pw_thread_loop_lock(pw_loop_global);
    TRACE("stream %p.\n", stream);
    if (stream->underrun_count || stream->overrun_count || stream->bad_buffer_count)
        WARN("stream %p underran %u times, overran %u times, bad buffers %u.\n",
             stream, stream->underrun_count, stream->overrun_count, stream->bad_buffer_count);
    if (stream->period)
    {
        struct pipewire_period *period = stream->period;

        if (period->timer_stream == stream)
        {
            period->timer_stream = NULL;
            period->grid_valid = FALSE;
        }
        list_remove(&stream->period_entry);
        stream->period = NULL;
        if (list_empty(&period->streams))
        {
            list_remove(&period->entry);
            __atomic_store_n(&period->please_quit, 1, __ATOMIC_RELEASE);
            dead_period = period;
        }
    }
    if (stream->pw)
    {
        spa_hook_remove(&stream->stream_listener);
        pw_stream_destroy(stream->pw);
        stream->pw = NULL;
    }
    list_remove(&stream->entry);
    pw_thread_loop_unlock(pw_loop_global);

    if (dead_period)
    {
        NtWaitForSingleObject(dead_period->timer_thread, FALSE, NULL);
        NtClose(dead_period->timer_thread);
        free(dead_period->device);
        free(dead_period);
    }

    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
    }
    if (stream->local_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &size, MEM_RELEASE);
    }
    if (stream->capture_ring)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->capture_ring, &size, MEM_RELEASE);
    }
    free(stream->surround);
    free(stream->device);
    free(stream);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Capture slicing + period group timer (8628-style shared timer; one Wine
 * thread per (device, period) group)
 * ---------------------------------------------------------------------- */

/* Slice period-sized packets out of the staging ring.  Runs on the Wine
 * timer thread with the loop lock held: ntdll (QPC) is legal here. */
static void pipewire_read(struct pipewire_stream *stream)
{
    while (__atomic_load_n(&stream->cap_held_bytes, __ATOMIC_ACQUIRE) >= stream->period_bytes)
    {
        ACPacket *p;
        LARGE_INTEGER stamp;

        if (!(p = (ACPacket *)list_head(&stream->packet_free_head)))
        {
            p = (ACPacket *)list_head(&stream->packet_filled_head);
            if (!p) return;
        }
        else
        {
            stream->held_bytes += stream->period_bytes;
        }
        NtQueryPerformanceCounter(&stamp, NULL);
        p->qpcpos = stamp.QuadPart;
        p->devpos = stream->capture_written - stream->cap_held_bytes;
        list_remove(&p->entry);
        list_add_tail(&stream->packet_filled_head, &p->entry);

        copy_from_ring(p->data, stream->capture_ring, stream->capture_ring_size,
                       stream->cap_read_offs, stream->period_bytes);
        clear_unused_sample_bits(stream, p->data, stream->period_bytes);
        stream->cap_read_offs = ((UINT64)stream->cap_read_offs + stream->period_bytes) % stream->capture_ring_size;
        __atomic_sub_fetch(&stream->cap_held_bytes, stream->period_bytes, __ATOMIC_RELEASE);
    }
}

static BOOL pipewire_stream_get_time(struct pipewire_stream *stream, UINT64 mono_ns, UINT64 *now)
{
    struct pw_time pwt;

    if (!stream->started || !stream_valid(stream) ||
        pw_stream_get_time_n(stream->pw, &pwt, sizeof(pwt)) < 0 ||
        !pwt.now || !pwt.rate.denom || mono_ns < (UINT64)pwt.now ||
        mono_ns - pwt.now >= 1000000000)
        return FALSE;

    /* Extrapolate the graph clock between its once-per-cycle updates so the
     * period grid does not chase quantum-sized steps when periods differ. */
    *now = pwt.ticks * (UINT64)pwt.rate.num * 1000000 / pwt.rate.denom
           + (mono_ns - pwt.now) / 1000;
    return TRUE;
}

static void pipewire_period_timer_loop(void *args)
{
    struct pipewire_period *period = args;
    struct pipewire_stream *stream;
    LARGE_INTEGER delay;
    UINT64 now = 0;

    delay.QuadPart = -(INT64)period->period_usec * 10;

    while (!__atomic_load_n(&period->please_quit, __ATOMIC_ACQUIRE))
    {
        struct timespec ts;
        UINT64 mono_ns;
        BOOL advance = TRUE;

        NtDelayExecution(FALSE, &delay);

        if (ntdll_process_is_exiting()) break;
        pw_thread_loop_lock(pw_loop_global);
        delay.QuadPart = -(INT64)period->period_usec * 10;

        clock_gettime(CLOCK_MONOTONIC, &ts);
        mono_ns = (UINT64)ts.tv_sec * 1000000000 + ts.tv_nsec;

        if (period->timer_stream &&
            !pipewire_stream_get_time(period->timer_stream, mono_ns, &now))
        {
            period->timer_stream = NULL;
            period->grid_valid = FALSE;
        }
        if (!period->timer_stream)
        {
            LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
            {
                if (pipewire_stream_get_time(stream, mono_ns, &now))
                {
                    period->timer_stream = stream;
                    period->grid_valid = FALSE;
                    break;
                }
            }
        }

        /* Without a usable graph clock, advance at the nominal period. */
        if (!period->timer_stream)
            period->grid_valid = FALSE;
        else if (!period->grid_valid)
        {
            /* (re)acquire the grid; start draining next tick, mirroring the
             * one-period start absorb of the old per-stream loop */
            period->last_time = now;
            period->grid_valid = TRUE;
            advance = FALSE;
        }
        else
        {
            INT64 adjust = (INT64)(period->last_time + period->period_usec) - (INT64)now;

            if (adjust > 1000000 || adjust < -1000000)
            {
                /* graph clock stalled or jumped: re-acquire the grid next tick */
                period->grid_valid = FALSE;
                advance = FALSE;
            }
            else
            {
                if (adjust > (INT64)(period->period_usec / 2))
                    adjust = period->period_usec / 2;
                else if (adjust < -(INT64)(period->period_usec / 2))
                    adjust = -(INT64)(period->period_usec / 2);

                delay.QuadPart = -((INT64)period->period_usec + adjust) * 10;
                period->last_time += period->period_usec;
            }
        }

        if (advance)
        {
            LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
            {
                if (!stream->started || !stream_valid(stream))
                    continue;
                if (stream->dataflow == eRender)
                {
                    UINT32 adv = min(stream->period_bytes, stream->held_bytes);
                    stream->lcl_offs_bytes = ((UINT64)stream->lcl_offs_bytes + adv) % stream->real_bufsize_bytes;
                    stream->held_bytes -= adv;
                }
                else
                    pipewire_read(stream);
            }
        }

        LIST_FOR_EACH_ENTRY(stream, &period->streams, struct pipewire_stream, period_entry)
        {
            if (stream->underrun_count && !stream->underrun_logged)
            {
                WARN("stream %p first underrun (count %u).\n", stream, stream->underrun_count);
                stream->underrun_logged = TRUE;
            }
            if (stream->overrun_count && !stream->overrun_logged)
            {
                WARN("stream %p first overrun (count %u).\n", stream, stream->overrun_count);
                stream->overrun_logged = TRUE;
            }
            if (stream->bad_buffer_count && !stream->bad_buffer_logged)
            {
                WARN("stream %p first bad process buffer (count %u).\n",
                     stream, stream->bad_buffer_count);
                stream->bad_buffer_logged = TRUE;
            }
            if (stream->event)
                NtSetEvent(stream->event, NULL);
        }

        pw_thread_loop_unlock(pw_loop_global);
    }
    PsTerminateSystemThread(0);
}

/* Called with the loop lock held. */
static HRESULT pipewire_add_stream_to_period(struct pipewire_stream *stream)
{
    static const WCHAR name[] = {'w','i','n','e','p','i','p','e','w','i','r','e','_','t','i','m','e','r',0};
    struct pipewire_period *period;

    if (stream->period)
        return S_OK;

    LIST_FOR_EACH_ENTRY(period, &active_periods, struct pipewire_period, entry)
    {
        if (period->period_usec == stream->mmdev_period_usec && !strcmp(period->device, stream->device))
        {
            stream->period = period;
            list_add_tail(&period->streams, &stream->period_entry);
            TRACE("stream %p joins period %p (%llu us, dev %s).\n", stream, period,
                  (unsigned long long)period->period_usec, debugstr_a(period->device));
            return S_OK;
        }
    }

    if (!(period = calloc(1, sizeof(*period))))
        return E_OUTOFMEMORY;
    if (!(period->device = strdup(stream->device)))
    {
        free(period);
        return E_OUTOFMEMORY;
    }
    period->period_usec = stream->mmdev_period_usec;
    list_init(&period->streams);
    stream->period = period;
    list_add_tail(&period->streams, &stream->period_entry);
    list_add_tail(&active_periods, &period->entry);

    if (create_unix_thread(&period->timer_thread, name, pipewire_period_timer_loop, period))
    {
        ERR("Failed to create timer thread for period %llu us.\n",
            (unsigned long long)stream->mmdev_period_usec);
        list_remove(&stream->period_entry);
        list_remove(&period->entry);
        stream->period = NULL;
        free(period->device);
        free(period);
        return E_FAIL;
    }
    TRACE("stream %p created period %p (%llu us, dev %s).\n", stream, period,
          (unsigned long long)period->period_usec, debugstr_a(period->device));
    return S_OK;
}

static NTSTATUS pipewire_start(void *args)
{
    struct start_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("stream %p.\n", stream);
    params->result = S_OK;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = S_OK;
        return STATUS_SUCCESS;
    }

    if ((stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) && !stream->event)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_EVENTHANDLE_NOT_SET;
        return STATUS_SUCCESS;
    }

    if (stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_NOT_STOPPED;
        return STATUS_SUCCESS;
    }

    if (pw_stream_set_active(stream->pw, true) < 0)
    {
        /* mirrors pulse_start's failed-uncork path */
        WARN("pw_stream_set_active failed for stream %p.\n", stream);
        params->result = E_FAIL;
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    if (FAILED(params->result = pipewire_add_stream_to_period(stream)))
    {
        if (pw_stream_set_active(stream->pw, false) < 0)
            WARN("pw_stream_set_active(false) rollback failed for stream %p.\n", stream);
        pw_thread_loop_unlock(pw_loop_global);
        return STATUS_SUCCESS;
    }

    stream->started = TRUE;
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_stop(void *args)
{
    struct stop_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("stream %p.\n", stream);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (!stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = S_FALSE;
        return STATUS_SUCCESS;
    }

    if (pw_stream_set_active(stream->pw, false) < 0)
    {
        WARN("pw_stream_set_active(false) failed for stream %p.\n", stream);
        pw_thread_loop_unlock(pw_loop_global);
        params->result = E_FAIL;
        return STATUS_SUCCESS;
    }
    stream->started = FALSE;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_reset(void *args)
{
    struct reset_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("stream %p.\n", stream);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (stream->started)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_NOT_STOPPED;
        return STATUS_SUCCESS;
    }

    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_BUFFER_OPERATION_PENDING;
        return STATUS_SUCCESS;
    }

    if (pw_stream_flush(stream->pw, false) < 0)
    {
        WARN("pw_stream_flush failed for stream %p.\n", stream);
        pw_thread_loop_unlock(pw_loop_global);
        params->result = E_FAIL;
        return STATUS_SUCCESS;
    }

    if (stream->dataflow == eRender)
    {
        stream->clock_lastpos = stream->clock_written = 0;
        stream->pa_offs_bytes = stream->lcl_offs_bytes = 0;
        stream->held_bytes = 0;
        stream->render_request_bytes = stream->last_render_request_bytes = 0;
        stream->failed_render_capacity = 0;
        if (stream->surround) surround_reset(stream->surround);
        __atomic_store_n(&stream->pa_held_bytes, 0, __ATOMIC_RELEASE);
    }
    else
    {
        ACPacket *p;
        stream->capture_written = stream->clock_written = stream->clock_lastpos = 0;
        stream->held_bytes = 0;
        stream->cap_read_offs = 0;
        __atomic_store_n(&stream->cap_held_bytes, 0, __ATOMIC_RELEASE);

        if ((p = stream->locked_ptr))
        {
            stream->locked_ptr = NULL;
            list_add_tail(&stream->packet_free_head, &p->entry);
        }
        list_move_tail(&stream->packet_free_head, &stream->packet_filled_head);
    }
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Render / capture buffer transfer
 * ---------------------------------------------------------------------- */

static BOOL alloc_tmp_buffer(struct pipewire_stream *stream, SIZE_T bytes)
{
    SIZE_T size;

    if (stream->tmp_buffer_bytes >= bytes)
        return TRUE;

    if (stream->tmp_buffer)
    {
        size = 0;
        NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer, &size, MEM_RELEASE);
        stream->tmp_buffer = NULL;
        stream->tmp_buffer_bytes = 0;
    }
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&stream->tmp_buffer,
                                zero_bits, &bytes, MEM_COMMIT, PAGE_READWRITE))
    {
        WARN("Out of memory allocating tmp buffer (%lu bytes).\n", (unsigned long)bytes);
        return FALSE;
    }

    stream->tmp_buffer_bytes = bytes;
    return TRUE;
}

static SIZE_T render_ring_limit(const struct pipewire_stream *stream)
{
    SIZE_T app_bytes = stream->bufsize_frames * stream->frame_size;
    SIZE_T quantum = stream->last_render_request_bytes;

    /* Leave room for the next WASAPI write alongside one graph cycle. */
    if (quantum > UINT32_MAX - app_bytes) return UINT32_MAX - UINT32_MAX % stream->frame_size;
    return app_bytes + max(quantum, app_bytes);
}

static void update_render_ring_size(struct pipewire_stream *stream)
{
    SIZE_T capacity, size, unread, tail, release_size = 0;
    BYTE *buffer = NULL;

    if (stream->render_request_bytes == stream->last_render_request_bytes) return;
    stream->last_render_request_bytes = stream->render_request_bytes;
    capacity = render_ring_limit(stream);
    if (capacity <= stream->real_bufsize_bytes) return;
    if (stream->failed_render_capacity && capacity >= stream->failed_render_capacity) return;

    size = capacity;
    if (NtAllocateVirtualMemory(GetCurrentProcess(), (void **)&buffer, zero_bits,
                                &size, MEM_COMMIT, PAGE_READWRITE))
    {
        stream->failed_render_capacity = capacity;
        return;
    }

    /* Both readers end at the same write position, even when one runs ahead. */
    unread = __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE);
    tail = max(unread, stream->held_bytes);
    copy_from_ring(buffer + (tail - unread), stream->local_buffer, stream->real_bufsize_bytes,
                   stream->pa_offs_bytes, unread);
    stream->pa_offs_bytes = tail - unread;
    stream->lcl_offs_bytes = tail - stream->held_bytes;
    NtFreeVirtualMemory(GetCurrentProcess(), (void **)&stream->local_buffer, &release_size, MEM_RELEASE);
    stream->local_buffer = buffer;
    size = min(size, UINT32_MAX);
    stream->real_bufsize_bytes = size - size % stream->frame_size;
}

static UINT32 pipewire_render_writable_frames(struct pipewire_stream *stream)
{
    SIZE_T unread = __atomic_load_n(&stream->pa_held_bytes, __ATOMIC_ACQUIRE);
    SIZE_T limit = min(render_ring_limit(stream), stream->real_bufsize_bytes);

    /* The WASAPI timer can advance before PipeWire reads the queued samples. */
    return min(stream->bufsize_frames - stream->held_bytes / stream->frame_size,
               (limit - min(unread, limit)) / stream->frame_size);
}

static UINT32 pipewire_capture_padding(struct pipewire_stream *stream)
{
    ACPacket *packet = stream->locked_ptr;
    if (!packet && !list_empty(&stream->packet_filled_head))
    {
        packet = (ACPacket *)list_head(&stream->packet_filled_head);
        stream->locked_ptr = packet;
        list_remove(&packet->entry);
    }
    return stream->held_bytes / stream->frame_size;
}

static NTSTATUS pipewire_get_render_buffer(void *args)
{
    struct get_render_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    size_t bytes;
    UINT32 wri_offs_bytes;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }

    if (!params->frames)
    {
        pw_thread_loop_unlock(pw_loop_global);
        *params->data = NULL;
        params->result = S_OK;
        return STATUS_SUCCESS;
    }

    if (params->frames > pipewire_render_writable_frames(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_BUFFER_TOO_LARGE;
        return STATUS_SUCCESS;
    }

    /* Honor the space already offered before applying a smaller graph quantum. */
    update_render_ring_size(stream);
    bytes = (SIZE_T)params->frames * stream->frame_size;
    wri_offs_bytes = ((UINT64)stream->lcl_offs_bytes + stream->held_bytes) % stream->real_bufsize_bytes;
    if (bytes > stream->real_bufsize_bytes - wri_offs_bytes)
    {
        if (!alloc_tmp_buffer(stream, bytes))
        {
            pw_thread_loop_unlock(pw_loop_global);
            WARN("Out of memory for render wrap buffer, stream %p.\n", stream);
            params->result = E_OUTOFMEMORY;
            return STATUS_SUCCESS;
        }
        *params->data = stream->tmp_buffer;
        stream->locked = -(INT64)bytes;
    }
    else
    {
        *params->data = stream->local_buffer + wri_offs_bytes;
        stream->locked = bytes;
    }

    silence_buffer(stream->info.format, *params->data, bytes);

    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static void pipewire_wrap_buffer(struct pipewire_stream *stream, BYTE *buffer, UINT32 written_bytes)
{
    UINT32 wri_offs_bytes = ((UINT64)stream->lcl_offs_bytes + stream->held_bytes) % stream->real_bufsize_bytes;
    UINT32 chunk_bytes = stream->real_bufsize_bytes - wri_offs_bytes;

    if (written_bytes <= chunk_bytes)
    {
        memcpy(stream->local_buffer + wri_offs_bytes, buffer, written_bytes);
    }
    else
    {
        memcpy(stream->local_buffer + wri_offs_bytes, buffer, chunk_bytes);
        memcpy(stream->local_buffer, buffer + chunk_bytes, written_bytes - chunk_bytes);
    }
}

static NTSTATUS pipewire_release_render_buffer(void *args)
{
    struct release_render_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    UINT32 written_bytes, locked_bytes;
    BYTE *buffer;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream->locked || !params->written_frames)
    {
        stream->locked = 0;
        pw_thread_loop_unlock(pw_loop_global);
        params->result = params->written_frames ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
        return STATUS_SUCCESS;
    }

    locked_bytes = stream->locked >= 0 ? stream->locked : -(INT64)stream->locked;
    if (params->written_frames > locked_bytes / stream->frame_size)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_INVALID_SIZE;
        return STATUS_SUCCESS;
    }

    if (stream->locked >= 0)
        buffer = stream->local_buffer + ((UINT64)stream->lcl_offs_bytes + stream->held_bytes) % stream->real_bufsize_bytes;
    else
        buffer = stream->tmp_buffer;

    written_bytes = params->written_frames * stream->frame_size;
    if (params->flags & AUDCLNT_BUFFERFLAGS_SILENT)
        silence_buffer(stream->info.format, buffer, written_bytes);

    if (stream->locked < 0)
        pipewire_wrap_buffer(stream, buffer, written_bytes);

    stream->held_bytes += written_bytes;
    __atomic_add_fetch(&stream->pa_held_bytes, written_bytes, __ATOMIC_RELEASE);
    stream->clock_written += written_bytes;
    stream->locked = 0;

    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_capture_buffer(void *args)
{
    struct get_capture_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    ACPacket *packet;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    if (stream->locked)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }

    pipewire_capture_padding(stream);
    if ((packet = stream->locked_ptr))
    {
        *params->frames = stream->period_bytes / stream->frame_size;
        *params->flags = 0;
        /* Absolute packet positions preserve gaps without altering older queued packets. */
        if (packet->devpos != stream->clock_written)
            *params->flags |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
        if (params->devpos)
            *params->devpos = packet->devpos / stream->frame_size;
        if (params->qpcpos)
            *params->qpcpos = packet->qpcpos;
        *params->data = packet->data;
    }
    else
        *params->frames = 0;
    stream->locked = *params->frames;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = *params->frames ? S_OK : AUDCLNT_S_BUFFER_EMPTY;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_release_capture_buffer(void *args)
{
    struct release_capture_buffer_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream->locked && params->done)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_OUT_OF_ORDER;
        return STATUS_SUCCESS;
    }
    if (params->done && stream->locked != params->done)
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_INVALID_SIZE;
        return STATUS_SUCCESS;
    }
    if (params->done)
    {
        ACPacket *packet = stream->locked_ptr;
        stream->locked_ptr = NULL;
        stream->held_bytes -= stream->period_bytes;
        stream->clock_written = packet->devpos + stream->period_bytes;
        list_add_tail(&stream->packet_free_head, &packet->entry);
    }
    stream->locked = 0;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * Clocks / sizes / volumes / events / rate
 * ---------------------------------------------------------------------- */

static NTSTATUS pipewire_get_current_padding(void *args)
{
    struct get_current_padding_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (stream->dataflow == eRender)
        *params->padding = stream->bufsize_frames - pipewire_render_writable_frames(stream);
    else
        *params->padding = pipewire_capture_padding(stream);
    pw_thread_loop_unlock(pw_loop_global);

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_buffer_size(void *args)
{
    struct get_buffer_size_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    params->result = S_OK;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
    else
        *params->frames = stream->bufsize_frames;
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_latency(void *args)
{
    struct get_latency_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    *params->latency = stream->latency;
    TRACE("stream %p latency %u ms.\n", stream, (unsigned)(*params->latency / 10000));
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_next_packet_size(void *args)
{
    struct get_next_packet_size_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }
    pipewire_capture_padding(stream);
    if (stream->locked_ptr)
        *params->frames = stream->period_bytes / stream->frame_size;
    else
        *params->frames = 0;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_frequency(void *args)
{
    struct get_frequency_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    /* Rate adjustment changes playback speed, not the clock's unit scale. */
    *params->freq = stream->rate_connected;
    if (stream->share == AUDCLNT_SHAREMODE_SHARED)
        *params->freq *= stream->frame_size;
    pw_thread_loop_unlock(pw_loop_global);
    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_get_position(void *args)
{
    struct get_position_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        pw_thread_loop_unlock(pw_loop_global);
        params->result = AUDCLNT_E_DEVICE_INVALIDATED;
        return STATUS_SUCCESS;
    }

    if (stream->dataflow == eCapture)
        *params->pos = stream->capture_written;
    else
        *params->pos = stream->clock_written - stream->held_bytes;

    if (*params->pos < stream->clock_lastpos)
        *params->pos = stream->clock_lastpos;
    else
        stream->clock_lastpos = *params->pos;

    if (stream->share == AUDCLNT_SHAREMODE_EXCLUSIVE || params->device)
        *params->pos /= stream->frame_size;
    pw_thread_loop_unlock(pw_loop_global);

    if (params->qpctime)
    {
        LARGE_INTEGER stamp;
        NtQueryPerformanceCounter(&stamp, NULL);
        *params->qpctime = stamp.QuadPart;
    }

    params->result = S_OK;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_volumes(void *args)
{
    struct set_volumes_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    unsigned int i;

    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    if (stream_valid(stream))
        for (i = 0; i < stream->info.channels; i++)
            stream->vol[i] = params->volumes[i] * params->master_volume *
                             params->session_volumes[i];
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_event_handle(void *args)
{
    struct set_event_handle_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("stream %p event %p.\n", stream, params->event);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
    else if (!(stream->flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK))
        hr = AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
    else if (stream->event)
        hr = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
    else
        stream->event = params->event;
    pw_thread_loop_unlock(pw_loop_global);

    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_set_sample_rate(void *args)
{
    struct set_sample_rate_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);
    HRESULT hr = S_OK;
    float ratio;
    SIZE_T period_bytes;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    TRACE("stream %p rate %f.\n", stream, params->rate);
    pw_thread_loop_lock(pw_loop_global);
    if (!stream_valid(stream))
    {
        hr = AUDCLNT_E_DEVICE_INVALIDATED;
        goto exit;
    }
    if (stream->dataflow != eRender)
    {
        hr = E_NOTIMPL;
        goto exit;
    }

    /* PulseAudio rejects rates outside [1, 48000 * 8] in
     * pa_stream_update_sample_rate; mirror winepulse's observable failure
     * code for rates the resampler cannot honor (the negated comparison
     * also catches NaN). */
    if (!(params->rate >= 1.0f && params->rate <= 384000.0f))
    {
        WARN("Unsupported sample rate %f.\n", params->rate);
        hr = E_OUTOFMEMORY;
        goto exit;
    }

    if (!calc_period_bytes(stream->mmdev_period_usec, (UINT32)params->rate, 1000000,
                           stream->frame_size, &period_bytes))
    {
        WARN("Invalid period after rate change: %llu us at %u Hz.\n",
             (unsigned long long)stream->mmdev_period_usec, (unsigned)params->rate);
        hr = E_INVALIDARG;
        goto exit;
    }

    ratio = params->rate / (float)stream->rate_connected;
    if (pw_stream_set_control(stream->pw, SPA_PROP_rate, 1, &ratio, 0) < 0)
    {
        /* needs PipeWire >= 1.2.6 and an active adaptive resampler */
        WARN("pw_stream_set_control(rate) failed for stream %p.\n", stream);
        hr = E_NOTIMPL;
        goto exit;
    }

    /* Rate adjustment must not discard queued frames or an acquired buffer. */
    stream->period_bytes = period_bytes;
    stream->info.rate = params->rate;

exit:
    pw_thread_loop_unlock(pw_loop_global);
    params->result = hr;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_is_started(void *args)
{
    struct is_started_params *params = args;
    struct pipewire_stream *stream = handle_get_stream(params->stream);

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    pw_thread_loop_lock(pw_loop_global);
    params->result = stream_valid(stream) && stream->started ? S_OK : S_FALSE;
    pw_thread_loop_unlock(pw_loop_global);
    return STATUS_SUCCESS;
}

static void loopback_query_global(void *data, uint32_t id, uint32_t permissions,
                                 const char *type, uint32_t version, const struct spa_dict *props)
{
    struct probe *probe = data;
    const char *name;

    if (!type || !props) return;
    if (!strcmp(type, PW_TYPE_INTERFACE_Node))
    {
        struct probe_node *node;
        EDataFlow flow;

        name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (!get_node_flow(spa_dict_lookup(props, PW_KEY_MEDIA_CLASS), &flow) || flow == eCapture ||
            !name || !name[0] || !device_is_sink(name)) return;
        if (!(node = calloc(1, sizeof(*node))))
        {
            probe->core_error = TRUE;
            return;
        }
        if (!(node->node_name = strdup(name)))
        {
            free(node);
            probe->core_error = TRUE;
            return;
        }
        node->id = id;
        list_add_tail(&probe->nodes, &node->entry);
        return;
    }
    if (strcmp(type, PW_TYPE_INTERFACE_Metadata) || probe->meta_default) return;
    name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
    if (!name || strcmp(name, "default")) return;

    probe->meta_default = pw_registry_bind(probe->registry, id, type, min(version, PW_VERSION_METADATA), 0);
    if (probe->meta_default)
    {
        probe->meta_default_id = id;
        if (pw_metadata_add_listener(probe->meta_default, &probe->meta_default_listener,
                                      &probe_metadata_events, probe) < 0)
            probe->core_error = TRUE;
    }
}

static const struct pw_registry_events loopback_query_registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = loopback_query_global,
    .global_remove = on_probe_registry_global_remove,
};

/* Called with the loop lock held. Snapshot the default metadata and live
 * sink names, without binding devices or probing formats. */
static HRESULT get_current_loopback_sink(char *sink, size_t size)
{
    struct probe query = {0}, *probe = &query;
    struct probe_node *node, *next;
    HRESULT result = AUDCLNT_E_DEVICE_INVALIDATED;

    list_init(&probe->nodes);
    list_init(&probe->devices);
    probe->loop = pw_loop_global;
    probe->core = pw_core_global;
    if (!(probe->registry = pw_core_get_registry(probe->core, PW_VERSION_REGISTRY, 0))) return result;
    if (pw_core_add_listener(probe->core, &probe->core_listener, &probe_core_events, probe) < 0 ||
        pw_registry_add_listener(probe->registry, &probe->registry_listener, &loopback_query_registry_events, probe) < 0)
        goto done;
    /* The first sync discovers and binds metadata. The second receives its
     * properties. Unrelated stream notifications cannot complete a sync. */
    if (probe_roundtrip(probe) && probe_roundtrip(probe) && probe->default_sink[0])
        LIST_FOR_EACH_ENTRY(node, &probe->nodes, struct probe_node, entry)
            if (!strcmp(node->node_name, probe->default_sink))
            {
                copy_cstr(sink, size, probe->default_sink);
                result = S_OK;
                break;
            }
done:
    LIST_FOR_EACH_ENTRY_SAFE(node, next, &probe->nodes, struct probe_node, entry)
        release_probe_node(node);
    if (probe->meta_default)
    {
        spa_hook_remove(&probe->meta_default_listener);
        pw_proxy_destroy((struct pw_proxy *)probe->meta_default);
    }
    spa_hook_remove(&probe->registry_listener);
    pw_proxy_destroy((struct pw_proxy *)probe->registry);
    spa_hook_remove(&probe->core_listener);
    return result;
}

static NTSTATUS pipewire_get_loopback_capture_device(void *args)
{
    struct get_loopback_capture_device_params *params = args;
    const char *device = params->device;
    const char *sink;
    char current_sink[256];
    UINT32 needed;

    if (pipewire_is_exiting(&params->result)) return STATUS_SUCCESS;
    /* Resolve the render device string to a concrete sink node name; an
     * empty string means the session-manager default sink.  create_stream
     * then sets PW_KEY_STREAM_CAPTURE_SINK for that name. */
    if (device && device[0] && !is_surround_device(device))
    {
        if (!device_is_sink(device))
        {
            WARN("loopback target %s is not a sink.\n", debugstr_a(device));
            params->result = E_FAIL;
            return STATUS_SUCCESS;
        }
        sink = device;
    }
    else
    {
        if (!pw_loop_global)
        {
            params->result = AUDCLNT_E_ENDPOINT_CREATE_FAILED;
            return STATUS_SUCCESS;
        }
        pw_thread_loop_lock(pw_loop_global);
        params->result = pipewire_connect(params->name);
        if (SUCCEEDED(params->result))
            params->result = get_current_loopback_sink(current_sink, sizeof(current_sink));
        pw_thread_loop_unlock(pw_loop_global);
        if (FAILED(params->result)) return STATUS_SUCCESS;
        sink = current_sink;
    }

    needed = strlen(sink) + 1;
    if (params->ret_device_len < needed || !params->ret_device)
    {
        params->ret_device_len = needed;
        params->result = STATUS_BUFFER_TOO_SMALL;
        return STATUS_SUCCESS;
    }
    memcpy(params->ret_device, sink, needed);
    TRACE("loopback capture from sink %s.\n", debugstr_a(sink));
    params->result = S_OK;
    return STATUS_SUCCESS;
}

/* ----------------------------------------------------------------------
 * MIDI delegation + dispatch tables
 * ---------------------------------------------------------------------- */

static NTSTATUS pipewire_midi_get_driver(void *args)
{
    static const WCHAR driver[] = {'a','l','s','a',0};

    /* Delegate MIDI to winealsa, exactly as winepulse does. */
    memcpy(args, driver, sizeof(driver));
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_not_implemented(void *args)
{
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    pipewire_process_attach,
    pipewire_process_detach,
    pipewire_main_loop_start,
    pipewire_main_loop_stop,
    pipewire_get_endpoint_ids,
    pipewire_create_stream,
    pipewire_release_stream,
    pipewire_start,
    pipewire_stop,
    pipewire_reset,
    pipewire_get_render_buffer,
    pipewire_release_render_buffer,
    pipewire_get_capture_buffer,
    pipewire_release_capture_buffer,
    pipewire_is_format_supported,
    pipewire_get_loopback_capture_device,
    pipewire_get_mix_format,
    pipewire_get_device_period,
    pipewire_get_buffer_size,
    pipewire_get_latency,
    pipewire_get_current_padding,
    pipewire_get_next_packet_size,
    pipewire_get_frequency,
    pipewire_get_position,
    pipewire_set_volumes,
    pipewire_set_event_handle,
    pipewire_set_sample_rate,
    pipewire_test_connect,
    pipewire_is_started,
    pipewire_get_prop_value,
    pipewire_midi_get_driver,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_start_endpoint_notifications,
    pipewire_wait_endpoint_changes,
    pipewire_stop_endpoint_notifications,
    pipewire_interrupt_endpoint_notifications,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == funcs_count);

#ifdef _WIN64

typedef UINT PTR32;

static NTSTATUS pipewire_wow64_process_attach(void *args)
{
    SYSTEM_BASIC_INFORMATION info;

    if (ntdll_process_is_exiting()) return STATUS_SUCCESS;
    NtQuerySystemInformation(SystemEmulationBasicInformation, &info, sizeof(info), NULL);
    zero_bits = (ULONG_PTR)info.HighestUserAddress | 0x7fffffff;

    return pipewire_process_attach( args );
}

static NTSTATUS pipewire_wow64_get_endpoint_ids(void *args)
{
    struct
    {
        EDataFlow flow;
        PTR32 endpoints;
        unsigned int size;
        HRESULT result;
        unsigned int num;
        unsigned int default_idx;
    } *params32 = args;
    struct get_endpoint_ids_params params =
    {
        .flow = params32->flow,
        .endpoints = ULongToPtr(params32->endpoints),
        .size = params32->size
    };
    pipewire_get_endpoint_ids(&params);
    params32->size = params.size;
    params32->result = params.result;
    params32->num = params.num;
    params32->default_idx = params.default_idx;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_create_stream(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        DWORD flags;
        REFERENCE_TIME duration;
        REFERENCE_TIME period;
        PTR32 fmt;
        HRESULT result;
        PTR32 channel_count;
        PTR32 stream;
    } *params32 = args;
    struct create_stream_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .flags = params32->flags,
        .duration = params32->duration,
        .period = params32->period,
        .fmt = ULongToPtr(params32->fmt),
        .channel_count = ULongToPtr(params32->channel_count),
        .stream = ULongToPtr(params32->stream)
    };
    pipewire_create_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_release_stream(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
    } *params32 = args;
    struct release_stream_params params =
    {
        .stream = params32->stream,
    };
    pipewire_release_stream(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_render_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        UINT32 frames;
        HRESULT result;
        PTR32 data;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_render_buffer_params params =
    {
        .stream = params32->stream,
        .frames = params32->frames,
        .data = &data
    };
    pipewire_get_render_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_capture_buffer(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 data;
        PTR32 frames;
        PTR32 flags;
        PTR32 devpos;
        PTR32 qpcpos;
    } *params32 = args;
    BYTE *data = NULL;
    struct get_capture_buffer_params params =
    {
        .stream = params32->stream,
        .data = &data,
        .frames = ULongToPtr(params32->frames),
        .flags = ULongToPtr(params32->flags),
        .devpos = ULongToPtr(params32->devpos),
        .qpcpos = ULongToPtr(params32->qpcpos)
    };
    pipewire_get_capture_buffer(&params);
    params32->result = params.result;
    *(unsigned int *)ULongToPtr(params32->data) = PtrToUlong(data);
    return STATUS_SUCCESS;
};

static NTSTATUS pipewire_wow64_is_format_supported(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        AUDCLNT_SHAREMODE share;
        PTR32 fmt_in;
        HRESULT result;
    } *params32 = args;
    struct is_format_supported_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .share = params32->share,
        .fmt_in = ULongToPtr(params32->fmt_in),
    };
    pipewire_is_format_supported(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_loopback_capture_device(void *args)
{
    struct
    {
        PTR32 name;
        PTR32 device;
        PTR32 ret_device;
        UINT32 ret_device_len;
        HRESULT result;
    } *params32 = args;

    struct get_loopback_capture_device_params params =
    {
        .name = ULongToPtr(params32->name),
        .device = ULongToPtr(params32->device),
        .ret_device = ULongToPtr(params32->ret_device),
        .ret_device_len = params32->ret_device_len,
    };

    pipewire_get_loopback_capture_device(&params);
    params32->result = params.result;
    params32->ret_device_len = params.ret_device_len;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_mix_format(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 fmt;
        HRESULT result;
    } *params32 = args;
    struct get_mix_format_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .fmt = ULongToPtr(params32->fmt),
    };
    pipewire_get_mix_format(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_device_period(void *args)
{
    struct
    {
        PTR32 device;
        EDataFlow flow;
        HRESULT result;
        PTR32 def_period;
        PTR32 min_period;
    } *params32 = args;
    struct get_device_period_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .def_period = ULongToPtr(params32->def_period),
        .min_period = ULongToPtr(params32->min_period),
    };
    pipewire_get_device_period(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_buffer_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_buffer_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    pipewire_get_buffer_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_latency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 latency;
    } *params32 = args;
    struct get_latency_params params =
    {
        .stream = params32->stream,
        .latency = ULongToPtr(params32->latency)
    };
    pipewire_get_latency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_current_padding(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 padding;
    } *params32 = args;
    struct get_current_padding_params params =
    {
        .stream = params32->stream,
        .padding = ULongToPtr(params32->padding)
    };
    pipewire_get_current_padding(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_next_packet_size(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 frames;
    } *params32 = args;
    struct get_next_packet_size_params params =
    {
        .stream = params32->stream,
        .frames = ULongToPtr(params32->frames)
    };
    pipewire_get_next_packet_size(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_frequency(void *args)
{
    struct
    {
        stream_handle stream;
        HRESULT result;
        PTR32 freq;
    } *params32 = args;
    struct get_frequency_params params =
    {
        .stream = params32->stream,
        .freq = ULongToPtr(params32->freq)
    };
    pipewire_get_frequency(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_position(void *args)
{
    struct
    {
        stream_handle stream;
        BOOL device;
        HRESULT result;
        PTR32 pos;
        PTR32 qpctime;
    } *params32 = args;
    struct get_position_params params =
    {
        .stream = params32->stream,
        .device = params32->device,
        .pos = ULongToPtr(params32->pos),
        .qpctime = ULongToPtr(params32->qpctime)
    };
    pipewire_get_position(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_set_volumes(void *args)
{
    struct
    {
        stream_handle stream;
        float master_volume;
        PTR32 volumes;
        PTR32 session_volumes;
    } *params32 = args;
    struct set_volumes_params params =
    {
        .stream = params32->stream,
        .master_volume = params32->master_volume,
        .volumes = ULongToPtr(params32->volumes),
        .session_volumes = ULongToPtr(params32->session_volumes),
    };
    return pipewire_set_volumes(&params);
}

static NTSTATUS pipewire_wow64_set_event_handle(void *args)
{
    struct
    {
        stream_handle stream;
        PTR32 event;
        HRESULT result;
    } *params32 = args;
    struct set_event_handle_params params =
    {
        .stream = params32->stream,
        .event = ULongToHandle(params32->event)
    };
    pipewire_set_event_handle(&params);
    params32->result = params.result;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_test_connect(void *args)
{
    struct
    {
        PTR32 name;
        enum driver_priority priority;
        BOOL endpoint_notifications;
    } *params32 = args;
    struct test_connect_params params =
    {
        .name = ULongToPtr(params32->name),
    };
    pipewire_test_connect(&params);
    params32->priority = params.priority;
    params32->endpoint_notifications = params.endpoint_notifications;
    return STATUS_SUCCESS;
}

static NTSTATUS pipewire_wow64_get_prop_value(void *args)
{
    struct propvariant32
    {
        WORD vt;
        WORD pad1, pad2, pad3;
        union
        {
            ULONG ulVal;
            PTR32 ptr;
            ULARGE_INTEGER uhVal;
        };
    } *value32;
    struct
    {
        PTR32 device;
        EDataFlow flow;
        PTR32 guid;
        PTR32 prop;
        HRESULT result;
        PTR32 value;
        PTR32 buffer; /* caller allocated buffer to hold value's strings */
        PTR32 buffer_size;
    } *params32 = args;
    PROPVARIANT value;
    struct get_prop_value_params params =
    {
        .device = ULongToPtr(params32->device),
        .flow = params32->flow,
        .guid = ULongToPtr(params32->guid),
        .prop = ULongToPtr(params32->prop),
        .value = &value,
        .buffer = ULongToPtr(params32->buffer),
        .buffer_size = ULongToPtr(params32->buffer_size)
    };
    pipewire_get_prop_value(&params);
    params32->result = params.result;
    if (SUCCEEDED(params.result))
    {
        value32 = UlongToPtr(params32->value);
        value32->vt = value.vt;
        switch (value.vt)
        {
        case VT_UI4:
            value32->ulVal = value.ulVal;
            break;
        case VT_LPWSTR:
        case VT_CLSID:
            value32->ptr = params32->buffer;
            break;
        default:
            FIXME("Unhandled vt %04x\n", value.vt);
        }
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    pipewire_wow64_process_attach,
    pipewire_process_detach,
    pipewire_main_loop_start,
    pipewire_main_loop_stop,
    pipewire_wow64_get_endpoint_ids,
    pipewire_wow64_create_stream,
    pipewire_wow64_release_stream,
    pipewire_start,
    pipewire_stop,
    pipewire_reset,
    pipewire_wow64_get_render_buffer,
    pipewire_release_render_buffer,
    pipewire_wow64_get_capture_buffer,
    pipewire_release_capture_buffer,
    pipewire_wow64_is_format_supported,
    pipewire_wow64_get_loopback_capture_device,
    pipewire_wow64_get_mix_format,
    pipewire_wow64_get_device_period,
    pipewire_wow64_get_buffer_size,
    pipewire_wow64_get_latency,
    pipewire_wow64_get_current_padding,
    pipewire_wow64_get_next_packet_size,
    pipewire_wow64_get_frequency,
    pipewire_wow64_get_position,
    pipewire_wow64_set_volumes,
    pipewire_wow64_set_event_handle,
    pipewire_set_sample_rate,
    pipewire_wow64_test_connect,
    pipewire_is_started,
    pipewire_wow64_get_prop_value,
    pipewire_midi_get_driver,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_not_implemented,
    pipewire_start_endpoint_notifications,
    pipewire_wait_endpoint_changes,
    pipewire_stop_endpoint_notifications,
    pipewire_interrupt_endpoint_notifications,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == funcs_count);

#endif /* _WIN64 */
