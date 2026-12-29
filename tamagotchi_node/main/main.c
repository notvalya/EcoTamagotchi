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
#include "esp_http_client.h"
#include "cJSON.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include <stdlib.h>

/* ===================== НАСТРОЙКИ ===================== */
#define WIFI_SSID         "YOUR_WIFI_SSID"
#define WIFI_PASS         "YOUR_WIFI_PASSWORD"
#define PLANT_NODE_URL    "http://YOUR_PLANT_NODE_IP/data"

#define PIN_BUZZER        GPIO_NUM_5
#define PIN_I2C_SDA       GPIO_NUM_21
#define PIN_I2C_SCL       GPIO_NUM_22

#define OLED_ADDR         0x3C
#define OLED_WIDTH        128
#define OLED_HEIGHT       64

#define PIN_BOOT_BUTTON GPIO_NUM_0

/* ===================== ГЛОБАЛЬНЫЕ ПЕРЕМЕННЫЕ ===================== */
static const char *TAG = "TAMA";
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0

static float g_soil = 0, g_light = 0;
static bool g_data_valid = false;

static bool g_sound_on = true;
static int g_last_mood = -2;

static uint8_t framebuf[1024];
static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t oled_dev;

static bool g_show_data = false;

/* ===================== OLED ДРАЙВЕР (SSD1306) ===================== */
static esp_err_t oled_command(uint8_t cmd)
{
    uint8_t buf[2] = {0x00, cmd};

    esp_err_t err = i2c_master_transmit(
        oled_dev,
        buf,
        sizeof(buf),
        pdMS_TO_TICKS(1000)
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OLED command 0x%02X failed: %s",
                 cmd, esp_err_to_name(err));
    }

    return err;
}



static esp_err_t oled_data(const uint8_t *data, size_t len)
{
    uint8_t buf[33];
    buf[0] = 0x40;

    for (size_t i = 0; i < len; i += 32) {
        size_t chunk = (len - i > 32) ? 32 : (len - i);

        memcpy(buf + 1, data + i, chunk);

        esp_err_t err = i2c_master_transmit(
            oled_dev,
            buf,
            chunk + 1,
            pdMS_TO_TICKS(1000)
        );

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "OLED data failed at byte %u: %s",
                     (unsigned)i, esp_err_to_name(err));
            return err;
        }
    }

    return ESP_OK;
}


static void oled_init(void) {

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &i2c_bus);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "I2C bus initialized");

    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        err = i2c_master_probe(
            i2c_bus, addr, pdMS_TO_TICKS(100)
        );

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "I2C device found: 0x%02X", addr);
        }
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = OLED_ADDR,
        .scl_speed_hz = 50000,
    };

    err = i2c_master_bus_add_device(
        i2c_bus, &dev_cfg, &oled_dev
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OLED add failed: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "OLED device added successfully");

    oled_command(0xAE);
    oled_command(0xD5); oled_command(0x80);
    oled_command(0xA8); oled_command(0x3F);
    oled_command(0xD3); oled_command(0x00);
    oled_command(0x40);
    oled_command(0x8D); oled_command(0x14);
    oled_command(0x20); oled_command(0x00);
    oled_command(0xA1);
    oled_command(0xC8);
    oled_command(0xDA); oled_command(0x12);
    oled_command(0x81); oled_command(0xCF);
    oled_command(0xD9); oled_command(0xF1);
    oled_command(0xDB); oled_command(0x40);
    oled_command(0xA4);
    oled_command(0xA6);
    oled_command(0xAF);

    ESP_LOGI(TAG, "OLED initialized");
}

static void oled_clear(void) {
    memset(framebuf, 0, 1024);
}

static void oled_set_pixel(int x, int y, bool color) {
    if (x < 0 || x >= OLED_WIDTH || y < 0 || y >= OLED_HEIGHT) return;
    if (color) framebuf[x + (y / 8) * OLED_WIDTH] |= (1 << (y % 8));
    else       framebuf[x + (y / 8) * OLED_WIDTH] &= ~(1 << (y % 8));
}


static void oled_update(void)
{
    if (oled_command(0x21) != ESP_OK) return;
    if (oled_command(0) != ESP_OK) return;
    if (oled_command(127) != ESP_OK) return;

    if (oled_command(0x22) != ESP_OK) return;
    if (oled_command(0) != ESP_OK) return;
    if (oled_command(7) != ESP_OK) return;

    oled_data(framebuf, sizeof(framebuf));
}

