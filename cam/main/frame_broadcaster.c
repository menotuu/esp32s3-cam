/*
 * MiBee Cam v0.1 — Frame broadcaster implementation
 *
 * Copyright (C) 2024 MiBee Cam Authors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Implements a single-producer, multi-consumer frame distribution model:
 *
 *   Broadcaster task
 *     └─ esp_camera_fb_get()  ── blocks until frame ready
 *     └─ memcpy to internal cache (PSRAM)
 *     └─ esp_camera_fb_return()
 *     └─ every ~5 s: log framerate + subscriber count
 *
 *   Consumer (any task)
 *     └─ frame_broadcaster_subscribe()
 *     └─ frame_broadcaster_get_frame()  ── copies from cache (non-blocking)
 *     └─ process frame ...
 *     └─ frame_broadcaster_release()
 *     └─ frame_broadcaster_unsubscribe()
 *
 * The camera fb queue (fb_count=2) is never held across consumer boundaries,
 * preventing the deadlock that would occur if 3+ consumers held raw fb refs.
 */

#include "frame_broadcaster.h"
#include "watchdog.h"
#include "camera_driver.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "frame_broadcaster";

/* ------------------------------------------------------------------ */
/*  Internal structures                                                */
/* ------------------------------------------------------------------ */

struct frame_sub {
    frame_sub_type_t type;
    bool             active;
    /* Persistent per-subscriber snapshot buffer: avoid malloc/free per frame. */
    uint8_t         *buffer;
    size_t           capacity;
};

/** Subscriber slot array. */
static struct frame_sub s_subs[FBROADCAST_MAX_SUBSCRIBERS];

/** Protects subscribe() / unsubscribe(). */
static SemaphoreHandle_t s_mutex;

/** Protects the managed frame cache. */
static SemaphoreHandle_t s_cache_mutex;

/** Single-slot managed buffer — always holds the latest frame. */
static frame_msg_t s_cache = {0};
static size_t s_cache_capacity = 0;

/** Monotonic frame sequence counter. */
static uint32_t s_seq = 0;

/** Broadcaster FreeRTOS task handle. */
static TaskHandle_t s_task = NULL;

/** Flag to signal the broadcaster task to stop. */
static volatile bool s_running = false;

/** Task handle waiting for broadcaster to stop (true-join). */
static TaskHandle_t s_stop_waiter = NULL;
/* ---- FPS tracking ------------------------------------------------- */

static uint32_t s_frame_count = 0;
static uint32_t s_last_fps_log_ms = 0;

/* ------------------------------------------------------------------ */
/*  Helpers                                                            */
/* ------------------------------------------------------------------ */

static int count_active_subs(void)
{
    if (!s_mutex) return 0;
    int count = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < FBROADCAST_MAX_SUBSCRIBERS; i++) {
        if (s_subs[i].active) count++;
    }
    xSemaphoreGive(s_mutex);
    return count;
}

/* Drop the last cached image on idle shutdown so a new subscriber cannot
 * mistake an old frame for a freshly captured one. */
static void clear_frame_cache(void)
{
    if (!s_cache_mutex) return;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (s_cache.data) {
        free(s_cache.data);
        s_cache.data = NULL;
    }
    s_cache.len = 0;
    s_cache_capacity = 0;
    xSemaphoreGive(s_cache_mutex);
}

/* ------------------------------------------------------------------ */
/*  Internal publish — updates the managed cache                       */
/* ------------------------------------------------------------------ */

static void publish_frame(const uint8_t *jpeg_data, size_t jpeg_len)
{
    if (!jpeg_data || jpeg_len == 0) return;

    s_seq++;

    /* ---- Update the single-slot latest frame cache -------------- */
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);

    if (jpeg_len > s_cache_capacity) {
        uint8_t *larger = heap_caps_malloc(jpeg_len, MALLOC_CAP_SPIRAM);
        if (!larger) {
            xSemaphoreGive(s_cache_mutex);
            ESP_LOGW(TAG, "Frame cache growth failed (%u bytes)", (unsigned)jpeg_len);
            return;
        }
        if (s_cache.data) free(s_cache.data);
        s_cache.data = larger;
        s_cache_capacity = jpeg_len;
    }
    if (s_cache.data) {
        memcpy(s_cache.data, jpeg_data, jpeg_len);
        s_cache.len = jpeg_len;
        s_cache.seq = s_seq;
    }

    xSemaphoreGive(s_cache_mutex);

    /* ---- FPS logging every ~5 s -------------------------------- */
    s_frame_count++;
    uint32_t now = pdTICKS_TO_MS(xTaskGetTickCount());
    if (s_last_fps_log_ms == 0) {
        s_last_fps_log_ms = now;
    } else if (now - s_last_fps_log_ms >= 5000) {
        float fps = (float)s_frame_count * 1000.0f / (float)(now - s_last_fps_log_ms);
        ESP_LOGI(TAG, "~%.1f fps  subs=%d  seq=%lu",
                 (double)fps, count_active_subs(), (unsigned long)s_seq);
        s_frame_count = 0;
        s_last_fps_log_ms = now;
    }
}

