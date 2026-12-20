#include "app_net.h"

#include <inttypes.h>
#include <stdio.h>
#include <time.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "app_battery.h"
#include "app_buffer.h"
#include "app_settings.h"

static const char *TAG = "app_net";

/* Long enough for a DHCP lease on a busy network, short enough that a wrong
 * password does not stall the first measurement for a minute. */
#define WIFI_CONNECT_TIMEOUT_MS 15000

/* Limit association retries during each publish attempt. */
#define WIFI_CONNECT_ATTEMPTS 5

/* How long to wait for the broker to acknowledge the state publish. Generous:
 * the alternative to waiting is losing the sample in deep sleep, and a slow
 * broker is not a reason to throw a reading away. */
#define PUBLISH_ACK_TIMEOUT_MS 5000

/* How long to wait for the MQTT CONNECT to complete before giving up on this
 * cycle. The publisher waits because the connection continues in the background. */
#define MQTT_CONNECT_TIMEOUT_MS 10000

#define GOT_IP_BIT BIT0
#define CONNECTED_BIT BIT2
#define PUBLISH_ACK_QUEUE_LENGTH 32

/* Home Assistant's default discovery prefix. */
#define DISCOVERY_PREFIX "homeassistant"

/* Home Assistant marks an entity unavailable if no state arrives within this
 * many seconds. Three publish intervals: one missed cycle is normal enough (a
 * failed association, a broker restart) that it should not paint the device as
 * dead, three in a row is not.
 *
 * This replaces an availability topic with a last will: availability between
 * the intentionally disconnected publish cycles is based on the timeout. */
static uint32_t expire_after_s(void)
{
    return 3 * app_settings()->interval_s * app_settings()->publish_every;
}

/* An empty credential means "anonymous", which esp-mqtt expresses as NULL, not
 * as an empty string - handing it "" makes it send a zero-length username, and
 * a broker that allows anonymous access can still reject that. */
static const char *optional_credential(const char *s)
{
    return s[0] != '\0' ? s : NULL;
}

/* Topic and payload buffers. The state payload is seven fixed fields, the
 * discovery payloads are the longest thing here - one device block plus one
 * entity. Sized with headroom and every write is a bounded snprintf. */
#define TOPIC_LEN 128
#define DISCOVERY_PAYLOAD_LEN 768

/* The state payload carries the newest reading plus the whole buffered bundle.
 * Every write is a bounded snprintf and the bundle stops
 * early rather than overflowing.
 *
 * It lives in .bss, not on the stack, and that is not a style choice: with deep
 * sleep the whole sequence runs on the main task, and 3 kB of payload plus a
 * discovery frame on top overflowed its 4 kB stack on the first publish. The
 * stack protector caught it. A buffer this size belongs in static memory, where
 * its cost is visible in the link map instead of depending on which task
 * happens to call. Single-threaded by construction - one panel, one radio, one
 * sequence - so sharing one buffer is safe. */
#define STATE_PAYLOAD_LEN 7168

/* esp-mqtt's default outbox buffer is 1 kB, which a full bundle exceeds - and
 * the failure mode is a publish that silently never goes out. Sized from the
 * payload rather than guessed. */
#define MQTT_BUFFER_LEN (STATE_PAYLOAD_LEN + 512)

static EventGroupHandle_t s_events;
static QueueHandle_t s_publish_acks;
static esp_mqtt_client_handle_t s_mqtt;
static bool s_mqtt_connected;
/* Survives deep sleep: the discovery configuration is retained on the broker,
 * so re-sending it on every wake would be needless publishes a cycle.
 *
 * Cleared by every boot that is not a deep-sleep wake - the bootloader reloads
 * RTC data on any other reset, software restarts included. That covers both
 * cases that need a resend: a cold boot (Home Assistant may have restarted,
 * the payload may have changed) and the restart that ends setup mode (a new
 * name, a sensor switched off - product design §8.5). */
static RTC_DATA_ATTR bool s_discovery_sent;
static RTC_DATA_ATTR uint32_t s_wifi_sends;
static int s_wifi_attempts;
static bool s_netif_initialized;
static bool s_event_loop_created;
static bool s_sta_created;
static bool s_wifi_initialized;
static bool s_wifi_handler_registered;
static bool s_ip_handler_registered;
static bool s_wifi_started;
static bool s_mqtt_started;

/* Derived from the station MAC, so two boards on the same broker do not fight
 * over one set of entities. */
