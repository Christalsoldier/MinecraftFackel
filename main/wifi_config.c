#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "wifi_config.h"

#define TAG "wifi_config"

#define AP_SSID "MinecraftFackel"
#define AP_PASS "password123"
#define AP_MAX_CONN 4
#define REBOOT_DELAY_MS 1500
#define CLOSE_AP_DELAY_MS 2000
#define WEB_MOUNT_POINT "/web"
#define WEB_FILE_AP WEB_MOUNT_POINT "/index_ap.html"
#define WEB_FILE_STA WEB_MOUNT_POINT "/index_sta.html"

static httpd_handle_t server = NULL;
static EventGroupHandle_t wifi_event_group;
static bool web_fs_ready = false;
const int WIFI_CONNECTED_BIT = BIT0;
const int WIFI_FAIL_BIT = BIT1;

typedef enum {
    REQUEST_SOURCE_UNKNOWN = 0,
    REQUEST_SOURCE_AP,
    REQUEST_SOURCE_STA,
} request_source_t;

// Forward declarations
static esp_err_t captive_portal_handler(httpd_req_t *req);
static void dns_server_task(void *pvParameters);
static bool is_ssid_visible(const char *target_ssid);
static esp_err_t serve_file(httpd_req_t *req, const char *path, const char *content_type);
static esp_err_t serve_page_for_request(httpd_req_t *req);
static esp_err_t setup_page_get_handler(httpd_req_t *req);
static request_source_t classify_request_source(httpd_req_t *req);
static bool ensure_web_fs_mounted(void);
static void start_dns_server(void);
static void stop_dns_server(void);
static bool wifi_connect_sta_internal(const char *ssid, const char *password);
static esp_err_t send_config_result(httpd_req_t *req, bool success, const char *message);
static bool parse_form_value(char *body, const char *key, char *value, size_t value_size);
static void url_decode_inplace(char *value);

// Configuration structure
config_t config;
bool wifi_configured = false;
bool wifi_connected = false;
bool server_configured = false;
static TaskHandle_t dns_task_handle = NULL;
static int dns_server_sock = -1;
static bool wifi_started = false;
static bool ap_active = false;
static bool sta_should_connect = false;
static bool sta_last_auth_failed = false;
static TaskHandle_t close_ap_task_handle = NULL;

static void close_ap_task(void *pvParameters)
{
    vTaskDelay(CLOSE_AP_DELAY_MS / portTICK_PERIOD_MS);
    wifi_stop_ap();
    close_ap_task_handle = NULL;
    vTaskDelete(NULL);
}

static void schedule_ap_close(void)
{
    if (close_ap_task_handle == NULL) {
        xTaskCreate(close_ap_task, "close_ap_task", 2048, NULL, 5, &close_ap_task_handle);
    }
}

static esp_err_t send_config_result(httpd_req_t *req, bool success, const char *message)
{
    char response[256];

    httpd_resp_set_type(req, "application/json");
    snprintf(response,
             sizeof(response),
             "{\"success\":%s,\"message\":\"%s\",\"rebooting\":%s}",
             success ? "true" : "false",
             message,
             success ? "true" : "false");
    return httpd_resp_sendstr(req, response);
}

static int hex_value(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }

    return -1;
}

static void url_decode_inplace(char *value)
{
    char *src = value;
    char *dst = value;

    while (*src != '\0') {
        if (*src == '+') {
            *dst++ = ' ';
            src++;
            continue;
        }

        if (*src == '%' && src[1] != '\0' && src[2] != '\0') {
            int hi = hex_value(src[1]);
            int lo = hex_value(src[2]);
            if (hi >= 0 && lo >= 0) {
                *dst++ = (char)((hi << 4) | lo);
                src += 3;
                continue;
            }
        }

        *dst++ = *src++;
    }

    *dst = '\0';
}

static bool parse_form_value(char *body, const char *key, char *value, size_t value_size)
{
    char *start = strstr(body, key);
    size_t key_len = strlen(key);

    if (start == NULL || (start != body && start[-1] != '&') || start[key_len] != '=') {
        return false;
    }

    start += key_len + 1;
    char *end = strchr(start, '&');
    size_t raw_len = end ? (size_t)(end - start) : strlen(start);

    if (raw_len >= value_size) {
        return false;
    }

    memcpy(value, start, raw_len);
    value[raw_len] = '\0';
    url_decode_inplace(value);
    return true;
}

