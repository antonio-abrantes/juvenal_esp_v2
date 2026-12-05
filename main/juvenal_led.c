/* Controle dos LEDs de estado independente de LCD/LVGL/Wi-Fi. */
#include "juvenal_led.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "led_strip.h"
#include "led_strip_rmt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stddef.h>

static const char *TAG = "juvenal_led";
static const int s_external_rgb_gpio[] = {5, 6, 21}; /* R, G, B */
enum {
    RGB_CHANNELS = sizeof(s_external_rgb_gpio) / sizeof(s_external_rgb_gpio[0]),
    EXTERNAL_RGB_FULL_BRIGHTNESS_INPUT = 71,
};

static led_strip_handle_t s_strip;
static bool s_external_rgb_enabled;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static juvenal_led_state_t s_state = JUVENAL_LED_BOOTING;
static TickType_t s_since;
static uint32_t s_color = 0x2b1600;
static bool s_paused, s_pause_transition;
static TickType_t s_pause_since;

static esp_err_t external_rgb_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer);
    if (err != ESP_OK) return err;

    for (size_t i = 0; i < RGB_CHANNELS; ++i) {
        const ledc_channel_config_t channel = {
            .gpio_num = s_external_rgb_gpio[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = (ledc_channel_t)i,
            .intr_type = LEDC_INTR_DISABLE,
            .timer_sel = LEDC_TIMER_0,
            .duty = 0,
        };
        err = ledc_channel_config(&channel);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t external_rgb_write(const uint8_t rgb[RGB_CHANNELS])
{
    /* Aumenta o brilho preservando a proporção entre os canais no limite do PWM. */
    uint32_t full_brightness_input = EXTERNAL_RGB_FULL_BRIGHTNESS_INPUT;
    for (size_t i = 0; i < RGB_CHANNELS; ++i) {
        if (rgb[i] > full_brightness_input) full_brightness_input = rgb[i];
    }

    for (size_t i = 0; i < RGB_CHANNELS; ++i) {
        ledc_channel_t channel = (ledc_channel_t)i;
        uint32_t duty = (rgb[i] * UINT8_MAX + full_brightness_input / 2) / full_brightness_input;
        esp_err_t err = ledc_set_duty(LEDC_LOW_SPEED_MODE, channel, duty);
        if (err != ESP_OK) return err;
        err = ledc_update_duty(LEDC_LOW_SPEED_MODE, channel);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static void led_task(void *unused)
{
    (void)unused;
    esp_err_t external_status = ESP_ERR_NOT_SUPPORTED;
    if (s_external_rgb_enabled) {
        external_status = external_rgb_init();
        if (external_status != ESP_OK) {
            ESP_LOGW(TAG, "LED RGB externo indisponivel: %s", esp_err_to_name(external_status));
        }
    }

    uint32_t previous = UINT32_MAX;
    uint32_t previous_external = UINT32_MAX;
    while (1) {
        portENTER_CRITICAL(&s_mux);
        TickType_t now = xTaskGetTickCount();
        juvenal_led_state_t state = s_state;
        TickType_t elapsed = now - s_since;
        if (state == JUVENAL_LED_BOOT_OK && elapsed >= pdMS_TO_TICKS(2000))
            state = s_state = JUVENAL_LED_NORMAL;
        uint32_t color = s_color;
        const TickType_t pause_step = (now - s_pause_since) / pdMS_TO_TICKS(200);
        if (s_pause_transition && pause_step >= 6) s_pause_transition = false;
        const bool pause_transition = s_pause_transition;
        const bool paused = s_paused;
        portEXIT_CRITICAL(&s_mux);
        if (state == JUVENAL_LED_BOOTING)
            color = ((elapsed / pdMS_TO_TICKS(350)) % 2) ? 0 : 0x2b1600;
        else if (state == JUVENAL_LED_BOOT_ERROR)
            color = ((elapsed / pdMS_TO_TICKS(250)) % 2) ? 0 : 0x340000;
        else if (state == JUVENAL_LED_BOOT_OK) color = 0x002e08;
        if (pause_transition) color = pause_step % 2 ? 0 : 0x300040;
        else if (paused) color = 0;
        const uint8_t rgb[RGB_CHANNELS] = {color >> 16, (color >> 8) & 255, color & 255};
        if (color != previous) {
            esp_err_t err = led_strip_set_pixel(s_strip, 0, rgb[0], rgb[1], rgb[2]);
            if (err == ESP_OK) err = led_strip_refresh(s_strip);
            if (err == ESP_OK) previous = color;
        }
        if (external_status == ESP_OK && color != previous_external) {
            external_status = external_rgb_write(rgb);
            if (external_status == ESP_OK) {
                previous_external = color;
            } else {
                for (size_t i = 0; i < RGB_CHANNELS; ++i) {
                    ledc_stop(LEDC_LOW_SPEED_MODE, (ledc_channel_t)i, 0);
                }
                ESP_LOGW(TAG, "LED RGB externo desativado: %s", esp_err_to_name(external_status));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
esp_err_t juvenal_led_init(bool external_rgb_enabled)
{
    if (s_strip) return ESP_ERR_INVALID_STATE;
    const led_strip_config_t strip = {
        .strip_gpio_num = 48, .max_leds = 1, .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    const led_strip_rmt_config_t rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000,
        .mem_block_symbols = 64, .flags = {.with_dma = false},
    };
    esp_err_t err = led_strip_new_rmt_device(&strip, &rmt, &s_strip);
    if (err != ESP_OK) return err;
    s_external_rgb_enabled = external_rgb_enabled;
    s_since = xTaskGetTickCount();
    if (xTaskCreate(led_task, "juvenal_led", 3072, NULL, 3, NULL) != pdPASS) {
        led_strip_del(s_strip); s_strip = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
void juvenal_led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    portENTER_CRITICAL(&s_mux);
    s_color = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    portEXIT_CRITICAL(&s_mux);
}
void juvenal_led_set_state(juvenal_led_state_t state)
{
    portENTER_CRITICAL(&s_mux);
    if (s_state != state) { s_state = state; s_since = xTaskGetTickCount(); }
    portEXIT_CRITICAL(&s_mux);
}
void juvenal_led_set_paused(bool paused)
{
    portENTER_CRITICAL(&s_mux);
    s_paused = paused;
    s_pause_since = xTaskGetTickCount();
    s_pause_transition = true;
    portEXIT_CRITICAL(&s_mux);
}
bool juvenal_led_pause_transition_active(void)
{
    portENTER_CRITICAL(&s_mux);
    const bool active = s_pause_transition;
    portEXIT_CRITICAL(&s_mux);
    return active;
}
juvenal_led_state_t juvenal_led_get_state(void)
{
    portENTER_CRITICAL(&s_mux);
    juvenal_led_state_t state = s_state;
    portEXIT_CRITICAL(&s_mux);
    return state;
}
const char *juvenal_led_state_name(void)
{
    switch (juvenal_led_get_state()) {
        case JUVENAL_LED_BOOTING: return "starting";
        case JUVENAL_LED_BOOT_ERROR: return "error";
        case JUVENAL_LED_BOOT_OK: return "ready";
        default: return "normal";
    }
}
