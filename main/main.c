/*
 * EKG-Monitor (ESP-IDF v6.1, Target esp32)
 *
 * Tastet das EKG-Signal mit fester Rate ab, bündelt die Werte zu Paketen und
 * sendet sie als JSON (Protokoll v1) per HTTP an den PC-Server.
 *
 *   esp_timer ──latest packet──▶ publisher task ──HTTP POST──▶ PC server
 *
 * Einstellungen (Pins, Testsignal): idf.py menuconfig → "EKG Monitor"
 *
 * Verkabelung AD8232 (Standard):
 *   OUTPUT → GPIO 34   LO+ → GPIO 32   LO- → GPIO 33   3V3 → 3V3   GND → GND
 *
 */
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "apps/dhcpserver/dhcpserver.h"
#include "nvs_flash.h"

#define FS_HZ        CONFIG_EKG_SAMPLE_RATE_HZ
#define N_PER_PACKET CONFIG_EKG_SAMPLES_PER_PACKET
#define WIFI_HAS_IP BIT0
#define DEVICE_ID_MAX 64
#define SIGNAL_SOURCE (CONFIG_EKG_USE_TEST_SIGNAL ? "synthetic" : "device")

/* Disabled bools are absent from sdkconfig.h. */
#ifndef CONFIG_EKG_USE_TEST_SIGNAL
#define CONFIG_EKG_USE_TEST_SIGNAL 0
#endif

static const char *TAG = "ekg";

typedef struct {
    uint32_t seq;
    int64_t t0_us;
    bool lead_off;
    uint16_t samples[N_PER_PACKET];
} ecg_packet_t;

static QueueHandle_t s_packet_queue;
static EventGroupHandle_t s_wifi_events;

/* ------------------------------------------------------------------ WLAN */

#if !CONFIG_EKG_USE_SOFTAP
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == IP_EVENT) {
        xEventGroupSetBits(s_wifi_events, WIFI_HAS_IP);
        ESP_LOGI(TAG, "Wi-Fi connected; PC publishing enabled");
        return;
    }

    xEventGroupClearBits(s_wifi_events, WIFI_HAS_IP);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not start Wi-Fi connection: %s", esp_err_to_name(err));
    }
}
#endif

static void wifi_init(void)
{
    s_wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(s_wifi_events ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
#if CONFIG_EKG_USE_SOFTAP
    esp_netif_t *netif = esp_netif_create_default_wifi_ap();
#else
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
#endif
    ESP_ERROR_CHECK(netif ? ESP_OK : ESP_ERR_NO_MEM);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
#if CONFIG_EKG_USE_SOFTAP
    wifi_config_t cfg = {.ap = {
        .ssid = "ECG-Monitor",
        .channel = 1,
        .authmode = WIFI_AUTH_OPEN,
        .max_connection = ESP_WIFI_MAX_CONN_NUM,
    }};
    /* Leave 192.168.4.2 available for the PC running the ingest server. */
    dhcps_lease_t leases = {.enable = true};
    IP4_ADDR(&leases.start_ip, 192, 168, 4, 3);
    IP4_ADDR(&leases.end_ip, 192, 168, 4, 17);
    ESP_ERROR_CHECK(esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET,
                                         ESP_NETIF_REQUESTED_IP_ADDRESS, &leases, sizeof(leases)));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Join ECG-Monitor and set the PC Wi-Fi IPv4 address to 192.168.4.2/24");
    xEventGroupSetBits(s_wifi_events, WIFI_HAS_IP);
#else
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t cfg = {0};
    memcpy(cfg.sta.ssid, CONFIG_EKG_WIFI_SSID, strlen(CONFIG_EKG_WIFI_SSID));
    memcpy(cfg.sta.password, CONFIG_EKG_WIFI_PASSWORD, strlen(CONFIG_EKG_WIFI_PASSWORD));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
#endif
}

/* ------------------------------------------------------------------ Signalquelle */

#if !CONFIG_EKG_USE_TEST_SIGNAL
static adc_oneshot_unit_handle_t s_adc;
static adc_channel_t s_adc_channel;
#endif

