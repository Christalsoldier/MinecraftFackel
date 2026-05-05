/* LEDC (LED Controller) fade example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "wifi_config.h"
#include "minecraft_query.h"

#define TAG "main"

#define LEDC_LS_TIMER          LEDC_TIMER_1
#define LEDC_LS_MODE           LEDC_LOW_SPEED_MODE

// RGB LED wiring (rename to represent colored channels)
#define LEDC_LS_RED_GPIO       (0)
#define LEDC_LS_RED_CHANNEL    LEDC_CHANNEL_0

#define LEDC_LS_GREEN_GPIO     (1)
#define LEDC_LS_GREEN_CHANNEL  LEDC_CHANNEL_1

#define LEDC_LS_BLUE_GPIO      (3)
#define LEDC_LS_BLUE_CHANNEL   LEDC_CHANNEL_2

#define LEDC_TEST_CH_NUM       (3)
#define LEDC_MAX_DUTY          ((1 << 13) - 1)  // 13-bit resolution max value

// Default flame RGB color (0..255). Change these values to set base flame shade.
#define FLAME_BASE_R           (128)
#define FLAME_BASE_G           (60)
#define FLAME_BASE_B           (12)

// Flicker amount in color units (0..255 range). Lower = smoother, higher = more intense flicker.
#define FLAME_FLICKER_VARIANCE (40)

// Base delay between flicker updates in ms.
#define FLAME_FLICKER_DELAY_BASE_MS (100)
// Delay variance in ms around base in both directions.
#define FLAME_FLICKER_DELAY_VARIANCE_MS (40)

// Minecraft server query settings
#define QUERY_INTERVAL_MS (5000)  // 5 seconds

// WiFi AP settings
#define AP_SSID "MinecraftFackel"
#define HOTSPOT_BUTTON_GPIO GPIO_NUM_10
#define HOTSPOT_BUTTON_POLL_MS 50
#define HOTSPOT_BUTTON_DEBOUNCE_MS 300

static bool players_online = false;
static uint8_t flame_base_red   = FLAME_BASE_R;
static uint8_t flame_base_green = FLAME_BASE_G;
static uint8_t flame_base_blue  = FLAME_BASE_B;

static uint8_t clamp8(int value)
{
    if (value < 0) return 0;
    if (value > 255) return 255;
    return (uint8_t) value;
}

static uint32_t color_to_duty(uint8_t color)
{
    return (uint32_t)color * LEDC_MAX_DUTY / 255;
}

static uint32_t flame_rng_state = 0x12345678;

static uint32_t flame_rng_next(void)
{
    flame_rng_state ^= flame_rng_state << 13;
    flame_rng_state ^= flame_rng_state >> 17;
    flame_rng_state ^= flame_rng_state << 5;
    return flame_rng_state;
}

static uint8_t flame_flicker_component(uint8_t base)
{
    int variation = (int)(flame_rng_next() % (FLAME_FLICKER_VARIANCE + 1));
    if (flame_rng_next() & 1) {
        variation = -variation;
    }
    int value = (int)base + variation;
    return clamp8(value);
}

static int flame_flicker_delay_ms(void)
{
    int delta = (int)(flame_rng_next() % (FLAME_FLICKER_DELAY_VARIANCE_MS + 1));
    if (flame_rng_next() & 1) {
        delta = -delta;
    }
    int delay = (int)FLAME_FLICKER_DELAY_BASE_MS + delta;
    if (delay < 10) {
        delay = 10;
    }
    return delay;
}

static void set_flicker_color(uint8_t r, uint8_t g, uint8_t b)
{
    flame_base_red = clamp8(r);
    flame_base_green = clamp8(g);
    flame_base_blue = clamp8(b);
}

// Task to query server periodically
static void server_query_task(void *pvParameters)
{
    while (1) {
        if (server_configured && wifi_connected) {
            players_online = query_minecraft_server();
            ESP_LOGI(TAG, "Players online: %s", players_online ? "Yes" : "No");
        }
        vTaskDelay(QUERY_INTERVAL_MS / portTICK_PERIOD_MS);
    }
}

static void init_hotspot_button(void)
{
    const gpio_config_t button_config = {
        .pin_bit_mask = 1ULL << HOTSPOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&button_config));
}

static void hotspot_button_task(void *pvParameters)
{
    int last_level = 1;
    TickType_t last_press_tick = 0;

    while (1) {
        int current_level = gpio_get_level(HOTSPOT_BUTTON_GPIO);
        TickType_t now = xTaskGetTickCount();

        if (last_level == 1 && current_level == 0 &&
            (now - last_press_tick) >= pdMS_TO_TICKS(HOTSPOT_BUTTON_DEBOUNCE_MS)) {
            ESP_LOGI(TAG, "Hotspot button pressed on GPIO10");
            wifi_enter_ap_mode();
            last_press_tick = now;
        }

        last_level = current_level;
        vTaskDelay(pdMS_TO_TICKS(HOTSPOT_BUTTON_POLL_MS));
    }
}

void app_main(void)
{
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Load configuration from NVS
    load_config();

    // Initialize WiFi subsystem (must be called once at startup)
    wifi_init_subsystem();
    init_hotspot_button();
    xTaskCreate(&hotspot_button_task, "hotspot_button", 3*1024, NULL, 5, NULL);

    if (wifi_configured) {
        ESP_LOGI(TAG, "WiFi credentials found. Starting in STA-only mode...");
        if (!wifi_connect_sta()) {
            ESP_LOGW(TAG, "Failed to connect to WiFi with stored credentials. Starting AP mode for configuration.");
            wifi_start_ap();
        }
    } else {
        wifi_start_ap();
        ESP_LOGI(TAG, "AP (hotspot) started at http://192.168.4.1/ - Configuration form accessible");
        ESP_LOGI(TAG, "No WiFi credentials found. Hotspot remains active for setup.");
    }

    // Initialize LEDC
    int ch;
    ledc_timer_config_t ledc_timer = {
        .duty_resolution = LEDC_TIMER_13_BIT, // resolution of PWM duty
        .freq_hz = 4000,                      // frequency of PWM signal
        .speed_mode = LEDC_LS_MODE,           // timer mode
        .timer_num = LEDC_LS_TIMER,            // timer index
        .clk_cfg = LEDC_AUTO_CLK,              // Auto select the source clock
    };
    ledc_timer_config(&ledc_timer);

    ledc_channel_config_t ledc_channel[LEDC_TEST_CH_NUM] = {
        {
            .channel    = LEDC_LS_RED_CHANNEL,
            .duty       = 0,
            .gpio_num   = LEDC_LS_RED_GPIO,
            .speed_mode = LEDC_LS_MODE,
            .hpoint     = 0,
            .timer_sel  = LEDC_LS_TIMER,
            .flags.output_invert = 0
        },
        {
            .channel    = LEDC_LS_GREEN_CHANNEL,
            .duty       = 0,
            .gpio_num   = LEDC_LS_GREEN_GPIO,
            .speed_mode = LEDC_LS_MODE,
            .hpoint     = 0,
            .timer_sel  = LEDC_LS_TIMER,
            .flags.output_invert = 0
        },
        {
            .channel    = LEDC_LS_BLUE_CHANNEL,
            .duty       = 0,
            .gpio_num   = LEDC_LS_BLUE_GPIO,
            .speed_mode = LEDC_LS_MODE,
            .hpoint     = 0,
            .timer_sel  = LEDC_LS_TIMER,
            .flags.output_invert = 0
        }
    };

    for (ch = 0; ch < LEDC_TEST_CH_NUM; ch++) {
        ledc_channel_config(&ledc_channel[ch]);
    }

    ledc_fade_func_install(0);

    // Start server query task
    xTaskCreate(&server_query_task, "server_query", 8192, NULL, 5, NULL);

    // Main LED control loop
    while (1) {
        if (players_online) {
            // Flame flicker when players are online
            uint8_t red   = flame_flicker_component(flame_base_red);
            uint8_t green = flame_flicker_component(flame_base_green);
            uint8_t blue  = flame_flicker_component(flame_base_blue);

            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_RED_CHANNEL, color_to_duty(red));
            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_GREEN_CHANNEL, color_to_duty(green));
            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_BLUE_CHANNEL, color_to_duty(blue));

            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_RED_CHANNEL);
            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_GREEN_CHANNEL);
            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_BLUE_CHANNEL);
        } else {
            // Turn off LED when no players
            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_RED_CHANNEL, 0);
            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_GREEN_CHANNEL, 0);
            ledc_set_duty(LEDC_LS_MODE, LEDC_LS_BLUE_CHANNEL, 0);

            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_RED_CHANNEL);
            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_GREEN_CHANNEL);
            ledc_update_duty(LEDC_LS_MODE, LEDC_LS_BLUE_CHANNEL);
        }

        int delay_ms = flame_flicker_delay_ms();
        vTaskDelay(delay_ms / portTICK_PERIOD_MS);
    }
}
