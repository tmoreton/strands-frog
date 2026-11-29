#include "wifi_setup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_ui.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi_default.h"
#include "nvs.h"

#define SETUP_HOST "192.168.4.1"
#define SETUP_PASSWORD "frogpond"
#define FORM_CAPACITY 640

static const char *TAG = "wifi_setup";
static const char *NAMESPACE = "frog_starter";
extern const char setup_html[] asm("_binary_wifi_setup_html_start");
static char nonce[25];
static esp_timer_handle_t reboot_timer;

typedef struct {
    char ssid[33];
    char password[65];
} saved_network_t;

static bool valid_network(const saved_network_t *network)
{
    size_t ssid = strnlen(network->ssid, sizeof(network->ssid));
    size_t password = strnlen(network->password, sizeof(network->password));
    if (ssid == 0 || ssid > 32 || password > 64) { return false; }
    if (password == 64) {
        return strspn(network->password, "0123456789abcdefABCDEF") == 64;
    }
    return password == 0 || password >= 8;
}

esp_err_t wifi_setup_load(wifi_config_t *config)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) { return err; }
    uint8_t requested = 0;
    nvs_get_u8(handle, "setup_once", &requested);
    if (requested) {
        nvs_close(handle);
        return ESP_ERR_NVS_NOT_FOUND;
    }
    saved_network_t saved = {0};
    size_t length = sizeof(saved);
    err = nvs_get_blob(handle, "wifi", &saved, &length);
    nvs_close(handle);
    if (err != ESP_OK) { return err; }
    if (length != sizeof(saved) || !valid_network(&saved)) { return ESP_ERR_INVALID_RESPONSE; }
    *config = (wifi_config_t){0};
    memcpy(config->sta.ssid, saved.ssid, strlen(saved.ssid));
    memcpy(config->sta.password, saved.password, strlen(saved.password));
    return ESP_OK;
}

// Call only after BOOT is released: GPIO0 held low changes the next boot mode.
esp_err_t wifi_setup_request(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) { return err; }
    err = nvs_set_u8(handle, "setup_once", 1);
    if (err == ESP_OK) { err = nvs_commit(handle); }
    nvs_close(handle);
    if (err == ESP_OK) { esp_restart(); }
    return err;
}

static bool local_request(httpd_req_t *req)
{
    char host[24];
    return httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
           (strcmp(host, SETUP_HOST) == 0 || strcmp(host, SETUP_HOST ":80") == 0);
}

static esp_err_t show_form(httpd_req_t *req)
{
    if (!local_request(req)) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Open http://" SETUP_HOST "/");
    }
    board_ui_note_activity();
    const char *marker = strstr(setup_html, "__SETUP_NONCE__");
    if (!marker) { return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Setup page unavailable"); }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'");
    ESP_RETURN_ON_ERROR(httpd_resp_send_chunk(req, setup_html, marker - setup_html), TAG, "Send setup page");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, nonce), TAG, "Send setup nonce");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, marker + strlen("__SETUP_NONCE__")), TAG, "Finish setup page");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static void reboot(void *context)
{
    (void)context;
    esp_restart();
}

// Wi-Fi fields become C strings; reject JSON NULs instead of saving a prefix.
static bool contains_json_nul(const char *json, size_t length)
{
    if (memchr(json, '\0', length) != NULL) { return true; }
    for (size_t i = 0; i < length; ++i) {
        if (json[i] == '\\' && ++i < length && json[i] == 'u' &&
            i + 4 < length && memcmp(json + i + 1, "0000", 4) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t save_network(httpd_req_t *req)
{
    char type[64];
    if (!local_request(req) ||
        httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/json") != 0) {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Use the setup page");
    }
    board_ui_note_activity();
    if (req->content_len <= 0 || req->content_len >= FORM_CAPACITY) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form size");
    }
    char body[FORM_CAPACITY];
    size_t received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) { return ESP_FAIL; }
        received += count;
    }
    body[received] = '\0';
    if (contains_json_nul(body, received)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Wi-Fi fields cannot contain NUL characters");
    }
    cJSON *form = cJSON_ParseWithOpts(body, NULL, true);
    const cJSON *ssid = cJSON_GetObjectItemCaseSensitive(form, "ssid");
    const cJSON *password = cJSON_GetObjectItemCaseSensitive(form, "password");
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(form, "nonce");
    saved_network_t saved = {0};
    bool valid = cJSON_IsObject(form) && cJSON_GetArraySize(form) == 3 &&
                 cJSON_IsString(ssid) && strlen(ssid->valuestring) <= 32 &&
                 cJSON_IsString(password) && strlen(password->valuestring) <= 64 &&
                 cJSON_IsString(token) && strcmp(token->valuestring, nonce) == 0;
    if (valid) {
        strcpy(saved.ssid, ssid->valuestring);
        strcpy(saved.password, password->valuestring);
        valid = valid_network(&saved);
    }
    cJSON_Delete(form);
    if (!valid) { return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Check the Wi-Fi name and password"); }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_blob(handle, "wifi", &saved, sizeof(saved));
        if (err == ESP_OK) {
            esp_err_t cleared = nvs_erase_key(handle, "setup_once");
            if (cleared != ESP_OK && cleared != ESP_ERR_NVS_NOT_FOUND) { err = cleared; }
        }
        if (err == ESP_OK) { err = nvs_commit(handle); }
        nvs_close(handle);
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Couldn't save Wi-Fi. Try again");
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    err = httpd_resp_sendstr(req, "Saved. Reconnect your phone to its usual Wi-Fi. The Frog is restarting.");
    // A failed browser delivery must not strand a successfully saved device in setup.
    esp_timer_start_once(reboot_timer, 1500000);
    return err;
}

esp_err_t wifi_setup_start(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Initialize setup network");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Create setup events");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_ap(), ESP_ERR_NO_MEM, TAG, "Create access point");
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Initialize Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Set temporary storage");
    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), TAG, "Read setup address");
    wifi_config_t config = {.ap = {.channel = 1, .max_connection = 2, .authmode = WIFI_AUTH_WPA2_PSK,
                                   .password = SETUP_PASSWORD}};
    snprintf((char *)config.ap.ssid, sizeof(config.ap.ssid), "Frog-Setup-%02X%02X", mac[4], mac[5]);
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "Set setup mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &config), TAG, "Configure setup network");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Start setup Wi-Fi");
    snprintf(nonce, sizeof(nonce), "%08lX%08lX%08lX", (unsigned long)esp_random(),
             (unsigned long)esp_random(), (unsigned long)esp_random());
    const esp_timer_create_args_t timer = {.callback = reboot, .name = "setup_reboot"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer, &reboot_timer), TAG, "Create restart timer");
    httpd_config_t settings = HTTPD_DEFAULT_CONFIG();
    settings.stack_size = 6144;
    settings.max_open_sockets = 3;
    settings.recv_wait_timeout = 3;
    settings.lru_purge_enable = true;
    httpd_handle_t server;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &settings), TAG, "Start setup page");
    const httpd_uri_t page = {.uri = "/", .method = HTTP_GET, .handler = show_form};
    const httpd_uri_t save = {.uri = "/save", .method = HTTP_POST, .handler = save_network};
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &page), TAG, "Register setup page");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &save), TAG, "Register save action");
    char instructions[128];
    snprintf(instructions, sizeof(instructions), "Join %s\nPassword: " SETUP_PASSWORD "\nThen open\nhttp://" SETUP_HOST "/",
             config.ap.ssid);
    board_ui_show(BOARD_UI_SETUP, instructions);
    ESP_LOGI(TAG, "Setup access point and page ready");
    return ESP_OK;
}
