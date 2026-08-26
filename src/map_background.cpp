#include "map_background.h"
#include "app_log.h"
#include "map_cache_policy.h"
#include "map_geometry.h"
#include "map_tile_cache.h"

#include <HTTPClient.h>
#include <PNGdec.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <algorithm>
#include <esp_heap_caps.h>
#include <math.h>
#include <new>

namespace RadarMap {

static constexpr char STADIA_RASTER_TILE_URL[] =
    "https://tiles-eu.stadiamaps.com/tiles/alidade_smooth_dark/%d/%d/%d.png";
static constexpr uint32_t MAP_HTTP_TIMEOUT_MS = 20000;
static constexpr size_t MAP_MAX_PNG_BYTES = 256 * 1024;
static constexpr unsigned MAP_DOWNLOAD_PROGRESS_STEPS = 5;

Background background;

struct TileDecodeContext {
    PNG *decoder = nullptr;
    uint16_t *strip = nullptr;
    uint16_t *line = nullptr;
    int stripWidth = 0;
    // Source-pixel column the tile's left edge lands on. The strip starts at the
    // first sampled pixel rather than a tile boundary, so the leading tile
    // starts left of the strip and the trailing one runs past its end.
    int destinationX = 0;
};

static uint16_t interpolateRgb565(uint16_t first, uint16_t second, uint16_t weight) {
    if (weight == 0 || first == second) return first;

    uint32_t inverseWeight = 256 - weight;
    uint32_t red =
        (((first >> 11) & 0x1f) * inverseWeight +
         ((second >> 11) & 0x1f) * weight + 128) >> 8;
    uint32_t green =
        (((first >> 5) & 0x3f) * inverseWeight +
         ((second >> 5) & 0x3f) * weight + 128) >> 8;
    uint32_t blue =
        ((first & 0x1f) * inverseWeight +
         (second & 0x1f) * weight + 128) >> 8;
    return static_cast<uint16_t>((red << 11) | (green << 5) | blue);
}

static uint16_t adjustBrightnessRgb565(uint16_t pixel, uint8_t brightnessPercent) {
    if (brightnessPercent >= 100) return pixel;

    uint32_t red = (((pixel >> 11) & 0x1f) * brightnessPercent + 50) / 100;
    uint32_t green = (((pixel >> 5) & 0x3f) * brightnessPercent + 50) / 100;
    uint32_t blue = ((pixel & 0x1f) * brightnessPercent + 50) / 100;
    return static_cast<uint16_t>((red << 11) | (green << 5) | blue);
}

static void emitProgress(
    LoadProgress &progress,
    LoadPhase phase,
    LoadProgressCallback callback,
    void *context,
    const char *error = nullptr
) {
    progress.phase = phase;
    progress.error = error;
    if (callback != nullptr) {
        callback(progress, context);
    }
}

static bool readHttpBody(
    HTTPClient &http,
    uint8_t *&data,
    size_t &size,
    LoadProgress &progress,
    LoadProgressCallback callback,
    void *context,
    const char *&error
) {
    error = nullptr;
    int contentLength = http.getSize();
    if (contentLength <= 0 || static_cast<size_t>(contentLength) > MAP_MAX_PNG_BYTES) {
        RADAR_LOGE("[map] invalid tile content length=%d\n", contentLength);
        error = "INVALID CONTENT LENGTH";
        return false;
    }

    size_t completedBytes = progress.viewReceivedBytes;
    progress.totalBytes = static_cast<size_t>(contentLength);
    progress.receivedBytes = 0;
    emitProgress(progress, LoadPhase::Download, callback, context);

    data = static_cast<uint8_t *>(heap_caps_malloc(
        static_cast<size_t>(contentLength),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    ));
    if (data == nullptr) {
        RADAR_LOGE("[map] tile PNG allocation failed bytes=%d\n", contentLength);
        error = "PNG ALLOCATION FAILED";
        return false;
    }

    auto *stream = http.getStreamPtr();
    size_t received = 0;
    uint32_t lastProgressMs = millis();
    unsigned lastProgressStep = 0;
    while (received < static_cast<size_t>(contentLength)) {
        int available = stream->available();
        if (available > 0) {
            size_t requested = std::min(
                static_cast<size_t>(available),
                static_cast<size_t>(contentLength) - received
            );
            int count = stream->read(data + received, requested);
            if (count > 0) {
                received += static_cast<size_t>(count);
                lastProgressMs = millis();
                unsigned progressStep = static_cast<unsigned>(
                    (received * MAP_DOWNLOAD_PROGRESS_STEPS) /
                    static_cast<size_t>(contentLength)
                );
                if (progressStep > lastProgressStep) {
                    lastProgressStep = progressStep;
                    progress.receivedBytes = received;
                    progress.viewReceivedBytes = completedBytes + received;
                    emitProgress(progress, LoadPhase::Download, callback, context);
                }
                continue;
            }
        }
        if ((!http.connected() && stream->available() == 0) ||
            millis() - lastProgressMs >= MAP_HTTP_TIMEOUT_MS) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    if (received != static_cast<size_t>(contentLength)) {
        RADAR_LOGE("[map] short tile response bytes=%u/%d\n",
                   static_cast<unsigned>(received), contentLength);
        progress.receivedBytes = received;
        progress.viewReceivedBytes = completedBytes + received;
        error = "INCOMPLETE DOWNLOAD";
        heap_caps_free(data);
        data = nullptr;
        return false;
    }

    size = received;
    progress.receivedBytes = received;
    progress.viewReceivedBytes = completedBytes + received;
    emitProgress(progress, LoadPhase::Download, callback, context);
    return true;
}

static int drawTilePngLine(PNGDRAW *draw) {
    auto *context = static_cast<TileDecodeContext *>(draw->pUser);
    if (context == nullptr || draw->iWidth != MAP_TILE_SIZE ||
        draw->y < 0 || draw->y >= MAP_TILE_SIZE) {
        return 0;
    }

    int clipLeft = std::max(0, -context->destinationX);
    int clipRight = std::min(
        MAP_TILE_SIZE,
        context->stripWidth - context->destinationX
    );
    if (clipLeft >= clipRight) return 1;

    context->decoder->getLineAsRGB565(
        draw,
        context->line,
        PNG_RGB565_LITTLE_ENDIAN,
        0xffffffff
    );
    memcpy(
        context->strip +
            static_cast<size_t>(draw->y + 1) * context->stripWidth +
            context->destinationX + clipLeft,
        context->line + clipLeft,
        static_cast<size_t>(clipRight - clipLeft) * sizeof(uint16_t)
    );
    return 1;
}

// The boot screen is the only diagnostic most users see, so the decode failure
// detail goes there as well as to the serial log.
static char tileDecodeErrorDetail[48] = {};

// Reports what the tile actually is when the decoder rejects it: a complete PNG
// that fails to inflate points at the decoder, a body without a trailing IEND
// points at the transfer.
static void describeTileDecodeFailure(
    int result,
    const uint8_t *pngData,
    size_t pngSize,
    int zoom,
    int tileX,
    int tileY,
    int stripWidth,
    int destinationX
) {
    bool hasSignature = pngSize >= 8 &&
        memcmp(pngData, "\x89PNG\r\n\x1a\n", 8) == 0;
    bool hasEnd = pngSize >= 8 &&
        memcmp(pngData + pngSize - 8, "\x00\x00\x00\x00IEND", 8) == 0;
    unsigned width = 0;
    unsigned height = 0;
    unsigned depth = 0;
    unsigned colorType = 0;
    unsigned interlace = 0;
    if (hasSignature && pngSize >= 33) {
        for (int i = 0; i < 4; i++) {
            width = (width << 8) | pngData[16 + i];
            height = (height << 8) | pngData[20 + i];
        }
        depth = pngData[24];
        colorType = pngData[25];
        interlace = pngData[28];
    }
    snprintf(
        tileDecodeErrorDetail,
        sizeof(tileDecodeErrorDetail),
        "PNG DECODE C%d SIG%d END%d %uX%u D%u T%u",
        result,
        hasSignature ? 1 : 0,
        hasEnd ? 1 : 0,
        width,
        height,
        depth,
        colorType
    );
    RADAR_LOGE(
        "[map] tile PNG decode failed code=%d z=%d x=%d y=%d bytes=%u "
        "sig=%d iend=%d ihdr=%ux%u depth=%u color=%u interlace=%u "
        "strip=%d destx=%d free_psram=%u largest_psram=%u\n",
        result,
        zoom,
        tileX,
        tileY,
        static_cast<unsigned>(pngSize),
        hasSignature ? 1 : 0,
        hasEnd ? 1 : 0,
        width,
        height,
        depth,
        colorType,
        interlace,
        stripWidth,
        destinationX,
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
        static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM))
    );
}

