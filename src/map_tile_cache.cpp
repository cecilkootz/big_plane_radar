#include "map_tile_cache.h"

#include "app_log.h"
#include "map_cache_policy.h"

#include <FS.h>
#include <SD_MMC.h>
#include <algorithm>
#include <esp_heap_caps.h>
#include <sys/time.h>
#include <time.h>

namespace RadarMap {

static constexpr char CACHE_ROOT[] = "/plane-radar/maps/stadia/alidade_smooth_dark/v1";
static constexpr int SD_CLK = 12;
static constexpr int SD_CMD = 11;
static constexpr int SD_D0 = 13;

TileCache tileCache;

static String sanitizedMetadataValue(const String &value) {
    String result = value;
    result.replace("\r", " ");
    result.replace("\n", " ");
    return result;
}

bool TileCache::begin() {
    if (_available) return true;
    if (!SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0)) {
        RADAR_LOGE("[map-cache] SDMMC pin configuration failed\n");
        return false;
    }
    // Never format automatically: a mount failure must not destroy a card that
    // happens to contain unrelated user files.
    if (!SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_HIGHSPEED, 2)) {
        RADAR_LOGI("[map-cache] no mountable FAT card found\n");
        return false;
    }
    if (SD_MMC.cardType() == CARD_NONE) {
        RADAR_LOGI("[map-cache] SDMMC mounted without a card\n");
        SD_MMC.end();
        return false;
    }

    static constexpr const char *DIRECTORIES[] = {
        "/plane-radar",
        "/plane-radar/maps",
        "/plane-radar/maps/stadia",
        "/plane-radar/maps/stadia/alidade_smooth_dark",
        CACHE_ROOT,
    };
    for (const char *directory : DIRECTORIES) {
        if (!SD_MMC.exists(directory) && !SD_MMC.mkdir(directory)) {
            RADAR_LOGE("[map-cache] unable to create %s\n", directory);
            SD_MMC.end();
            return false;
        }
    }

    _available = true;
    _cardBytes = SD_MMC.cardSize();
    _cachedBytes = countCachedBytes(CACHE_ROOT);
    RADAR_LOGI(
        "[map-cache] FAT card ready card_mb=%llu cache_kb=%llu limit_mb=%llu\n",
        _cardBytes / (1024ULL * 1024ULL),
        _cachedBytes / 1024ULL,
        MAX_CACHE_BYTES / (1024ULL * 1024ULL)
    );
    return true;
}

void TileCache::end() {
    if (!_available) return;
    SD_MMC.end();
    _available = false;
    RADAR_LOGI("[map-cache] TF card unmounted after preload\n");
}

uint64_t TileCache::now() const {
    time_t current = time(nullptr);
    return current > 0 ? static_cast<uint64_t>(current) : 0;
}

bool TileCache::hasValidClock() const {
    return CachePolicy::clockIsValid(now());
}

bool TileCache::syncClock(uint32_t timeoutMs) {
    if (hasValidClock()) return true;
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
    uint32_t startedMs = millis();
    while (!hasValidClock() && millis() - startedMs < timeoutMs) {
        delay(50);
    }
    RADAR_LOGI("[map-cache] UTC clock %s epoch=%llu\n",
               hasValidClock() ? "ready" : "unavailable",
               now());
    return hasValidClock();
}

bool TileCache::syncClockFromHttpDate(const String &httpDate) {
    if (hasValidClock()) return true;
    struct tm parsed = {};
    char *end = strptime(httpDate.c_str(), "%a, %d %b %Y %H:%M:%S GMT", &parsed);
    if (end == nullptr || *end != '\0') return false;
    // configTime() uses UTC for this device, so mktime() converts the parsed
    // GMT response without a local-time offset. timegm() is not exposed by the
    // Arduino ESP32 toolchain.
    parsed.tm_isdst = 0;
    time_t epoch = mktime(&parsed);
    if (!CachePolicy::clockIsValid(static_cast<uint64_t>(epoch))) return false;
    struct timeval value = {epoch, 0};
    if (settimeofday(&value, nullptr) != 0) return false;
    RADAR_LOGI("[map-cache] UTC clock set from tile response epoch=%llu\n", now());
    return true;
}

bool TileCache::tilePath(
    int zoom,
    int tileX,
    int tileY,
    char *out,
    size_t outSize
) const {
    int written = snprintf(out, outSize, "%s/%d/%d/%d.png", CACHE_ROOT, zoom, tileX, tileY);
    return written > 0 && static_cast<size_t>(written) < outSize;
}

bool TileCache::ensureTileDirectory(int zoom, int tileX) {
    char zoomDirectory[128];
    char tileDirectory[144];
    int zoomWritten = snprintf(zoomDirectory, sizeof(zoomDirectory), "%s/%d", CACHE_ROOT, zoom);
    int tileWritten = snprintf(tileDirectory, sizeof(tileDirectory), "%s/%d", zoomDirectory, tileX);
    if (zoomWritten <= 0 || static_cast<size_t>(zoomWritten) >= sizeof(zoomDirectory) ||
        tileWritten <= 0 || static_cast<size_t>(tileWritten) >= sizeof(tileDirectory)) {
        return false;
    }
    return (SD_MMC.exists(zoomDirectory) || SD_MMC.mkdir(zoomDirectory)) &&
           (SD_MMC.exists(tileDirectory) || SD_MMC.mkdir(tileDirectory));
}

