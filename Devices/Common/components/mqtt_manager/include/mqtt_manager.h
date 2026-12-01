#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef void (*mqtt_message_cb_t)(
    const char *topic,
    const char *data,
    size_t data_len
);

esp_err_t mqtt_manager_init(void);
void mqtt_manager_wait_connected(void);

void mqtt_manager_set_message_callback(mqtt_message_cb_t cb);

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

#endif