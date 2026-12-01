#include "pir_sensor.h"
#include "config_manager.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#define PIR_GPIO GPIO_NUM_14
#define PIR_POLL_MS 25
#define PIR_DEBOUNCE_SAMPLES 4

static const char *TAG = "pir";
static volatile bool s_active;
static bool s_ready;

static void pir_task(void *arg)
{
    (void)arg;
    int candidate = -1;
    unsigned stable = 0;
    for (;;) {
        bool level = gpio_get_level(PIR_GPIO) != 0;
        bool active = (level == config_get_pir_active_high());
        if ((int)active == candidate) {
            if (stable < PIR_DEBOUNCE_SAMPLES) stable++;
        } else {
            candidate = (int)active;
            stable = 1;
        }
        if (stable >= PIR_DEBOUNCE_SAMPLES) {
            s_active = active && config_get_pir_enable() &&
                       (config_get_detection_mode() == 0 ||
                        config_get_detection_mode() == 2);
        }
        vTaskDelay(pdMS_TO_TICKS(PIR_POLL_MS));
    }
}

esp_err_t pir_sensor_init(void)
{
    if (s_ready) return ESP_OK;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIR_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) return err;
    if (xTaskCreate(pir_task, "pir_input", 2048, NULL, 5, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    ESP_LOGI(TAG, "PIR input active on GPIO%d (active %s)",
             (int)PIR_GPIO, config_get_pir_active_high() ? "HIGH" : "LOW");
    return ESP_OK;
}

bool pir_sensor_is_active(void)
{
    return s_active;
}