bool TileCache::recoverBackup(const char *path) {
    if (SD_MMC.exists(path)) return true;
    String backup = String(path) + F(".bak");
    return SD_MMC.exists(backup) && SD_MMC.rename(backup, path);
}

bool TileCache::readMetadataFile(const char *path, TileCacheMetadata &metadata) {
    File file = SD_MMC.open(path, FILE_READ);
    if (!file) return false;
    bool versionOk = false;
    while (file.available()) {
        String line = file.readStringUntil('\n');
        line.trim();
        int separator = line.indexOf('=');
        if (separator <= 0) continue;
        String key = line.substring(0, separator);
        String value = line.substring(separator + 1);
        if (key == F("version")) {
            versionOk = value == F("1");
        } else if (key == F("stored")) {
            metadata.storedAt = strtoull(value.c_str(), nullptr, 10);
        } else if (key == F("expires")) {
            metadata.expiresAt = strtoull(value.c_str(), nullptr, 10);
        } else if (key == F("etag")) {
            metadata.etag = value;
        } else if (key == F("last_modified")) {
            metadata.lastModified = value;
        }
    }
    file.close();
    return versionOk;
}

bool TileCache::lookup(int zoom, int tileX, int tileY, TileCacheMetadata &metadata) {
    metadata = TileCacheMetadata{};
    if (!_available) return false;
    char path[160];
    if (!tilePath(zoom, tileX, tileY, path, sizeof(path)) || !recoverBackup(path)) {
        return false;
    }
    String metadataPath = String(path) + F(".meta");
    recoverBackup(metadataPath.c_str());
    readMetadataFile(metadataPath.c_str(), metadata);
    if (hasValidClock()) {
        uint64_t current = now();
        if (!CachePolicy::clockIsValid(metadata.storedAt)) {
            metadata.storedAt = current;
        }
        uint64_t thirtyDayExpiry =
            metadata.storedAt + CachePolicy::DEFAULT_LIFETIME_SECONDS;
        if (metadata.expiresAt != thirtyDayExpiry) {
            metadata.expiresAt = thirtyDayExpiry;
            writeMetadataFile(metadataPath.c_str(), metadata);
        }
    }
    return true;
}