static char s_device_id[24];
static char s_topic_state[TOPIC_LEN];
static char s_topic_status[TOPIC_LEN];

/* See the note on STATE_PAYLOAD_LEN: these are static so they cannot overflow
 * the caller's stack. */
static char s_payload[STATE_PAYLOAD_LEN];
static char s_discovery_payload[DISCOVERY_PAYLOAD_LEN];
static char s_discovery_topic[TOPIC_LEN];

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_wifi_started) {
            esp_wifi_connect();
        }
        return;
    }

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_events, GOT_IP_BIT);
        if (!s_wifi_started) {
            return;
        }
        const wifi_event_sta_disconnected_t *event = data;
        s_wifi_attempts++;
        /* The reason code is the whole diagnosis here: 15 is a wrong password,
         * 201 is an SSID that was never seen - 2.4 GHz vs 5 GHz, usually. */
        ESP_LOGW(TAG, "disconnected, reason %d (attempt %d)", event->reason,
                 s_wifi_attempts);
        if (s_wifi_attempts < WIFI_CONNECT_ATTEMPTS) {
            esp_wifi_connect();
        } else {
            ESP_LOGE(TAG, "giving up on the association for this cycle");
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (!s_wifi_started) {
            return;
        }
        const ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "got " IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_attempts = 0;
        xEventGroupSetBits(s_events, GOT_IP_BIT);
    }
}

static void mqtt_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const esp_mqtt_event_handle_t event = data;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected to %s", app_settings()->mqtt_uri);
        s_mqtt_connected = true;
        xEventGroupSetBits(s_events, CONNECTED_BIT);
        break;
    case MQTT_EVENT_PUBLISHED:
        if (xQueueSend(s_publish_acks, &event->msg_id, 0) != pdTRUE) {
            ESP_LOGW(TAG, "publish acknowledgement queue is full");
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        s_mqtt_connected = false;
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        break;
    case MQTT_EVENT_ERROR:
        /* Without this the failure mode is a silent reconnect loop. */
        if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            /* The socket errno is a plain errno, not an esp_err_t - printing it
             * through esp_err_to_name() turns 0 into a cheerful "ESP_OK" next
             * to a failure. 113/118 is "no route": wrong broker address in
             * the settings, or no association yet. */
            ESP_LOGE(TAG, "MQTT transport error: socket errno %d, esp-tls %s "
                          "(stack 0x%x) - broker %s",
                     event->error_handle->esp_transport_sock_errno,
                     esp_err_to_name(event->error_handle->esp_tls_last_esp_err),
                     event->error_handle->esp_tls_stack_err, app_settings()->mqtt_uri);
        } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            ESP_LOGE(TAG, "broker refused the connection, code %d - usually "
                          "credentials or anonymous access being off",
                     event->error_handle->connect_return_code);
        }
        break;
    default:
        break;
    }
}

static void build_identity(void)
{
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(s_device_id, sizeof(s_device_id), "soilsensor_%02x%02x%02x", mac[3],
             mac[4], mac[5]);
    snprintf(s_topic_state, sizeof(s_topic_state), "soilsensor/%s/state", s_device_id);
    snprintf(s_topic_status, sizeof(s_topic_status), "soilsensor/%s/status", s_device_id);
    ESP_LOGI(TAG, "device id %s, state topic %s", s_device_id, s_topic_state);
}