static bool decodeTilePng(
    PNG *decoder,
    uint16_t *line,
    uint8_t *pngData,
    size_t pngSize,
    uint16_t *strip,
    int stripWidth,
    int destinationX,
    int zoom,
    int tileX,
    int tileY
) {
    TileDecodeContext context;
    context.decoder = decoder;
    context.strip = strip;
    context.line = line;
    context.stripWidth = stripWidth;
    context.destinationX = destinationX;

    int result = decoder->openRAM(pngData, static_cast<int>(pngSize), drawTilePngLine);
    if (result == PNG_SUCCESS &&
        decoder->getWidth() == MAP_TILE_SIZE &&
        decoder->getHeight() == MAP_TILE_SIZE &&
        !decoder->isInterlaced()) {
        result = decoder->decode(&context, PNG_FAST_PALETTE);
    } else if (result == PNG_SUCCESS) {
        RADAR_LOGE("[map] unexpected tile PNG %dx%d interlaced=%d\n",
                   decoder->getWidth(), decoder->getHeight(), decoder->isInterlaced());
        result = PNG_INVALID_FILE;
    }
    decoder->close();

    if (result != PNG_SUCCESS) {
        describeTileDecodeFailure(
            result, pngData, pngSize, zoom, tileX, tileY, stripWidth, destinationX
        );
        return false;
    }
    return true;
}