bool TileCache::read(
    int zoom,
    int tileX,
    int tileY,
    size_t maximumBytes,
    uint8_t *&data,
    size_t &size
) {
    data = nullptr;
    size = 0;
    if (!_available) return false;
    char path[160];
    if (!tilePath(zoom, tileX, tileY, path, sizeof(path)) || !recoverBackup(path)) {
        return false;
    }
    File file = SD_MMC.open(path, FILE_READ);
    if (!file) return false;
    size_t fileSize = file.size();
    if (fileSize < 20 || fileSize > maximumBytes) {
        RADAR_LOGE("[map-cache] invalid cached tile size=%u path=%s\n",
                   static_cast<unsigned>(fileSize), path);
        file.close();
        return false;
    }
    auto *buffer = static_cast<uint8_t *>(heap_caps_malloc(
        fileSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buffer == nullptr) {
        file.close();
        return false;
    }
    size_t received = file.read(buffer, fileSize);
    file.close();
    bool pngEnvelope = received == fileSize && fileSize >= 20 &&
        memcmp(buffer, "\x89PNG\r\n\x1a\n", 8) == 0 &&
        memcmp(buffer + fileSize - 12, "\x00\x00\x00\x00IEND", 8) == 0;
    if (!pngEnvelope) {
        RADAR_LOGE("[map-cache] incomplete cached PNG path=%s bytes=%u/%u\n",
                   path,
                   static_cast<unsigned>(received),
                   static_cast<unsigned>(fileSize));
        heap_caps_free(buffer);
        return false;
    }
    data = buffer;
    size = fileSize;
    return true;
}

bool TileCache::replaceFile(const char *path, const uint8_t *data, size_t size) {
    String temporary = String(path) + F(".tmp");
    String backup = String(path) + F(".bak");
    if (SD_MMC.exists(temporary)) SD_MMC.remove(temporary);
    File file = SD_MMC.open(temporary, FILE_WRITE);
    if (!file) return false;
    size_t written = file.write(data, size);
    file.flush();
    file.close();
    if (written != size) {
        if (SD_MMC.exists(temporary)) SD_MMC.remove(temporary);
        return false;
    }

    if (SD_MMC.exists(backup)) SD_MMC.remove(backup);
    bool hadOriginal = SD_MMC.exists(path);
    if (hadOriginal && !SD_MMC.rename(path, backup)) {
        if (SD_MMC.exists(temporary)) SD_MMC.remove(temporary);
        return false;
    }
    if (!SD_MMC.rename(temporary, path)) {
        if (hadOriginal) SD_MMC.rename(backup, path);
        if (SD_MMC.exists(temporary)) SD_MMC.remove(temporary);
        return false;
    }
    if (SD_MMC.exists(backup)) SD_MMC.remove(backup);
    return true;
}

bool TileCache::writeMetadataFile(const char *path, const TileCacheMetadata &metadata) {
    String contents;
    contents.reserve(128 + metadata.etag.length() + metadata.lastModified.length());
    contents += F("version=1\nstored=");
    contents += String(static_cast<unsigned long long>(metadata.storedAt));
    contents += F("\nexpires=");
    contents += String(static_cast<unsigned long long>(metadata.expiresAt));
    contents += F("\netag=");
    contents += sanitizedMetadataValue(metadata.etag);
    contents += F("\nlast_modified=");
    contents += sanitizedMetadataValue(metadata.lastModified);
    contents += '\n';
    return replaceFile(
        path,
        reinterpret_cast<const uint8_t *>(contents.c_str()),
        contents.length()
    );
}

bool TileCache::store(
    int zoom,
    int tileX,
    int tileY,
    const uint8_t *data,
    size_t size,
    const TileCacheMetadata &metadata
) {
    if (!_available || data == nullptr || size == 0 || !ensureTileDirectory(zoom, tileX)) {
        return false;
    }
    char path[160];
    if (!tilePath(zoom, tileX, tileY, path, sizeof(path))) return false;

    uint64_t previousSize = 0;
    if (SD_MMC.exists(path)) {
        File previous = SD_MMC.open(path, FILE_READ);
        if (previous) {
            previousSize = previous.size();
            previous.close();
        }
    }
    uint64_t projected = _cachedBytes - std::min(_cachedBytes, previousSize) + size;
    if (projected > MAX_CACHE_BYTES) {
        RADAR_LOGE("[map-cache] cache limit reached bytes=%llu requested=%u\n",
                   _cachedBytes,
                   static_cast<unsigned>(size));
        return false;
    }
    if (!replaceFile(path, data, size)) {
        RADAR_LOGE("[map-cache] tile write failed path=%s\n", path);
        return false;
    }
    _cachedBytes = projected;
    String metadataPath = String(path) + F(".meta");
    if (!writeMetadataFile(metadataPath.c_str(), metadata)) {
        RADAR_LOGE("[map-cache] metadata write failed path=%s\n", metadataPath.c_str());
    }
    return true;
}

bool TileCache::updateMetadata(
    int zoom,
    int tileX,
    int tileY,
    const TileCacheMetadata &metadata
) {
    if (!_available) return false;
    char path[160];
    if (!tilePath(zoom, tileX, tileY, path, sizeof(path)) || !SD_MMC.exists(path)) {
        return false;
    }
    String metadataPath = String(path) + F(".meta");
    return writeMetadataFile(metadataPath.c_str(), metadata);
}

void TileCache::remove(int zoom, int tileX, int tileY) {
    if (!_available) return;
    char path[160];
    if (!tilePath(zoom, tileX, tileY, path, sizeof(path))) return;
    File existing = SD_MMC.open(path, FILE_READ);
    uint64_t previousSize = 0;
    if (existing) {
        previousSize = existing.size();
        existing.close();
    }
    String temporary = String(path) + F(".tmp");
    String backup = String(path) + F(".bak");
    String metadata = String(path) + F(".meta");
    String metadataTemporary = metadata + F(".tmp");
    String metadataBackup = metadata + F(".bak");
    if (SD_MMC.exists(path)) SD_MMC.remove(path);
    if (SD_MMC.exists(temporary)) SD_MMC.remove(temporary);
    if (SD_MMC.exists(backup)) SD_MMC.remove(backup);
    if (SD_MMC.exists(metadata)) SD_MMC.remove(metadata);
    if (SD_MMC.exists(metadataTemporary)) SD_MMC.remove(metadataTemporary);
    if (SD_MMC.exists(metadataBackup)) SD_MMC.remove(metadataBackup);
    _cachedBytes -= std::min(_cachedBytes, previousSize);
}

uint64_t TileCache::countCachedBytes(const char *path) {
    File root = SD_MMC.open(path, FILE_READ);
    if (!root) return 0;
    if (!root.isDirectory()) {
        uint64_t bytes = String(path).endsWith(F(".png")) ? root.size() : 0;
        root.close();
        return bytes;
    }
    uint64_t bytes = 0;
    File entry = root.openNextFile();
    while (entry) {
        String entryPath = entry.path();
        bool directory = entry.isDirectory();
        uint64_t entrySize = entry.size();
        entry.close();
        if (directory) {
            bytes += countCachedBytes(entryPath.c_str());
        } else if (entryPath.endsWith(F(".png"))) {
            bytes += entrySize;
        }
        entry = root.openNextFile();
    }
    root.close();
    return bytes;
}

} // namespace RadarMap