static esp_err_t start_wifi(void)
{
    if (!s_netif_initialized) {
        ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init failed");
        s_netif_initialized = true;
    }
    if (!s_event_loop_created) {
        ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop failed");
        s_event_loop_created = true;
    }
    if (!s_sta_created) {
        ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_sta() != NULL, ESP_FAIL, TAG,
                            "could not create the STA netif");
        s_sta_created = true;
    }
    if (!s_wifi_initialized) {
        wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "wifi init failed");
        s_wifi_initialized = true;
    }
    if (!s_wifi_handler_registered) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                                wifi_event_handler, NULL, NULL),
                            TAG, "wifi handler failed");
        s_wifi_handler_registered = true;
    }
    if (!s_ip_handler_registered) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                                wifi_event_handler, NULL, NULL),
                            TAG, "ip handler failed");
        s_ip_handler_registered = true;
    }
    ESP_RETURN_ON_FALSE(!s_wifi_started, ESP_ERR_INVALID_STATE, TAG,
                        "wifi is still running");

    /* Copied in rather than initialised from literals: the credentials are
     * settings now, and wifi_config_t holds fixed arrays. An empty password
     * is an open network, which a WPA2 threshold would refuse to join. */
    const app_settings_t *settings = app_settings();
    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = settings->wifi_password[0] != '\0' ? WIFI_AUTH_WPA2_PSK
                                                                     : WIFI_AUTH_OPEN,
        },
    };
    strlcpy((char *)wifi_config.sta.ssid, settings->wifi_ssid, sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password, settings->wifi_password,
            sizeof(wifi_config.sta.password));
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG,
                        "set config failed");
    s_wifi_attempts = 0;
    xEventGroupClearBits(s_events, GOT_IP_BIT | CONNECTED_BIT);
    s_wifi_started = true;
    const esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        s_wifi_started = false;
        ESP_LOGE(TAG, "wifi start failed: %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static esp_err_t start_mqtt(void)
{
    const esp_mqtt_client_config_t config = {
        .broker.address.uri = app_settings()->mqtt_uri,
        .credentials.username = optional_credential(app_settings()->mqtt_username),
        .credentials.authentication.password =
            optional_credential(app_settings()->mqtt_password),
        /* No last will: availability is based on the discovery timeout. */
        .buffer.size = MQTT_BUFFER_LEN,
        .buffer.out_size = MQTT_BUFFER_LEN,
    };

    s_mqtt = esp_mqtt_client_init(&config);
    ESP_RETURN_ON_FALSE(s_mqtt != NULL, ESP_FAIL, TAG, "mqtt client init failed");
    ESP_RETURN_ON_ERROR(esp_mqtt_client_register_event(s_mqtt, MQTT_EVENT_ANY,
                                                       mqtt_event_handler, NULL),
                        TAG, "mqtt handler failed");
    const esp_err_t err = esp_mqtt_client_start(s_mqtt);
    if (err == ESP_OK) {
        s_mqtt_started = true;
    }
    return err;
}

/* One discovery message per entity. They all share the same state topic and
 * pick their value out of the JSON, which is why a single publish per cycle can
 * feed the whole device.
 *
 * `unique_id` is what lets Home Assistant remember the entity across reboots,
 * and the identical `device.identifiers` is what groups them into one device
 * rather than a handful of loose sensors. */
static esp_err_t publish_discovery_entity(const char *object_id, const char *component,
                                          const char *name, const char *extra)
{
    char *const topic = s_discovery_topic;
    char *const payload = s_discovery_payload;

    snprintf(topic, TOPIC_LEN, "%s/%s/%s/%s/config", DISCOVERY_PREFIX, component,
             s_device_id, object_id);

    const int written = snprintf(payload, DISCOVERY_PAYLOAD_LEN,
        "{"
        "\"name\":\"%s\","
        "\"unique_id\":\"%s_%s\","
        "\"state_topic\":\"%s\","
        "\"json_attributes_topic\":\"%s\","
        "\"expire_after\":%" PRIu32 ","
        "%s"
        "\"device\":{"
        "\"identifiers\":[\"%s\"],"
        "\"name\":\"%s\","
        "\"model\":\"SoilSensor rev0.1.0\","
        "\"manufacturer\":\"Ryafar & Michael\""
        "}"
        "}",
        name, s_device_id, object_id, s_topic_state, s_topic_state, expire_after_s(),
        extra, s_device_id, app_settings()->device_name);
    ESP_RETURN_ON_FALSE(written > 0 && written < DISCOVERY_PAYLOAD_LEN, ESP_ERR_NO_MEM, TAG,
                        "discovery payload for %s does not fit", object_id);

    /* Retained: Home Assistant has to find the configuration whenever it
     * restarts, not only while the device happens to be publishing. */
    const int id = esp_mqtt_client_publish(s_mqtt, topic, payload, written, 1, 1);
    ESP_RETURN_ON_FALSE(id >= 0, ESP_FAIL, TAG, "discovery publish for %s failed",
                        object_id);
    return ESP_OK;
}

static esp_err_t publish_status_discovery(void)
{
    snprintf(s_discovery_topic, TOPIC_LEN, "%s/sensor/%s/device_status/config",
             DISCOVERY_PREFIX, s_device_id);
    const int written = snprintf(s_discovery_payload, DISCOVERY_PAYLOAD_LEN,
        "{"
        "\"name\":\"Device status\","
        "\"unique_id\":\"%s_device_status\","
        "\"state_topic\":\"%s\","
        "\"device_class\":\"enum\","
        "\"options\":[\"ok\",\"charging\",\"battery_low\",\"battery_empty\","
                    "\"battery_unknown\"],"
        "\"entity_category\":\"diagnostic\","
        "\"device\":{"
        "\"identifiers\":[\"%s\"],"
        "\"name\":\"%s\","
        "\"model\":\"SoilSensor rev0.1.0\","
        "\"manufacturer\":\"Ryafar & Michael\""
        "}"
        "}",
        s_device_id, s_topic_status, s_device_id, app_settings()->device_name);
    ESP_RETURN_ON_FALSE(written > 0 && written < DISCOVERY_PAYLOAD_LEN, ESP_ERR_NO_MEM, TAG,
                        "device status discovery payload does not fit");
    const int id = esp_mqtt_client_publish(s_mqtt, s_discovery_topic, s_discovery_payload,
                                           written, 1, 1);
    ESP_RETURN_ON_FALSE(id >= 0, ESP_FAIL, TAG, "device status discovery publish failed");
    return ESP_OK;
}

/* A switched-off sensor's entity is deleted, not left behind: an empty
 * retained message on its config topic is how Home Assistant is told to
 * remove it. Sent on every cold boot like the rest of discovery, so switching
 * a sensor off in setup (which reboots) takes the entity away. */
static esp_err_t remove_discovery_entity(const char *object_id, const char *component)
{
    snprintf(s_discovery_topic, TOPIC_LEN, "%s/%s/%s/%s/config", DISCOVERY_PREFIX,
             component, s_device_id, object_id);
    const int id = esp_mqtt_client_publish(s_mqtt, s_discovery_topic, "", 0, 1, 1);
    ESP_RETURN_ON_FALSE(id >= 0, ESP_FAIL, TAG, "discovery removal for %s failed",
                        object_id);
    return ESP_OK;
}

/* The optional sensors. A null value (sensor on, reading failed) renders as
 * None, which Home Assistant shows as "unknown" rather than as a number. */
static esp_err_t publish_optional_discovery(void)
{
    const app_settings_t *settings = app_settings();

    if (settings->soil_temperature) {
        ESP_RETURN_ON_ERROR(publish_discovery_entity(
            "soil_temperature", "sensor", "Soil temperature",
            "\"device_class\":\"temperature\","
            "\"unit_of_measurement\":\"°C\","
            "\"state_class\":\"measurement\","
            "\"suggested_display_precision\":1,"
            "\"value_template\":\"{{ value_json.soil_temp_c }}\","),
            TAG, "soil temperature discovery");
    } else {
        ESP_RETURN_ON_ERROR(remove_discovery_entity("soil_temperature", "sensor"), TAG,
                            "soil temperature removal");
    }

    if (settings->air) {
        ESP_RETURN_ON_ERROR(publish_discovery_entity(
            "air_temperature", "sensor", "Air temperature",
            "\"device_class\":\"temperature\","
            "\"unit_of_measurement\":\"°C\","
            "\"state_class\":\"measurement\","
            "\"suggested_display_precision\":1,"
            "\"value_template\":\"{{ value_json.air_temp_c }}\","),
            TAG, "air temperature discovery");
        ESP_RETURN_ON_ERROR(publish_discovery_entity(
            "air_humidity", "sensor", "Air humidity",
            "\"device_class\":\"humidity\","
            "\"unit_of_measurement\":\"%\","
            "\"state_class\":\"measurement\","
            "\"suggested_display_precision\":0,"
            "\"value_template\":\"{{ value_json.air_rh }}\","),
            TAG, "air humidity discovery");
    } else {
        ESP_RETURN_ON_ERROR(remove_discovery_entity("air_temperature", "sensor"), TAG,
                            "air temperature removal");
        ESP_RETURN_ON_ERROR(remove_discovery_entity("air_humidity", "sensor"), TAG,
                            "air humidity removal");
    }
    return ESP_OK;
}

static esp_err_t publish_discovery(void)
{
    ESP_RETURN_ON_ERROR(publish_status_discovery(), TAG, "device status discovery");
    ESP_RETURN_ON_ERROR(publish_optional_discovery(), TAG, "optional sensors");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "soil", "sensor", "Soil moisture",
        "\"unit_of_measurement\":\"%\","
        "\"state_class\":\"measurement\","
        "\"suggested_display_precision\":0,"
        "\"icon\":\"mdi:water-percent\","
        "\"value_template\":\"{{ value_json.soil_pct }}\","), TAG, "soil discovery");

    /* The probe's own output, next to the percentage that is derived from it.
     * Worth its own entity as long as the wet calibration point is a
     * placeholder: this is the number that stays true when the mapping changes,
     * and graphing it is how the real wet point gets found. */
    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "soil_voltage", "sensor", "Soil voltage",
        "\"device_class\":\"voltage\","
        "\"unit_of_measurement\":\"V\","
        "\"state_class\":\"measurement\","
        "\"suggested_display_precision\":3,"
        "\"value_template\":\"{{ value_json.soil_mv / 1000 }}\","),
        TAG, "soil voltage discovery");

    /* Three decimals, not two: the ADC resolves single millivolts, and the
     * whole point of this entity is watching a cell drift by a few mV over
     * hours. Rounding in the template would throw that away before Home
     * Assistant ever sees it - the state carries full resolution and
     * suggested_display_precision decides what the dashboard shows, which is a
     * display setting the user can still change per entity. */
    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "battery", "sensor", "Battery voltage",
        "\"device_class\":\"voltage\","
        "\"unit_of_measurement\":\"V\","
        "\"state_class\":\"measurement\","
        "\"suggested_display_precision\":3,"
        "\"value_template\":\"{{ value_json.vbat_mv / 1000 }}\","),
        TAG, "battery discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "battery_level", "sensor", "Battery level",
        "\"device_class\":\"battery\","
        "\"unit_of_measurement\":\"%\","
        "\"state_class\":\"measurement\","
        "\"suggested_display_precision\":0,"
        "\"value_template\":\"{{ value_json.battery_pct }}\","),
        TAG, "battery level discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "charging", "binary_sensor", "Charging",
        "\"device_class\":\"battery_charging\","
        "\"payload_on\":\"true\","
        "\"payload_off\":\"false\","
        "\"value_template\":\"{{ value_json.charging | lower }}\","),
        TAG, "charging discovery");

    /* Diagnostic: it says whether a missing publish was the radio or the
     * broker, which is the question that comes up first. */
    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "rssi", "sensor", "WiFi signal",
        "\"device_class\":\"signal_strength\","
        "\"unit_of_measurement\":\"dBm\","
        "\"state_class\":\"measurement\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.rssi }}\","), TAG, "rssi discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "measurement_cycles", "sensor", "Measurement cycles",
        "\"state_class\":\"total_increasing\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.measurement_cycles }}\","), TAG,
        "measurement cycles discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "wifi_sends", "sensor", "WiFi sends",
        "\"state_class\":\"total_increasing\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.wifi_sends }}\","), TAG,
        "WiFi sends discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "deep_sleep_wakes", "sensor", "Deep sleep wake-ups",
        "\"state_class\":\"total_increasing\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.deep_sleep_wakes }}\","), TAG,
        "deep sleep wake-ups discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "awake_time", "sensor", "Awake time",
        "\"device_class\":\"duration\","
        "\"unit_of_measurement\":\"s\","
        "\"state_class\":\"total_increasing\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.awake_s }}\","), TAG,
        "awake time discovery");

    ESP_RETURN_ON_ERROR(publish_discovery_entity(
        "deep_sleep_time", "sensor", "Deep sleep time",
        "\"device_class\":\"duration\","
        "\"unit_of_measurement\":\"s\","
        "\"state_class\":\"total_increasing\","
        "\"entity_category\":\"diagnostic\","
        "\"value_template\":\"{{ value_json.deep_sleep_s }}\","), TAG,
        "deep sleep time discovery");

    ESP_LOGI(TAG, "published Home Assistant discovery for %s", s_device_id);
    return ESP_OK;
}

