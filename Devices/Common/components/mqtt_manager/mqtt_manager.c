#include "mqtt_manager.h"

#include <string.h>

#include "esp_log.h"
#include "mqtt_client.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "secrets.h"

static const char *TAG = "mqtt_manager";

static esp_mqtt_client_handle_t mqtt_client;
static EventGroupHandle_t mqtt_event_group;

#define MQTT_CONNECTED_BIT    BIT0
#define MQTT_MAX_SUBS         8
#define MQTT_SUB_TOPIC_MAX    128
#define MQTT_RX_BUF_SIZE      4096

typedef struct {
    char topic[MQTT_SUB_TOPIC_MAX];
    int qos;
    bool used;
} mqtt_sub_entry_t;

static mqtt_sub_entry_t s_subs[MQTT_MAX_SUBS];
static mqtt_message_cb_t s_msg_cb = NULL;

static char s_rx_topic[MQTT_SUB_TOPIC_MAX];
static char s_rx_buf[MQTT_RX_BUF_SIZE];
static bool s_rx_overflow = false;

static void resubscribe_all(void)
{
    if (mqtt_client == NULL) {
        return;
    }

    for (size_t i = 0; i < MQTT_MAX_SUBS; ++i) {
        if (s_subs[i].used) {
            int msg_id = esp_mqtt_client_subscribe(
                mqtt_client,
                s_subs[i].topic,
                s_subs[i].qos
            );
            ESP_LOGI(TAG, "Subscribed to '%s' (msg_id=%d)",
                     s_subs[i].topic, msg_id);
        }
    }
}

static void handle_mqtt_data(esp_mqtt_event_handle_t event)
{
    if (event->current_data_offset == 0) {
        size_t tlen = (size_t)event->topic_len;
        if (tlen >= sizeof(s_rx_topic)) {
            tlen = sizeof(s_rx_topic) - 1;
        }
        if (event->topic != NULL && tlen > 0) {
            memcpy(s_rx_topic, event->topic, tlen);
        }
        s_rx_topic[tlen] = '\0';
        s_rx_overflow = false;
    }

    int total = event->total_data_len;
    if (total <= 0) {
        total = event->data_len;
    }

    if ((size_t)total >= sizeof(s_rx_buf)) {
        s_rx_overflow = true;
    } else if (!s_rx_overflow && event->data != NULL && event->data_len > 0) {
        if ((size_t)(event->current_data_offset + event->data_len) < sizeof(s_rx_buf)) {
            memcpy(
                s_rx_buf + event->current_data_offset,
                event->data,
                (size_t)event->data_len
            );
        } else {
            s_rx_overflow = true;
        }
    }

    if (event->current_data_offset + event->data_len >= total) {
        if (s_rx_overflow) {
            ESP_LOGW(TAG, "RX payload too large (%d bytes) on '%s'",
                     total, s_rx_topic);
            return;
        }

        s_rx_buf[total] = '\0';

        if (s_msg_cb != NULL) {
            s_msg_cb(s_rx_topic, s_rx_buf, (size_t)total);
        }
    }
}

static void mqtt_event_handler(
    void *handler_args,
    esp_event_base_t base,
    int32_t event_id,
    void *event_data
)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (event_id) {

    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to MQTT broker");
        xEventGroupSetBits(mqtt_event_group, MQTT_CONNECTED_BIT);
        resubscribe_all();
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected from MQTT broker");
        xEventGroupClearBits(mqtt_event_group, MQTT_CONNECTED_BIT);
        break;

    case MQTT_EVENT_DATA:
        handle_mqtt_data(event);
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT connection error");
        break;

    default:
        break;
    }
}

esp_err_t mqtt_manager_init(void)
{
    mqtt_event_group = xEventGroupCreate();

    if (mqtt_event_group == NULL) {
        ESP_LOGE(TAG, "Failed to create event group");
        return ESP_ERR_NO_MEM;
    }

    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .buffer.size = MQTT_RX_BUF_SIZE,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);

    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Failed to create MQTT client");
        vEventGroupDelete(mqtt_event_group);
        mqtt_event_group = NULL;
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(
        mqtt_client,
        ESP_EVENT_ANY_ID,
        mqtt_event_handler,
        NULL
    );

    if (err != ESP_OK) {
        return err;
    }

    return esp_mqtt_client_start(mqtt_client);
}

void mqtt_manager_wait_connected(void)
{
    if (mqtt_event_group == NULL) {
        ESP_LOGE(TAG, "MQTT manager is not initialized");
        return;
    }

    xEventGroupWaitBits(
        mqtt_event_group,
        MQTT_CONNECTED_BIT,
        pdFALSE,
        pdTRUE,
        portMAX_DELAY
    );
}

bool mqtt_manager_is_connected(void)
{
    if (mqtt_event_group == NULL) {
        return false;
    }

    EventBits_t bits = xEventGroupGetBits(mqtt_event_group);
    return (bits & MQTT_CONNECTED_BIT) != 0;
}

void mqtt_manager_set_message_callback(mqtt_message_cb_t cb)
{
    s_msg_cb = cb;
}

int mqtt_manager_subscribe(const char *topic, int qos)
{
    if (topic == NULL || topic[0] == '\0') {
        return -1;
    }

    int free_idx = -1;
    for (int i = 0; i < MQTT_MAX_SUBS; ++i) {
        if (s_subs[i].used) {
            if (strcmp(s_subs[i].topic, topic) == 0) {
                s_subs[i].qos = qos;
                free_idx = i;
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    if (free_idx < 0) {
        ESP_LOGE(TAG, "Subscription table full");
        return -1;
    }

    snprintf(s_subs[free_idx].topic, sizeof(s_subs[free_idx].topic), "%s", topic);
    s_subs[free_idx].qos = qos;
    s_subs[free_idx].used = true;

    if (mqtt_client != NULL && mqtt_manager_is_connected()) {
        return esp_mqtt_client_subscribe(mqtt_client, topic, qos);
    }

    return 0;
}

int mqtt_manager_publish(
    const char *topic,
    const char *data,
    int qos,
    int retain
)
{
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "MQTT client is not initialized");
        return -1;
    }

    if (!mqtt_manager_is_connected()) {
        ESP_LOGW(TAG, "Cannot publish: MQTT is disconnected");
        return -1;
    }

    return esp_mqtt_client_publish(
        mqtt_client,
        topic,
        data,
        0,
        qos,
        retain
    );
}