/*
 * Binaural rendering for PipeWire
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <stdbool.h>
#include <stdint.h>
#include <spa/param/audio/raw.h>

/* Seven horizontal speakers, optional back centre, LFE and four heights. */
#define SURROUND_MAX_CHANNELS 13

struct surround;

bool surround_supported(const struct spa_audio_info_raw *info);
struct surround *surround_create(const struct spa_audio_info_raw *info);
void surround_reset(struct surround *surround);
void surround_process(struct surround *surround, const uint8_t *input, float *output, unsigned int frames);
