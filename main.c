#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_wifi.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"

#define SDA_PIN_1      8
#define SCL_PIN_1      9
#define ADDR_1         0x3C

#define SDA_PIN_2      13
#define SCL_PIN_2      14
#define ADDR_2         0x3C

/* ─────────── EDIT THESE TWO LINES ───────────
 * STREAM_URL must be the LAN IP of the PC running the Python server,
 * NOT localhost. On the PC, find it with:  ip -4 addr | grep 192.168
 * On the ESP32, verify with the boot log line "IP: 192.168.x.y".
 * Both must be on the same subnet.
 */
#define STREAM_HOST    "192.168.31.37"     /* <-- change me */
#define STREAM_URL     "http://" STREAM_HOST ":8000/raw"

#define WIFI_SSID      "RedmiNote_13"
#define WIFI_PASS      "47350977"

#define FRAME_BYTES    2048
#define HALF_BYTES     1024
#define RECONNECT_MS   2000

static i2c_master_dev_handle_t oled[2];
static i2c_master_bus_handle_t bus_handle[2];
static uint8_t left_half[HALF_BYTES];
static uint8_t right_half[HALF_BYTES];

static const char *TAG = "ANIME_STREAM";

/* ───────────────────────── I2C / OLED ───────────────────────── */

static void ssd1306_cmd(i2c_master_dev_handle_t d, uint8_t c)
{
    uint8_t buf[2] = { 0x00, c };
    i2c_master_transmit(d, buf, 2, pdMS_TO_TICKS(1000));
}

static void ssd1306_data(i2c_master_dev_handle_t d, const uint8_t *data, size_t len)
{
    uint8_t buf[129];
    buf[0] = 0x40;
    while (len) {
        size_t chunk = len > 128 ? 128 : len;
        memcpy(buf + 1, data, chunk);
        i2c_master_transmit(d, buf, chunk + 1, pdMS_TO_TICKS(1000));
        data += chunk;
        len  -= chunk;
    }
}

static void oled_init(i2c_master_dev_handle_t d)
{
    static const uint8_t seq[] = {
        0xAE, 0xD5, 0x80, 0xA8, 0x3F, 0xD3, 0x00, 0x40,
        0x8D, 0x14, 0x20, 0x00, 0xA1, 0xC8, 0xDA, 0x12,
        0x81, 0xCF, 0xD9, 0xF1, 0xDB, 0x40, 0xA4, 0xA6, 0xAF
    };
    for (size_t i = 0; i < sizeof(seq); i++) ssd1306_cmd(d, seq[i]);
}

static void oled_flush(i2c_master_dev_handle_t d, const uint8_t *data)
{
    ssd1306_cmd(d, 0x21); ssd1306_cmd(d, 0); ssd1306_cmd(d, 127);
    ssd1306_cmd(d, 0x22); ssd1306_cmd(d, 0); ssd1306_cmd(d, 7);
    ssd1306_data(d, data, HALF_BYTES);
}

/* ───────────────────────── Wi-Fi ───────────────────────── */

/* Optional: scan before setting credentials, useful when debugging. */
static void wifi_scan_and_print(void)
{
    ESP_LOGI(TAG, "----- Wi-Fi SCAN -----");
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL, .bssid = NULL, .channel = 0,
        .show_hidden = true, .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    if (esp_wifi_scan_start(&scan_cfg, true) != ESP_OK) {
        ESP_LOGE(TAG, "Scan failed");
        return;
    }
    uint16_t ap_count = 0;
    esp_wifi_scan_get_ap_num(&ap_count);
    ESP_LOGI(TAG, "Found %u networks", ap_count);
    if (ap_count == 0) return;

    wifi_ap_record_t *aps = malloc(sizeof(wifi_ap_record_t) * ap_count);
    uint16_t got = ap_count;
    esp_wifi_scan_get_ap_records(&got, aps);
    for (int i = 0; i < got; i++) {
        ESP_LOGI(TAG, "  SSID: '%s' | RSSI: %d | CH: %d | AUTH: %d",
                 (char *)aps[i].ssid, aps[i].rssi,
                 aps[i].primary, aps[i].authmode);
    }
    free(aps);
    ESP_LOGI(TAG, "----------------------");
}

/* Wait until DHCP has assigned a real (non-zero) IPv4 address.
 * esp_wifi_sta_get_ap_info() only tells you that L2 association succeeded,
 * which can be >1 second before the IP is usable. That was the original bug. */
