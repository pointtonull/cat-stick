#pragma once

#include <stdbool.h>

#include "esp_err.h"

/* Device settings kept in NVS namespace "vs_settings" (VoiceStick ADR-004).
 * Upstream erases the default NVS partition only when it is unreadable; these
 * keys live beside the pairing and survive reboots and app-only flashes. */

typedef enum {
    LOCAL_TRIGGER_OFF = 0,
    LOCAL_TRIGGER_TOGGLE = 1,
    LOCAL_TRIGGER_HOLD = 2,
} local_trigger_t;

typedef struct {
    local_trigger_t local_trigger;
    int volume; /* tone volume, percent, 0..SOUND_VOLUME_MAX */
} settings_t;

/* Fills defaults for missing keys; needs nvs_flash_init() done. */
esp_err_t settings_load(settings_t *out);
esp_err_t settings_save(const settings_t *settings);
const char *settings_trigger_name(local_trigger_t trigger);
bool settings_trigger_from_name(const char *name, local_trigger_t *out);
