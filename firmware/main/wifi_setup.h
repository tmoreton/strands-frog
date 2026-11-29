#pragma once

#include "esp_wifi.h"

// The starter owns one network in a separate NVS namespace from the full build.
esp_err_t wifi_setup_load(wifi_config_t *config);
esp_err_t wifi_setup_start(void);
// Call after releasing BOOT; persists setup mode until a network is saved, and restarts on success.
esp_err_t wifi_setup_request(void);