// WiFi event handler
static void wifi_event_handler(void* arg, esp_event_base_t event_base,
                               int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
        ap_active = true;
        ESP_LOGI(TAG, "[WiFi] AP started successfully");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STOP) {
        ap_active = false;
        ESP_LOGI(TAG, "[WiFi] AP stopped");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "[WiFi] Station connected to AP");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        ESP_LOGI(TAG, "[WiFi] Station disconnected from AP");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "[WiFi] STA started");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconnected = (wifi_event_sta_disconnected_t*) event_data;
        wifi_connected = false;
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        sta_last_auth_failed = false;
        ESP_LOGW(TAG, "[WiFi] STA disconnected. Reason code: %d", disconnected->reason);

        // Parse disconnect reason
        switch (disconnected->reason) {
            case WIFI_REASON_UNSPECIFIED:
                ESP_LOGW(TAG, "  -> Reason: Unspecified");
                break;
            case WIFI_REASON_AUTH_EXPIRE:
                sta_last_auth_failed = true;
                ESP_LOGW(TAG, "  -> Reason: Authentication expired");
                break;
            case WIFI_REASON_AUTH_LEAVE:
                sta_last_auth_failed = true;
                ESP_LOGW(TAG, "  -> Reason: Authentication failed");
                break;
            case WIFI_REASON_ASSOC_TOOMANY:
                ESP_LOGW(TAG, "  -> Reason: Too many associated devices");
                break;
            case WIFI_REASON_ASSOC_NOT_AUTHED:
                sta_last_auth_failed = true;
                ESP_LOGW(TAG, "  -> Reason: Association failed (wrong password?)");
                break;
            case WIFI_REASON_MIC_FAILURE:
                sta_last_auth_failed = true;
                ESP_LOGW(TAG, "  -> Reason: MIC failure (WRONG PASSWORD!)");
                break;
            case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
                sta_last_auth_failed = true;
                ESP_LOGW(TAG, "  -> Reason: 4-Way handshake timeout");
                break;
            default:
                ESP_LOGW(TAG, "  -> Reason: Code %d", disconnected->reason);
                break;
        }

        if (sta_should_connect) {
            xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
        } else {
            ESP_LOGI(TAG, "[WiFi] STA disconnect requested by application");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "[WiFi] STA got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "[WiFi] ✓ Connected to home WiFi!");
        start_webserver();
        ESP_LOGI(TAG, "[Web] STA webserver available (serving index_sta.html for STA requests)");
        wifi_connected = true;
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// Initialize WiFi subsystem (call once at startup)
void wifi_init_subsystem(void)
{
    // Create event group for WiFi
    if (!wifi_event_group) {
        wifi_event_group = xEventGroupCreate();
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // Create both AP and STA network interfaces for dual-mode operation
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();
    ESP_LOGI(TAG, "[WiFi] Created AP and STA network interfaces");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Register event handlers for WiFi and IP events
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler,
                                                        NULL,
                                                        NULL));

    ESP_LOGI(TAG, "[WiFi] WiFi subsystem initialized (ready for AP+STA mode)");
}

// Start AP mode (hotspot) - call after wifi_init_subsystem()
void wifi_start_ap(void)
{
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = strlen(AP_SSID),
            .password = AP_PASS,
            .max_connection = AP_MAX_CONN,
            .authmode = WIFI_AUTH_WPA_WPA2_PSK
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));

    if (!wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        wifi_started = true;
    }

    start_webserver();
    start_dns_server();
    ap_active = true;

    ESP_LOGI(TAG, "[WiFi] AP mode started");
    ESP_LOGI(TAG, "[WiFi] Hotspot SSID: %s | Password: %s", AP_SSID, AP_PASS);
    ESP_LOGI(TAG, "[WiFi] Web interface: http://192.168.4.1/");
}

void wifi_stop_ap(void)
{
    if (!wifi_started || !ap_active) {
        return;
    }

    stop_dns_server();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ap_active = false;

    ESP_LOGI(TAG, "[WiFi] Hotspot closed because STA is connected");
}

