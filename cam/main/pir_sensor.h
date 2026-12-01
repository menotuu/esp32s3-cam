/*
 * MiBee Cam — PIR input
 * GPIO14, active level is configurable in NVS.
 */
#pragma once
#include <stdbool.h>
#include "esp_err.h"
#ifdef __cplusplus
extern "C" {
#endif
esp_err_t pir_sensor_init(void);
bool pir_sensor_is_active(void);
#ifdef __cplusplus
}
#endif
