#pragma once

/* The Wi-Fi decisions with no hardware in them (VoiceStick ADR-035), built on the host by test_wifi_policy.py. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WIFI_MAX_NETWORKS 4
#define WIFI_SSID_MAX 32 /* bytes; the driver's field has no room for a terminator */
#define WIFI_PASS_MIN 8
#define WIFI_PASS_MAX 63

/* A name is 1..32 bytes; a password is empty (an open network) or 8..63 characters (WPA2 and WPA3). */
static inline bool wifi_credentials_valid(const char *ssid, const char *password)
{
    if (!ssid || !password) {
        return false;
    }
    const size_t s = strlen(ssid);
    const size_t p = strlen(password);
    return s >= 1 && s <= WIFI_SSID_MAX && (p == 0 || (p >= WIFI_PASS_MIN && p <= WIFI_PASS_MAX));
}

/* Which stored network to join: the index in known[] of the one the scan saw with the strongest signal, or -1 when
 * none is in range. A name that several access points share counts at its best one; a tie goes to the earlier
 * stored network. */
static inline int wifi_pick_network(const char *const *known, size_t n_known, const char *const *seen,
                                    const int8_t *rssi, size_t n_seen)
{
    int best = -1;
    int best_rssi = 0;
    for (size_t k = 0; k < n_known; ++k) {
        bool found = false;
        int strongest = 0;
        for (size_t s = 0; s < n_seen; ++s) {
            if (strcmp(known[k], seen[s]) == 0 && (!found || rssi[s] > strongest)) {
                found = true;
                strongest = rssi[s];
            }
        }
        if (found && (best < 0 || strongest > best_rssi)) {
            best = (int)k;
            best_rssi = strongest;
        }
    }
    return best;
}
