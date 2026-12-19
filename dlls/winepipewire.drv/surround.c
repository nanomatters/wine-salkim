/*
 * Binaural rendering for PipeWire
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "surround.h"
#include "kemar.h"

struct impulse
{
    const int16_t *ear[2];
};

/* Positive azimuth is to the listener's right. Mirror the measured pair
 * for speakers on the left. Keep bass in phase with the centre channel. */
static const struct impulse impulses[] =
{
    [SPA_AUDIO_CHANNEL_FL]  = {{kemar_30_right, kemar_30_left}},
    [SPA_AUDIO_CHANNEL_FR]  = {{kemar_30_left, kemar_30_right}},
    [SPA_AUDIO_CHANNEL_FC]  = {{kemar_0_left, kemar_0_left}},
    [SPA_AUDIO_CHANNEL_LFE] = {{kemar_0_left, kemar_0_left}},
    [SPA_AUDIO_CHANNEL_RL]  = {{kemar_150_right, kemar_150_left}},
    [SPA_AUDIO_CHANNEL_RR]  = {{kemar_150_left, kemar_150_right}},
    [SPA_AUDIO_CHANNEL_SL]  = {{kemar_90_right, kemar_90_left}},
    [SPA_AUDIO_CHANNEL_SR]  = {{kemar_90_left, kemar_90_right}},
    [SPA_AUDIO_CHANNEL_FLC] = {{kemar_15_right, kemar_15_left}},
    [SPA_AUDIO_CHANNEL_FRC] = {{kemar_15_left, kemar_15_right}},
    [SPA_AUDIO_CHANNEL_RC]  = {{kemar_180_left, kemar_180_left}},
    [SPA_AUDIO_CHANNEL_TFL] = {{kemar_45_right, kemar_45_left}},
    [SPA_AUDIO_CHANNEL_TFR] = {{kemar_45_left, kemar_45_right}},
    [SPA_AUDIO_CHANNEL_TRL] = {{kemar_135_right, kemar_135_left}},
    [SPA_AUDIO_CHANNEL_TRR] = {{kemar_135_left, kemar_135_right}},
};

struct surround
{
    enum spa_audio_format format;
    unsigned int channels, length, offset;
    float *filter[SURROUND_MAX_CHANNELS];
    float pending[];
};

bool surround_supported(const struct spa_audio_info_raw *info)
{
    unsigned int i;

    if (info->channels < 3 || info->channels > SURROUND_MAX_CHANNELS || info->rate < 8000 || info->rate > 192000) return false;
    for (i = 0; i < info->channels; ++i)
        if (info->position[i] >= sizeof(impulses) / sizeof(*impulses) || !impulses[info->position[i]].ear[0])
            return false;
    return info->format == SPA_AUDIO_FORMAT_F32_LE || info->format == SPA_AUDIO_FORMAT_S16_LE ||
           info->format == SPA_AUDIO_FORMAT_S24_LE || info->format == SPA_AUDIO_FORMAT_S32_LE ||
           info->format == SPA_AUDIO_FORMAT_U8;
}

static double sinc(double x)
{
    return x ? sin(M_PI * x) / (M_PI * x) : 1.0;
}

/* Resample the impulse once per stream. Downsampling also needs a low-pass
 * filter. Preserve the integral of each impulse across sample rates. */
static void prepare_filter(float *dst, const struct impulse *ir, unsigned int rate, unsigned int length)
{
    double step = 44100.0 / rate, cutoff = step > 1.0 ? 1.0 / step : 1.0;
    unsigned int i;
    int j;

    for (i = 0; i < length; ++i)
    {
        double pos = i * step, l = 0, r = 0;
        for (j = (int)ceil(pos - 8.0 / cutoff); j <= pos + 8.0 / cutoff && j < 128; ++j)
        {
            double x, weight;
            if (j < 0) continue;
            x = (pos - j) * cutoff;
            weight = sinc(x) * sinc(x / 8.0);
            l += ir->ear[0][j] * weight;
            r += ir->ear[1][j] * weight;
        }
        /* Allow headroom for signals from multiple virtual speakers. */
        dst[2 * i] = l * step * cutoff * (0.35 / 32768.0);
        dst[2 * i + 1] = r * step * cutoff * (0.35 / 32768.0);
    }
}

struct surround *surround_create(const struct spa_audio_info_raw *info)
{
    unsigned int i, taps;
    struct surround *s;

    if (!surround_supported(info)) return NULL;
    taps = (128 * info->rate + 44099) / 44100;
    if (!(s = calloc(1, sizeof(*s) + (2 + info->channels) * 2 * taps * sizeof(float)))) return NULL;
    s->format = info->format;
    s->channels = info->channels;
    s->length = 2 * taps;
    for (i = 0; i < s->channels; ++i)
    {
        s->filter[i] = s->pending + (2 + i) * s->length;
        prepare_filter(s->filter[i], &impulses[info->position[i]], info->rate, taps);
    }
    return s;
}

void surround_reset(struct surround *s)
{
    memset(s->pending, 0, 2 * s->length * sizeof(float));
    s->offset = 0;
}

static float read_sample(enum spa_audio_format format, const uint8_t **src)
{
    const uint8_t *p = *src;
    uint32_t bits;
    float value;

    if (format == SPA_AUDIO_FORMAT_U8)
    {
        *src += 1;
        return (*p - 128) / 128.0f;
    }
    bits = p[0] | (p[1] << 8);
    if (format == SPA_AUDIO_FORMAT_S16_LE)
    {
        *src += 2;
        return (int16_t)bits / 32768.0f;
    }
    bits |= p[2] << 16;
    if (format == SPA_AUDIO_FORMAT_S24_LE)
    {
        *src += 3;
        return (int32_t)(bits << 8) / 2147483648.0f;
    }
    *src += 4;
    bits |= (uint32_t)p[3] << 24;
    if (format == SPA_AUDIO_FORMAT_S32_LE) return (int32_t)bits / 2147483648.0f;
    if ((bits & 0x7f800000) == 0x7f800000) return 0.0f;
    memcpy(&value, &bits, sizeof(value));
    return value < -1.0f ? -1.0f : value > 1.0f ? 1.0f : value;
}

static void accumulate(float *restrict dst, const float *restrict filter, unsigned int length, float sample)
{
    unsigned int j;
    for (j = 0; j < length; j++) dst[j] += sample * filter[j];
}

/* Accumulate both ears together. A second block keeps each multiply-add
 * contiguous across the wrap. NULL input drains the tail into silence. */
void surround_process(struct surround *s, const uint8_t *input, float *output, unsigned int frames)
{
    unsigned int i;

    while (frames--)
    {
        float *dst = s->pending + s->offset;
        if (input)
        {
            for (i = 0; i < s->channels; ++i)
            {
                const float *filter = s->filter[i];
                float sample = read_sample(s->format, &input);
                if (!sample) continue;
                accumulate(dst, filter, s->length, sample);
            }
        }
        for (i = 0; i < 2; ++i)
            *output++ = dst[i] < -1.0f ? -1.0f : dst[i] > 1.0f ? 1.0f : dst[i];
        if ((s->offset += 2) == s->length)
        {
            memcpy(s->pending, s->pending + s->length, s->length * sizeof(float));
            memset(s->pending + s->length, 0, s->length * sizeof(float));
            s->offset = 0;
        }
    }
}
