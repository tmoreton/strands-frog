#include "wifi_setup.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "board_ui.h"
#include "bootloader_random.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"
#include "nvs.h"
#include "portal_dns.h"
#include "usb_setup.h"
#include "wifi_profiles.h"

#define SCAN_RESULTS 24
#define FORM_CAPACITY 640
#define PORTAL_HOSTNAME "frog"
#define PORTAL_LOCAL_HOST PORTAL_HOSTNAME ".local"

extern const char setup_html[] asm("_binary_wifi_setup_html_start");
extern const char setup_svg_start[] asm("_binary_strands_frog_svg_start");
extern const char setup_svg_end[] asm("_binary_strands_frog_svg_end");

typedef struct {
    char ssid[33];
    bool secured;
} setup_network_t;

static const char *TAG = "wifi_setup";
static char form_nonce[25];
static char portal_host[16];
static char usb_host[16];
static char portal_url[sizeof("http:///") + sizeof(portal_host) - 1];
static esp_timer_handle_t reboot_timer;
static wifi_profiles_t profiles;
static bool profiles_need_reload;
static bool profiles_unreadable;
static portMUX_TYPE scan_lock = portMUX_INITIALIZER_UNLOCKED;
static bool scanning;
static size_t network_count;
static setup_network_t networks[SCAN_RESULTS];

static bool is_portal_host(httpd_req_t *req)
{
    char host[sizeof(portal_host) + sizeof(":80") - 1];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    char *port = strchr(host, ':');
    if (port != NULL) {
        if (strcmp(port, ":80") != 0) {
            return false;
        }
        *port = '\0';
    }
    return strcmp(host, portal_host) == 0 || (usb_host[0] != '\0' && strcmp(host, usb_host) == 0) ||
           strcasecmp(host, PORTAL_LOCAL_HOST) == 0 || strcasecmp(host, PORTAL_LOCAL_HOST ".") == 0;
}

static esp_err_t redirect_to_portal(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", portal_url);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // The captive network check on iOS also expects a nonempty response body.
    return httpd_resp_sendstr(req, "Open Strands Frog Wi-Fi setup.");
}

static esp_err_t redirect_unknown_page(httpd_req_t *req, httpd_err_code_t error)
{
    (void)error;
    if (req->method == HTTP_GET && !is_portal_host(req)) {
        return redirect_to_portal(req);
    }
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Open the setup address shown on the frog.");
}

static esp_err_t show_form(httpd_req_t *req)
{
    if (!is_portal_host(req)) {
        return redirect_to_portal(req);
    }
    ESP_LOGI(TAG, "Serving Wi-Fi setup page");
    const char marker[] = "__SETUP_NONCE__";
    if (strstr(setup_html, marker) == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Couldn't open Wi-Fi setup.");
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const char *cursor = setup_html;
    const char *nonce;
    while ((nonce = strstr(cursor, marker)) != NULL) {
        ESP_RETURN_ON_ERROR(httpd_resp_send_chunk(req, cursor, nonce - cursor), TAG, "Send setup page");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, form_nonce), TAG, "Send setup nonce");
        cursor = nonce + sizeof(marker) - 1;
    }
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, cursor), TAG, "Finish setup page");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t show_frog(httpd_req_t *req)
{
    if (!is_portal_host(req)) {
        return redirect_to_portal(req);
    }
    httpd_resp_set_type(req, "image/svg+xml");
    return httpd_resp_send(req, setup_svg_start, setup_svg_end - setup_svg_start);
}

static esp_err_t start_network_scan(void)
{
    portENTER_CRITICAL(&scan_lock);
    bool already_running = scanning;
    scanning = true;
    portEXIT_CRITICAL(&scan_lock);
    if (already_running) {
        return ESP_OK;
    }
    const wifi_scan_config_t config = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = {.min = 40, .max = 90},
        .home_chan_dwell_time = 45,
    };
    esp_err_t err = esp_wifi_scan_start(&config, false);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&scan_lock);
        scanning = false;
        portEXIT_CRITICAL(&scan_lock);
    }
    return err;
}

static bool supported_network(wifi_auth_mode_t auth)
{
    return auth == WIFI_AUTH_OPEN || auth == WIFI_AUTH_WPA2_PSK || auth == WIFI_AUTH_WPA_WPA2_PSK ||
           auth == WIFI_AUTH_WPA3_PSK || auth == WIFI_AUTH_WPA2_WPA3_PSK;
}