void wifi_enter_ap_mode(void)
{
    sta_should_connect = false;
    wifi_connected = false;
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    wifi_start_ap();

    if (wifi_started) {
        esp_err_t err = esp_wifi_disconnect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "[WiFi] esp_wifi_disconnect returned: %s", esp_err_to_name(err));
        }
    }

    ESP_LOGI(TAG, "[WiFi] Switched to hotspot mode by request");
}

static bool wifi_connect_sta_internal(const char *ssid, const char *password)
{
    wifi_config_t wifi_config = { 0 };
    wifi_mode_t current_mode = WIFI_MODE_NULL;
    wifi_connected = false;
    xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    strlcpy((char*)wifi_config.sta.ssid, ssid, MIN(sizeof(wifi_config.sta.ssid), strlen(ssid) + 1));
    strlcpy((char*)wifi_config.sta.password, password, MIN(sizeof(wifi_config.sta.password), strlen(password) + 1));
    wifi_config.sta.scan_method = WIFI_FAST_SCAN;
    wifi_config.sta.bssid_set = false;

    ESP_LOGI(TAG, "[WiFi] Connecting to SSID: %s", wifi_config.sta.ssid);

    ESP_ERROR_CHECK(esp_wifi_get_mode(&current_mode));
    if (current_mode != WIFI_MODE_STA && current_mode != WIFI_MODE_APSTA) {
        // WIFI mode is either AP or NULL, switch to APSTA to enable simultaneous AP+STA operation
        ESP_LOGE(TAG, "[WiFi] Current mode is AP or NULL, switching to APSTA");
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA)); // Start with STA-Mode to check if credentials are valid
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    if (!wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        wifi_started = true;
    }

    ESP_LOGI(TAG, "[WiFi] STA configuration set and wifi started");

    esp_err_t connect_err = esp_wifi_connect();
    if (connect_err == ESP_OK) {
        ESP_LOGI(TAG, "[WiFi] Connection attempt started...");
    } else if (connect_err == ESP_ERR_WIFI_STATE) {
        ESP_LOGW(TAG, "[WiFi] Connect already in progress (ESP_ERR_WIFI_STATE), waiting for result...");
    } else {
        ESP_LOGE(TAG, "[WiFi] esp_wifi_connect failed: %s", esp_err_to_name(connect_err));
        wifi_connected = false;
        return false;
    }

    ESP_LOGI(TAG, "[WiFi] Waiting for STA connection (max 30 seconds)...");

    EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
            WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
            pdTRUE,
            pdFALSE,
            30000 / portTICK_PERIOD_MS);

    if (bits & WIFI_CONNECTED_BIT) {
        wifi_connected = true;
        ESP_LOGI(TAG, "[WiFi] ✓ Successfully connected to home WiFi!");
        ESP_LOGI(TAG, "[WiFi] No need to open AP");
        return true;
    } else {
        wifi_connected = false;
        ESP_LOGW(TAG, "[WiFi] ✗ STA connection failed or timed out");
        return false;
    }
}

bool wifi_connect_sta(void)
{
    return wifi_connect_sta_internal(config.wifi_ssid, config.wifi_pass);
}

static bool is_ssid_visible(const char *target_ssid)
{
    if (target_ssid == NULL || target_ssid[0] == '\0') {
        return false;
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = target_ssid,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    esp_err_t ret = esp_wifi_scan_start(&scan_cfg, true);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "[WiFi] Scan failed: %s", esp_err_to_name(ret));
        return false;
    }

    uint16_t ap_count = 0;
    ret = esp_wifi_scan_get_ap_num(&ap_count);
    if (ret != ESP_OK || ap_count == 0) {
        ESP_LOGI(TAG, "[WiFi] AP not found during scan");
        return false;
    } else {
        ESP_LOGI(TAG, "[WiFi] Scan found AP");
        return true;
    }
}

static bool ensure_web_fs_mounted(void)
{
    if (web_fs_ready) {
        return true;
    }

    esp_vfs_spiffs_conf_t conf = {
        .base_path = WEB_MOUNT_POINT,
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = false,
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "[Web] Failed to mount SPIFFS: %s", esp_err_to_name(ret));
        return false;
    }

    size_t total = 0;
    size_t used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "[Web] SPIFFS mounted at %s (%u / %u bytes used)",
                 WEB_MOUNT_POINT, (unsigned)used, (unsigned)total);
    }

    web_fs_ready = true;
    return true;
}

