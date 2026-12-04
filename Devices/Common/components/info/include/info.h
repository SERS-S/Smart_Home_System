#ifndef INFO_H
#define INFO_H

#define INFO_PERIOD_MS 60000

void voltage_init(void);
void publish_info(
    char *device_id,
    char *version,
    char *topic
);

#endif