static bool loadTile(
    WiFiClientSecure &client,
    HTTPClient &http,
    const MapGeometry &geometry,
    PNG *decoder,
    uint16_t *line,
    int64_t unwrappedTileX,
    int tileY,
    const String &apiKey,
    uint16_t *strip,
    int stripWidth,
    int destinationX,
    LoadProgress &progress,
    LoadProgressCallback callback,
    void *callbackContext
) {
    int tileX = wrapTileX(unwrappedTileX, geometry.zoom);
    tileDecodeErrorDetail[0] = '\0';
    progress.tileX = tileX;
    progress.tileY = tileY;
    progress.httpStatus = 0;
    progress.receivedBytes = 0;
    progress.totalBytes = 0;
    TileCacheMetadata cachedMetadata;
    bool cached = tileCache.lookup(geometry.zoom, tileX, tileY, cachedMetadata);
    bool clockValid = tileCache.hasValidClock();

    auto decodeData = [&](uint8_t *pngData, size_t pngSize, LoadPhase sourcePhase,
                          bool countBytes) {
        progress.receivedBytes = pngSize;
        progress.totalBytes = pngSize;
        if (countBytes) progress.viewReceivedBytes += pngSize;
        emitProgress(progress, sourcePhase, callback, callbackContext);
        uint32_t startedMs = millis();
        emitProgress(progress, LoadPhase::Decode, callback, callbackContext);
        bool decoded = decodeTilePng(
            decoder,
            line,
            pngData,
            pngSize,
            strip,
            stripWidth,
            destinationX,
            geometry.zoom,
            tileX,
            tileY
        );
        progress.decodeMs += millis() - startedMs;
        return decoded;
    };

    auto readAndDecodeCached = [&](LoadPhase sourcePhase) {
        uint8_t *pngData = nullptr;
        size_t pngSize = 0;
        if (!tileCache.read(
                geometry.zoom, tileX, tileY, MAP_MAX_PNG_BYTES, pngData, pngSize)) {
            return false;
        }
        bool decoded = decodeData(pngData, pngSize, sourcePhase, true);
        heap_caps_free(pngData);
        if (!decoded) {
            tileCache.remove(geometry.zoom, tileX, tileY);
        }
        return decoded;
    };

    if (cached && (!clockValid || CachePolicy::isFresh(
                       tileCache.now(), cachedMetadata.expiresAt))) {
        if (readAndDecodeCached(LoadPhase::Cache)) {
            RADAR_LOGI("[map-cache] hit z=%d x=%d y=%d\n", geometry.zoom, tileX, tileY);
            return true;
        }
        cached = false;
    }

    const char *failure = WiFi.status() == WL_CONNECTED
        ? "HTTP REQUEST FAILED"
        : "WIFI NOT CONNECTED";
    if (WiFi.status() == WL_CONNECTED) {
        emitProgress(progress, LoadPhase::Request, callback, callbackContext);

        char url[192];
        snprintf(
            url,
            sizeof(url),
            STADIA_RASTER_TILE_URL,
            geometry.zoom,
            tileX,
            tileY
        );
        if (!http.begin(client, url)) {
            RADAR_LOGE("[map] tile HTTP begin failed z=%d x=%d y=%d\n",
                       geometry.zoom, tileX, tileY);
            failure = "HTTP BEGIN FAILED";
        } else {
            static const char *RESPONSE_HEADERS[] = {
                "Cache-Control", "Age", "ETag", "Last-Modified", "Date"
            };
            http.collectHeaders(
                RESPONSE_HEADERS,
                sizeof(RESPONSE_HEADERS) / sizeof(RESPONSE_HEADERS[0])
            );
            String authorization = F("Stadia-Auth ");
            authorization += apiKey;
            http.addHeader(F("Authorization"), authorization);
            if (cached && !cachedMetadata.etag.isEmpty()) {
                http.addHeader(F("If-None-Match"), cachedMetadata.etag);
            } else if (cached && !cachedMetadata.lastModified.isEmpty()) {
                http.addHeader(F("If-Modified-Since"), cachedMetadata.lastModified);
            }
            int status = http.GET();
            progress.httpStatus = status;
            emitProgress(progress, LoadPhase::Response, callback, callbackContext);

            tileCache.syncClockFromHttpDate(http.header("Date"));

            String cacheControl = http.header("Cache-Control");
            String ageValue = http.header("Age");
            uint32_t responseAge = static_cast<uint32_t>(strtoul(ageValue.c_str(), nullptr, 10));
            CachePolicy::ResponsePolicy responsePolicy =
                CachePolicy::responsePolicy(cacheControl.c_str(), responseAge);
            TileCacheMetadata responseMetadata = cachedMetadata;
            responseMetadata.storedAt = tileCache.now();
            responseMetadata.expiresAt = tileCache.hasValidClock()
                ? responseMetadata.storedAt + responsePolicy.lifetimeSeconds
                : 0;
            String responseEtag = http.header("ETag");
            String responseLastModified = http.header("Last-Modified");
            if (!responseEtag.isEmpty()) responseMetadata.etag = responseEtag;
            if (!responseLastModified.isEmpty()) {
                responseMetadata.lastModified = responseLastModified;
            }

            if (status == HTTP_CODE_NOT_MODIFIED && cached) {
                http.end();
                if (!responsePolicy.storeAllowed) {
                    tileCache.remove(geometry.zoom, tileX, tileY);
                    cached = false;
                    failure = "CACHE DISALLOWED";
                } else {
                    tileCache.updateMetadata(
                        geometry.zoom, tileX, tileY, responseMetadata);
                    if (readAndDecodeCached(LoadPhase::Cache)) {
                        RADAR_LOGI("[map-cache] revalidated z=%d x=%d y=%d\n",
                                   geometry.zoom, tileX, tileY);
                        return true;
                    }
                    cached = false;
                    failure = "CACHED PNG INVALID";
                }
            } else if (status == HTTP_CODE_OK) {
                uint8_t *pngData = nullptr;
                size_t pngSize = 0;
                const char *downloadError = nullptr;
                bool downloaded = readHttpBody(
                    http,
                    pngData,
                    pngSize,
                    progress,
                    callback,
                    callbackContext,
                    downloadError
                );
                http.end();
                if (downloaded) {
                    bool decoded = decodeData(
                        pngData, pngSize, LoadPhase::Download, false);
                    if (decoded) {
                        if (responsePolicy.storeAllowed) {
                            tileCache.store(
                                geometry.zoom,
                                tileX,
                                tileY,
                                pngData,
                                pngSize,
                                responseMetadata
                            );
                        } else if (cached) {
                            tileCache.remove(geometry.zoom, tileX, tileY);
                        }
                        heap_caps_free(pngData);
                        return true;
                    }
                    failure = tileDecodeErrorDetail[0] != '\0'
                        ? tileDecodeErrorDetail
                        : "PNG DECODE FAILED";
                    heap_caps_free(pngData);
                } else {
                    failure = downloadError != nullptr
                        ? downloadError
                        : "INCOMPLETE DOWNLOAD";
                }
            } else {
                RADAR_LOGE("[map] tile HTTP status=%d z=%d x=%d y=%d\n",
                           status, geometry.zoom, tileX, tileY);
                failure = "HTTP REQUEST FAILED";
                http.end();
            }
        }
    }

    if (cached && readAndDecodeCached(LoadPhase::StaleCache)) {
        RADAR_LOGI("[map-cache] stale fallback z=%d x=%d y=%d reason=%s\n",
                   geometry.zoom, tileX, tileY, failure);
        return true;
    }
    emitProgress(progress, LoadPhase::Error, callback, callbackContext, failure);
    return false;
}