static bool get_socket_address(int sockfd, bool peer, struct sockaddr_in *addr)
{
    socklen_t addr_len = sizeof(*addr);

    memset(addr, 0, sizeof(*addr));
    if ((peer ? getpeername(sockfd, (struct sockaddr *)addr, &addr_len)
              : getsockname(sockfd, (struct sockaddr *)addr, &addr_len)) != 0) {
        return false;
    }

    return addr->sin_family == AF_INET;
}

static bool is_ap_ip(uint32_t network_order_addr)
{
    return ntohl(network_order_addr) == 0xC0A80401U;
}

static bool is_ap_subnet(uint32_t network_order_addr)
{
    return (ntohl(network_order_addr) & 0xFFFFFF00U) == 0xC0A80400U;
}

static request_source_t classify_request_source(httpd_req_t *req)
{
    int sockfd = httpd_req_to_sockfd(req);
    struct sockaddr_in local_addr;
    struct sockaddr_in peer_addr;

    if (get_socket_address(sockfd, false, &local_addr) && is_ap_ip(local_addr.sin_addr.s_addr)) {
        return REQUEST_SOURCE_AP;
    }

    if (get_socket_address(sockfd, true, &peer_addr) && is_ap_subnet(peer_addr.sin_addr.s_addr)) {
        return REQUEST_SOURCE_AP;
    }

    if (get_socket_address(sockfd, false, &local_addr)) {
        return REQUEST_SOURCE_STA;
    }

    return REQUEST_SOURCE_UNKNOWN;
}

static esp_err_t serve_file(httpd_req_t *req, const char *path, const char *content_type)
{
    FILE *file = fopen(path, "rb");
    char chunk[512];
    size_t read_len;

    if (file == NULL) {
        ESP_LOGE(TAG, "[Web] Failed to open %s", path);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Web content unavailable");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, content_type);

    while ((read_len = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, read_len) != ESP_OK) {
            fclose(file);
            httpd_resp_sendstr_chunk(req, NULL);
            return ESP_FAIL;
        }
    }

    fclose(file);
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t serve_page_for_request(httpd_req_t *req)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    const char *page_path = WEB_FILE_AP;

    if (!ensure_web_fs_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to mount web storage");
        return ESP_FAIL;
    }

    if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_STA) {
        page_path = WEB_FILE_STA;
    }

    return serve_file(req, page_path, "text/html; charset=utf-8");
}

static esp_err_t setup_page_get_handler(httpd_req_t *req)
{
    if (!ensure_web_fs_mounted()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to mount web storage");
        return ESP_FAIL;
    }

    return serve_file(req, WEB_FILE_AP, "text/html; charset=utf-8");
}

esp_err_t config_get_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "[Web] Received GET request for configuration page");
    return serve_page_for_request(req);
}

esp_err_t wifi_post_handler(httpd_req_t *req)
{
    char buf[512];
    char ssid_val[32] = {0};
    char pass_val[64] = {0};
    int ret, remaining = req->content_len;

    if (remaining >= sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content too long");
        return ESP_FAIL;
    }

    ret = httpd_req_recv(req, buf, remaining);
    if (ret <= 0) {
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            httpd_resp_send_408(req);
        }
        return ESP_FAIL;
    }

    buf[ret] = '\0';

    if (!parse_form_value(buf, "ssid", ssid_val, sizeof(ssid_val)) ||
        !parse_form_value(buf, "pass", pass_val, sizeof(pass_val))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid data");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "[WiFi] Checking visibility of configured SSID: %s", ssid_val);
    if (!is_ssid_visible(ssid_val)) {
        return send_config_result(req, false,
                                  "SSID nicht gefunden. Bitte pruefe den WLAN-Namen und versuche es erneut.");
    }

    if (!wifi_connect_sta_internal(ssid_val, pass_val)) {
        if (sta_last_auth_failed) {
            return send_config_result(req, false,
                                      "WLAN-Passwort ist falsch oder Authentifizierung fehlgeschlagen. Bitte pruefe SSID/Passwort. Der Hotspot bleibt offen.");
        } else {
            return send_config_result(req, false,
                                      "WLAN-Verbindung fehlgeschlagen. Bitte pruefe Netzwerkreichweite und Zugangsdaten. Der Hotspot bleibt offen.");
        }
    }

    sta_should_connect = false;
    strlcpy(config.wifi_ssid, ssid_val, sizeof(config.wifi_ssid));
    strlcpy(config.wifi_pass, pass_val, sizeof(config.wifi_pass));

    save_config();
    wifi_configured = true;
    schedule_ap_close();
    return send_config_result(req, true,
                              "WLAN-Verbindung erfolgreich. Das Gerät ist nun Mit deinem Heimnetz verbunden.");
}

