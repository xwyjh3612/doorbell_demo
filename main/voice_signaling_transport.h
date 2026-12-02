#pragma once

#include "sdkconfig.h"
#if CONFIG_VOICE_WIFI_TRANSPORT
#include "mqtt.h"
namespace VoiceSignaling {
Mqtt *GetMqttInstance();
bool SignalingAvailable();
bool Start();
}
#else
#include "network_4g.h"
namespace VoiceSignaling = Network4g;
#endif
