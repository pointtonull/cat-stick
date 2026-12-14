#include "wifi_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "wifi_link";

#define NVS_NAMESPACE "vs_wifi"
#define KEY_COUNT "n"
#define SCAN_MAX 20
#define WORKER_STACK 5120
#define WORKER_PRIORITY 4

typedef enum {
    MSG_CONNECT,
    MSG_DISCONNECT,
    MSG_STA_START,
    MSG_SCAN_DONE,
    MSG_GOT_IP,
    MSG_DISCONNECTED,
    MSG_TIMEOUT,
} msg_type_t;

typedef struct {
    msg_type_t type;
    uint32_t arg; /* the disconnect reason, or the address (network order) of MSG_GOT_IP */
    uint32_t gen; /* the driver session an event belongs to; commands carry 0 and are never stale */
} msg_t;

static struct {
    SemaphoreHandle_t lock; /* guards status and every driver call */
    QueueHandle_t queue;
    TaskHandle_t task;
    esp_timer_handle_t timeout;
    esp_netif_t *netif;
    esp_event_handler_instance_t wifi_instance;
    esp_event_handler_instance_t ip_instance;
    bool stack_ready; /* esp_netif_init and the default event loop, once */
    bool wifi_inited; /* esp_wifi_init succeeded and is not yet deinit */
    bool driver_up;   /* esp_wifi_start succeeded */
    volatile uint32_t generation; /* bumped by every teardown: events of an older session are dropped */
    wifi_network_t nets[WIFI_MAX_NETWORKS];
    size_t n_nets;
    wifi_link_status_t status;
} s;

static uint32_t free_internal(void)
{
    return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

const char *wifi_link_state_name(wifi_link_state_t state)
{
    switch (state) {
    case WIFI_LINK_SCANNING:
        return "scanning";
    case WIFI_LINK_CONNECTING:
        return "connecting";
    case WIFI_LINK_CONNECTED:
        return "connected";
    case WIFI_LINK_FAILED:
        return "failed";
    default:
        return "off";
    }
}

/* ---- the stored list (NVS) ---- */

/* "s0".."s3" (names) and "p0".."p3" (passwords): one digit, so the key always fits and never truncates. */
static void net_key(char key[3], char prefix, size_t i)
{
    key[0] = prefix;
    key[1] = (char)('0' + (i % WIFI_MAX_NETWORKS));
    key[2] = '\0';
}

static size_t load_networks(wifi_network_t *list)
{
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) != ESP_OK) {
        return 0;
    }
    uint8_t stored = 0;
    (void)nvs_get_u8(nvs, KEY_COUNT, &stored);
    size_t got = 0;
    for (unsigned i = 0; i < stored && i < WIFI_MAX_NETWORKS; ++i) {
        char key_ssid[3], key_pass[3];
        net_key(key_ssid, 's', i);
        net_key(key_pass, 'p', i);
        wifi_network_t *net = &list[got];
        memset(net, 0, sizeof(*net));
        size_t len = sizeof(net->ssid);
        if (nvs_get_str(nvs, key_ssid, net->ssid, &len) != ESP_OK) {
            continue;
        }
        len = sizeof(net->password);
        if (nvs_get_str(nvs, key_pass, net->password, &len) != ESP_OK) {
            net->password[0] = '\0';
        }
        if (wifi_credentials_valid(net->ssid, net->password)) {
            ++got;
        }
    }
    nvs_close(nvs);
    return got;
}

esp_err_t wifi_link_set_networks(const wifi_network_t *list, size_t n)
{
    if (n > WIFI_MAX_NETWORKS || (n > 0 && !list)) {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < n; ++i) {
        if (!wifi_credentials_valid(list[i].ssid, list[i].password)) {
            return ESP_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(list[i].ssid, list[j].ssid) == 0) {
                return ESP_ERR_INVALID_ARG;
            }
        }
    }
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(nvs);
    for (size_t i = 0; err == ESP_OK && i < n; ++i) {
        char key_ssid[3], key_pass[3];
        net_key(key_ssid, 's', i);
        net_key(key_pass, 'p', i);
        err =nvs_set_str(nvs, key_ssid, list[i].ssid);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, key_pass, list[i].password);
        }
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, KEY_COUNT, (uint8_t)n);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%u network(s) stored", (unsigned)n);
    }
    return err;
}

