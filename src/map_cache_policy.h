#pragma once

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace RadarMap {
namespace CachePolicy {

static constexpr uint32_t MAX_LIFETIME_SECONDS = 30U * 24U * 60U * 60U;
static constexpr uint32_t DEFAULT_LIFETIME_SECONDS = MAX_LIFETIME_SECONDS;

struct ResponsePolicy {
    bool storeAllowed = true;
    uint32_t lifetimeSeconds = DEFAULT_LIFETIME_SECONDS;
};

inline bool equalsIgnoreCase(const char *first, size_t firstLength, const char *second) {
    size_t secondLength = strlen(second);
    if (firstLength != secondLength) return false;
    for (size_t i = 0; i < firstLength; i++) {
        if (tolower(static_cast<unsigned char>(first[i])) !=
            tolower(static_cast<unsigned char>(second[i]))) {
            return false;
        }
    }
    return true;
}

inline ResponsePolicy responsePolicy(const char *cacheControl, uint32_t responseAgeSeconds = 0) {
    ResponsePolicy policy;
    (void)responseAgeSeconds;
    if (cacheControl == nullptr || cacheControl[0] == '\0') {
        return policy;
    }

    const char *cursor = cacheControl;
    while (*cursor != '\0') {
        while (*cursor == ',' || isspace(static_cast<unsigned char>(*cursor))) cursor++;
        const char *end = cursor;
        while (*end != '\0' && *end != ',') end++;

        const char *tokenEnd = end;
        while (tokenEnd > cursor && isspace(static_cast<unsigned char>(tokenEnd[-1]))) tokenEnd--;
        const char *equals = static_cast<const char *>(memchr(cursor, '=', tokenEnd - cursor));
        const char *nameEnd = equals != nullptr ? equals : tokenEnd;
        while (nameEnd > cursor && isspace(static_cast<unsigned char>(nameEnd[-1]))) nameEnd--;

        if (equalsIgnoreCase(cursor, static_cast<size_t>(nameEnd - cursor), "no-store")) {
            policy.storeAllowed = false;
            policy.lifetimeSeconds = 0;
            return policy;
        }
        cursor = end;
    }
    return policy;
}

inline bool clockIsValid(uint64_t epochSeconds) {
    // 2025-01-01 UTC. A freshly booted ESP32 starts near the Unix epoch.
    return epochSeconds >= 1735689600ULL;
}

inline bool isFresh(uint64_t now, uint64_t expiresAt) {
    return clockIsValid(now) && expiresAt > now;
}

} // namespace CachePolicy
} // namespace RadarMap