esp_err_t app_net_start(void)
{
    ESP_RETURN_ON_FALSE(s_mqtt == NULL, ESP_ERR_INVALID_STATE, TAG,
                        "previous MQTT client was not stopped");
    if (s_events == NULL) {
        s_events = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_events != NULL, ESP_ERR_NO_MEM, TAG, "event group failed");
    }
    if (s_publish_acks == NULL) {
        s_publish_acks = xQueueCreate(PUBLISH_ACK_QUEUE_LENGTH, sizeof(int));
        ESP_RETURN_ON_FALSE(s_publish_acks != NULL, ESP_ERR_NO_MEM, TAG,
                            "publish acknowledgement queue failed");
    }

    ESP_RETURN_ON_ERROR(start_wifi(), TAG, "wifi startup failed");
    build_identity(); // needs the MAC, which needs the driver started

    const EventBits_t bits = xEventGroupWaitBits(s_events, GOT_IP_BIT, pdFALSE, pdTRUE,
                                                 pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
    if ((bits & GOT_IP_BIT) == 0) {
        ESP_LOGW(TAG, "no IP after %d ms - starting MQTT anyway, it connects when "
                      "the association comes up", WIFI_CONNECT_TIMEOUT_MS);
    }

    ESP_RETURN_ON_ERROR(start_mqtt(), TAG, "mqtt startup failed");
    return ESP_OK;
}

