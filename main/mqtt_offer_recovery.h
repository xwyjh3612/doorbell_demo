#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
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

inline bool has_ml307_offer_envelope(const cJSON *json, const char *device_id)
{
    if (!cJSON_IsObject(json)) return false;
    const auto *type = cJSON_GetObjectItemCaseSensitive(json, "type");
    const auto *target = cJSON_GetObjectItemCaseSensitive(json, "target");
    const auto *from = cJSON_GetObjectItemCaseSensitive(json, "from");
    const auto *timestamp = cJSON_GetObjectItemCaseSensitive(json, "timestamp");
    const auto *valid = cJSON_GetObjectItemCaseSensitive(json, "valid");
    const auto *call_id = cJSON_GetObjectItemCaseSensitive(json, "callId");
    // Require the known server envelope. Counting fields rejects duplicate
    // and differently cased keys before the call handler uses the object.
    return cJSON_GetArraySize(json) == (call_id ? 8 : 7) && (!call_id || cJSON_IsString(call_id)) &&
        cJSON_IsString(type) && strcmp(type->valuestring, "offer") == 0 &&
        cJSON_IsString(target) && strcmp(target->valuestring, device_id) == 0 &&
        cJSON_IsString(from) && from->valuestring[0] &&
        cJSON_IsNumber(timestamp) && timestamp->valuedouble > 0 && cJSON_IsTrue(valid) &&
        cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "data")) &&
        cJSON_IsString(cJSON_GetObjectItemCaseSensitive(json, "sdp"));
}

inline std::string_view ml307_offer_string(std::string_view object, std::string_view key)
{
    const auto key_at = object.find(key);
    if (key_at == object.npos) return {};
    const auto start = key_at + key.size();
    // The caller already parsed the object; retain the original escaping so
    // we can verify and move the actual received bytes.
    for (auto i = start; i < object.size(); ++i) {
        if (object[i] == '\\') ++i;
        else if (object[i] == '"') return object.substr(start, i - start);
    }
    return {};
}

inline bool restore_ml307_sdp_fragment(const std::string &payload, const char *device_id,
                                      size_t fragment_limit, std::string &ordered)
{
    const char *end = nullptr;
    {
        const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> prefix(
            cJSON_ParseWithLengthOpts(payload.c_str(), payload.size() + 1, &end, false), cJSON_Delete);
        if (!has_ml307_offer_envelope(prefix.get(), device_id)) return false;
    }
    const auto json_size = static_cast<size_t>(end - payload.c_str());
    const std::string_view text(payload);
    const auto trailer = text.substr(json_size);
    if (trailer.empty() || trailer.size() > fragment_limit) return false;

    const auto object = text.substr(0, json_size);
    auto shorter = ml307_offer_string(object, R"("data":")");
    auto longer = ml307_offer_string(object, R"("sdp":")");
    if (!shorter.data() || !longer.data()) return false;
    if (shorter.size() > longer.size()) std::swap(shorter, longer);
    if (shorter.size() + trailer.size() != longer.size()) return false;

    // Find a gap where inserting the trailer makes the two escaped copies
    // identical. Every equivalent gap produces the same reconstructed bytes.
    const auto last = std::mismatch(shorter.begin(), shorter.end(), longer.begin()).first - shorter.begin();
    const auto first = std::mismatch(shorter.rbegin(), shorter.rend(), longer.rbegin()).first.base() - shorter.begin();
    const auto gap = longer.find(trailer, first);
    if (gap > static_cast<size_t>(last)) return false;
    const size_t at = (shorter.data() - text.data()) + gap;
    ordered.assign(text.substr(0, at));
    ordered.append(trailer);
    ordered.append(text.substr(at, json_size - at));
    return true;
}

// ML307 publish URCs have no fragment offset. Recover one fragment that was
// appended after the JSON: either the opening fragment or part of one SDP copy.
inline cJSON *recover_ml307_offer(const std::string &payload, const char *device_id,
                                 std::string &ordered)
{
    constexpr size_t fragment_limit = 512;
    if (payload.size() <= fragment_limit || payload.size() > 8192 ||
        payload.find('\0') != std::string::npos || payload.find("\\u0000") != std::string::npos) {
        return nullptr;
    }
    if (payload.front() == '{') {
        if (!restore_ml307_sdp_fragment(payload, device_id, fragment_limit, ordered)) return nullptr;
    } else {
        const auto boundary = payload.find("}{");
        if (boundary == payload.npos || payload.size() - boundary - 1 > fragment_limit ||
            payload.find("}{", boundary + 1) != payload.npos) {
            return nullptr;
        }
        ordered.assign(payload, boundary + 1, payload.npos);
        ordered.append(payload, 0, boundary + 1);
    }
    cJSON *json = parse_complete_mqtt_json(ordered);
    if (has_ml307_offer_envelope(json, device_id)) {
        const auto *data = cJSON_GetObjectItemCaseSensitive(json, "data")->valuestring;
        const auto *sdp = cJSON_GetObjectItemCaseSensitive(json, "sdp")->valuestring;
        if (strncmp(data, "v=0\r\n", 5) == 0 && strcmp(data, sdp) == 0) return json;
    }
    cJSON_Delete(json);
    return nullptr;
}
