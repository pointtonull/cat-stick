#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t ui_status_init(void);
esp_err_t ui_status_set_brightness(uint8_t brightness);
void ui_status_prepare_deep_sleep(void);
void ui_status_set_device_name(const char *device_name);
/* No host is linked. `paired`: a host owns the stick, so it is ready (the ready cat); else the pairing cat. `hint`
 * is what a press does. The scenes carry no title (VoiceStick ADR-032). */
void ui_status_set_advertising(bool paired, const char *hint);
/* The host link, which the status bar's dot shows (blue: none, green: linked, red: an error scene). */
void ui_status_set_link(bool linked);
void ui_status_set_pairing(const char *device_name);
void ui_status_flash_connected(void);
void ui_status_set_idle_hint(const char *hint);
void ui_status_set_idle(void);
void ui_status_set_idle_dimmed(bool dimmed);
const char *ui_status_output_kind(void);
void ui_status_set_output(uint32_t rgb, uint32_t period_ms, bool low_battery_hint, const char *title, const char *text, const char *icon);
void ui_status_set_recording(uint32_t session_id);
void ui_status_set_battery(int level_percent, bool charging, bool usb_powered);
void ui_status_set_partial_text(const char *text);
void ui_status_set_ota_progress(uint32_t written, uint32_t size);
void ui_status_set_ota_rebooting(void);
void ui_status_set_error(const char *message);

/* One option of the side button's list (VoiceStick ADR-030): where it is in the list, the names of all of
 * them, the current option's one word (a level, a percent), a line of detail and what the main button does. */
typedef struct {
    int index;
    int count;
    const char *const *names; /* count entries */
    const char *big;
    const char *detail;
    const char *hint;
} ui_status_option_t;

void ui_status_set_option(const ui_status_option_t *option);