static void scan_finished(void *context, esp_event_base_t base, int32_t event, void *data)
{
    (void)context;
    (void)base;
    (void)event;
    const wifi_event_sta_scan_done_t *result = data;
    wifi_ap_record_t *records = result->status == 0 ? calloc(SCAN_RESULTS, sizeof(*records)) : NULL;
    uint16_t count = SCAN_RESULTS;
    bool complete = records != NULL && esp_wifi_scan_get_ap_records(&count, records) == ESP_OK;
    if (!complete) {
        esp_wifi_clear_ap_list();
    }

    portENTER_CRITICAL(&scan_lock);
    if (complete) {
        network_count = 0;
        // ESP-IDF returns strongest first. Keep one entry for each SSID.
        for (size_t i = 0; i < count; ++i) {
            const char *ssid = (const char *)records[i].ssid;
            if (!ssid[0] || !supported_network(records[i].authmode)) {
                continue;
            }
            size_t j = 0;
            while (j < network_count && strcmp(networks[j].ssid, ssid) != 0) {
                ++j;
            }
            if (j == network_count) {
                memcpy(networks[j].ssid, ssid, 32);
                networks[j].ssid[32] = '\0';
                networks[j].secured = records[i].authmode != WIFI_AUTH_OPEN;
                ++network_count;
            }
        }
    }
    size_t found = network_count;
    scanning = false;
    portEXIT_CRITICAL(&scan_lock);
    free(records);
    if (complete) {
        ESP_LOGI(TAG, "Setup Wi-Fi scan found %u networks", (unsigned)found);
    } else {
        ESP_LOGW(TAG, "Setup Wi-Fi scan did not complete");
    }
}

