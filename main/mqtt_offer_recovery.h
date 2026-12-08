#pragma once

#include <cstring>
#include <string>
#include "cJSON.h"

inline cJSON *parse_complete_mqtt_json(const std::string &payload)
{
    const char *end = nullptr;
    cJSON *json = cJSON_ParseWithLengthOpts(payload.c_str(), payload.size() + 1, &end, true);
    if (json && end != payload.c_str() + payload.size()) {
        cJSON_Delete(json);
        return nullptr;
    }
    return json;
}

// ML307 publish URCs have no fragment offset. Recover only the observed case:
// a complete offer whose opening fragment was appended after its closing brace.
inline cJSON *recover_ml307_offer(const std::string &payload, const char *device_id,
                                 std::string &ordered)
{
    constexpr size_t fragment_limit = 512;
    if (payload.size() <= fragment_limit || payload.size() > 8192 || payload.front() == '{' ||
        payload.find('\0') != std::string::npos || payload.find("\\u0000") != std::string::npos) {
        return nullptr;
    }
    const auto boundary = payload.find("}{");
    if (boundary == std::string::npos || payload.size() - boundary - 1 > fragment_limit ||
        payload.find("}{", boundary + 1) != std::string::npos) {
        return nullptr;
    }
    ordered.assign(payload, boundary + 1, std::string::npos);
    ordered.append(payload, 0, boundary + 1);
    cJSON *json = parse_complete_mqtt_json(ordered);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        return nullptr;
    }
    const auto *type = cJSON_GetObjectItemCaseSensitive(json, "type");
    const auto *target = cJSON_GetObjectItemCaseSensitive(json, "target");
    const auto *from = cJSON_GetObjectItemCaseSensitive(json, "from");
    const auto *timestamp = cJSON_GetObjectItemCaseSensitive(json, "timestamp");
    const auto *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    const auto *sdp = cJSON_GetObjectItemCaseSensitive(json, "sdp");
    const auto *valid = cJSON_GetObjectItemCaseSensitive(json, "valid");
    const auto *call_id = cJSON_GetObjectItemCaseSensitive(json, "callId");
    // Require the known envelope, including both identical copies of the SDP.
    // The member count also excludes duplicate or differently cased fields.
    if (cJSON_GetArraySize(json) == (call_id ? 8 : 7) && (!call_id || cJSON_IsString(call_id)) &&
        cJSON_IsString(type) && strcmp(type->valuestring, "offer") == 0 &&
        cJSON_IsString(target) && strcmp(target->valuestring, device_id) == 0 &&
        cJSON_IsString(from) && from->valuestring[0] &&
        cJSON_IsNumber(timestamp) && timestamp->valuedouble > 0 && cJSON_IsTrue(valid) &&
        cJSON_IsString(data) && cJSON_IsString(sdp) &&
        strncmp(data->valuestring, "v=0\r\n", 5) == 0 &&
        strcmp(data->valuestring, sdp->valuestring) == 0) {
        return json;
    }
    cJSON_Delete(json);
    return nullptr;
}