size_t wifi_link_network_names(char names[][WIFI_SSID_MAX + 1], size_t max)
{
    wifi_network_t list[WIFI_MAX_NETWORKS];
    const size_t n = load_networks(list);
    size_t out = 0;
    for (size_t i = 0; i < n && out < max; ++i) {
        memcpy(names[out++], list[i].ssid, WIFI_SSID_MAX + 1);
    }
    memset(list, 0, sizeof(list)); /* passwords off the stack */
    return out;
}

/* ---- events: only queue a message for the worker ---- */

static void post(msg_type_t type, uint32_t arg)
{
    const bool command = type == MSG_CONNECT || type == MSG_DISCONNECT;
    const msg_t msg = {.type = type, .arg = arg, .gen = command ? 0 : s.generation};
    (void)xQueueSend(s.queue, &msg, 0);
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    switch (id) {
    case WIFI_EVENT_STA_START:
        post(MSG_STA_START, 0);
        break;
    case WIFI_EVENT_SCAN_DONE:
        post(MSG_SCAN_DONE, 0);
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        post(MSG_DISCONNECTED, ((const wifi_event_sta_disconnected_t *)data)->reason);
        break;
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == IP_EVENT_STA_GOT_IP) {
        post(MSG_GOT_IP, ((const ip_event_got_ip_t *)data)->ip_info.ip.addr);
    }
}

static void on_timeout(void *arg)
{
    (void)arg;
    post(MSG_TIMEOUT, 0);
}

/* ---- the driver, only ever touched with the lock held, in the worker ---- */

static void teardown_driver(void)
{
    s.generation++;
    (void)esp_timer_stop(s.timeout);
    if (s.wifi_instance) {
        (void)esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s.wifi_instance);
        s.wifi_instance = NULL;
    }
    if (s.ip_instance) {
        (void)esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s.ip_instance);
        s.ip_instance = NULL;
    }
    if (s.driver_up) {
        (void)esp_wifi_stop();
        s.driver_up = false;
    }
    if (s.wifi_inited) {
        (void)esp_wifi_deinit();
        s.wifi_inited = false;
    }
    if (s.netif) {
        esp_netif_destroy_default_wifi(s.netif);
        s.netif = NULL;
    }
    memset(s.nets, 0, sizeof(s.nets)); /* passwords out of RAM while the radio is off */
    s.n_nets = 0;
}

static void fail(const char *reason, uint32_t disconnect_reason)
{
    ESP_LOGW(TAG, "failed: %s (disconnect reason %u), internal heap %u", reason, (unsigned)disconnect_reason,
             (unsigned)free_internal());
    teardown_driver();
    s.status.state = WIFI_LINK_FAILED;
    s.status.rssi = 0;
    s.status.ip[0] = '\0';
    s.status.disconnect_reason = (int)disconnect_reason;
    snprintf(s.status.reason, sizeof(s.status.reason), "%s", reason);
}

static esp_err_t start_driver(void)
{
    esp_err_t err = ESP_OK;
    if (!s.stack_ready) {
        err = esp_netif_init();
        if (err != ESP_OK) {
            return err;
        }
        err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) { /* another owner made it first */
            return err;
        }
        s.stack_ready = true;
    }
    s.netif = esp_netif_create_default_wifi_sta();
    if (!s.netif) {
        return ESP_FAIL;
    }
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        return err;
    }
    s.wifi_inited = true;
    /* Credentials live in our own NVS namespace only, never in the driver's. */
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL,
                                                  &s.wifi_instance);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL,
                                                  &s.ip_instance);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err == ESP_OK) {
        s.driver_up = true;
        /* Power save is what ESP-IDF's coexistence expects while Bluetooth runs. */
        (void)esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
    return err;
}