esp_err_t minecraft_post_handler(httpd_req_t *req)
{
    char buf[512];
    char server_ip[60] = {0};
    char server_port[8] = {0};
    int ret, remaining = req->content_len;

    if (remaining >= sizeof(buf)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content too long");
        return ESP_FAIL;
    }

    ret = httpd_req_recv(req, buf, remaining);
    if (ret <= 0) {
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            httpd_resp_send_408(req);
        }
        return ESP_FAIL;
    }

    buf[ret] = '\0';

    if (!parse_form_value(buf, "serverip", server_ip, sizeof(server_ip)) ||
        !parse_form_value(buf, "port", server_port, sizeof(server_port))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid data");
        return ESP_FAIL;
    }

    char *end_ptr = NULL;
    long parsed_port = strtol(server_port, &end_ptr, 10);
    if (end_ptr == NULL || *end_ptr != '\0' || parsed_port <= 0 || parsed_port > 65535) {
        return send_config_result(req, false, "Der Minecraft-Port ist ungueltig.");
    }

    strlcpy(config.mc_server_ip, server_ip, sizeof(config.mc_server_ip));
    config.mc_server_port = (uint16_t)parsed_port;

    save_config();
    server_configured = true;

    return send_config_result(req, true,
                              "Minecraft server erfolgreich übernommen");
}

void start_webserver(void)
{
    if (server) {
        return;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;

    if (!ensure_web_fs_mounted()) {
        ESP_LOGE(TAG, "[Web] Web filesystem unavailable, server not started");
        return;
    }

    httpd_uri_t config_get = {
        .uri       = "/",
        .method    = HTTP_GET,
        .handler   = config_get_handler,
        .user_ctx  = NULL
    };

    httpd_uri_t setup_get = {
        .uri       = "/setup",
        .method    = HTTP_GET,
        .handler   = setup_page_get_handler,
        .user_ctx  = NULL
    };

    httpd_uri_t wifi_post = {
        .uri       = "/wifi",
        .method    = HTTP_POST,
        .handler   = wifi_post_handler,
        .user_ctx  = NULL
    };

    httpd_uri_t minecraft_post = {
        .uri       = "/minecraft",
        .method    = HTTP_POST,
        .handler   = minecraft_post_handler,
        .user_ctx  = NULL
    };

    // Catch-all handler for captive portal
    httpd_uri_t captive_portal = {
        .uri       = "/*",
        .method    = HTTP_GET,
        .handler   = captive_portal_handler,
        .user_ctx  = NULL
    };

    ESP_ERROR_CHECK(httpd_start(&server, &config));
    httpd_register_uri_handler(server, &config_get);
    httpd_register_uri_handler(server, &setup_get);
    httpd_register_uri_handler(server, &wifi_post);
    httpd_register_uri_handler(server, &minecraft_post);
    httpd_register_uri_handler(server, &captive_portal);

    ESP_LOGI(TAG, "HTTP server started");
}

void stop_webserver(void)
{
    stop_dns_server();

    if (server) {
        httpd_stop(server);
        server = NULL;
    }
}

// Captive portal catch-all handler for any other URI
static esp_err_t captive_portal_handler(httpd_req_t *req)
{
    if (classify_request_source(req) == REQUEST_SOURCE_AP) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }

    return serve_page_for_request(req);
}

