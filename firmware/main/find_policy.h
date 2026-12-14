#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The two decisions of find my stick (VoiceStick ADR-034) that need no hardware, so a host test can run them
 * (host/test_find_policy.py). */

/* A find wake keeps the screen dark when the battery is below min_percent, or cannot be read: a lit screen
 * is the biggest drain of a wake that repeats until the stick is found. */
static inline bool find_screen_dark(bool battery_known, int percent, int min_percent)
{
    return !battery_known || percent < min_percent;
}

/* How long to deep-sleep so that two calls are period_us apart: what is left of the period since the last
 * call, never less than min_us (the stick must stay down long enough to be worth the wake) and never more
 * than the period. */
static inline uint64_t find_sleep_us(int64_t now_us, int64_t last_call_us, uint64_t period_us, uint64_t min_us)
{
    const int64_t since = now_us - last_call_us;
    if (since < 0 || (uint64_t)since >= period_us) {
        return min_us < period_us ? min_us : period_us;
    }
    const uint64_t left = period_us - (uint64_t)since;
    return left < min_us ? min_us : left;
}
