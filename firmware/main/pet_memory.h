#pragma once

#include <stdbool.h>

#include "esp_err.h"

#define PET_MEMORY_MAX_BYTES 320

// Use from boot and the single voice worker. Strings are bounded UTF-8, with LF
// allowed and ASCII control characters excluded. No truncation is performed.
bool pet_memory_is_valid(const char *summary);
esp_err_t pet_memory_load(void);
const char *pet_memory_get(void);

// Empty clears the saved summary. Unchanged values skip NVS writes unless a prior
// write failed. Valid updates take effect in RAM even if persistence fails.
esp_err_t pet_memory_save(const char *summary);