static bool wait_for_ip(uint32_t timeout_ms)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) {
        ESP_LOGE(TAG, "STA netif not found");
        return false;
    }

    esp_netif_ip_info_t ip;
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);

    while (xTaskGetTickCount() < deadline) {
        if (esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0) {
            ESP_LOGI(TAG, "Got IP: " IPSTR "  gw: " IPSTR,
                     IP2STR(&ip.ip), IP2STR(&ip.gw));
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    ESP_LOGE(TAG, "Timed out waiting for IP");
    return false;
}

static void wifi_init(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    /* Uncomment if you need to debug SSID visibility. */
    // wifi_scan_and_print();

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }

    ESP_LOGI(TAG, "Connecting to Wi-Fi '%s'...", WIFI_SSID);
    if (!wait_for_ip(20000)) {
        ESP_LOGE(TAG, "Wi-Fi never got an IP. Restarting in 5 s.");
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_restart();
    }
}

/* ───────────────────────── Streaming ───────────────────────── */

static void stream_task(void *pvParameters)
{
    esp_http_client_config_t config = {
        .url               = STREAM_URL,
        .timeout_ms        = 10000,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "esp_http_client_init failed");
        vTaskDelete(NULL);
    }

    uint8_t frame_buffer[FRAME_BYTES];

    ESP_LOGI(TAG, "Streaming from %s", STREAM_URL);

    while (1) {
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "HTTP open failed: %s — retrying in %d ms",
                     esp_err_to_name(err), RECONNECT_MS);
            vTaskDelay(pdMS_TO_TICKS(RECONNECT_MS));
            continue;
        }

        int content_len = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        ESP_LOGI(TAG, "HTTP %d, content-length: %d — streaming",
                 status, content_len);

        uint32_t frame_count = 0;
        TickType_t last_log = xTaskGetTickCount();

        while (1) {
            /* Read exactly FRAME_BYTES — the server sends fixed-size frames. */
            int bytes_read = 0;
            while (bytes_read < FRAME_BYTES) {
                int n = esp_http_client_read(client,
                                             (char *)frame_buffer + bytes_read,
                                             FRAME_BYTES - bytes_read);
                if (n <= 0) break;
                bytes_read += n;
            }

            if (bytes_read != FRAME_BYTES) {
                ESP_LOGW(TAG, "Short read (%d/%d) — reconnecting",
                         bytes_read, FRAME_BYTES);
                break;
            }
			
			memcpy(left_half,  frame_buffer,       1024);
			memcpy(right_half, frame_buffer + 1024, 1024);
			oled_flush(oled[0], left_half);
			oled_flush(oled[1], right_half);

            frame_count++;

            /* Once per second, report the frame rate we're actually achieving. */
            TickType_t now = xTaskGetTickCount();
            if (now - last_log >= pdMS_TO_TICKS(1000)) {
                ESP_LOGI(TAG, "%.1f fps  (%lu frames total)",
                         (float)frame_count * 1000.0f /
                             ((now - last_log) * portTICK_PERIOD_MS),
                         (unsigned long)frame_count);
                frame_count = 0;
                last_log = now;
            }
        }

        esp_http_client_close(client);
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

/* ───────────────────────── Entry point ───────────────────────── */

void app_main(void)
{
    vTaskDelay(pdMS_TO_TICKS(100));

    /* 1) OLEDs on two separate I2C buses. */
    struct display_cfg { int sda, scl; uint8_t addr; i2c_port_t port; };
    const struct display_cfg cfgs[2] = {
        { .sda = SDA_PIN_1, .scl = SCL_PIN_1, .addr = ADDR_1, .port = I2C_NUM_0 },
        { .sda = SDA_PIN_2, .scl = SCL_PIN_2, .addr = ADDR_2, .port = I2C_NUM_1 },
    };

    for (int i = 0; i < 2; i++) {
        i2c_master_bus_config_t bus_cfg = {
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .i2c_port   = cfgs[i].port,
            .sda_io_num = cfgs[i].sda,
            .scl_io_num = cfgs[i].scl,
            .glitch_ignore_cnt = 7,
            .flags.enable_internal_pullup = true,
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus_handle[i]));

        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = cfgs[i].addr,
            .scl_speed_hz = 1000000,
        };
        ESP_ERROR_CHECK(i2c_master_bus_add_device(bus_handle[i],
                                                  &dev_cfg, &oled[i]));
        oled_init(oled[i]);
    }

    /* 2) Wi-Fi — blocks until DHCP completes. */
    wifi_init();

    /* 3) Stream task. 8192 bytes of stack is plenty for the HTTP client + buffers. */
    xTaskCreate(stream_task, "stream_task", 8192, NULL, 5, NULL);

    /* app_main can return; the stream task keeps running. */
}