static void signal_init(void)
{
#if CONFIG_EKG_USE_TEST_SIGNAL
    ESP_LOGI(TAG, "Signalquelle: eingebautes Testsignal");
#else
    adc_unit_t unit;
    ESP_ERROR_CHECK(adc_oneshot_io_to_channel(CONFIG_EKG_ADC_GPIO, &unit, &s_adc_channel));
    adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = unit};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &s_adc));
    adc_oneshot_chan_cfg_t ch_cfg = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, s_adc_channel, &ch_cfg));
    ESP_LOGI(TAG, "Signalquelle: ADC an GPIO %d", CONFIG_EKG_ADC_GPIO);
#endif

#if CONFIG_EKG_LO_PLUS_GPIO >= 0 && CONFIG_EKG_LO_MINUS_GPIO >= 0
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << CONFIG_EKG_LO_PLUS_GPIO) | (1ULL << CONFIG_EKG_LO_MINUS_GPIO),
        .mode = GPIO_MODE_INPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
#endif
}

#if CONFIG_EKG_USE_TEST_SIGNAL
/* Sehr einfaches EKG: P, QRS, T als Gauß-Wellen, 72/min, auf 12-bit-Skala */
static uint16_t test_signal_sample(uint32_t n)
{
    const float rr = 60.0f / 72.0f;
    float t = fmodf((float)n / FS_HZ, rr) - 0.3f;   /* R-Zacke bei 0,3 s im Zyklus */
    struct { float dt, amp, w; } waves[] = {
        {-0.20f, 0.15f, 0.025f}, {-0.035f, -0.12f, 0.010f}, {0.0f, 1.2f, 0.012f},
        {0.035f, -0.25f, 0.012f}, {0.28f, 0.30f, 0.050f},
    };
    float mv = 0;
    for (int i = 0; i < 5; i++) {
        float d = t - waves[i].dt;
        mv += waves[i].amp * expf(-(d * d) / (2 * waves[i].w * waves[i].w));
    }
    int v = 2048 + (int)(600.0f * mv);             /* 1 mV ≙ 600 Counts */
    return (uint16_t)(v < 0 ? 0 : v > 4095 ? 4095 : v);
}
#endif

static uint16_t read_sample(uint32_t n)
{
#if CONFIG_EKG_USE_TEST_SIGNAL
    return test_signal_sample(n);
#else
    int raw = 0;
    adc_oneshot_read(s_adc, s_adc_channel, &raw);
    return (uint16_t)raw;
#endif
}

static bool read_lead_off(void)
{
#if CONFIG_EKG_LO_PLUS_GPIO >= 0 && CONFIG_EKG_LO_MINUS_GPIO >= 0 && !CONFIG_EKG_USE_TEST_SIGNAL
    return gpio_get_level(CONFIG_EKG_LO_PLUS_GPIO) || gpio_get_level(CONFIG_EKG_LO_MINUS_GPIO);
#else
    return false;
#endif
}

/* ------------------------------------------------------------------ Abtastung */

static ecg_packet_t s_fill;     /* wird nur im Timer-Callback benutzt */
static uint32_t s_fill_pos;
static uint32_t s_sample_no;

static void sample_timer_cb(void *arg)
{
    if (s_fill_pos == 0) {
        s_fill.t0_us = esp_timer_get_time();
        s_fill.lead_off = false;
    }
    s_fill.samples[s_fill_pos++] = read_sample(s_sample_no++);
    s_fill.lead_off |= read_lead_off();

    if (s_fill_pos >= N_PER_PACKET) {
        /* Keep only the latest waiting packet; replacements are visible as seq gaps. */
        xQueueOverwrite(s_packet_queue, &s_fill);
        s_fill.seq++;
        s_fill_pos = 0;
    }
}

/* ------------------------------------------------------------------ HTTP publishing */

static int build_json(const ecg_packet_t *p, char *buf, size_t size)
{
    int len = snprintf(buf, size,
        "{\"v\":1,\"device_id\":\"%s\",\"seq\":%" PRIu32 ",\"fs\":%d,\"t0_us\":%" PRId64 ","
        "\"unit\":\"adc_raw\",\"adc_bits\":12,\"source\":\"%s\",\"lead_off\":%s,\"samples\":[",
        CONFIG_EKG_DEVICE_ID, p->seq, FS_HZ, p->t0_us, SIGNAL_SOURCE,
        p->lead_off ? "true" : "false");
    if (len < 0) return -1;
    for (int i = 0; i < N_PER_PACKET && len < (int)size; i++) {
        int n = snprintf(buf + len, size - len, i ? ",%u" : "%u", (unsigned)p->samples[i]);
        if (n < 0) return -1;
        len += n;
    }
    if ((size_t)len >= size || size - (size_t)len < sizeof("]}")) return -1;
    memcpy(buf + len, "]}", sizeof("]}"));
    return len + 2;
}