static bool renderAvailableRows(
    const MapGeometry &geometry,
    const BilinearSample *sourceX,
    const uint16_t *strip,
    int stripWidth,
    int64_t rowBase,
    uint16_t *destination,
    int destinationWidth,
    int destinationHeight,
    uint8_t brightnessPercent,
    int &nextDestinationY
) {
    int64_t availableFirstY = rowBase - 1;
    int64_t availableLastY = rowBase + MAP_TILE_SIZE - 1;
    while (nextDestinationY < destinationHeight) {
        double coordinate = clampSourceY(sourceCoordinate(
            geometry.centerPixelY,
            nextDestinationY,
            destinationHeight,
            geometry.sourcePixelsPerDestinationPixel
        ), geometry.worldPixelSize);
        PixelSample sourceY = pixelSample(coordinate);
        if (sourceY.second > availableLastY) break;
        if (sourceY.first < availableFirstY) {
            RADAR_LOGE("[map] source row unavailable y=%d source=%lld..%lld available=%lld..%lld\n",
                       nextDestinationY,
                       static_cast<long long>(sourceY.first),
                       static_cast<long long>(sourceY.second),
                       static_cast<long long>(availableFirstY),
                       static_cast<long long>(availableLastY));
            return false;
        }

        size_t firstRow = static_cast<size_t>(sourceY.first - availableFirstY) * stripWidth;
        size_t secondRow = static_cast<size_t>(sourceY.second - availableFirstY) * stripWidth;
        uint16_t *destinationLine = destination +
            static_cast<size_t>(nextDestinationY) * destinationWidth;
        for (int x = 0; x < destinationWidth; x++) {
            const BilinearSample &sampleX = sourceX[x];
            uint16_t firstRowPixel = interpolateRgb565(
                strip[firstRow + sampleX.first],
                strip[firstRow + sampleX.second],
                sampleX.weight
            );
            uint16_t pixel = firstRowPixel;
            if (sourceY.weight != 0) {
                uint16_t secondRowPixel = interpolateRgb565(
                    strip[secondRow + sampleX.first],
                    strip[secondRow + sampleX.second],
                    sampleX.weight
                );
                pixel = interpolateRgb565(
                    firstRowPixel,
                    secondRowPixel,
                    sourceY.weight
                );
            }
            destinationLine[x] = adjustBrightnessRgb565(pixel, brightnessPercent);
        }
        nextDestinationY++;
    }
    return true;
}

