#pragma once

#include <cstring>
#include <memory>
#include <string>
#include <vector>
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

inline bool is_ml307_recovered_offer(const cJSON *json, const char *device_id)
{
    if (!cJSON_IsObject(json)) return false;
    const auto *type = cJSON_GetObjectItemCaseSensitive(json, "type");
    const auto *target = cJSON_GetObjectItemCaseSensitive(json, "target");
    const auto *from = cJSON_GetObjectItemCaseSensitive(json, "from");
    const auto *timestamp = cJSON_GetObjectItemCaseSensitive(json, "timestamp");
    const auto *valid = cJSON_GetObjectItemCaseSensitive(json, "valid");
    const auto *call_id = cJSON_GetObjectItemCaseSensitive(json, "callId");
    const auto *data = cJSON_GetObjectItemCaseSensitive(json, "data");
    const auto *sdp = cJSON_GetObjectItemCaseSensitive(json, "sdp");
    // Require the known server envelope. Counting fields rejects duplicate
    // and differently cased keys before the call handler uses the object.
    return cJSON_GetArraySize(json) == (call_id ? 8 : 7) && (!call_id || cJSON_IsString(call_id)) &&
        cJSON_IsString(type) && strcmp(type->valuestring, "offer") == 0 &&
        cJSON_IsString(target) && strcmp(target->valuestring, device_id) == 0 &&
        cJSON_IsString(from) && from->valuestring[0] &&
        cJSON_IsNumber(timestamp) && timestamp->valuedouble > 0 && cJSON_IsTrue(valid) &&
        cJSON_IsString(data) && cJSON_IsString(sdp) &&
        strncmp(data->valuestring, "v=0\r\n", 5) == 0 && strcmp(data->valuestring, sdp->valuestring) == 0;
}

// The modem supplies fragment lengths, but no offset in the original payload.
// Try the last fragment at the recorded boundaries only. It may span JSON fields.
inline cJSON *recover_ml307_offer(const std::string &payload, const std::vector<std::size_t> &fragments,
                                 const char *device_id, std::string &ordered)
{
    constexpr size_t fragment_limit = 512;
    if (payload.size() <= fragment_limit || payload.size() > 8192 ||
        fragments.size() < 2 || fragments.size() > 32 || fragments.front() != 0 ||
        payload.find('\0') != std::string::npos || payload.find("\\u0000") != std::string::npos) {
        return nullptr;
    }
    const size_t late = fragments.back();
    if (!late || late >= payload.size() || payload.size() - late > fragment_limit || payload[late - 1] != '}') {
        return nullptr;
    }
    for (size_t i = 1; i < fragments.size(); ++i) {
        if (fragments[i] <= fragments[i - 1]) return nullptr;
    }

    using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
    if (payload.front() == '{') {
        // A complete, intact offer followed by extra bytes is not a reorder.
        const Json prefix(parse_complete_mqtt_json(payload.substr(0, late)), cJSON_Delete);
        if (is_ml307_recovered_offer(prefix.get(), device_id)) return nullptr;
    }

    Json recovered(nullptr, cJSON_Delete);
    std::string candidate;
    candidate.reserve(payload.size());
    for (size_t at : fragments) {
        if (at == late) break;
        if ((at == 0 ? payload[late] : payload.front()) != '{') continue;
        candidate.assign(payload, 0, at);
        candidate.append(payload, late, payload.npos);
        candidate.append(payload, at, late - at);
        Json json(parse_complete_mqtt_json(candidate), cJSON_Delete);
        if (!is_ml307_recovered_offer(json.get(), device_id)) continue;
        if (recovered && ordered != candidate) return nullptr;  // Two different valid messages are ambiguous.
        if (!recovered) {
            ordered = candidate;
            recovered = std::move(json);
        }
    }
    return recovered.release();
}
