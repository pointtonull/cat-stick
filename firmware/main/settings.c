#include "settings.h"

#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "sound.h"

static const char *TAG = "settings";

#define SETTINGS_NAMESPACE "vs_settings"
#define KEY_TRIGGER "trigger"
#define KEY_VOLUME "volume"

static const char *const k_trigger_names[] = {
    [LOCAL_TRIGGER_OFF] = "off",
    [LOCAL_TRIGGER_TOGGLE] = "toggle",
    [LOCAL_TRIGGER_HOLD] = "hold",
};

static void set_defaults(settings_t *out)
{
    out->local_trigger = LOCAL_TRIGGER_HOLD; /* VoiceStick ADR-028: hold records, a click only wakes */
    out->volume = SOUND_VOLUME_DEFAULT;
}

esp_err_t settings_load(settings_t *out)
{
    set_defaults(out);
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "no saved settings, defaults");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open: %s, defaults", esp_err_to_name(err));
        return err;
    }
    uint8_t value = 0;
    if (nvs_get_u8(nvs, KEY_TRIGGER, &value) == ESP_OK && value <= LOCAL_TRIGGER_HOLD) {
        out->local_trigger = (local_trigger_t)value;
    }
    if (nvs_get_u8(nvs, KEY_VOLUME, &value) == ESP_OK) {
        out->volume = value > SOUND_VOLUME_MAX ? SOUND_VOLUME_MAX : value;
    }
    nvs_close(nvs);
    ESP_LOGI(TAG, "loaded local_trigger=%s volume=%d",
             settings_trigger_name(out->local_trigger), out->volume);
    return ESP_OK;
}

esp_err_t settings_save(const settings_t *settings)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(nvs, KEY_TRIGGER, (uint8_t)settings->local_trigger);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, KEY_VOLUME, (uint8_t)settings->volume);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

const char *settings_trigger_name(local_trigger_t trigger)
{
    return (unsigned)trigger <= LOCAL_TRIGGER_HOLD ? k_trigger_names[trigger] : "off";
}

bool settings_trigger_from_name(const char *name, local_trigger_t *out)
{
    if (!name) {
        return false;
    }
    for (int i = 0; i <= LOCAL_TRIGGER_HOLD; ++i) {
        if (strcmp(k_trigger_names[i], name) == 0) {
            *out = (local_trigger_t)i;
            return true;
        }
    }
    return false;
}
