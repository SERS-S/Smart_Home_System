#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t operation_id;
    bool supported;
} hab_voice_start_t;

// A recognizable operation ID is returned even if the audio format is rejected,
// so the sender receives completed:false instead of retrying an invalid command.
hab_voice_start_t hab_voice_parse_start(const char *data, size_t length);
