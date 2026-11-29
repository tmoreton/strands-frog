#include "pet_memory.h"

#include <stdint.h>
#include <string.h>

#include "nvs.h"

static const char *NAMESPACE = "strands_pet";
static const char *MEMORY_KEY = "memory";
static char memory[PET_MEMORY_MAX_BYTES + 1];
static bool dirty;

bool pet_memory_is_valid(const char *summary)
{
    if (summary == NULL) {
        return false;
    }
    size_t length = strnlen(summary, PET_MEMORY_MAX_BYTES + 1);
    if (length > PET_MEMORY_MAX_BYTES) {
        return false;
    }
    for (size_t i = 0; i < length;) {
        unsigned char first = (unsigned char)summary[i++];
        if (first < 0x80) {
            if ((first < 0x20 && first != '\n') || first == 0x7f) {
                return false;
            }
            continue;
        }
        unsigned continuation;
        uint32_t codepoint;
        uint32_t minimum;
        if (first >= 0xc2 && first <= 0xdf) {
            continuation = 1;
            codepoint = first & 0x1f;
            minimum = 0x80;
        } else if (first >= 0xe0 && first <= 0xef) {
            continuation = 2;
            codepoint = first & 0x0f;
            minimum = 0x800;
        } else if (first >= 0xf0 && first <= 0xf4) {
            continuation = 3;
            codepoint = first & 0x07;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (continuation > length - i) {
            return false;
        }
        for (unsigned n = 0; n < continuation; ++n) {
            unsigned char next = (unsigned char)summary[i++];
            if ((next & 0xc0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if (codepoint < minimum || codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
            return false;
        }
    }
    return true;
}

esp_err_t pet_memory_load(void)
{
    memset(memory, 0, sizeof(memory));
    dirty = false;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        dirty = err != ESP_ERR_NVS_NOT_FOUND;
        return err;
    }
    char loaded[sizeof(memory)] = {0};
    size_t length = sizeof(loaded);
    err = nvs_get_str(handle, MEMORY_KEY, loaded, &length);
    nvs_close(handle);
    if (err == ESP_OK && (length == 0 || length > sizeof(loaded) ||
        loaded[length - 1] != '\0' || strnlen(loaded, length) + 1 != length ||
        !pet_memory_is_valid(loaded))) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK) {
        memcpy(memory, loaded, length);
    } else {
        dirty = err != ESP_ERR_NVS_NOT_FOUND;
    }
    return err;
}

const char *pet_memory_get(void)
{
    return memory;
}

esp_err_t pet_memory_save(const char *summary)
{
    if (!pet_memory_is_valid(summary)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!dirty && strcmp(memory, summary) == 0) {
        return ESP_OK;
    }
    size_t length = strlen(summary);
    memmove(memory, summary, length + 1);
    memset(memory + length + 1, 0, sizeof(memory) - length - 1);
    dirty = true;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    if (memory[0] == '\0') {
        err = nvs_erase_key(handle, MEMORY_KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            nvs_close(handle);
            dirty = false;
            return ESP_OK;
        }
    } else {
        err = nvs_set_str(handle, MEMORY_KEY, memory);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    dirty = err != ESP_OK;
    return err;
}