static const uint8_t mini_font[][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, // 32:  
    {0x00, 0x00, 0x5F, 0x00, 0x00}, // 33: !
    {0x00, 0x07, 0x00, 0x07, 0x00}, // 34: "
    {0x14, 0x7F, 0x14, 0x7F, 0x14}, // 35: #
    {0x24, 0x2A, 0x7F, 0x2A, 0x12}, // 36: $
    {0x23, 0x13, 0x08, 0x64, 0x62}, // 37: %
    {0x36, 0x49, 0x55, 0x22, 0x50}, // 38: &
    {0x00, 0x05, 0x03, 0x00, 0x00}, // 39: '
    {0x00, 0x1C, 0x22, 0x41, 0x00}, // 40: скобка грустная
    {0x00, 0x41, 0x22, 0x1C, 0x00}, // 41: скобка веселая
    {0x14, 0x08, 0x3E, 0x08, 0x14}, // 42: *
    {0x08, 0x08, 0x3E, 0x08, 0x08}, // 43: +
    {0x00, 0x50, 0x30, 0x00, 0x00}, // 44: ,
    {0x08, 0x08, 0x08, 0x08, 0x08}, // 45: -
    {0x00, 0x60, 0x60, 0x00, 0x00}, // 46: .
    {0x20, 0x10, 0x08, 0x04, 0x02}, // 47: /
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, // 48: 0
    {0x00, 0x42, 0x7F, 0x40, 0x00}, // 49: 1
    {0x42, 0x61, 0x51, 0x49, 0x46}, // 50: 2
    {0x21, 0x41, 0x45, 0x4B, 0x31}, // 51: 3
    {0x18, 0x14, 0x12, 0x7F, 0x10}, // 52: 4
    {0x27, 0x45, 0x45, 0x45, 0x39}, // 53: 5
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, // 54: 6
    {0x01, 0x71, 0x09, 0x05, 0x03}, // 55: 7
    {0x36, 0x49, 0x49, 0x49, 0x36}, // 56: 8
    {0x06, 0x49, 0x49, 0x29, 0x1E}, // 57: 9
    {0x00, 0x36, 0x36, 0x00, 0x00}, // 58: :
    {0x00, 0x56, 0x36, 0x00, 0x00}, // 59: ;
    {0x08, 0x14, 0x22, 0x41, 0x00}, // 60: <
    {0x14, 0x14, 0x14, 0x14, 0x14}, // 61: =
    {0x00, 0x41, 0x22, 0x14, 0x08}, // 62: >
    {0x02, 0x01, 0x51, 0x09, 0x06}, // 63: ?
    {0x32, 0x49, 0x79, 0x41, 0x3E}, // 64: @
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, // 65: A
    {0x7F, 0x49, 0x49, 0x49, 0x36}, // 66: B
    {0x3E, 0x41, 0x41, 0x41, 0x22}, // 67: C
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, // 68: D
    {0x7F, 0x49, 0x49, 0x49, 0x41}, // 69: E
    {0x7F, 0x09, 0x09, 0x09, 0x01}, // 70: F
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, // 71: G
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, // 72: H
    {0x00, 0x41, 0x7F, 0x41, 0x00}, // 73: I
    {0x20, 0x40, 0x41, 0x3F, 0x01}, // 74: J
    {0x7F, 0x08, 0x14, 0x22, 0x41}, // 75: K
    {0x7F, 0x40, 0x40, 0x40, 0x40}, // 76: L
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, // 77: M
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, // 78: N
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, // 79: O
    {0x7F, 0x09, 0x09, 0x09, 0x06}, // 80: P
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, // 81: Q
    {0x7F, 0x09, 0x19, 0x29, 0x46}, // 82: R
    {0x46, 0x49, 0x49, 0x49, 0x31}, // 83: S
    {0x01, 0x01, 0x7F, 0x01, 0x01}, // 84: T
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, // 85: U
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, // 86: V
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, // 87: W
    {0x63, 0x14, 0x08, 0x14, 0x63}, // 88: X
    {0x07, 0x08, 0x70, 0x08, 0x07}, // 89: Y
    {0x61, 0x51, 0x49, 0x45, 0x43}, // 90: Z
    {0x00, 0x7F, 0x41, 0x41, 0x00}, // 91: скобка квадратная грустная
    {0x02, 0x04, 0x08, 0x10, 0x20}, // 92: слеш лево верх
    {0x00, 0x41, 0x41, 0x7F, 0x00}, // 93: скобка квадратная веселая
    {0x04, 0x02, 0x01, 0x02, 0x04}, // 94: ^
    {0x40, 0x40, 0x40, 0x40, 0x40}, // 95: _
    {0x00, 0x01, 0x02, 0x04, 0x00}, // 96: `
    {0x20, 0x54, 0x54, 0x54, 0x78}, // 97: a
    {0x7F, 0x48, 0x44, 0x44, 0x38}, // 98: b
    {0x38, 0x44, 0x44, 0x44, 0x20}, // 99: c
    {0x38, 0x44, 0x44, 0x48, 0x7F}, // 100: d
    {0x38, 0x54, 0x54, 0x54, 0x18}, // 101: e
    {0x08, 0x7E, 0x09, 0x01, 0x02}, // 102: f
    {0x0C, 0x52, 0x52, 0x52, 0x3E}, // 103: g
    {0x7F, 0x08, 0x04, 0x04, 0x78}, // 104: h
    {0x00, 0x44, 0x7D, 0x40, 0x00}, // 105: i
    {0x20, 0x40, 0x44, 0x3D, 0x00}, // 106: j
    {0x7F, 0x10, 0x28, 0x44, 0x00}, // 107: k
    {0x00, 0x41, 0x7F, 0x40, 0x00}, // 108: l
    {0x7C, 0x04, 0x18, 0x04, 0x78}, // 109: m
    {0x7C, 0x08, 0x04, 0x04, 0x78}, // 110: n
    {0x38, 0x44, 0x44, 0x44, 0x38}, // 111: o
    {0x7C, 0x14, 0x14, 0x14, 0x08}, // 112: p
    {0x08, 0x14, 0x14, 0x18, 0x7C}, // 113: q
    {0x7C, 0x08, 0x04, 0x04, 0x08}, // 114: r
    {0x48, 0x54, 0x54, 0x54, 0x20}, // 115: s
    {0x04, 0x3F, 0x44, 0x40, 0x20}, // 116: t
    {0x3C, 0x40, 0x40, 0x20, 0x7C}, // 117: u
    {0x1C, 0x20, 0x40, 0x20, 0x1C}, // 118: v
    {0x3C, 0x40, 0x30, 0x40, 0x3C}, // 119: w
    {0x44, 0x28, 0x10, 0x28, 0x44}, // 120: x
    {0x0C, 0x50, 0x50, 0x50, 0x3C}, // 121: y
    {0x44, 0x64, 0x54, 0x4C, 0x44}, // 122: z
    {0x00, 0x08, 0x36, 0x41, 0x00}, // 123: скобка фигурная грустная
    {0x00, 0x00, 0x7F, 0x00, 0x00}, // 124: |
    {0x00, 0x41, 0x36, 0x08, 0x00}, // 125: скобка фигурная веселая
    {0x10, 0x08, 0x08, 0x10, 0x08}, // 126: ~
};