static void begin(void)
{
    s.n_nets = load_networks(s.nets);
    if (s.n_nets == 0) {
        fail("no_networks", 0);
        return;
    }
    esp_err_t err = start_driver();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver start: %s", esp_err_to_name(err));
        fail(err == ESP_ERR_NO_MEM ? "no_memory" : "driver", 0);
        return;
    }
    (void)esp_timer_start_once(s.timeout, (uint64_t)CONFIG_VOICE_STICK_WIFI_CONNECT_TIMEOUT_S * 1000000ULL);
    ESP_LOGI(TAG, "radio on, %u network(s) stored, internal heap %u -> %u", (unsigned)s.n_nets,
             (unsigned)s.status.heap_before, (unsigned)free_internal());
}

static void scan_done(void)
{
    uint16_t num = SCAN_MAX;
    wifi_ap_record_t *records = calloc(SCAN_MAX, sizeof(*records));
    if (!records) {
        fail("no_memory", 0);
        return;
    }
    if (esp_wifi_scan_get_ap_records(&num, records) != ESP_OK) {
        num = 0;
    }
    const char *known[WIFI_MAX_NETWORKS];
    for (size_t i = 0; i < s.n_nets; ++i) {
        known[i] = s.nets[i].ssid;
    }
    const char *seen[SCAN_MAX];
    int8_t rssi[SCAN_MAX];
    for (uint16_t i = 0; i < num; ++i) {
        seen[i] = (const char *)records[i].ssid;
        rssi[i] = records[i].rssi;
    }
    const int pick = wifi_pick_network(known, s.n_nets, seen, rssi, num);
    ESP_LOGI(TAG, "scan saw %u access point(s), picked %d", (unsigned)num, pick);
    free(records);
    if (pick < 0) {
        fail("no_network", 0);
        return;
    }

    const wifi_network_t *net = &s.nets[pick];
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, net->ssid, strlen(net->ssid)); /* up to 32 bytes: no room for a terminator */
    memcpy(config.sta.password, net->password, strlen(net->password));
    config.sta.threshold.authmode = net->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    config.sta.pmf_cfg.capable = true;
    config.sta.pmf_cfg.required = false;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    memset(&config, 0, sizeof(config));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect: %s", esp_err_to_name(err));
        fail("driver", 0);
        return;
    }
    snprintf(s.status.ssid, sizeof(s.status.ssid), "%s", net->ssid);
    s.status.state = WIFI_LINK_CONNECTING;
    ESP_LOGI(TAG, "joining \"%s\"", s.status.ssid);
}

static const char *reason_name(uint32_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "auth";
    case WIFI_REASON_NO_AP_FOUND:
        return "no_ap";
    default:
        return "refused";
    }
}

