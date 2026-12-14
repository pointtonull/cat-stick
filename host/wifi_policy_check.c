/* Host build of the Wi-Fi decisions (firmware/components/wifi_link/include/wifi_policy.h), for test_wifi_policy.py.
 * Reads lines from stdin and prints one answer per line:
 *   valid SSID PASSWORD          -> "yes" or "no" (use "-" for an empty password)
 *   pick KNOWN... / SEEN...      -> the index of the strongest known name that was seen, or -1.
 *                                   KNOWN is a name list; SEEN is a list of name=rssi, after the slash. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_policy.h"

int main(void)
{
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        char *words[64];
        size_t n = 0;
        for (char *w = strtok(line, " \r\n"); w && n < 64; w = strtok(NULL, " \r\n")) {
            words[n++] = w;
        }
        if (n == 0) {
            continue;
        }
        if (strcmp(words[0], "valid") == 0 && n == 3) {
            puts(wifi_credentials_valid(words[1], strcmp(words[2], "-") == 0 ? "" : words[2]) ? "yes" : "no");
        } else if (strcmp(words[0], "pick") == 0) {
            const char *known[64], *seen[64];
            int8_t rssi[64];
            size_t n_known = 0, n_seen = 0;
            size_t i = 1;
            for (; i < n && strcmp(words[i], "/") != 0; ++i) {
                known[n_known++] = words[i];
            }
            for (++i; i < n; ++i) {
                char *eq = strrchr(words[i], '=');
                if (!eq) {
                    return 2;
                }
                *eq = '\0';
                seen[n_seen] = words[i];
                rssi[n_seen++] = (int8_t)atoi(eq + 1);
            }
            printf("%d\n", wifi_pick_network(known, n_known, seen, rssi, n_seen));
        } else {
            return 2;
        }
    }
    return 0;
}