static void oled_draw_string(int x, int y, const char *str) {
    for (int i = 0; str[i] != '\0'; i++) {
        char c = str[i];
        if (c < 32 || c > 126) c = 32;
        const uint8_t *glyph = mini_font[c - 32];
        for (int col = 0; col < 5; col++) {
            uint8_t line = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (line & (1 << row)) {
                    oled_set_pixel(x + i * 6 + col, y + row, true);
                }
            }
        }
    }
}

/* ===================== РИСОВАНИЕ СМАЙЛИКОВ ===================== */
static void draw_line(int x0, int y0, int x1, int y1)
{
    int dx = abs(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;

    while (1) {
        oled_set_pixel(x0, y0, true);

        if (x0 == x1 && y0 == y1) break;

        int e2 = 2 * err;

        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }

        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void draw_filled_circle(int cx, int cy, int r)
{
    for (int y = -r; y <= r; y++) {
        for (int x = -r; x <= r; x++) {
            if (x * x + y * y <= r * r) {
                oled_set_pixel(cx + x, cy + y, true);
            }
        }
    }
}

/* ====== СЧАСТЛИВЫЙ ====== */
static void draw_happy_face(void)
{
    // Большие глазки
    draw_filled_circle(43, 25, 5);
    draw_filled_circle(85, 25, 5);

    // Блики в глазах
    oled_set_pixel(41, 23, false);
    oled_set_pixel(83, 23, false);

    // Щёчки
    draw_filled_circle(29, 37, 2);
    draw_filled_circle(99, 37, 2);

    // Улыбка
    for (int x = 49; x <= 79; x++) {
        int dx = x - 64;
        int y = 39 + (dx * dx) / 45;
        oled_set_pixel(x, y, true);
    }

    // Маленькие декоративные искорки
    oled_set_pixel(25, 20, true);
    oled_set_pixel(103, 20, true);
    oled_set_pixel(64, 12, true);
}

/* ====== ГРУСТНЫЙ ====== */
static void draw_sad_face(void)
{
    // Глазки
    draw_filled_circle(43, 29, 4);
    draw_filled_circle(85, 29, 4);

    // Брови
    draw_line(35, 18, 48, 22);
    draw_line(80, 22, 93, 18);

    // Грустный рот
    for (int x = 48; x <= 80; x++) {
        int dx = x - 64;
        int y = 49 - (dx * dx) / 45;
        oled_set_pixel(x, y, true);
    }

    // Слёзки
    oled_set_pixel(31, 35, true);
    oled_set_pixel(31, 36, true);
    oled_set_pixel(97, 35, true);
    oled_set_pixel(97, 36, true);
}

/* ====== СОННЫЙ ====== */
static void draw_sleep_face(void)
{
    // Закрытые глазки
    draw_line(34, 29, 48, 29);
    draw_line(34, 29, 38, 33);
    draw_line(44, 33, 48, 29);

    draw_line(80, 29, 94, 29);
    draw_line(80, 29, 84, 33);
    draw_line(90, 33, 94, 29);

    // Спокойная улыбка
    for (int x = 53; x <= 75; x++) {
        int dx = x - 64;
        int y = 42 + (dx * dx) / 45;
        oled_set_pixel(x, y, true);
    }

    // Zzz
    oled_draw_string(96, 8, "Z");
    oled_draw_string(105, 2, "z");
    oled_draw_string(113, 0, "z");
}

/* ===================== ЗУММЕР (LEDC) ===================== */
static void buzzer_init(void) {
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .timer_num = LEDC_TIMER_0,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .freq_hz = 2000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&timer);

    ledc_channel_config_t channel = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .intr_type = LEDC_INTR_DISABLE,
        .gpio_num = PIN_BUZZER,
        .duty = 0,
        .hpoint = 0,
    };
    ledc_channel_config(&channel);
}

