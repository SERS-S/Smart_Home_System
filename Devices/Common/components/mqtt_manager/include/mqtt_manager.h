#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef void (*mqtt_message_cb_t)(
    const char *topic,
    const char *data,
    size_t data_len,
    bool retained
);

#define MQTT_TOPIC_INFO_BROADCAST "devces/home/broadcast/info"
void mqtt_manager_set_info_request_callback(void (*callback)(void));

esp_err_t mqtt_manager_init(void);
void mqtt_manager_wait_connected(void);

void mqtt_manager_set_message_callback(mqtt_message_cb_t cb);
void mqtt_manager_set_connection_callback(void (*cb)(bool connected));
// Set before init; the strings must remain valid for the client's lifetime.
void mqtt_manager_set_last_will(const char *topic, const char *payload);
// Called from application tasks, never from an MQTT event callback.
esp_err_t mqtt_manager_publish_confirmed(const char *topic, const char *payload,
                                         uint32_t timeout_ms);

int mqtt_manager_subscribe(
    const char *topic,
    int qos
);

int mqtt_manager_publish(
    const char *topic,
    const char *data,
    int qos,
    int retain
);

bool mqtt_manager_is_connected(void);

// Queue a QoS 1 message for delivery, including during a broker outage.
int mqtt_manager_enqueue(const char *topic, const char *data);

#endif