bool Background::begin(int width, int height, size_t viewCount, int preloadStripWidth) {
    if (_mutex == nullptr) {
        _mutex = xSemaphoreCreateMutexStatic(&_mutexStorage);
    }
    if (_mutex == nullptr || width <= 0 || height <= 0 ||
        viewCount == 0 || viewCount > MAX_VIEWS) {
        return false;
    }
    int stripCapacity = stripCapacityWidth(width);
    if (preloadStripWidth <= 0) preloadStripWidth = stripCapacity;
    if (preloadStripWidth > stripCapacity) return false;
    if (_viewCount > 0) {
        return width == _width && height == _height && viewCount == _viewCount;
    }

    size_t bytes = static_cast<size_t>(width) * height * sizeof(uint16_t);
    for (size_t i = 0; i < viewCount; i++) {
        _buffers[i] = static_cast<uint16_t *>(heap_caps_malloc(
            bytes,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        ));
        if (_buffers[i] == nullptr) {
            for (size_t allocated = 0; allocated < i; allocated++) {
                heap_caps_free(_buffers[allocated]);
                _buffers[allocated] = nullptr;
            }
            RADAR_LOGE("[map] framebuffer allocation failed views=%u bytes=%u\n",
                       static_cast<unsigned>(viewCount),
                       static_cast<unsigned>(bytes * viewCount));
            return false;
        }
    }

    // Reserve the renderer's large scratch allocations before SDMMC and Wi-Fi
    // start. Both drivers leave enough total memory, but their smaller
    // allocations split the remaining contiguous regions on the 7B board.
    _preloadDecoderStorage = heap_caps_calloc(
        1, sizeof(PNG), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    );
    if (_preloadDecoderStorage == nullptr) {
        for (size_t allocated = 0; allocated < viewCount; allocated++) {
            heap_caps_free(_buffers[allocated]);
            _buffers[allocated] = nullptr;
        }
        RADAR_LOGE(
            "[map] preload decoder allocation failed bytes=%u free_heap=%u largest_heap=%u\n",
            static_cast<unsigned>(sizeof(PNG)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL))
        );
        return false;
    }
    _preloadStripBytes = static_cast<size_t>(preloadStripWidth) *
        (MAP_TILE_SIZE + 1) * sizeof(uint16_t);
    _preloadStrip = static_cast<uint16_t *>(heap_caps_malloc(
        _preloadStripBytes,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    ));
    if (_preloadStrip == nullptr) {
        for (size_t allocated = 0; allocated < viewCount; allocated++) {
            heap_caps_free(_buffers[allocated]);
            _buffers[allocated] = nullptr;
        }
        heap_caps_free(_preloadDecoderStorage);
        _preloadDecoderStorage = nullptr;
        RADAR_LOGE(
            "[map] preload buffer allocation failed bytes=%u free_psram=%u largest_psram=%u\n",
            static_cast<unsigned>(_preloadStripBytes),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM))
        );
        _preloadStripBytes = 0;
        return false;
    }
    _width = width;
    _height = height;
    _viewCount = viewCount;
    memset(_ready, 0, sizeof(_ready));
    RADAR_LOGI("[map] cache ready size=%dx%d views=%u bytes=%u free_psram=%u\n",
               width,
               height,
               static_cast<unsigned>(viewCount),
               static_cast<unsigned>(bytes * viewCount),
               static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    return true;
}

