#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A 16-bit mono PCM WAV held in memory, such as an embedded file (VoiceStick ADR-023). */
typedef struct {
    const uint8_t *data; /* little-endian samples; may start on an odd address, so read them with clip_sample() */
    size_t samples;
    int peak; /* largest absolute sample value */
} clip_t;

/* Finds the data chunk of the RIFF/WAVE image [start, end) and checks that it is PCM, one channel, 16 bits at
 * `rate` Hz. A data chunk whose size runs past the end is cut at the end. Returns false for anything else,
 * and for a clip with no samples; `out` is only set on success. */
bool clip_parse(const uint8_t *start, const uint8_t *end, uint32_t rate, clip_t *out);

int16_t clip_sample(const clip_t *clip, size_t index);