/* ===================== МУЗЫКА ДЛЯ ПАССИВНОГО ЗУММЕРА ===================== */
// Частоты музыкальных нот
#define NOTE_C4  262
#define NOTE_D4  294
#define NOTE_E4  330
#define NOTE_G4  392
#define NOTE_A4  440
#define NOTE_C5  523
#define NOTE_D5  587
#define NOTE_E5  659
#define NOTE_G5  784

static void buzzer_on(uint32_t freq)
{
    if (!g_sound_on) return;

    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq);

    ledc_set_duty(
        LEDC_LOW_SPEED_MODE,
        LEDC_CHANNEL_0,
        512
    );

    ledc_update_duty(
        LEDC_LOW_SPEED_MODE,
        LEDC_CHANNEL_0
    );
}

static void buzzer_off(void)
{
    ledc_set_duty(
        LEDC_LOW_SPEED_MODE,
        LEDC_CHANNEL_0,
        0
    );

    ledc_update_duty(
        LEDC_LOW_SPEED_MODE,
        LEDC_CHANNEL_0
    );
}

static void play_note(int frequency, int duration_ms)
{
    if (!g_sound_on) {
        buzzer_off();
        return;
    }

    buzzer_on(frequency);

    vTaskDelay(pdMS_TO_TICKS(duration_ms));

    buzzer_off();

    vTaskDelay(pdMS_TO_TICKS(40));
}

// Весёлая мелодия
static void melody_happy(void)
{
    play_note(NOTE_C5, 120);
    play_note(NOTE_E5, 120);
    play_note(NOTE_G5, 180);
    play_note(NOTE_E5, 120);
    play_note(NOTE_G5, 250);
}

// Грустная мелодия
static void melody_sad(void)
{
    play_note(NOTE_E4, 180);
    play_note(NOTE_D4, 180);
    play_note(NOTE_C4, 300);
}

// Сонная мелодия
static void melody_sleep(void)
{
    play_note(NOTE_G4, 220);
    play_note(NOTE_E4, 250);
    play_note(NOTE_D4, 250);
    play_note(NOTE_C4, 400);
}

// Звук переключения режима
static void beep(void)
{
    play_note(NOTE_C5, 70);
    play_note(NOTE_G5, 100);
}

/* ===================== Wi-Fi и HTTP ===================== */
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


typedef struct {
    char body[256];
    size_t len;
} http_response_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_response_t *response =
        (http_response_t *)evt->user_data;

    if (evt->event_id == HTTP_EVENT_ON_DATA &&
        response != NULL &&
        evt->data != NULL &&
        evt->data_len > 0) {

        size_t available =
            sizeof(response->body) - response->len - 1;

        size_t copy_len = evt->data_len;

        if (copy_len > available) {
            copy_len = available;
        }

        if (copy_len > 0) {
            memcpy(response->body + response->len,
                   evt->data, copy_len);

            response->len += copy_len;
            response->body[response->len] = '\0';
        }
    }

    return ESP_OK;
}