static esp_err_t show_networks(httpd_req_t *req)
{
    if (!is_portal_host(req)) {
        return redirect_to_portal(req);
    }
    setup_network_t snapshot[SCAN_RESULTS];
    portENTER_CRITICAL(&scan_lock);
    size_t count = network_count;
    bool running = scanning;
    memcpy(snapshot, networks, count * sizeof(*snapshot));
    portEXIT_CRITICAL(&scan_lock);

    char *json = NULL;
    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(root, "networks");
    bool ok = list && cJSON_AddBoolToObject(root, "scanning", running);
    for (size_t i = 0; ok && i < count; ++i) {
        cJSON *entry = cJSON_CreateObject();
        if (entry == NULL || !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            ok = false;
        } else {
            ok = cJSON_AddStringToObject(entry, "ssid", snapshot[i].ssid) &&
                 cJSON_AddBoolToObject(entry, "secured", snapshot[i].secured);
        }
    }
    if (ok) {
        json = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    if (json == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Couldn't list Wi-Fi networks.");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return err;
}

static int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    ch = tolower((unsigned char)ch);
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
}

static bool decode_field(const char *encoded, char *field, size_t capacity)
{
    size_t length = 0;
    while (*encoded) {
        unsigned char byte = *encoded++;
        if (byte == '+') {
            byte = ' ';
        } else if (byte == '%') {
            if (!encoded[0] || !encoded[1]) {
                return false;
            }
            int high = hex_digit(encoded[0]);
            int low = hex_digit(encoded[1]);
            if (high < 0 || low < 0) {
                return false;
            }
            byte = (high << 4) | low;
            encoded += 2;
        }
        if (byte < 32 || byte == 127 || length + 1 >= capacity) {
            return false;
        }
        field[length++] = byte;
    }
    field[length] = '\0';
    return true;
}

enum {
    FORM_NONCE = 1,
    FORM_SSID = 2,
    FORM_PASSWORD = 4,
};

typedef struct {
    char nonce[sizeof(form_nonce)];
    char ssid[33];
    char password[65];
} setup_form_t;

static bool parse_form(char *form, setup_form_t *values, unsigned expected_fields)
{
    unsigned found = 0;
    char *remaining;
    for (char *field = strtok_r(form, "&", &remaining); field != NULL;
         field = strtok_r(NULL, "&", &remaining)) {
        char *value = strchr(field, '=');
        if (value == NULL) {
            return false;
        }
        *value++ = '\0';
        char name[16];
        if (!decode_field(field, name, sizeof(name))) {
            return false;
        }
        unsigned flag;
        char *destination;
        size_t capacity;
        if (strcmp(name, "nonce") == 0) {
            flag = FORM_NONCE;
            destination = values->nonce;
            capacity = sizeof(values->nonce);
        } else if (strcmp(name, "ssid") == 0) {
            flag = FORM_SSID;
            destination = values->ssid;
            capacity = sizeof(values->ssid);
        } else if (strcmp(name, "password") == 0) {
            flag = FORM_PASSWORD;
            destination = values->password;
            capacity = sizeof(values->password);
        } else {
            return false;
        }
        if ((found & flag) || !(expected_fields & flag) || !decode_field(value, destination, capacity)) {
            return false;
        }
        found |= flag;
    }
    return found == expected_fields && strcmp(values->nonce, form_nonce) == 0 &&
           (!(expected_fields & FORM_SSID) || values->ssid[0] != '\0');
}

static bool receive_form(httpd_req_t *req, setup_form_t *values, unsigned expected_fields)
{
    static const char form_type[] = "application/x-www-form-urlencoded";
    char content_type[80];
    if (!is_portal_host(req) ||
        httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strncasecmp(content_type, form_type, sizeof(form_type) - 1) != 0 ||
        (content_type[sizeof(form_type) - 1] != '\0' && content_type[sizeof(form_type) - 1] != ';')) {
        return false;
    }
    char form[FORM_CAPACITY];
    size_t length = req->content_len;
    if (length == 0 || length >= sizeof(form)) {
        return false;
    }
    for (size_t offset = 0; offset < length;) {
        int received = httpd_req_recv(req, form + offset, length - offset);
        if (received <= 0) {
            return false;
        }
        offset += received;
    }
    if (memchr(form, '\0', length) != NULL) {
        return false;
    }
    form[length] = '\0';
    return parse_form(form, values, expected_fields);
}

static esp_err_t send_feedback(httpd_req_t *req, const char *status, bool ok, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char accept[96];
    if (httpd_req_get_hdr_value_str(req, "Accept", accept, sizeof(accept)) == ESP_OK &&
        strstr(accept, "application/json") != NULL) {
        cJSON *root = cJSON_CreateObject();
        bool created = root && cJSON_AddBoolToObject(root, "ok", ok) &&
                       cJSON_AddStringToObject(root, "message", message);
        char *json = created ? cJSON_PrintUnformatted(root) : NULL;
        cJSON_Delete(root);
        if (json == NULL) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Couldn't send setup feedback.");
        }
        httpd_resp_set_type(req, "application/json");
        esp_err_t err = httpd_resp_sendstr(req, json);
        cJSON_free(json);
        return err;
    }

    // Feedback copy is fixed server text. Network names never enter this HTML.
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req,
        "<!doctype html><html lang=\"en\"><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Strands Wi-Fi setup</title><body style=\"background:#000;color:#eee;"
        "font:18px system-ui;max-width:420px;margin:48px auto;padding:20px\">"
        "<h1>Wi-Fi setup</h1><p>"), TAG, "Send feedback page");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, message), TAG, "Send feedback text");
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req,
        "</p><p><a style=\"color:#95eca0\" href=\"/\">Add or manage networks</a></p>"),
        TAG, "Send setup link");
    if (profiles.count != 0 && strcmp(req->uri, "/connect") != 0 && is_portal_host(req)) {
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req,
            "<form method=\"post\" action=\"/connect\"><input type=\"hidden\" name=\"nonce\" value=\""),
            TAG, "Send connect form");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, form_nonce), TAG, "Send connect nonce");
        ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req,
            "\"><button style=\"font:inherit;padding:12px 24px\">Connect</button></form>"),
            TAG, "Send connect button");
    }
    ESP_RETURN_ON_ERROR(httpd_resp_sendstr_chunk(req, "</body></html>"), TAG, "Finish feedback page");
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t invalid_form(httpd_req_t *req)
{
    return send_feedback(req, "400 Bad Request", false,
                         "Check your entries and reload the Frog setup page, then try again.");
}

static esp_err_t reload_profiles(void)
{
    wifi_profiles_t next;
    esp_err_t err = wifi_profiles_load(&next);
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        profiles = next;
        profiles_need_reload = false;
        return ESP_OK;
    }
    return err;
}

