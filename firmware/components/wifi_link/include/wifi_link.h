#pragma once

/* Wi-Fi station for the Voice Stick fork (VoiceStick ADR-035): off until wifi_link_connect(), one attempt per
 * request, up to WIFI_MAX_NETWORKS stored networks. Every driver call runs in the component's own worker task. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "wifi_policy.h"

typedef enum {
    WIFI_LINK_OFF = 0,
    WIFI_LINK_SCANNING,
    WIFI_LINK_CONNECTING,
    WIFI_LINK_CONNECTED,
    WIFI_LINK_FAILED,
} wifi_link_state_t;

typedef struct {
    char ssid[WIFI_SSID_MAX + 1];
    char password[WIFI_PASS_MAX + 1];
} wifi_network_t;

typedef struct {
    wifi_link_state_t state;
    char ssid[WIFI_SSID_MAX + 1]; /* the network being joined, or joined */
    int rssi;                     /* dBm, only while connected */
    char ip[16];                  /* dotted quad, only while connected */
    char reason[24];              /* why `failed`: no_networks, no_network, auth, timeout, lost, ... */
    int disconnect_reason;        /* the driver's reason code of the last disconnect, 0 when none */
    uint32_t heap_before;         /* free internal heap before the driver started */
    uint32_t heap_now;            /* free internal heap now */
} wifi_link_status_t;

const char *wifi_link_state_name(wifi_link_state_t state);

/* Replaces the stored list (NVS). n = 0 clears it. Names must be unique and valid (wifi_credentials_valid). */
esp_err_t wifi_link_set_networks(const wifi_network_t *list, size_t n);
/* The stored names, at most `max`; returns how many. Passwords never leave the component. */
size_t wifi_link_network_names(char names[][WIFI_SSID_MAX + 1], size_t max);

/* Starts one attempt and returns at once; ESP_ERR_NOT_FOUND when no network is stored. A call while scanning,
 * connecting or connected returns ESP_OK and changes nothing. */
esp_err_t wifi_link_connect(void);
/* Stops the radio and frees the driver; returns at once. */
void wifi_link_disconnect(void);
/* The same, and waits (up to 2 s) until the radio is off: for deep sleep. */
void wifi_link_shutdown(void);

void wifi_link_status(wifi_link_status_t *out);