static void handle(const msg_t *msg)
{
    if (msg->type != MSG_CONNECT && msg->type != MSG_DISCONNECT && msg->gen != s.generation) {
        return; /* an event of a driver session that has been torn down */
    }
    const wifi_link_state_t state = s.status.state;
    const bool running = state == WIFI_LINK_SCANNING || state == WIFI_LINK_CONNECTING;
    switch (msg->type) {
    case MSG_CONNECT:
        /* wifi_link_connect set SCANNING before queueing this; the driver is not up yet. */
        if (state == WIFI_LINK_SCANNING && !s.driver_up) {
            begin();
        }
        break;
    case MSG_DISCONNECT:
        teardown_driver();
        memset(&s.status, 0, sizeof(s.status));
        s.status.heap_before = free_internal();
        ESP_LOGI(TAG, "radio off, internal heap %u", (unsigned)free_internal());
        break;
    case MSG_STA_START:
        if (state == WIFI_LINK_SCANNING) {
            const wifi_scan_config_t scan = {.show_hidden = false}; /* every channel, active */
            esp_err_t err = esp_wifi_scan_start(&scan, false);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "scan start: %s", esp_err_to_name(err));
                fail("driver", 0);
            }
        }
        break;
    case MSG_SCAN_DONE:
        if (state == WIFI_LINK_SCANNING) {
            scan_done();
        }
        break;
    case MSG_GOT_IP:
        if (state == WIFI_LINK_CONNECTING) {
            const uint32_t ip = msg->arg;
            (void)esp_timer_stop(s.timeout);
            snprintf(s.status.ip, sizeof(s.status.ip), "%u.%u.%u.%u", (unsigned)(ip & 0xff),
                     (unsigned)((ip >> 8) & 0xff), (unsigned)((ip >> 16) & 0xff), (unsigned)((ip >> 24) & 0xff));
            s.status.state = WIFI_LINK_CONNECTED;
            s.status.reason[0] = '\0';
            ESP_LOGI(TAG, "connected to \"%s\" as %s, internal heap %u -> %u", s.status.ssid, s.status.ip,
                     (unsigned)s.status.heap_before, (unsigned)free_internal());
        }
        break;
    case MSG_DISCONNECTED:
        if (running) {
            fail(reason_name(msg->arg), msg->arg);
        } else if (state == WIFI_LINK_CONNECTED) {
            fail("lost", msg->arg);
        }
        break;
    case MSG_TIMEOUT:
        if (running) {
            fail("timeout", 0);
        }
        break;
    }
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        msg_t msg;
        if (xQueueReceive(s.queue, &msg, portMAX_DELAY) == pdTRUE) {
            xSemaphoreTake(s.lock, portMAX_DELAY);
            handle(&msg);
            xSemaphoreGive(s.lock);
        }
    }
}

/* ---- the API, called from the app task ---- */

static esp_err_t ensure_started(void)
{
    if (s.task) {
        return ESP_OK;
    }
    s.lock = xSemaphoreCreateMutex();
    s.queue = xQueueCreate(8, sizeof(msg_t));
    const esp_timer_create_args_t timer = {.callback = on_timeout, .name = "wifi_timeout"};
    if (!s.lock || !s.queue || esp_timer_create(&timer, &s.timeout) != ESP_OK) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(worker, "wifi_link", WORKER_STACK, NULL, WORKER_PRIORITY, &s.task) != pdPASS) {
        s.task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t wifi_link_connect(void)
{
    esp_err_t err = ensure_started();
    if (err != ESP_OK) {
        return err;
    }
    wifi_network_t stored[WIFI_MAX_NETWORKS];
    const size_t n = load_networks(stored);
    memset(stored, 0, sizeof(stored));
    if (n == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    const wifi_link_state_t state = s.status.state;
    if (state == WIFI_LINK_SCANNING || state == WIFI_LINK_CONNECTING || state == WIFI_LINK_CONNECTED) {
        xSemaphoreGive(s.lock);
        return ESP_OK;
    }
    memset(&s.status, 0, sizeof(s.status));
    s.status.state = WIFI_LINK_SCANNING; /* so the next status call already says so */
    s.status.heap_before = free_internal();
    xSemaphoreGive(s.lock);
    post(MSG_CONNECT, 0);
    return ESP_OK;
}

void wifi_link_disconnect(void)
{
    if (s.task) {
        post(MSG_DISCONNECT, 0);
    }
}

void wifi_link_shutdown(void)
{
    if (!s.task) {
        return;
    }
    wifi_link_disconnect();
    for (int i = 0; i < 200; ++i) {
        wifi_link_status_t status;
        wifi_link_status(&status);
        if (status.state == WIFI_LINK_OFF) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "radio still not off after 2 s");
}

void wifi_link_status(wifi_link_status_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s.task) {
        out->heap_before = out->heap_now = free_internal();
        return;
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    *out = s.status;
    if (out->state == WIFI_LINK_CONNECTED) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            out->rssi = ap.rssi;
        }
    }
    out->heap_now = free_internal();
    xSemaphoreGive(s.lock);
}
