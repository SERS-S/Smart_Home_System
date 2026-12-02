#include "voice_protocol.h"

#include <math.h>
#include <string.h>
#include "cJSON.h"

static bool text_equals(cJSON *root, const char *key, const char *expected)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) && strcmp(item->valuestring, expected) == 0;
}

static bool number_equals(cJSON *root, const char *key, int expected)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) && item->valuedouble == expected;
}

hab_voice_start_t hab_voice_parse_start(const char *data, size_t length)
{
    hab_voice_start_t result = {0};
    cJSON *root = cJSON_ParseWithLength(data, length);
    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "operation_id");
    if (cJSON_IsObject(root) && cJSON_IsNumber(id) && isfinite(id->valuedouble) &&
        id->valuedouble >= 1 && id->valuedouble <= 9007199254740991.0 &&
        floor(id->valuedouble) == id->valuedouble) {
        result.operation_id = (uint64_t)id->valuedouble;
        result.supported = text_equals(root, "codec", "PCM") &&
            text_equals(root, "sample_format", "s16le") &&
            number_equals(root, "channels", 1) && number_equals(root, "sample_rate", 16000) &&
            number_equals(root, "fragment_duration", 100) && number_equals(root, "fragment_size", 3200);
    }
    cJSON_Delete(root);
    return result;
}
