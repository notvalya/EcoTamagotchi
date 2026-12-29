#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "esp_timer.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_adc/adc_oneshot.h"

#include "esp_http_server.h"
#include "cJSON.h"

/* ===================== НАСТРОЙКИ ===================== */
#define WIFI_SSID      "YOUR_WIFI_SSID"
#define WIFI_PASS      "YOUR_WIFI_PASSWORD"

#define PIN_SOIL_POWER   GPIO_NUM_32
#define PIN_SOIL_ADC     GPIO_NUM_34
#define PIN_I2C_SDA      GPIO_NUM_21
#define PIN_I2C_SCL      GPIO_NUM_22

#define BH1750_ADDR      0x23

/* ===================== ГЛОБАЛЬНЫЕ ДАННЫЕ ===================== */
static float g_soil  = 0.0f;
static float g_light = 0.0f;

static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
static const char *TAG = "PLANT";

static adc_oneshot_unit_handle_t adc_handle = NULL;
static i2c_master_bus_handle_t i2c_bus = NULL;
static i2c_master_dev_handle_t bh1750_dev = NULL;

/* ===================== Wi-Fi ===================== */
static void wifi_event_handler(void *arg,
                               esp_event_base_t base,
                               int32_t id,
                               void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "WiFi started, connecting...");
        esp_wifi_connect();
    }
    else if (base == WIFI_EVENT &&
             id == WIFI_EVENT_STA_DISCONNECTED) {

        ESP_LOGW(TAG, "WiFi disconnected, reconnecting...");
        xEventGroupClearBits(s_wifi_event_group,
                             WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    }
    else if (base == IP_EVENT &&
             id == IP_EVENT_STA_GOT_IP) {

        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;

        ESP_LOGI(TAG, "Got IP: " IPSTR,
                 IP2STR(&event->ip_info.ip));

        xEventGroupSetBits(s_wifi_event_group,
                           WIFI_CONNECTED_BIT);
    }
}

static void wifi_init(void)
{
    s_wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t wc = {0};
    strncpy((char *)wc.sta.ssid, WIFI_SSID, sizeof(wc.sta.ssid));
    strncpy((char *)wc.sta.password, WIFI_PASS, sizeof(wc.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to WiFi: %s", WIFI_SSID);

    EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT,
                                            pdFALSE, pdTRUE, pdMS_TO_TICKS(30000));
    
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Connected to WiFi successfully");
    } else {
        ESP_LOGE(TAG, "WiFi connection failed! Check SSID, password, and 2.4GHz band");
        ESP_LOGE(TAG, "Retrying in 5 seconds...");
        vTaskDelay(pdMS_TO_TICKS(5000));
        esp_wifi_connect();
    }
}

/* ===================== BH1750 ===================== */
static void bh1750_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &i2c_bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BH1750_ADDR,
        .scl_speed_hz = 100000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &dev_cfg, &bh1750_dev));

    uint8_t cmd;
    cmd = 0x01;
    i2c_master_transmit(bh1750_dev, &cmd, 1, pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(10));
    cmd = 0x10;
    i2c_master_transmit(bh1750_dev, &cmd, 1, pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(180));
}

static float bh1750_read_lux(void)
{
    uint8_t buf[2];
    esp_err_t err = i2c_master_receive(bh1750_dev, buf, 2, pdMS_TO_TICKS(100));
    if (err != ESP_OK) return -1.0f;

    uint16_t raw = (buf[0] << 8) | buf[1];
    return (float)raw / 1.2f;
}

/* ===================== Датчик почвы ===================== */
static void soil_init(void)
{
    gpio_set_direction(PIN_SOIL_POWER, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SOIL_POWER, 0);

    adc_oneshot_unit_init_cfg_t init_cfg = {
        .unit_id = ADC_UNIT_1,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_cfg, &adc_handle));

    adc_oneshot_chan_cfg_t chan_cfg = {
        .bitwidth = ADC_BITWIDTH_12,
        .atten    = ADC_ATTEN_DB_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, ADC_CHANNEL_6, &chan_cfg));
}

static float soil_read_percent(void)
{
    gpio_set_level(PIN_SOIL_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(100));

    int raw;
    ESP_ERROR_CHECK(adc_oneshot_read(adc_handle, ADC_CHANNEL_6, &raw));

    gpio_set_level(PIN_SOIL_POWER, 0);

    const int DRY  = 3000;
    const int WET  = 1200;
    float pct = (float)(raw - DRY) / (float)(WET - DRY) * 100.0f;
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

/* ===================== Задача опроса ===================== */
static void sensor_task(void *arg)
{
    while (1) {
        g_soil  = soil_read_percent();
        g_light = bh1750_read_lux();

        ESP_LOGI(TAG, "soil=%.1f%% light=%.1flx",
                 g_soil, g_light);

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

/* ===================== HTTP-сервер ===================== */
static esp_err_t data_handler(httpd_req_t *req)
{
    cJSON *json = cJSON_CreateObject();

    cJSON_AddNumberToObject(json, "soil", g_soil);
    cJSON_AddNumberToObject(json, "light", g_light);

    char *str = cJSON_PrintUnformatted(json);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, str, strlen(str));

    free(str);
    cJSON_Delete(json);

    return ESP_OK;
}

static httpd_handle_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    httpd_uri_t uri_data = {
        .uri      = "/data",
        .method   = HTTP_GET,
        .handler  = data_handler,
        .user_ctx = NULL,
    };

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &uri_data);
        ESP_LOGI(TAG, "HTTP server started on port 80");
    }
    return server;
}

/* ===================== app_main ===================== */
void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_flash_init();
    }

    bh1750_init();
    soil_init();
    wifi_init();

    xTaskCreate(sensor_task, "sensor", 4096, NULL, 5, NULL);
    start_http_server();

    ESP_LOGI(TAG, "=== PLANT NODE READY ===");
}