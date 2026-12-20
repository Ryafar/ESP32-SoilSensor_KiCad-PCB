/* WiFi and MQTT for the application.
 *
 * In `main/` rather than in a component because none of it is board-specific
 * and all of it is policy: which topics, which Home Assistant discovery
 * payload, how long to wait for an association. A component would have to take
 * all of that through an init struct and would be a wrapper around esp_wifi
 * that adds nothing (firmware-architecture.md, "When a wrapper earns its
 * place").
 *
 * The radio comes up for each publish cycle and is stopped immediately after
 * the publish, before the display refresh. This also applies in bench mode.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "app_sample.h"

typedef enum {
    APP_DEVICE_STATUS_OK,
    APP_DEVICE_STATUS_CHARGING,
    APP_DEVICE_STATUS_BATTERY_LOW,
    APP_DEVICE_STATUS_BATTERY_EMPTY,
    APP_DEVICE_STATUS_BATTERY_UNKNOWN,
} app_device_status_t;

/* Starts the station interface and MQTT client and waits for an IP address.
 * The MQTT client is still started if association times out. Call
 * app_net_stop() after every attempt, including a failed start. */
esp_err_t app_net_start(void);

/* True once MQTT is connected. Publishing before that is not an error, it just
 * does nothing. */
bool app_net_is_connected(void);

/* Publishes the last known device status retained, including the Home
 * Assistant discovery entity. Waits for the broker's acknowledgement. */
esp_err_t app_net_publish_status(app_device_status_t status);

/* Reset the diagnostic publish counter when USB power is detected. */
void app_net_reset_wifi_sends(void);

/* Publishes one bundle: `samples` oldest first, `count` of them, the newest
 * becoming the entity state and the whole set riding along as a JSON attribute
 * (product design §6.2). `measurement_cycles` and `deep_sleep_wakes` are the
 * current diagnostic counters since USB was last detected; the latter includes
 * wakes without a measurement. Awake and deep-sleep times are
 * cumulative seconds. Also sends the Home Assistant discovery configuration
 * on the first successful connection after a cold boot.
 *
 * Waits for the broker to acknowledge the message before returning, and only
 * returns ESP_OK if it did. That is what makes it safe for the caller to clear
 * the buffer on success and keep it otherwise: QoS 1 only queues the publish,
 * and a device that sleeps immediately afterwards takes the message with it. */
esp_err_t app_net_publish(const app_sample_t *samples, size_t count, uint32_t measurement_cycles,
                          uint32_t deep_sleep_wakes, uint64_t awake_s, uint64_t deep_sleep_s);

/* Disconnects MQTT and stops the radio, including after a partial start.
 * The networking infrastructure is retained for the next publish cycle. */
esp_err_t app_net_stop(void);
