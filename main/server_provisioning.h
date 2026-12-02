#pragma once
#include <stdbool.h>
#ifdef __cplusplus
#include "mqtt.h"
#include <string>
struct VoiceServerRecord { char active[64]; char previous[64]; };
VoiceServerRecord voice_server_records();
bool voice_server_save(const std::string& host);
std::string voice_server_take_candidate();
bool voice_server_verify(Mqtt& mqtt,const std::string& host);
bool voice_server_management_message(const std::string& topic,const std::string& payload);
void voice_server_setup();
bool voice_server_managed();
void voice_server_status(const char* status);
void voice_server_publish_result(Mqtt& mqtt);
void voice_server_ble_tick(bool automatic);
void voice_server_ble_prepare();
void voice_server_ble_finish();
extern "C" {
#endif
void voice_server_request_local(void);
bool voice_server_local_available(void);
#ifdef __cplusplus
}
#endif
