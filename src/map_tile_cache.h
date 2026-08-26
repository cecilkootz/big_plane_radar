#pragma once

#include <Arduino.h>

namespace RadarMap {

struct TileCacheMetadata {
    uint64_t storedAt = 0;
    uint64_t expiresAt = 0;
    String etag;
    String lastModified;
};

class TileCache {
public:
    bool begin();
    void end();
    bool isAvailable() const { return _available; }
    bool syncClock(uint32_t timeoutMs = 10000);
    bool syncClockFromHttpDate(const String &httpDate);
    uint64_t now() const;
    bool hasValidClock() const;

    bool lookup(int zoom, int tileX, int tileY, TileCacheMetadata &metadata);
    bool read(
        int zoom,
        int tileX,
        int tileY,
        size_t maximumBytes,
        uint8_t *&data,
        size_t &size
    );
    bool store(
        int zoom,
        int tileX,
        int tileY,
        const uint8_t *data,
        size_t size,
        const TileCacheMetadata &metadata
    );
    bool updateMetadata(
        int zoom,
        int tileX,
        int tileY,
        const TileCacheMetadata &metadata
    );
    void remove(int zoom, int tileX, int tileY);

    uint64_t cardBytes() const { return _cardBytes; }
    uint64_t cachedBytes() const { return _cachedBytes; }

private:
    static constexpr uint64_t MAX_CACHE_BYTES = 95ULL * 1024ULL * 1024ULL;
    bool _available = false;
    uint64_t _cardBytes = 0;
    uint64_t _cachedBytes = 0;

    bool tilePath(int zoom, int tileX, int tileY, char *out, size_t outSize) const;
    bool ensureTileDirectory(int zoom, int tileX);
    bool readMetadataFile(const char *path, TileCacheMetadata &metadata);
    bool writeMetadataFile(const char *path, const TileCacheMetadata &metadata);
    bool replaceFile(const char *path, const uint8_t *data, size_t size);
    bool recoverBackup(const char *path);
    uint64_t countCachedBytes(const char *path);
};

extern TileCache tileCache;

} // namespace RadarMap
