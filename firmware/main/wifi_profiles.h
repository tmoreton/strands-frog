#pragma once

#include <stdint.h>

#include "esp_err.h"

#define WIFI_PROFILES_MAX 5
#define WIFI_PROFILES_VERSION 1

typedef struct {
    char ssid[33];
    char password[65];
} wifi_profile_t;

typedef struct {
    uint8_t version;
    uint8_t count;
    wifi_profile_t entries[WIFI_PROFILES_MAX];
} wifi_profiles_t;

// Entry zero is preferred. Callers must serialize operations on a list.
// Load initializes an empty version-1 list on failure. Missing both formats returns
// ESP_ERR_NVS_NOT_FOUND. Invalid stored data returns ESP_ERR_INVALID_RESPONSE.
// When the new key is absent, a valid legacy settings blob is migrated and retained.
esp_err_t wifi_profiles_load(wifi_profiles_t *profiles);

// Add at the end or update an existing SSID without changing its preference order.
// ESP_ERR_NO_MEM means the list is full. Invalid lists/credentials return
// ESP_ERR_INVALID_ARG. SSIDs contain 1-32 bytes. Passwords are empty, 8-63 bytes,
// or exactly 64 hexadecimal digits. Inputs are NUL-terminated C strings.
esp_err_t wifi_profiles_save_network(wifi_profiles_t *profiles, const char *ssid,
                                     const char *password);

// Forget compacts the list. Prefer moves the named entry to the front.
// An unknown SSID returns ESP_ERR_NVS_NOT_FOUND.
esp_err_t wifi_profiles_forget(wifi_profiles_t *profiles, const char *ssid);
esp_err_t wifi_profiles_prefer(wifi_profiles_t *profiles, const char *ssid);

// Mutations write one versioned NVS blob and commit before updating caller memory.
// On any error caller memory is unchanged. NVS may already have written the new
// blob before reporting a flash/commit error, so reload before retrying an edit.
