/*
 * MiBee Cam — PIR status API
 * GET /api/pir/status
 */
#include "web_server.h"
#include "web_server_internal.h"
#include "config_manager.h"
#include "pir_sensor.h"
#include "cJSON.h"

esp_err_t api_pir_status_handler(httpd_req_t *req)
{
    cJSON *data = cJSON_CreateObject();
    if (!data) return json_error(req, "Out of memory", HTTPD_500_INTERNAL_SERVER_ERROR);
    cJSON_AddBoolToObject(data, "enabled", config_get_pir_enable());
    cJSON_AddBoolToObject(data, "active_high", config_get_pir_active_high());
    cJSON_AddBoolToObject(data, "motion", pir_sensor_is_active());
    cJSON_AddNumberToObject(data, "detection_mode", config_get_detection_mode());
    cJSON_AddNumberToObject(data, "gpio", 14);
    return json_ok(req, data);
}