static void http_task(void *arg)
{
    http_response_t response = {0};

    esp_http_client_config_t config = {
        .url = PLANT_NODE_URL,
        .timeout_ms = 5000,
        .event_handler = http_event_handler,
        .user_data = &response,
    };

    esp_http_client_handle_t client =
        esp_http_client_init(&config);

    if (client == NULL) {
        ESP_LOGE(TAG, "HTTP client init failed");
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        memset(response.body, 0, sizeof(response.body));
        response.len = 0;

        esp_err_t err = esp_http_client_perform(client);

        if (err == ESP_OK) {
            int status =
                esp_http_client_get_status_code(client);

            if (status == 200 && response.len > 0) {
                cJSON *json = cJSON_Parse(response.body);

                if (json != NULL) {
                    cJSON *s = cJSON_GetObjectItem(json, "soil");
                    cJSON *l = cJSON_GetObjectItem(json, "light");

                    if (cJSON_IsNumber(s)) g_soil = s->valuedouble;
                    if (cJSON_IsNumber(l)) g_light = l->valuedouble;

                    g_data_valid = true;

                    ESP_LOGI(TAG,
                        "Plant data: soil=%.1f light=%.1f",
                        g_soil, g_light);

                    cJSON_Delete(json);
                } else {
                    ESP_LOGE(TAG, "JSON parse failed: %s",
                             response.body);
                }
            } else {
                ESP_LOGW(TAG, "HTTP status=%d, body length=%u",
                         status, (unsigned)response.len);
            }
        } else {
            ESP_LOGE(TAG, "HTTP request failed: %s",
                     esp_err_to_name(err));
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    esp_http_client_cleanup(client);
}


/* ===================== ГЛАВНЫЙ ЦИКЛ (UI) ===================== */
static void ui_task(void *arg)
{
    static int boot_was_pressed = 0;

    while (1) {
        int boot_pressed = (gpio_get_level(PIN_BOOT_BUTTON) == 0);

        if (boot_pressed && !boot_was_pressed) {
            vTaskDelay(pdMS_TO_TICKS(40));
            if (gpio_get_level(PIN_BOOT_BUTTON) == 0) {
                g_show_data = !g_show_data;
            }
        }
        boot_was_pressed = boot_pressed;

        // Определяем настроение питомца по освещённости и влажности почвы.
        int mood = -1;
        if (g_data_valid) {
            if (g_light < 20.0f) {
                mood = 0; // Сонный: недостаточно света
            } else if (g_soil < 20.0f) {
                mood = 1; // Грустный: почва сухая
            } else {
                mood = 2; // Счастливый
            }
        }

        // Проигрываем мелодию только при смене настроения.
        if (mood >= 0 && mood != g_last_mood) {
            g_last_mood = mood;

            if (mood == 0) {
                melody_sleep();
            } else if (mood == 1) {
                melody_sad();
            } else {
                melody_happy();
            }
            buzzer_off();
        }

        // Отрисовываем выбранный экран.
        oled_clear();

        if (g_show_data) {
            if (g_data_valid) {
                char buf[24];
                sprintf(buf, "Soil: %.1f%%", g_soil);
                oled_draw_string(0, 15, buf);
                sprintf(buf, "Light: %.1f lx", g_light);
                oled_draw_string(0, 30, buf);
            } else {
                oled_draw_string(10, 25, "No Data");
            }
        } else {
            if (!g_data_valid) {
                oled_draw_string(10, 20, "No Data");
            } else if (mood == 0) {
                draw_sleep_face();
            } else if (mood == 1) {
                draw_sad_face();
            } else {
                draw_happy_face();
            }
        }

        if (!g_sound_on) {
            oled_draw_string(100, 0, "M");
        }

        oled_update();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/* ===================== app_main ===================== */
void app_main(void) {
    nvs_flash_init();
    
    gpio_config_t boot_btn_conf = {
        .pin_bit_mask = (1ULL << PIN_BOOT_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&boot_btn_conf);

    oled_init();
    buzzer_init();
    wifi_init();

    xTaskCreate(http_task, "http", 4096, NULL, 5, NULL);
    xTaskCreate(ui_task, "ui", 8192, NULL, 5, NULL);

    ESP_LOGI(TAG, "=== TAMAGOTCHI NODE READY ===");
}