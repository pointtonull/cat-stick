/* Host build of the find-my-stick decisions (firmware/main/find_policy.h), for test_find_policy.py.
 * Reads lines from stdin and prints one answer per line:
 *   screen KNOWN PERCENT MIN             -> "dark" or "lit"
 *   sleep NOW_US LAST_US PERIOD_US MIN_US -> the deep sleep in microseconds */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "find_policy.h"

int main(void)
{
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char verb[16];
        if (sscanf(line, "%15s", verb) != 1) {
            continue;
        }
        if (strcmp(verb, "screen") == 0) {
            int known, percent, min;
            if (sscanf(line, "%*s %d %d %d", &known, &percent, &min) != 3) {
                return 2;
            }
            puts(find_screen_dark(known != 0, percent, min) ? "dark" : "lit");
        } else if (strcmp(verb, "sleep") == 0) {
            int64_t now, last;
            uint64_t period, min;
            if (sscanf(line, "%*s %" SCNd64 " %" SCNd64 " %" SCNu64 " %" SCNu64, &now, &last, &period, &min) != 4) {
                return 2;
            }
            printf("%" PRIu64 "\n", find_sleep_us(now, last, period, min));
        } else {
            return 2;
        }
    }
    return 0;
}