bool app_net_is_connected(void)
{
    return s_mqtt_connected;
}

/* One bundle entry. `age_s` rather than a timestamp: there is no SNTP yet, so
 * an absolute time would be seconds since this board last cold-booted, which no
 * consumer can interpret. An age can be subtracted from the time of receipt and
 * is correct whether or not a clock was ever synchronised (product design §5).
 *
 * Returns the number of characters written, or a negative value if it did not
 * fit - the caller stops the bundle there rather than truncating JSON. */
/* `,"name":12.34` or `,"name":null`. */
static int append_centi(char *out, size_t room, const char *name, bool valid, int32_t centi)
{
    if (!valid) {
        return snprintf(out, room, ",\"%s\":null", name);
    }
    char value[16];
    app_format_centi(value, sizeof(value), centi);
    return snprintf(out, room, ",\"%s\":%s", name, value);
}

/* The optional sensors' fields, each preceded by a comma. A switched-off
 * sensor is left out entirely - its entity no longer exists, so there is
 * nothing to feed - while one that is on but failed says null, which is the
 * honest answer to "what is the soil temperature" when the part did not
 * reply. Returns the characters written, or -1 if they did not fit. */
static int append_optional(char *out, size_t room, const app_sample_t *sample)
{
    const app_settings_t *settings = app_settings();
    size_t at = 0;
    int n = 0;

    if (settings->soil_temperature) {
        n = append_centi(out + at, room - at, "soil_temp_c", sample->has_soil_temp,
                         sample->soil_temp_centi_c);
        if (n < 0 || (size_t)n >= room - at) {
            return -1;
        }
        at += n;
    }
    if (settings->air) {
        n = append_centi(out + at, room - at, "air_temp_c", sample->has_air,
                         sample->air_temp_centi_c);
        if (n < 0 || (size_t)n >= room - at) {
            return -1;
        }
        at += n;
        n = append_centi(out + at, room - at, "air_rh", sample->has_air,
                         sample->air_rh_centi_pct);
        if (n < 0 || (size_t)n >= room - at) {
            return -1;
        }
        at += n;
    }
    return (int)at;
}

