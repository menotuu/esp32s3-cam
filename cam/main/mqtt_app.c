/*
 * MiBee Cam — MQTT + Home Assistant MQTT Discovery
 * Broker credentials are read from NVS; never compile secrets into firmware.
 */
#include "mqtt_app.h"
#include "config_manager.h"
#include "device_id.h"
#include "pir_sensor.h"
#include "ai_pipeline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "esp_log.h"
#include "mqtt_client.h"
#include "esp_event.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define AI_MOTION_THRESHOLD 15
#define MQTT_POLL_MS 500

static const char *TAG = "mqtt_ha";
static esp_mqtt_client_handle_t s_client;
static volatile bool s_connected;
static char s_base[80];
static char s_availability[112];
static char s_topic_motion[112], s_topic_pir[112], s_topic_ai[112];
static char s_topic_face[112], s_topic_mode[112], s_topic_mode_cmd[112];

static const char *mode_name(uint8_t mode)
{
    static const char *names[] = {"PIR", "AI", "PIR+AI", "OFF"};
    return mode < 4 ? names[mode] : "OFF";
}

static void publish_text(const char *topic, const char *value, int retain)
{
    if (s_connected && s_client) {
        esp_mqtt_client_publish(s_client, topic, value, 0, 1, retain);
    }
}

static void publish_binary(const char *topic, bool active)
{
    publish_text(topic, active ? "ON" : "OFF", 1);
}

static void publish_discovery_binary(const char *object_id, const char *name,
                                     const char *state_topic, const char *device_class)
{
    char topic[160], unique[128];
    snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s_%s/config",
             device_get_serial(), object_id);
    snprintf(unique, sizeof(unique), "mibeecam_%s_%s", device_get_serial(), object_id);
    cJSON *root = cJSON_CreateObject();
    cJSON *device = cJSON_CreateObject();
    cJSON *ids = cJSON_CreateArray();
    if (!root || !device || !ids) goto done;
    cJSON_AddStringToObject(root, "name", name);
    cJSON_AddStringToObject(root, "unique_id", unique);
    if (!strcmp(object_id, "motion")) cJSON_AddStringToObject(root, "default_entity_id", "binary_sensor.mibee_motion");
    else if (!strcmp(object_id, "pir_motion")) cJSON_AddStringToObject(root, "default_entity_id", "binary_sensor.mibee_pir_motion");
    else if (!strcmp(object_id, "ai_motion")) cJSON_AddStringToObject(root, "default_entity_id", "binary_sensor.mibee_ai_motion");
    else if (!strcmp(object_id, "ai_face")) cJSON_AddStringToObject(root, "default_entity_id", "binary_sensor.mibee_ai_face");
    cJSON_AddStringToObject(root, "state_topic", state_topic);
    cJSON_AddStringToObject(root, "availability_topic", s_availability);
    cJSON_AddStringToObject(root, "payload_on", "ON");
    cJSON_AddStringToObject(root, "payload_off", "OFF");
    if (device_class) cJSON_AddStringToObject(root, "device_class", device_class);
    cJSON_AddItemToArray(ids, cJSON_CreateString(device_get_serial()));
    cJSON_AddItemToObject(device, "identifiers", ids);
    cJSON_AddStringToObject(device, "name", config_get_device_name());
    cJSON_AddStringToObject(device, "manufacturer", "MiBee");
    cJSON_AddStringToObject(device, "model", "ESP32-S3 CAM / OV3660");
    cJSON_AddItemToObject(root, "device", device);
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, 1);
        free(payload);
    }
done:
    if (root) cJSON_Delete(root);
}

static void publish_discovery_select(void)
{
    char topic[160], unique[128];
    snprintf(topic, sizeof(topic), "homeassistant/select/%s_detection_mode/config",
             device_get_serial());
    snprintf(unique, sizeof(unique), "mibeecam_%s_detection_mode", device_get_serial());
    cJSON *root = cJSON_CreateObject();
    cJSON *device = cJSON_CreateObject();
    cJSON *ids = cJSON_CreateArray();
    cJSON *opts = cJSON_CreateArray();
    if (!root || !device || !ids || !opts) goto done;
    cJSON_AddItemToArray(opts, cJSON_CreateString("PIR"));
    cJSON_AddItemToArray(opts, cJSON_CreateString("AI"));
    cJSON_AddItemToArray(opts, cJSON_CreateString("PIR+AI"));
    cJSON_AddItemToArray(opts, cJSON_CreateString("OFF"));
    cJSON_AddStringToObject(root, "name", "Detection mode");
    cJSON_AddStringToObject(root, "unique_id", unique);
    cJSON_AddStringToObject(root, "default_entity_id", "select.mibee_detection_mode");
    cJSON_AddStringToObject(root, "state_topic", s_topic_mode);
    cJSON_AddStringToObject(root, "command_topic", s_topic_mode_cmd);
    cJSON_AddStringToObject(root, "availability_topic", s_availability);
    cJSON_AddItemToObject(root, "options", opts);
    cJSON_AddItemToArray(ids, cJSON_CreateString(device_get_serial()));
    cJSON_AddItemToObject(device, "identifiers", ids);
    cJSON_AddStringToObject(device, "name", config_get_device_name());
    cJSON_AddStringToObject(device, "manufacturer", "MiBee");
    cJSON_AddStringToObject(device, "model", "ESP32-S3 CAM / OV3660");
    cJSON_AddItemToObject(root, "device", device);
    char *payload = cJSON_PrintUnformatted(root);
    if (payload) {
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, 1);
        free(payload);
    }
done:
    if (root) cJSON_Delete(root);
}

