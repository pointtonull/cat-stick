#include "clip.h"

#include <string.h>

#define WAVE_FORMAT_PCM 1

static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | le16(p + 2) << 16;
}

int16_t clip_sample(const clip_t *clip, size_t index)
{
    return (int16_t)le16(clip->data + 2 * index);
}

bool clip_parse(const uint8_t *start, const uint8_t *end, uint32_t rate, clip_t *out)
{
    if (!start || !out || end < start || (size_t)(end - start) < 12 || memcmp(start, "RIFF", 4) != 0 ||
        memcmp(start + 8, "WAVE", 4) != 0) {
        return false;
    }
    bool have_format = false;
    const uint8_t *chunk = start + 12;
    while ((size_t)(end - chunk) >= 8) {
        const uint8_t *body = chunk + 8;
        const size_t room = (size_t)(end - body);
        size_t size = le32(chunk + 4);
        if (memcmp(chunk, "data", 4) == 0) {
            if (!have_format) {
                return false;
            }
            if (size > room) {
                size = room; /* a streamed file leaves the size at its maximum */
            }
            clip_t clip = {.data = body, .samples = size / 2, .peak = 0};
            if (clip.samples == 0) {
                return false;
            }
            for (size_t i = 0; i < clip.samples; ++i) {
                const int v = clip_sample(&clip, i);
                const int magnitude = v < 0 ? -v : v;
                if (magnitude > clip.peak) {
                    clip.peak = magnitude;
                }
            }
            *out = clip;
            return true;
        }
        if (size > room) {
            return false;
        }
        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (size < 16 || le16(body) != WAVE_FORMAT_PCM || le16(body + 2) != 1 || le32(body + 4) != rate ||
                le16(body + 14) != 16) {
                return false;
            }
            have_format = true;
        }
        const size_t step = size + (size & 1); /* chunks are padded to an even size */
        if (step > room) {
            return false;
        }
        chunk = body + step;
    }
    return false;
}