static esp_err_t profile_save_error(httpd_req_t *req)
{
    // A failed commit can still have written a complete blob. Re-read before retrying.
    profiles_need_reload = true;
    return send_feedback(req, "500 Internal Server Error", false,
                         "Couldn't save the change. Reload the network list before trying again.");
}

static esp_err_t show_profiles(httpd_req_t *req)
{
    if (!is_portal_host(req)) {
        return redirect_to_portal(req);
    }
    if (profiles_need_reload && reload_profiles() != ESP_OK) {
        return send_feedback(req, "500 Internal Server Error", false,
                             "Couldn't read saved networks. Reload this page and try again.");
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *list = root ? cJSON_AddArrayToObject(root, "profiles") : NULL;
    bool ok = list != NULL;
    if (ok && profiles_unreadable) {
        ok = cJSON_AddStringToObject(root, "warning",
            "Saved networks couldn't be read. Save a network to replace the damaged list.") != NULL;
    }
    for (unsigned i = 0; ok && i < profiles.count; ++i) {
        cJSON *entry = cJSON_CreateObject();
        if (entry == NULL || !cJSON_AddItemToArray(list, entry)) {
            cJSON_Delete(entry);
            ok = false;
        } else {
            ok = cJSON_AddStringToObject(entry, "ssid", profiles.entries[i].ssid) &&
                 cJSON_AddBoolToObject(entry, "preferred", i == 0);
        }
    }
    char *json = ok ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    if (json == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Couldn't list saved networks.");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return err;
}

static esp_err_t save_form(httpd_req_t *req)
{
    setup_form_t values = {0};
    if (!receive_form(req, &values, FORM_NONCE | FORM_SSID | FORM_PASSWORD)) {
        return invalid_form(req);
    }
    if (profiles_need_reload && reload_profiles() != ESP_OK) {
        return profile_save_error(req);
    }
    esp_err_t err = wifi_profiles_save_network(&profiles, values.ssid, values.password);
    bool full = profiles.count == WIFI_PROFILES_MAX;
    for (unsigned i = 0; full && i < profiles.count; ++i) {
        full = strcmp(profiles.entries[i].ssid, values.ssid) != 0;
    }
    if (err == ESP_ERR_NO_MEM && full) {
        return send_feedback(req, "409 Conflict", false,
                             "Five networks are saved. Forget one before adding another.");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return send_feedback(req, "400 Bad Request", false,
                             "Use a network name up to 32 bytes and a password of 8 to 63 characters or 64 hexadecimal digits. Leave it blank for an open network.");
    }
    if (err != ESP_OK) {
        return profile_save_error(req);
    }
    profiles_unreadable = false;
    ESP_LOGI(TAG, "Saved Wi-Fi profile");
    return send_feedback(req, "200 OK", true,
                         "Network saved. Add another network, or select Connect when you're ready.");
}

static esp_err_t prefer_profile(httpd_req_t *req)
{
    setup_form_t values = {0};
    if (!receive_form(req, &values, FORM_NONCE | FORM_SSID)) {
        return invalid_form(req);
    }
    if (profiles_need_reload && reload_profiles() != ESP_OK) {
        return profile_save_error(req);
    }
    esp_err_t err = wifi_profiles_prefer(&profiles, values.ssid);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return send_feedback(req, "404 Not Found", false, "This network is no longer saved. Reload the list.");
    }
    if (err != ESP_OK) {
        return profile_save_error(req);
    }
    return send_feedback(req, "200 OK", true, "The Frog will try this network first.");
}

static esp_err_t forget_profile(httpd_req_t *req)
{
    setup_form_t values = {0};
    if (!receive_form(req, &values, FORM_NONCE | FORM_SSID)) {
        return invalid_form(req);
    }
    if (profiles_need_reload && reload_profiles() != ESP_OK) {
        return profile_save_error(req);
    }
    esp_err_t err = wifi_profiles_forget(&profiles, values.ssid);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return send_feedback(req, "404 Not Found", false, "This network is no longer saved. Reload the list.");
    }
    if (err != ESP_OK) {
        return profile_save_error(req);
    }
    return send_feedback(req, "200 OK", true, "Network forgotten.");
}