/* ------------------------------------------------------------------ */
/*  Broadcaster task — camera_frame producer                           */
/* ------------------------------------------------------------------ */

static void broadcaster_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Broadcaster task started");
    watchdog_register_current("bcast");
    s_last_fps_log_ms = 0;
    s_frame_count = 0;

    /* camera_init() is performed by app_main before the broadcaster starts. */
    bool camera_active = true;
    bool idle_timer_active = false;
    TickType_t idle_since = 0;
    const TickType_t idle_shutdown_ticks = pdMS_TO_TICKS(1500);

    while (s_running) {
        int subscribers = count_active_subs();

        if (subscribers == 0) {
            if (!idle_timer_active) {
                idle_since = xTaskGetTickCount();
                idle_timer_active = true;
            }

            /* Keep a short grace period for page reloads / stream reconnects.
             * After that, deinit the sensor: on ESP32-S3 the pinned upstream
             * #873 fix also disconnects XCLK, stopping the sensor's DVP output. */
            if (camera_active &&
                (TickType_t)(xTaskGetTickCount() - idle_since) >= idle_shutdown_ticks) {
                esp_err_t err = camera_deinit();
                if (err == ESP_OK) {
                    camera_active = false;
                    clear_frame_cache();
                    ESP_LOGI(TAG, "Idle shutdown complete: subs=0, camera and XCLK stopped");
                } else {
                    ESP_LOGE(TAG, "Idle camera shutdown failed: %s", esp_err_to_name(err));
                    idle_since = xTaskGetTickCount(); /* retry after another grace period */
                }
            }

            watchdog_feed_current();
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        idle_timer_active = false;

        /* The first subscriber owns the wake-up transition. No consumer calls
         * esp_camera_fb_get() until init has completed and sensor settings restored. */
        if (!camera_active) {
            ESP_LOGI(TAG, "Subscriber present (count=%d): reinitializing camera", subscribers);
            esp_err_t err = camera_init();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Camera resume failed: %s; retrying", esp_err_to_name(err));
                watchdog_feed_current();
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            camera_active = true;
            s_frame_count = 0;
            s_last_fps_log_ms = 0;

            /* Discard two startup frames so auto-exposure / sensor timing can settle. */
            for (int i = 0; i < 2; i++) {
                camera_fb_t *warmup = esp_camera_fb_get();
                if (warmup) esp_camera_fb_return(warmup);
            }
            ESP_LOGI(TAG, "Camera resumed; publishing fresh frames");
        }

        camera_fb_t *fb = esp_camera_fb_get();
        watchdog_feed_current();
        if (fb) {
            publish_frame(fb->buf, fb->len);
            esp_camera_fb_return(fb);
            /* Cap broadcaster work to ~12.5 fps; leave CPU/memory bandwidth to Wi-Fi. */
            vTaskDelay(pdMS_TO_TICKS(80));
        } else {
            ESP_LOGW(TAG, "esp_camera_fb_get returned NULL");
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    /* Signal the waiter that we have exited the loop (true-join) */
    if (s_stop_waiter) {
        xTaskNotifyGive(s_stop_waiter);
        s_stop_waiter = NULL;
    }

    ESP_LOGI(TAG, "Broadcaster task stopped");
    s_task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

esp_err_t frame_broadcaster_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    s_cache_mutex = xSemaphoreCreateMutex();

    if (!s_mutex || !s_cache_mutex) {
        ESP_LOGE(TAG, "Failed to create mutexes");
        if (s_mutex)       vSemaphoreDelete(s_mutex);
        if (s_cache_mutex) vSemaphoreDelete(s_cache_mutex);
        return ESP_FAIL;
    }

    memset(s_subs, 0, sizeof(s_subs));
    s_cache_capacity = 0;
    s_seq = 0;
    s_running = false;
    s_task = NULL;

    ESP_LOGI(TAG, "Initialized (%d subscriber slots)", FBROADCAST_MAX_SUBSCRIBERS);
    return ESP_OK;
}

esp_err_t frame_broadcaster_start(void)
{
    if (s_task != NULL) {
        ESP_LOGW(TAG, "Task already running");
        return ESP_ERR_INVALID_STATE;
    }

    s_running = true;

    BaseType_t ret = xTaskCreatePinnedToCore(
        broadcaster_task,
        "fbroadcast",
        4096,            /* stack — shallow call chain */
        NULL,
        3,               /* below network-facing streamer tasks */
        &s_task,
        1                /* app core (core 1) */
    );

    if (ret != pdPASS) {
        s_running = false;
        s_task = NULL;
        ESP_LOGE(TAG, "Failed to create task");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Task started on core %d", 1);
    return ESP_OK;
}

void frame_broadcaster_stop(void)
{
    s_running = false;
    if (s_task) {
        s_stop_waiter = xTaskGetCurrentTaskHandle();
        /* Notify task so it checks s_running promptly */
        xTaskNotifyGive(s_task);
        /* Wait for the task to signal it has exited the loop */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        s_task = NULL;
        s_stop_waiter = NULL;
    }
}

void frame_broadcaster_deinit(void)
{
    frame_broadcaster_stop();

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (s_cache.data) {
        free(s_cache.data);
        s_cache.data = NULL;
        s_cache.len = 0;
        s_cache_capacity = 0;
    }
    xSemaphoreGive(s_cache_mutex);

    if (s_cache_mutex) {
        vSemaphoreDelete(s_cache_mutex);
        s_cache_mutex = NULL;
    }
    if (s_mutex) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    }

    ESP_LOGI(TAG, "Deinitialized");
}

frame_sub_t *frame_broadcaster_subscribe(frame_sub_type_t type)
{
    if (!s_mutex) {
        ESP_LOGE(TAG, "Subscribe called before init");
        return NULL;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    frame_sub_t *sub = NULL;
    for (int i = 0; i < FBROADCAST_MAX_SUBSCRIBERS; i++) {
        if (!s_subs[i].active) {
            sub = &s_subs[i];
            break;
        }
    }

    if (!sub) {
        xSemaphoreGive(s_mutex);
        ESP_LOGW(TAG, "No free subscriber slots");
        return NULL;
    }

    sub->type   = type;
    sub->active = true;
    sub->buffer = NULL;
    sub->capacity = 0;

    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Subscriber registered type=%d", (int)type);
    return sub;
}

void frame_broadcaster_unsubscribe(frame_sub_t *sub)
{
    if (!sub) return;
    if (!s_mutex) return;

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (sub->active) {
        sub->active = false;
        ESP_LOGI(TAG, "Subscriber type=%d unregistered", (int)sub->type);
    }
    if (sub->buffer) {
        free(sub->buffer);
        sub->buffer = NULL;
        sub->capacity = 0;
    }

    xSemaphoreGive(s_mutex);
}

bool frame_broadcaster_get_frame(frame_sub_t *sub, frame_msg_t *msg)
{
    if (!sub || !sub->active || !msg) return false;
    if (!s_cache_mutex) return false;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);

    if (!s_cache.data) {
        xSemaphoreGive(s_cache_mutex);
        return false;
    }

    if (s_cache.len > sub->capacity) {
        uint8_t *larger = heap_caps_malloc(s_cache.len, MALLOC_CAP_SPIRAM);
        if (!larger) {
            xSemaphoreGive(s_cache_mutex);
            return false;
        }
        if (sub->buffer) free(sub->buffer);
        sub->buffer = larger;
        sub->capacity = s_cache.len;
    }

    memcpy(sub->buffer, s_cache.data, s_cache.len);
    msg->data = sub->buffer;
    msg->len = s_cache.len;
    msg->seq = s_cache.seq;

    xSemaphoreGive(s_cache_mutex);
    return true;
}

void frame_broadcaster_release(frame_msg_t *msg)
{
    /* Buffer belongs to the subscriber and is reused by its next get_frame(). */
    if (msg) {
        msg->data = NULL;
        msg->len = 0;
        msg->seq = 0;
    }
}
