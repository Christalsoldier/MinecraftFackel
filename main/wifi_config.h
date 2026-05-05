#ifndef WIFI_CONFIG_H
#define WIFI_CONFIG_H

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

// Configuration structure
typedef struct {
    char wifi_ssid[32];
    char wifi_pass[64];
    char mc_server_ip[64];
    uint16_t mc_server_port;
} config_t;

// Global variables
extern config_t config;
extern bool wifi_configured;
extern bool wifi_connected;
extern bool server_configured;

// Function declarations
void wifi_init_subsystem(void);    // Initialize WiFi subsystem (call once)
void wifi_start_ap(void);          // Start AP mode (hotspot)
void wifi_stop_ap(void);           // Stop AP mode while keeping STA active
void wifi_enter_ap_mode(void);     // Open hotspot and disconnect STA
bool wifi_connect_sta(void);       // Connect to WiFi via STA mode
esp_err_t config_get_handler(httpd_req_t *req);
esp_err_t config_post_handler(httpd_req_t *req);
void start_webserver(void);
void stop_webserver(void);
void load_config(void);
void save_config(void);

#endif // WIFI_CONFIG_H