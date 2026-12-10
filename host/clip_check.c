/* Host build of the firmware's WAV parser (firmware/components/sound/clip.c), for test_clip.py.
 * Usage: clip_check RATE FILE... Prints one line per file: "ok SAMPLES PEAK FIRST LAST OFFSET" or "fail",
 * where OFFSET is where the samples start in the file. Each file is read to an odd address in a buffer
 * that ends where the file does, as the firmware's embedded clips may start anywhere and a read past
 * the end must show under the address sanitizer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clip.h"

static int check(const char *path, unsigned rate)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buffer = malloc((size_t)size + 1);
    if (!buffer || fread(buffer + 1, 1, (size_t)size, f) != (size_t)size) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    fclose(f);
    const unsigned char *start = buffer + 1; /* odd address; the buffer ends where the file does */
    clip_t clip;
    if (clip_parse(start, start + size, rate, &clip)) {
        printf("ok %zu %d %d %d %ld\n", clip.samples, clip.peak, clip_sample(&clip, 0),
               clip_sample(&clip, clip.samples - 1), (long)(clip.data - start));
    } else {
        puts("fail");
    }
    free(buffer);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: clip_check RATE FILE...\n");
        return 2;
    }
    const unsigned rate = (unsigned)strtoul(argv[1], NULL, 10);
    for (int i = 2; i < argc; ++i) {
        if (check(argv[i], rate) != 0) {
            return 2;
        }
    }
    return 0;
}
