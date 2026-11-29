#pragma once

#include "esp_err.h"

#define CONVERSATION_MAX_PAIRS 3
#define CONVERSATION_USER_BYTES 200
#define CONVERSATION_ASSISTANT_BYTES 300
#define CONVERSATION_WIRE_BYTES 2048
#define CONVERSATION_IDLE_US (5 * 60 * 1000000LL)

// Boot RAM only. The voice worker serializes normal access. An idle sleep owner
// may reset after excluding new turns. Reset releases cached pairs.
void conversation_reset(void);

// Keep UTF-8-safe prefixes of the returned transcript and reply. Invalid or blank
// prefixes return ESP_ERR_INVALID_ARG. Allocation failure preserves prior pairs.
esp_err_t conversation_append(const char *user, const char *assistant);

// Expire after five idle minutes and fit whole recent pairs into the wire bound.
// The caller releases the JSON with cJSON_free(). NULL means allocation failed.
char *conversation_prepare(void);