/* Keep RTC samples in millivolts; all reported percentages use the current
 * setup endpoints, including samples buffered before a settings change. */
static void format_battery_percent(char out[12], int millivolts)
{
    const app_settings_t *settings = app_settings();
    const int pct = app_battery_percent(millivolts, settings->battery_empty_mv,
                                        settings->battery_full_mv);
    if (pct < 0) {
        memcpy(out, "null", 5);
    } else {
        snprintf(out, 12, "%d", pct);
    }
}

static int append_sample(char *out, size_t room, const app_sample_t *sample, uint32_t now_s)
{
    const uint32_t age_s = now_s >= sample->taken_at_s ? now_s - sample->taken_at_s : 0;
    char battery_pct[12];
    format_battery_percent(battery_pct, sample->battery_mv);

    int at = snprintf(out, room,
        "{\"seq\":%" PRIu32 ",\"age_s\":%" PRIu32 ",\"soil_mv\":%d,"
        "\"soil_pct\":%d,\"vbat_mv\":%d,\"battery_pct\":%s,\"charging\":%s,\"usb\":%s",
        sample->sequence, age_s, sample->soil_mv, sample->soil_percent,
        sample->battery_mv, battery_pct, sample->charging ? "true" : "false",
        sample->usb_present ? "true" : "false");
    if (at <= 0 || (size_t)at >= room) {
        return -1;
    }

    const int optional = append_optional(out + at, room - at, sample);
    if (optional < 0) {
        return -1;
    }
    at += optional;

    if ((size_t)at + 1 >= room) {
        return -1;
    }
    out[at++] = '}';
    out[at] = '\0';
    return at;
}