static void publish_discovery(void)
{
    publish_discovery_binary("motion", "Motion", s_topic_motion, "motion");
    publish_discovery_binary("pir_motion", "PIR motion", s_topic_pir, "motion");
    publish_discovery_binary("ai_motion", "AI motion", s_topic_ai, "motion");
    publish_discovery_binary("ai_face", "AI face detected", s_topic_face, "occupancy");
    publish_discovery_select();
}

static void apply_mode(uint8_t mode)
{
    char value[4];
    if (mode > 3) return;
    snprintf(value, sizeof(value), "%u", (unsigned)mode);
    if (config_set("detect_mode", value) == ESP_OK) config_save();
    bool ai_on = (mode == 1 || mode == 2);
    ai_enable(AI_FEATURE_FACE_DETECT, ai_on && config_get_ai_face_enable());
    ai_enable(AI_FEATURE_MOTION_DETECT, ai_on && config_get_ai_motion_enable());
    ai_enable(AI_FEATURE_QR_DECODE, ai_on && config_get_ai_qr_enable());
    publish_text(s_topic_mode, mode_name(mode), 1);
}

static void mqtt_event_handler(void *arg, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t event = event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "Connected to broker; publishing Home Assistant discovery");
        esp_mqtt_client_subscribe(s_client, s_topic_mode_cmd, 1);
        publish_discovery();
        publish_text(s_availability, "online", 1);
        publish_text(s_topic_mode, mode_name(config_get_detection_mode()), 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "Broker disconnected");
        break;
    case MQTT_EVENT_DATA:
        if (event->topic && event->data &&
            (int)strlen(s_topic_mode_cmd) == event->topic_len &&
            memcmp(event->topic, s_topic_mode_cmd, event->topic_len) == 0) {
            char command[16] = {0};
            int n = event->data_len < (int)sizeof(command)-1 ? event->data_len : (int)sizeof(command)-1;
            memcpy(command, event->data, n);
            if (!strcmp(command, "PIR")) apply_mode(0);
            else if (!strcmp(command, "AI")) apply_mode(1);
            else if (!strcmp(command, "PIR+AI")) apply_mode(2);
            else if (!strcmp(command, "OFF")) apply_mode(3);
        }
        break;
    default:
        break;
    }
}

static void mqtt_state_task(void *arg)
{
    (void)arg;
    bool last_motion = false, last_pir = false, last_ai = false, last_face = false;
    bool first = true;
    for (;;) {
        if (s_connected) {
            uint8_t mode = config_get_detection_mode();
            bool pir = (mode == 0 || mode == 2) && pir_sensor_is_active();
            ai_result_t result;
            bool have_ai = ai_get_result(&result);
            bool ai_enabled = (mode == 1 || mode == 2);
            bool ai_motion = ai_enabled && config_get_ai_motion_enable() &&
                             have_ai && result.motion.score >= AI_MOTION_THRESHOLD;
            bool face = ai_enabled && config_get_ai_face_enable() &&
                        have_ai && result.face.count > 0;
            bool motion = pir || ai_motion;
            if (first || pir != last_pir) publish_binary(s_topic_pir, pir);
            if (first || ai_motion != last_ai) publish_binary(s_topic_ai, ai_motion);
            if (first || face != last_face) publish_binary(s_topic_face, face);
            if (first || motion != last_motion) publish_binary(s_topic_motion, motion);
            if (first) publish_text(s_topic_mode, mode_name(mode), 1);
            last_pir = pir; last_ai = ai_motion; last_face = face; last_motion = motion;
            first = false;
        } else {
            first = true;
        }
        vTaskDelay(pdMS_TO_TICKS(MQTT_POLL_MS));
    }
}

esp_err_t mqtt_app_start(void)
{
    if (!config_get_mqtt_enable() || !config_get_mqtt_host()[0]) {
        ESP_LOGI(TAG, "MQTT disabled or broker host not configured");
        return ESP_OK;
    }
    snprintf(s_base, sizeof(s_base), "mibeecam/%s", device_get_serial());
    snprintf(s_availability, sizeof(s_availability), "%s/availability", s_base);
    snprintf(s_topic_motion, sizeof(s_topic_motion), "%s/state/motion", s_base);
    snprintf(s_topic_pir, sizeof(s_topic_pir), "%s/state/pir_motion", s_base);
    snprintf(s_topic_ai, sizeof(s_topic_ai), "%s/state/ai_motion", s_base);
    snprintf(s_topic_face, sizeof(s_topic_face), "%s/state/ai_face", s_base);
    snprintf(s_topic_mode, sizeof(s_topic_mode), "%s/state/detection_mode", s_base);
    snprintf(s_topic_mode_cmd, sizeof(s_topic_mode_cmd), "%s/cmd/detection_mode", s_base);

    static char uri[128];
    snprintf(uri, sizeof(uri), "mqtt://%s:%u", config_get_mqtt_host(),
             (unsigned)config_get_mqtt_port());
    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = uri,
        .credentials.username = config_get_mqtt_user()[0] ? config_get_mqtt_user() : NULL,
        .credentials.authentication.password = config_get_mqtt_pass()[0] ? config_get_mqtt_pass() : NULL,
        .session.last_will.topic = s_availability,
        .session.last_will.msg = "offline",
        .session.last_will.qos = 1,
        .session.last_will.retain = 1,
    };
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) return ESP_FAIL;
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT start failed: %s", esp_err_to_name(err));
        return err;
    }
    if (xTaskCreate(mqtt_state_task, "mqtt_state", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Could not create MQTT state task");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "MQTT client started for %s", config_get_mqtt_host());
    return ESP_OK;
}
