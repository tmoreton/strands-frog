#include "wifi_profiles.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "nvs.h"

static const char *NAMESPACE = "strands_demo";
static const char *PROFILES_KEY = "wifi_profiles";

typedef struct {
    char ssid[33];
    char password[65];
    char reserved[225];
} legacy_wifi_settings_t;

_Static_assert(sizeof(legacy_wifi_settings_t) == 323, "Preserve the legacy Wi-Fi blob format");
_Static_assert(sizeof(wifi_profiles_t) == 492, "Preserve the version-1 Wi-Fi profiles format");

static bool valid_ssid(const char *ssid)
{
    if (ssid == NULL) {
        return false;
    }
    size_t length = strnlen(ssid, sizeof(((wifi_profile_t *)0)->ssid));
    return length > 0 && length <= 32;
}

static bool valid_network(const char *ssid, const char *password)
{
    if (!valid_ssid(ssid) || password == NULL) {
        return false;
    }
    size_t length = strnlen(password, sizeof(((wifi_profile_t *)0)->password));
    return length == 0 || (length >= 8 && length < 64) ||
           (length == 64 && strspn(password, "0123456789abcdefABCDEF") == 64);
}

static bool valid_profiles(const wifi_profiles_t *profiles)
{
    if (profiles == NULL || profiles->version != WIFI_PROFILES_VERSION ||
        profiles->count > WIFI_PROFILES_MAX) {
        return false;
    }
    for (unsigned i = 0; i < profiles->count; ++i) {
        const wifi_profile_t *entry = &profiles->entries[i];
        if (!valid_network(entry->ssid, entry->password)) {
            return false;
        }
        for (unsigned previous = 0; previous < i; ++previous) {
            if (strcmp(entry->ssid, profiles->entries[previous].ssid) == 0) {
                return false;
            }
        }
    }
    const wifi_profile_t empty = {0};
    for (unsigned i = profiles->count; i < WIFI_PROFILES_MAX; ++i) {
        if (memcmp(&profiles->entries[i], &empty, sizeof(empty)) != 0) {
            return false;
        }
    }
    return true;
}

static esp_err_t read_blob(nvs_handle_t handle, const char *key, void *value, size_t expected)
{
    size_t length = expected;
    esp_err_t err = nvs_get_blob(handle, key, value, &length);
    if (err == ESP_ERR_NVS_INVALID_LENGTH || err == ESP_ERR_NVS_TYPE_MISMATCH ||
        (err == ESP_OK && length != expected)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

static esp_err_t persist_profiles(const wifi_profiles_t *profiles)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, PROFILES_KEY, profiles, sizeof(*profiles));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t wifi_profiles_load(wifi_profiles_t *profiles)
{
    if (profiles == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *profiles = (wifi_profiles_t){.version = WIFI_PROFILES_VERSION};
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    wifi_profiles_t loaded = {0};
    err = read_blob(handle, PROFILES_KEY, &loaded, sizeof(loaded));
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        if (err == ESP_OK && !valid_profiles(&loaded)) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
        if (err == ESP_OK) {
            *profiles = loaded;
        }
        return err;
    }

    legacy_wifi_settings_t legacy = {0};
    err = read_blob(handle, "settings", &legacy, sizeof(legacy));
    nvs_close(handle);
    if (err != ESP_OK) {
        return err;
    }
    if (!valid_network(legacy.ssid, legacy.password)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    loaded = (wifi_profiles_t){.version = WIFI_PROFILES_VERSION, .count = 1};
    memcpy(loaded.entries[0].ssid, legacy.ssid, strlen(legacy.ssid));
    memcpy(loaded.entries[0].password, legacy.password, strlen(legacy.password));
    err = persist_profiles(&loaded);
    if (err == ESP_OK) {
        *profiles = loaded;
    }
    return err;
}

static unsigned find_profile(const wifi_profiles_t *profiles, const char *ssid)
{
    for (unsigned i = 0; i < profiles->count; ++i) {
        if (strcmp(profiles->entries[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return profiles->count;
}

static esp_err_t commit_edit(wifi_profiles_t *profiles, const wifi_profiles_t *next)
{
    if (memcmp(profiles, next, sizeof(*profiles)) == 0) {
        return ESP_OK;
    }
    esp_err_t err = persist_profiles(next);
    if (err == ESP_OK) {
        *profiles = *next;
    }
    return err;
}

esp_err_t wifi_profiles_save_network(wifi_profiles_t *profiles, const char *ssid,
                                     const char *password)
{
    if (!valid_profiles(profiles) || !valid_network(ssid, password)) {
        return ESP_ERR_INVALID_ARG;
    }
    unsigned index = find_profile(profiles, ssid);
    if (index == WIFI_PROFILES_MAX) {
        return ESP_ERR_NO_MEM;
    }
    wifi_profiles_t next = *profiles;
    wifi_profile_t *entry = &next.entries[index];
    memset(entry, 0, sizeof(*entry));
    memcpy(entry->ssid, ssid, strlen(ssid));
    memcpy(entry->password, password, strlen(password));
    if (index == next.count) {
        ++next.count;
    }
    return commit_edit(profiles, &next);
}

esp_err_t wifi_profiles_forget(wifi_profiles_t *profiles, const char *ssid)
{
    if (!valid_profiles(profiles) || !valid_ssid(ssid)) {
        return ESP_ERR_INVALID_ARG;
    }
    unsigned index = find_profile(profiles, ssid);
    if (index == profiles->count) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    wifi_profiles_t next = *profiles;
    --next.count;
    memmove(&next.entries[index], &next.entries[index + 1],
            (next.count - index) * sizeof(next.entries[0]));
    memset(&next.entries[next.count], 0, sizeof(next.entries[0]));
    return commit_edit(profiles, &next);
}

esp_err_t wifi_profiles_prefer(wifi_profiles_t *profiles, const char *ssid)
{
    if (!valid_profiles(profiles) || !valid_ssid(ssid)) {
        return ESP_ERR_INVALID_ARG;
    }
    unsigned index = find_profile(profiles, ssid);
    if (index == profiles->count) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    wifi_profiles_t next = *profiles;
    wifi_profile_t preferred = next.entries[index];
    memmove(&next.entries[1], &next.entries[0], index * sizeof(next.entries[0]));
    next.entries[0] = preferred;
    return commit_edit(profiles, &next);
}