void Background::releasePreloadMemory() {
    if (_preloadStrip != nullptr) {
        heap_caps_free(_preloadStrip);
        _preloadStrip = nullptr;
        _preloadStripBytes = 0;
    }
    if (_preloadDecoderStorage != nullptr) {
        heap_caps_free(_preloadDecoderStorage);
        _preloadDecoderStorage = nullptr;
    }
}

bool Background::fetchStadia(
    double centerLat,
    double centerLon,
    float outerKm,
    int radarRadius,
    const String &apiKey,
    uint8_t brightnessPercent,
    size_t viewIndex,
    LoadProgressCallback progressCallback,
    void *progressContext
) {
    if (viewIndex >= _viewCount || _buffers[viewIndex] == nullptr || apiKey.isEmpty()) {
        return false;
    }

    xSemaphoreTake(_mutex, portMAX_DELAY);
    _ready[viewIndex] = false;
    xSemaphoreGive(_mutex);

    MapGeometry geometry = mapGeometry(
        centerLat,
        centerLon,
        outerKm,
        radarRadius,
        _width,
        _height
    );
    LoadProgress progress;
    progress.viewIndex = viewIndex;
    progress.zoom = geometry.zoom;
    progress.sourceWidth = geometry.sourceWidth;
    progress.sourceHeight = geometry.sourceHeight;
    progress.destinationWidth = _width;
    progress.destinationHeight = _height;
    progress.tileCount = static_cast<size_t>(geometry.tileColumns * geometry.tileRows);
    progress.tileColumns = geometry.tileColumns;
    progress.tileRows = geometry.tileRows;

    int stripCapacity = stripCapacityWidth(_width);
    if (geometry.stripWidth <= 0 || geometry.stripWidth > stripCapacity ||
        geometry.tileColumns <= 0 || geometry.tileRows <= 0 ||
        geometry.tileColumns > MAP_MAX_TILE_COLUMNS ||
        geometry.tileRows > MAP_MAX_TILE_ROWS) {
        RADAR_LOGE("[map] invalid XYZ geometry source=%dx%d tiles=%dx%d strip=%d/%d\n",
                   geometry.sourceWidth,
                   geometry.sourceHeight,
                   geometry.tileColumns,
                   geometry.tileRows,
                   geometry.stripWidth,
                   stripCapacity);
        emitProgress(
            progress,
            LoadPhase::Error,
            progressCallback,
            progressContext,
            "XYZ GEOMETRY TOO LARGE"
        );
        return false;
    }

    int stripWidth = geometry.stripWidth;
    size_t requiredStripBytes = static_cast<size_t>(stripWidth) *
        (MAP_TILE_SIZE + 1) * sizeof(uint16_t);
    bool usingPreloadStrip =
        _preloadStrip != nullptr && _preloadStripBytes >= requiredStripBytes;
    // The startup reservation is sized to the widest configured view and reused
    // by every view, retaining the fragmentation protection without reserving
    // the geometry's absolute worst case.
    size_t stripBytes = usingPreloadStrip ? _preloadStripBytes : requiredStripBytes;
    auto *strip = usingPreloadStrip
        ? _preloadStrip
        : static_cast<uint16_t *>(heap_caps_malloc(
            stripBytes,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
        ));
    auto *previousLine = static_cast<uint16_t *>(heap_caps_malloc(
        static_cast<size_t>(stripWidth) * sizeof(uint16_t),
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    ));
    auto *sourceX = static_cast<BilinearSample *>(heap_caps_malloc(
        static_cast<size_t>(_width) * sizeof(BilinearSample),
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    ));
    // One decoder for the whole view. Allocating it per tile took ~45 KB out of
    // the PSRAM the strip has just about exhausted, which failed partway through
    // every view. Internal DRAM is preferred for the same reason, with PSRAM as
    // the fallback for boards where the internal heap is the tighter one.
    bool usingPreloadDecoder = _preloadDecoderStorage != nullptr;
    void *decoderStorage = usingPreloadDecoder
        ? _preloadDecoderStorage
        : heap_caps_calloc(1, sizeof(PNG), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (decoderStorage == nullptr && !usingPreloadDecoder) {
        decoderStorage = heap_caps_calloc(
            1, sizeof(PNG), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    auto *line = static_cast<uint16_t *>(heap_caps_malloc(
        MAP_TILE_SIZE * sizeof(uint16_t),
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    ));
    if (strip == nullptr || previousLine == nullptr || sourceX == nullptr ||
        decoderStorage == nullptr || line == nullptr) {
        RADAR_LOGE(
            "[map] XYZ working buffer allocation failed strip=%u decoder=%u "
            "free_psram=%u largest_psram=%u free_heap=%u largest_heap=%u\n",
            static_cast<unsigned>(stripBytes),
            static_cast<unsigned>(sizeof(PNG)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM)),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
            static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        if (line != nullptr) heap_caps_free(line);
        if (decoderStorage != nullptr && !usingPreloadDecoder) heap_caps_free(decoderStorage);
        if (sourceX != nullptr) heap_caps_free(sourceX);
        if (previousLine != nullptr) heap_caps_free(previousLine);
        if (strip != nullptr && !usingPreloadStrip) heap_caps_free(strip);
        emitProgress(
            progress,
            LoadPhase::Error,
            progressCallback,
            progressContext,
            "XYZ BUFFER ALLOCATION FAILED"
        );
        return false;
    }

    auto *decoder = new (decoderStorage) PNG();

    int64_t stripOriginX = geometry.stripOriginX;
    bool samplesValid = true;
    for (int x = 0; x < _width; x++) {
        PixelSample worldX = pixelSample(sourceCoordinate(
            geometry.centerPixelX,
            x,
            _width,
            geometry.sourcePixelsPerDestinationPixel
        ));
        int64_t first = worldX.first - stripOriginX;
        int64_t second = worldX.second - stripOriginX;
        if (first < 0 || second >= stripWidth) {
            samplesValid = false;
            break;
        }
        sourceX[x].first = static_cast<uint16_t>(first);
        sourceX[x].second = static_cast<uint16_t>(second);
        sourceX[x].weight = worldX.weight;
    }
    if (!samplesValid) {
        RADAR_LOGE("[map] horizontal XYZ samples exceed strip\n");
        decoder->~PNG();
        heap_caps_free(line);
        if (!usingPreloadDecoder) heap_caps_free(decoderStorage);
        heap_caps_free(sourceX);
        heap_caps_free(previousLine);
        if (!usingPreloadStrip) heap_caps_free(strip);
        emitProgress(
            progress,
            LoadPhase::Error,
            progressCallback,
            progressContext,
            "XYZ SAMPLE RANGE ERROR"
        );
        return false;
    }

    RADAR_LOGI(
        "[map] XYZ view=%u zoom=%d source=%dx%d grid=%dx%d working=%u\n",
        static_cast<unsigned>(viewIndex),
        geometry.zoom,
        geometry.sourceWidth,
        geometry.sourceHeight,
        geometry.tileColumns,
        geometry.tileRows,
        static_cast<unsigned>(stripBytes)
    );

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(MAP_HTTP_TIMEOUT_MS);
    http.setReuse(true);
    bool loaded = true;
    int nextDestinationY = 0;
    uint8_t brightness = static_cast<uint8_t>(std::min(100, static_cast<int>(brightnessPercent)));
    for (int tileRow = 0; tileRow < geometry.tileRows && loaded; tileRow++) {
        if (tileRow > 0) {
            memcpy(strip, previousLine, static_cast<size_t>(stripWidth) * sizeof(uint16_t));
        }
        int tileY = geometry.tileMinY + tileRow;
        for (int tileColumn = 0; tileColumn < geometry.tileColumns; tileColumn++) {
            progress.tileIndex = static_cast<size_t>(
                tileRow * geometry.tileColumns + tileColumn
            );
            loaded = loadTile(
                client,
                http,
                geometry,
                decoder,
                line,
                geometry.tileMinX + tileColumn,
                tileY,
                apiKey,
                strip,
                stripWidth,
                static_cast<int>(
                    (geometry.tileMinX + tileColumn) * MAP_TILE_SIZE - stripOriginX
                ),
                progress,
                progressCallback,
                progressContext
            );
            if (!loaded) break;
        }
        if (!loaded) break;

        int64_t rowBase = static_cast<int64_t>(tileY) * MAP_TILE_SIZE;
        loaded = renderAvailableRows(
            geometry,
            sourceX,
            strip,
            stripWidth,
            rowBase,
            _buffers[viewIndex],
            _width,
            _height,
            brightness,
            nextDestinationY
        );
        memcpy(
            previousLine,
            strip + static_cast<size_t>(MAP_TILE_SIZE) * stripWidth,
            static_cast<size_t>(stripWidth) * sizeof(uint16_t)
        );
    }

    decoder->~PNG();
    heap_caps_free(line);
    if (!usingPreloadDecoder) heap_caps_free(decoderStorage);
    heap_caps_free(sourceX);
    heap_caps_free(previousLine);
    if (!usingPreloadStrip) heap_caps_free(strip);

    if (!loaded || nextDestinationY != _height) {
        if (loaded) {
            RADAR_LOGE("[map] XYZ render incomplete rows=%d/%d\n", nextDestinationY, _height);
            emitProgress(
                progress,
                LoadPhase::Error,
                progressCallback,
                progressContext,
                "XYZ RENDER INCOMPLETE"
            );
        }
        return false;
    }

    xSemaphoreTake(_mutex, portMAX_DELAY);
    _ready[viewIndex] = true;
    xSemaphoreGive(_mutex);
    progress.tileIndex = progress.tileCount;
    progress.receivedBytes = 0;
    progress.totalBytes = 0;
    emitProgress(progress, LoadPhase::Ready, progressCallback, progressContext);
    RADAR_LOGI(
        "[map] XYZ ready view=%u tiles=%u bytes=%u decode_ms=%lu free_psram=%u\n",
        static_cast<unsigned>(viewIndex),
        static_cast<unsigned>(progress.tileCount),
        static_cast<unsigned>(progress.viewReceivedBytes),
        static_cast<unsigned long>(progress.decodeMs),
        static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM))
    );
    return true;
}

bool Background::draw(PanelDisplay::Canvas &canvas, size_t viewIndex) {
    if (_mutex == nullptr || viewIndex >= _viewCount) return false;
    xSemaphoreTake(_mutex, portMAX_DELAY);
    bool ready = _ready[viewIndex] && _buffers[viewIndex] != nullptr;
    if (ready) {
        canvas.blitRGB565(0, 0, _width, _height, _buffers[viewIndex], _width);
    }
    xSemaphoreGive(_mutex);
    return ready;
}

bool Background::isReady(size_t viewIndex) {
    if (_mutex == nullptr || viewIndex >= _viewCount) return false;
    xSemaphoreTake(_mutex, portMAX_DELAY);
    bool ready = _ready[viewIndex];
    xSemaphoreGive(_mutex);
    return ready;
}

void Background::clear() {
    if (_mutex == nullptr) return;
    xSemaphoreTake(_mutex, portMAX_DELAY);
    memset(_ready, 0, sizeof(_ready));
    xSemaphoreGive(_mutex);
}

} // namespace RadarMap
