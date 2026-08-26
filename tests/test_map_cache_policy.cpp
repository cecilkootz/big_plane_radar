#include "map_cache_policy.h"

#include <stdio.h>
#include <stdlib.h>

using RadarMap::CachePolicy::DEFAULT_LIFETIME_SECONDS;
using RadarMap::CachePolicy::MAX_LIFETIME_SECONDS;
using RadarMap::CachePolicy::clockIsValid;
using RadarMap::CachePolicy::isFresh;
using RadarMap::CachePolicy::responsePolicy;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static void testDefaultLifetime() {
    CHECK(responsePolicy(nullptr).lifetimeSeconds == DEFAULT_LIFETIME_SECONDS);
    CHECK(responsePolicy("").lifetimeSeconds == DEFAULT_LIFETIME_SECONDS);
    CHECK(responsePolicy("public").lifetimeSeconds == DEFAULT_LIFETIME_SECONDS);
}

static void testMaxAgeAndAge() {
    auto policy = responsePolicy("public, max-age=2592000", 120);
    CHECK(policy.storeAllowed);
    CHECK(policy.lifetimeSeconds == MAX_LIFETIME_SECONDS);

    policy = responsePolicy("max-age=31536000");
    CHECK(policy.lifetimeSeconds == MAX_LIFETIME_SECONDS);

    policy = responsePolicy("MAX-AGE = 60", 60);
    CHECK(policy.lifetimeSeconds == MAX_LIFETIME_SECONDS);
}

static void testRevalidationDirectives() {
    auto policy = responsePolicy("private, no-cache, max-age=3600");
    CHECK(policy.storeAllowed);
    CHECK(policy.lifetimeSeconds == MAX_LIFETIME_SECONDS);

    policy = responsePolicy("max-age=3600, no-store");
    CHECK(!policy.storeAllowed);
    CHECK(policy.lifetimeSeconds == 0);
}

static void testClockFreshness() {
    CHECK(!clockIsValid(100));
    CHECK(clockIsValid(1735689600ULL));
    CHECK(isFresh(1735689600ULL, 1735689601ULL));
    CHECK(!isFresh(1735689600ULL, 1735689600ULL));
    CHECK(!isFresh(100, 1735689601ULL));
}

int main() {
    testDefaultLifetime();
    testMaxAgeAndAge();
    testRevalidationDirectives();
    testClockFreshness();
    printf("map cache policy tests passed\n");
    return 0;
}