static esp_err_t connect_profiles(httpd_req_t *req)
{
    setup_form_t values = {0};
    if (!receive_form(req, &values, FORM_NONCE)) {
        return invalid_form(req);
    }
    if (profiles_need_reload && reload_profiles() != ESP_OK) {
        return profile_save_error(req);
    }
    if (profiles.count == 0) {
        return send_feedback(req, "400 Bad Request", false, "Save a network before connecting.");
    }
    esp_err_t result = send_feedback(req, "200 OK", true,
        "Saved networks are ready. The Frog is restarting to join Wi-Fi. Wait for it to appear and wave.");
    if (result == ESP_OK) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(reboot_timer, 900000));
    }
    return result;
}

static esp_err_t scan_again(httpd_req_t *req)
{
    setup_form_t values = {0};
    if (!receive_form(req, &values, FORM_NONCE)) {
        return invalid_form(req);
    }
    if (start_network_scan() != ESP_OK) {
        return send_feedback(req, "500 Internal Server Error", false, "Couldn't scan for Wi-Fi.");
    }
    return send_feedback(req, "202 Accepted", true, "Looking for networks.");
}

static void reboot(void *context)
{
    (void)context;
    esp_restart();
}

static void log_phone_connection(void *context, esp_event_base_t base, int32_t event, void *data)
{
    (void)context;
    (void)data;
    if (base == IP_EVENT && event == IP_EVENT_AP_STAIPASSIGNED) {
        ESP_LOGI(TAG, "Setup network assigned a client address");
    } else if (base == WIFI_EVENT && event == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "Setup network client joined");
    } else if (base == WIFI_EVENT && event == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "Setup network client left");
    }
}

static esp_err_t start_portal_discovery(esp_netif_t *usb)
{
    ESP_RETURN_ON_ERROR(mdns_init(), TAG, "Start portal discovery");
    ESP_RETURN_ON_ERROR(mdns_hostname_set(PORTAL_HOSTNAME), TAG, "Set portal name");
    if (usb != NULL) {
        ESP_RETURN_ON_ERROR(mdns_register_netif(usb), TAG, "Register USB for portal discovery");
        ESP_RETURN_ON_ERROR(mdns_netif_action(usb, MDNS_EVENT_ENABLE_IP4), TAG, "Advertise portal over USB");
    }
    return ESP_OK;
}

