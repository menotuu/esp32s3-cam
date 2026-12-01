#pragma once
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Starts MQTT and Home Assistant discovery when broker settings are configured. */
esp_err_t mqtt_app_start(void);
#ifdef __cplusplus
}
#endif
