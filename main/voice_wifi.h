#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t voice_wifi_start(void);
void voice_wifi_request_setup(void);
void voice_wifi_setup_key_init(void);
bool voice_wifi_ready(void);
uint32_t voice_wifi_ipv4(void); // network byte order, zero while offline
unsigned voice_wifi_link_epoch(void);

#ifdef __cplusplus
}
#include <string>
void voice_wifi_ble_window(bool open);
void voice_wifi_ble_new_link();
std::string voice_wifi_ble_read();
bool voice_wifi_ble_write(const std::string& message);
std::string voice_wifi_ble_session_read();
bool voice_wifi_ble_session_write(const std::string& message);
#endif