static void publisher_task(void *arg)
{
    static char json[256 + N_PER_PACKET * 5];
    ecg_packet_t packet;
    const esp_http_client_config_t config = {
        .url = CONFIG_EKG_SERVER_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 1000,
        .disable_auto_redirect = true,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    ESP_ERROR_CHECK(client ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_http_client_set_header(client, "Content-Type", "application/json"));

    bool ingest_online = false;
    while (true) {
        xEventGroupWaitBits(s_wifi_events, WIFI_HAS_IP, pdFALSE, pdTRUE, portMAX_DELAY);
        xQueueReceive(s_packet_queue, &packet, portMAX_DELAY);
        if (!(xEventGroupGetBits(s_wifi_events) & WIFI_HAS_IP)) {
            continue;
        }

        int len = build_json(&packet, json, sizeof(json));
        if (len < 0) {
            ESP_LOGE(TAG, "ECG packet exceeds JSON buffer");
            continue;
        }
        ESP_ERROR_CHECK(esp_http_client_set_post_field(client, json, len));
        esp_err_t err = esp_http_client_perform(client);
        int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
        if (err != ESP_OK || status != 202) {
            ingest_online = false;
            ESP_LOGW(TAG, "Ingest POST failed: %s, HTTP status %d", esp_err_to_name(err), status);
            esp_err_t close_err = esp_http_client_close(client);
            if (close_err != ESP_OK) {
                ESP_LOGW(TAG, "Could not close ingest connection: %s", esp_err_to_name(close_err));
            }
            /* Don't replay a packet that the PC may have already accepted. */
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else if (!ingest_online) {
            ESP_LOGI(TAG, "PC accepted %s packet (HTTP 202)", SIGNAL_SOURCE);
            ingest_online = true;
        }
    }
}

/* ------------------------------------------------------------------ Start */

void app_main(void)
{
    const char *id = CONFIG_EKG_DEVICE_ID;
    size_t id_len = strlen(id);
    if (!id_len || id_len > DEVICE_ID_MAX ||
        strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != id_len) {
        ESP_LOGE(TAG, "Invalid device ID; see EKG Monitor in menuconfig");
        return;
    }
    if (strncmp(CONFIG_EKG_SERVER_URL, "http://", 7) != 0 || !CONFIG_EKG_SERVER_URL[7]) {
        ESP_LOGE(TAG, "Configure the HTTP ingest URL in EKG Monitor in menuconfig");
        return;
    }
#if !CONFIG_EKG_USE_SOFTAP
    if (!CONFIG_EKG_WIFI_SSID[0] || sizeof(CONFIG_EKG_WIFI_SSID) - 1 > sizeof(((wifi_config_t *)0)->sta.ssid) ||
        sizeof(CONFIG_EKG_WIFI_PASSWORD) - 1 > sizeof(((wifi_config_t *)0)->sta.password)) {
        ESP_LOGE(TAG, "Configure the Wi-Fi network in EKG Monitor in menuconfig");
        return;
    }
#endif
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_packet_queue = xQueueCreate(1, sizeof(ecg_packet_t));
    ESP_ERROR_CHECK(s_packet_queue ? ESP_OK : ESP_ERR_NO_MEM);
    signal_init();
    wifi_init();
    ESP_ERROR_CHECK(xTaskCreate(publisher_task, "ekg_publish", 4096, NULL, 5, NULL) == pdPASS
                    ? ESP_OK : ESP_ERR_NO_MEM);

    const esp_timer_create_args_t timer_args = {.callback = sample_timer_cb, .name = "ekg_sample"};
    esp_timer_handle_t timer;
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer, 1000000 / FS_HZ));

    ESP_LOGI(TAG, "%s: %d Hz, %d samples/packet", id, FS_HZ, N_PER_PACKET);
}