static esp_err_t wait_for_broker(void)
{
    ESP_RETURN_ON_FALSE(s_mqtt != NULL && s_events != NULL && s_publish_acks != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "MQTT client is not started");
    if (!s_mqtt_connected) {
        ESP_LOGI(TAG, "waiting up to %d ms for the broker", MQTT_CONNECT_TIMEOUT_MS);
        const EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE,
                                                     pdTRUE,
                                                     pdMS_TO_TICKS(MQTT_CONNECT_TIMEOUT_MS));
        if ((bits & CONNECTED_BIT) == 0) {
            ESP_LOGW(TAG, "no broker connection");
            return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

static esp_err_t publish_confirmed(const char *topic, const char *payload, int length,
                                   bool retain)
{
    int acknowledged_id;
    while (xQueueReceive(s_publish_acks, &acknowledged_id, 0) == pdTRUE) {
    }

    const int id = esp_mqtt_client_publish(s_mqtt, topic, payload, length, 1, retain);
    ESP_RETURN_ON_FALSE(id >= 0, ESP_FAIL, TAG, "publish to %s failed", topic);

    const TickType_t started = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(PUBLISH_ACK_TIMEOUT_MS);
    for (;;) {
        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= timeout ||
            xQueueReceive(s_publish_acks, &acknowledged_id, timeout - elapsed) != pdTRUE) {
            ESP_LOGW(TAG, "no PUBACK for %s within %d ms", topic, PUBLISH_ACK_TIMEOUT_MS);
            return ESP_ERR_TIMEOUT;
        }
        if (acknowledged_id == id) {
            return ESP_OK;
        }
    }
}

esp_err_t app_net_publish_status(app_device_status_t status)
{
    const char *value;
    switch (status) {
    case APP_DEVICE_STATUS_OK:
        value = "ok";
        break;
    case APP_DEVICE_STATUS_CHARGING:
        value = "charging";
        break;
    case APP_DEVICE_STATUS_BATTERY_LOW:
        value = "battery_low";
        break;
    case APP_DEVICE_STATUS_BATTERY_EMPTY:
        value = "battery_empty";
        break;
    case APP_DEVICE_STATUS_BATTERY_UNKNOWN:
        value = "battery_unknown";
        break;
    default:
        ESP_LOGE(TAG, "invalid device status %d", (int)status);
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(wait_for_broker(), TAG, "device status not published");
    /* Publish the status first, even if discovery cannot be completed. */
    ESP_RETURN_ON_ERROR(publish_confirmed(s_topic_status, value, 0, true), TAG,
                        "device status publish failed");
    if (!s_discovery_sent) {
        ESP_RETURN_ON_ERROR(publish_discovery(), TAG, "discovery failed");
        /* A second acknowledgement confirms the preceding discovery messages. */
        ESP_RETURN_ON_ERROR(publish_confirmed(s_topic_status, value, 0, true), TAG,
                            "device status confirmation failed");
        s_discovery_sent = true;
    }
    ESP_LOGI(TAG, "published device status: %s", value);
    return ESP_OK;
}

void app_net_reset_wifi_sends(void)
{
    s_wifi_sends = 0;
}

esp_err_t app_net_publish(const app_sample_t *samples, size_t count, uint32_t measurement_cycles,
                          uint32_t deep_sleep_wakes, uint64_t awake_s, uint64_t deep_sleep_s)
{
    ESP_RETURN_ON_FALSE(samples != NULL && count > 0, ESP_ERR_INVALID_ARG, TAG,
                        "nothing to publish");

    ESP_RETURN_ON_ERROR(wait_for_broker(), TAG, "samples stay buffered");

    if (!s_discovery_sent) {
        /* Once per boot that was not a deep-sleep wake, and before the first
         * state message, so Home Assistant has somewhere to put the value it
         * is about to receive. */
        ESP_RETURN_ON_ERROR(publish_discovery(), TAG, "discovery failed");
    }

    wifi_ap_record_t ap = {0};
    const int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    const uint32_t now_s = (uint32_t)time(NULL);

    /* The newest sample is the entity state - that is what Home Assistant
     * graphs, and it is the only part of this payload with a value_template
     * pointing at it. The bundle is an attribute. */
    const app_sample_t *newest = &samples[count - 1];
    const uint32_t wifi_sends = s_wifi_sends + 1U;

    char *const payload = s_payload;
    char battery_pct[12];
    format_battery_percent(battery_pct, newest->battery_mv);
    int at = snprintf(payload, STATE_PAYLOAD_LEN,
        "{\"seq\":%" PRIu32 ",\"measurement_cycles\":%" PRIu32
        ",\"wifi_sends\":%" PRIu32 ",\"deep_sleep_wakes\":%" PRIu32
        ",\"awake_s\":%" PRIu64 ",\"deep_sleep_s\":%" PRIu64
        ",\"soil_mv\":%d,\"soil_pct\":%d,\"vbat_mv\":%d,"
        "\"battery_pct\":%s,\"charging\":%s,\"usb\":%s",
        newest->sequence, measurement_cycles, wifi_sends, deep_sleep_wakes, awake_s, deep_sleep_s,
        newest->soil_mv, newest->soil_percent, newest->battery_mv, battery_pct,
        newest->charging ? "true" : "false",
        newest->usb_present ? "true" : "false");
    ESP_RETURN_ON_FALSE(at > 0 && at < STATE_PAYLOAD_LEN, ESP_ERR_NO_MEM, TAG,
                        "state payload does not fit");

    const int optional = append_optional(payload + at, STATE_PAYLOAD_LEN - at, newest);
    ESP_RETURN_ON_FALSE(optional >= 0, ESP_ERR_NO_MEM, TAG, "state payload does not fit");
    at += optional;

    const int tail = snprintf(payload + at, STATE_PAYLOAD_LEN - at,
        ",\"rssi\":%d,\"buffered\":%u,\"dropped\":%" PRIu32 ",\"samples\":[",
        rssi, (unsigned)count, app_buffer_dropped());
    ESP_RETURN_ON_FALSE(tail > 0 && at + tail < STATE_PAYLOAD_LEN, ESP_ERR_NO_MEM, TAG,
                        "state payload does not fit");
    at += tail;

    size_t included = 0;
    for (size_t i = 0; i < count; i++) {
        const size_t room = STATE_PAYLOAD_LEN - at - 2; // ']' and '}' still to come
        char *cursor = payload + at;

        int step = 0;
        if (included > 0) {
            if (room < 1) {
                break;
            }
            *cursor++ = ',';
            step = 1;
        }

        const int written = append_sample(cursor, room - step, &samples[i], now_s);
        if (written < 0) {
            /* Out of room. Stopping here loses the oldest samples from this
             * payload but keeps the JSON valid and the newest readings in it,
             * which is the right way round. They stay in the buffer. */
            ESP_LOGW(TAG, "bundle truncated at %u of %u samples", (unsigned)included,
                     (unsigned)count);
            break;
        }
        at += step + written;
        included++;
    }

    at += snprintf(payload + at, STATE_PAYLOAD_LEN - at, "]}");
    ESP_RETURN_ON_FALSE(at < STATE_PAYLOAD_LEN, ESP_ERR_NO_MEM, TAG, "payload overflow");

    /* Samples are not retained, unlike the last known device status. */
    ESP_RETURN_ON_ERROR(publish_confirmed(s_topic_state, payload, at, false), TAG,
                        "state publish failed; %u samples stay buffered", (unsigned)count);

    /* The state PUBACK follows the queued discovery publishes on the connection. */
    s_discovery_sent = true;
    s_wifi_sends = wifi_sends;
    ESP_LOGI(TAG, "published %u samples (%d bytes), WiFi send #%" PRIu32,
             (unsigned)included, at, s_wifi_sends);
    return ESP_OK;
}

esp_err_t app_net_stop(void)
{
    esp_err_t result = ESP_OK;
    if (s_mqtt != NULL) {
        if (s_mqtt_started) {
            /* stop sends MQTT DISCONNECT itself when connected. */
            const esp_err_t err = esp_mqtt_client_stop(s_mqtt);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "MQTT stop failed: %s", esp_err_to_name(err));
                result = err;
            }
            s_mqtt_started = false;
        }
        const esp_err_t err = esp_mqtt_client_destroy(s_mqtt);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "MQTT destroy failed: %s", esp_err_to_name(err));
            result = err;
        } else {
            s_mqtt = NULL;
            s_mqtt_connected = false;
        }
    }

    if (s_wifi_started) {
        s_wifi_started = false;
        const esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK) {
            s_wifi_started = true;
            ESP_LOGW(TAG, "wifi stop failed: %s", esp_err_to_name(err));
            result = err;
        } else {
            ESP_LOGI(TAG, "wifi stopped after publish attempt");
        }
    }
    return result;
}