esp_err_t wifi_setup_start(void)
{
    esp_err_t profile_error = reload_profiles();
    if (profile_error == ESP_ERR_INVALID_RESPONSE) {
        profiles = (wifi_profiles_t){.version = WIFI_PROFILES_VERSION};
        profiles_unreadable = true;
        ESP_LOGW(TAG, "Saved network list is invalid; waiting for replacement in setup");
    } else {
        ESP_RETURN_ON_ERROR(profile_error, TAG, "Read saved networks");
    }
    // Setup runs without audio/ADC. Seed the password before the Wi-Fi radio starts.
    uint8_t random[8];
    bootloader_random_enable();
    esp_fill_random(random, sizeof(random));
    bootloader_random_disable();
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Initialize network");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Start event loop");
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(ap, ESP_FAIL, TAG, "Create setup access point");
    esp_netif_ip_info_t ip;
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(ap, &ip), TAG, "Read setup network address");
    ESP_RETURN_ON_FALSE(ip.ip.addr != 0, ESP_FAIL, TAG, "Setup network has no address");
    snprintf(portal_host, sizeof(portal_host), IPSTR, IP2STR(&ip.ip));
    snprintf(portal_url, sizeof(portal_url), "http://%s/", portal_host);

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED,
                                                    log_phone_connection, NULL), TAG, "Watch setup joins");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED,
                                                    log_phone_connection, NULL), TAG, "Watch setup leaves");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED,
                                                    log_phone_connection, NULL), TAG, "Watch setup leases");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                                    scan_finished, NULL), TAG, "Watch network scans");
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Initialize Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Set temporary Wi-Fi storage");

    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), TAG, "Read setup address");
    wifi_config_t config = {.ap = {.channel = 1, .max_connection = 2, .authmode = WIFI_AUTH_WPA2_PSK}};
    snprintf((char *)config.ap.ssid, sizeof(config.ap.ssid), "Strands-Frog-%02X%02X", mac[4], mac[5]);
    static const char alphabet[] = "23456789abcdefghijkmnpqrstuvwxyz";
    _Static_assert(sizeof(alphabet) == 33, "Use 32 distinct setup password characters");
    for (size_t i = 0; i < sizeof(random); ++i) {
        config.ap.password[i] = alphabet[random[i] & 31];
    }
    // Station mode is enabled only for scanning here; it never connects upstream.
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "Set setup and scan mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &config), TAG, "Configure access point");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Start setup Wi-Fi");
    snprintf(form_nonce, sizeof(form_nonce), "%08lX%08lX%08lX", (unsigned long)esp_random(),
             (unsigned long)esp_random(), (unsigned long)esp_random());

    esp_netif_t *usb = NULL;
    esp_err_t usb_result = usb_setup_start(&usb);
    esp_netif_ip_info_t usb_ip;
    if (usb_result == ESP_OK) {
        usb_result = esp_netif_get_ip_info(usb, &usb_ip);
    }
    if (usb_result == ESP_OK) {
        snprintf(usb_host, sizeof(usb_host), IPSTR, IP2STR(&usb_ip.ip));
    } else {
        ESP_LOGW(TAG, "USB setup address unavailable: %s", esp_err_to_name(usb_result));
    }

    const esp_timer_create_args_t timer_config = {.callback = reboot, .name = "setup_reboot"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer_config, &reboot_timer), TAG, "Create restart timer");
    httpd_config_t server_config = HTTPD_DEFAULT_CONFIG();
    // Leave room for HTTPD's three internal sockets, the DNS socket, and DHCP.
    server_config.max_open_sockets = 5;
    server_config.lru_purge_enable = true;
    server_config.recv_wait_timeout = 3;
    server_config.stack_size = 6144;
    server_config.max_uri_handlers = 12;
    httpd_handle_t server = NULL;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &server_config), TAG, "Start setup page");
    const httpd_uri_t form = {.uri = "/", .method = HTTP_GET, .handler = show_form};
    const httpd_uri_t frog = {.uri = "/frog.svg", .method = HTTP_GET, .handler = show_frog};
    const httpd_uri_t list = {.uri = "/networks", .method = HTTP_GET, .handler = show_networks};
    const httpd_uri_t scan = {.uri = "/scan", .method = HTTP_POST, .handler = scan_again};
    const httpd_uri_t submit = {.uri = "/save", .method = HTTP_POST, .handler = save_form};
    const httpd_uri_t saved = {.uri = "/profiles", .method = HTTP_GET, .handler = show_profiles};
    const httpd_uri_t prefer = {.uri = "/prefer", .method = HTTP_POST, .handler = prefer_profile};
    const httpd_uri_t forget = {.uri = "/forget", .method = HTTP_POST, .handler = forget_profile};
    const httpd_uri_t connect = {.uri = "/connect", .method = HTTP_POST, .handler = connect_profiles};
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &form), TAG, "Register setup page");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &frog), TAG, "Register frog logo");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &list), TAG, "Register network list");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &scan), TAG, "Register network scan");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &submit), TAG, "Register setup form");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &saved), TAG, "Register saved networks");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &prefer), TAG, "Register first network");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &forget), TAG, "Register forget network");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(server, &connect), TAG, "Register connect");
    ESP_RETURN_ON_ERROR(httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, redirect_unknown_page),
                        TAG, "Register setup redirect");
    // The default DHCP configuration advertises the SoftAP's address as DNS.
    // Keep the direct IP form available even if DNS couldn't start.
    ESP_ERROR_CHECK_WITHOUT_ABORT(portal_dns_start(ip.ip.addr));

    bool named = start_portal_discovery(usb) == ESP_OK;
    const char *connection = named && usb_host[0] ? "USB-C or join" : "Join";
    char instructions[105];
    snprintf(instructions, sizeof(instructions), "%s %.17s\nPassword %.8s\nOpen %s", connection,
             (const char *)config.ap.ssid, (const char *)config.ap.password,
             named ? "http://" PORTAL_LOCAL_HOST "/" : portal_url);
    board_ui_show(BOARD_UI_SETUP, instructions);
    ESP_LOGI(TAG, "Wi-Fi setup ready");
    ESP_ERROR_CHECK_WITHOUT_ABORT(start_network_scan());
    return ESP_OK;
}