// DNS server task - responds to all DNS queries with device IP
static void dns_server_task(void *pvParameters)
{
    const uint16_t dns_port = 53;
    struct sockaddr_in server_addr, client_addr;
    int server_sock;
    uint8_t buf[256];
    socklen_t client_addr_len;

    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(dns_port);

    server_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (server_sock < 0) {
        ESP_LOGE(TAG, "Unable to create DNS socket");
        dns_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct timeval timeout = {
        .tv_sec = 1,
        .tv_usec = 0,
    };
    setsockopt(server_sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    dns_server_sock = server_sock;

    if (bind(server_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGE(TAG, "Unable to bind DNS socket");
        close(server_sock);
        dns_server_sock = -1;
        dns_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "DNS server started on port 53");

    while (1) {
        if (ulTaskNotifyTake(pdTRUE, 0) > 0) {
            break;
        }

        client_addr_len = sizeof(client_addr);
        int recv_len = recvfrom(server_sock, buf, sizeof(buf), 0,
                                (struct sockaddr *)&client_addr, &client_addr_len);

        if (recv_len <= 0) {
            if (ulTaskNotifyTake(pdTRUE, 0) > 0 || dns_server_sock < 0) {
                break;
            }
            continue;
        }

        // Simple DNS response: always return device IP (192.168.4.1)
        // This is a simplified implementation - respond with device IP for any query
        uint8_t response[512];
        memcpy(response, buf, recv_len);

        // DNS header manipulation (simplified)
        // Set response flag (bit 15), clear recursion desired
        response[2] |= 0x80;  // QR = 1 (response)
        response[3] |= 0x00;  // Set standard response

        // For this captive portal, we'll craft a simple response
        // Response with A record pointing to 192.168.4.1
        int response_len = recv_len + 16;
        if (response_len <= sizeof(response)) {
            // Add answer section (simplified)
            response[6] = 0x00;
            response[7] = 0x01;  // 1 answer
            response[8] = 0x00;
            response[9] = 0x00;
            response[10] = 0x00;
            response[11] = 0x00;

            // Send response with device IP
            sendto(server_sock, response, recv_len + 16, 0,
                   (struct sockaddr *)&client_addr, client_addr_len);
        }
    }

    if (dns_server_sock == server_sock) {
        dns_server_sock = -1;
    }
    close(server_sock);
    dns_task_handle = NULL;
    vTaskDelete(NULL);
}

static void start_dns_server(void)
{
    if (dns_task_handle != NULL) {
        return;
    }

    xTaskCreate(&dns_server_task, "dns_server", 4096, NULL, 5, &dns_task_handle);
}

static void stop_dns_server(void)
{
    if (dns_task_handle == NULL) {
        return;
    }

    xTaskNotifyGive(dns_task_handle);
    if (dns_server_sock >= 0) {
        close(dns_server_sock);
        dns_server_sock = -1;
    }
}

void load_config(void)
{
    nvs_handle_t nvs_handle;
    memset(&config, 0, sizeof(config));
    esp_err_t ret = nvs_open("config", NVS_READONLY, &nvs_handle);
    if (ret == ESP_OK) {
        size_t len = sizeof(config.wifi_ssid);
        nvs_get_str(nvs_handle, "wifi_ssid", config.wifi_ssid, &len);
        len = sizeof(config.wifi_pass);
        nvs_get_str(nvs_handle, "wifi_pass", config.wifi_pass, &len);
        len = sizeof(config.mc_server_ip);
        nvs_get_str(nvs_handle, "mc_server_ip", config.mc_server_ip, &len);
        nvs_get_u16(nvs_handle, "mc_server_port", &config.mc_server_port);
        nvs_close(nvs_handle);

        if (strlen(config.wifi_ssid) > 0) {
            wifi_configured = true;
        }
        if (strlen(config.mc_server_ip) > 0) {
            server_configured = true;
        }
    }
}

void save_config(void)
{
    nvs_handle_t nvs_handle;
    ESP_ERROR_CHECK(nvs_open("config", NVS_READWRITE, &nvs_handle));
    ESP_ERROR_CHECK(nvs_set_str(nvs_handle, "wifi_ssid", config.wifi_ssid));
    ESP_ERROR_CHECK(nvs_set_str(nvs_handle, "wifi_pass", config.wifi_pass));
    ESP_ERROR_CHECK(nvs_set_str(nvs_handle, "mc_server_ip", config.mc_server_ip));
    ESP_ERROR_CHECK(nvs_set_u16(nvs_handle, "mc_server_port", config.mc_server_port));
    ESP_ERROR_CHECK(nvs_commit(nvs_handle));
    nvs_close(nvs_handle);
}