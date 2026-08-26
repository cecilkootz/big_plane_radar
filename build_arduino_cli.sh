#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$PROJECT_DIR/.." && pwd)"
ARDUINO_CLI_BIN="${ARDUINO_CLI_BIN:-arduino-cli}"
ARDUINO_CLI_CONFIG_FILE="${ARDUINO_CLI_CONFIG_FILE:-}"

if [[ -n "${WAVESHARE_LIB_DIR:-}" ]]; then
  :
elif [[ -d "$PROJECT_DIR/vendor/waveshare-libraries" ]]; then
  WAVESHARE_LIB_DIR="$PROJECT_DIR/vendor/waveshare-libraries"
elif [[ -d "$ROOT_DIR/ESP32-S3-Touch-LCD-7-Demo/Arduino/libraries" ]]; then
  WAVESHARE_LIB_DIR="$ROOT_DIR/ESP32-S3-Touch-LCD-7-Demo/Arduino/libraries"
else
  echo "Waveshare Arduino libraries not found." >&2
  echo "Set WAVESHARE_LIB_DIR=/path/to/ESP32-S3-Touch-LCD-7-Demo/Arduino/libraries" >&2
  exit 1
fi

PORT="${PORT:-/dev/cu.usbmodem5B901696781}"
UPLOAD="${UPLOAD:-0}"
CLEAN="${CLEAN:-0}"
DEFAULT_WIFI_SSID="${DEFAULT_WIFI_SSID:-}"
DEFAULT_WIFI_PASSWORD="${DEFAULT_WIFI_PASSWORD:-}"
DEFAULT_LAT="${DEFAULT_LAT:-27.978870429966108}"
DEFAULT_LON="${DEFAULT_LON:--82.53492455701293}"
DEFAULT_MAP_PROVIDER="${DEFAULT_MAP_PROVIDER:-none}"
DEFAULT_STADIA_API_KEY="${DEFAULT_STADIA_API_KEY:-}"
DEFAULT_MQTT_HOST="${DEFAULT_MQTT_HOST:-}"
DEFAULT_MQTT_PORT="${DEFAULT_MQTT_PORT:-1883}"
DEFAULT_MQTT_USER="${DEFAULT_MQTT_USER:-}"
DEFAULT_MQTT_PASSWORD="${DEFAULT_MQTT_PASSWORD:-}"
# Unset means "on when a broker was given"; an explicit value always wins.
DEFAULT_MQTT_ENABLED="${DEFAULT_MQTT_ENABLED:-}"
LOG_LEVEL="${LOG_LEVEL:-info}"
RGB_BOUNCE_LINES="${RGB_BOUNCE_LINES:-20}"
RGB_7B_PCLK_MHZ="${RGB_7B_PCLK_MHZ:-}"
HIGH_PERF_ROOT="${PLANE_RADAR_HIGH_PERF_ROOT:-$HOME/.cache/big-plane-radar/arduino-high-perf-3.2.0}"

if [[ -n "$RGB_7B_PCLK_MHZ" && ! "$RGB_7B_PCLK_MHZ" =~ ^[0-9]+$ ]]; then
  echo "RGB_7B_PCLK_MHZ must be an integer (MHz), e.g. 20." >&2
  exit 1
fi

case "$RGB_BOUNCE_LINES" in
  10|20) ;;
  *)
    echo "RGB_BOUNCE_LINES must be 10 or 20." >&2
    exit 1
    ;;
esac

# The high-perf SDK lives in its own arduino-cli data dir, so an explicit config
# file means the caller already picked a toolchain (build_arduino_highperf.sh
# does). Otherwise adopt an already-installed high-perf SDK rather than silently
# building against the stock core; installing it stays the wrapper's job.
if [[ -z "$ARDUINO_CLI_CONFIG_FILE" && "${REQUIRE_HIGH_PERF:-1}" == "1" &&
      -f "$HIGH_PERF_ROOT/arduino-cli.yaml" ]]; then
  ARDUINO_CLI_CONFIG_FILE="$HIGH_PERF_ROOT/arduino-cli.yaml"
  REQUIRE_HIGH_PERF=1
  BUILD_PATH="${BUILD_PATH:-$PROJECT_DIR/build/arduino-highperf-$RGB_BOUNCE_LINES}"
  HIGH_PERF_AUTODETECTED=1
fi

REQUIRE_HIGH_PERF="${REQUIRE_HIGH_PERF:-0}"
BUILD_PATH="${BUILD_PATH:-$PROJECT_DIR/build/arduino}"
HIGH_PERF_AUTODETECTED="${HIGH_PERF_AUTODETECTED:-0}"

case "$REQUIRE_HIGH_PERF" in
  0|1) ;;
  *)
    echo "REQUIRE_HIGH_PERF must be 0 or 1." >&2
    exit 1
    ;;
esac

# display_tuning.h defaults the 7B to 30 MHz, which only holds on the high-perf
# SDK. Fail loudly rather than shipping a stock build that tears on that panel.
if [[ "$REQUIRE_HIGH_PERF" == "0" && -z "$RGB_7B_PCLK_MHZ" ]]; then
  echo "Stock SDK build defaults the LCD-7B to 30 MHz, which tears." >&2
  echo "Use 'bash build_arduino_highperf.sh', or pass RGB_7B_PCLK_MHZ=14." >&2
  exit 1
fi

if [[ "$REQUIRE_HIGH_PERF" == "1" ]]; then
  SDK_ORIGIN=""
  if [[ "$HIGH_PERF_AUTODETECTED" == "1" ]]; then
    SDK_ORIGIN=" (auto-detected)"
  fi
  echo "SDK: high-performance$SDK_ORIGIN $ARDUINO_CLI_CONFIG_FILE"
else
  echo "SDK: stock (7B pclk ${RGB_7B_PCLK_MHZ} MHz)"
fi
echo "Build path: $BUILD_PATH"

case "$LOG_LEVEL" in
  off|0)
    APP_LOG_LEVEL=0
    CORE_DEBUG_LEVEL=none
    ;;
  error|1)
    APP_LOG_LEVEL=1
    CORE_DEBUG_LEVEL=error
    ;;
  info|2)
    APP_LOG_LEVEL=2
    CORE_DEBUG_LEVEL=error
    ;;
  debug|3)
    APP_LOG_LEVEL=3
    CORE_DEBUG_LEVEL=debug
    ;;
  *)
    echo "LOG_LEVEL must be 'off', 'error', 'info', or 'debug'." >&2
    exit 1
    ;;
esac

if [[ ! "$DEFAULT_MQTT_PORT" =~ ^[0-9]+$ ]] ||
   (( DEFAULT_MQTT_PORT < 1 || DEFAULT_MQTT_PORT > 65535 )); then
  echo "DEFAULT_MQTT_PORT must be an integer from 1 to 65535." >&2
  exit 1
fi

case "$DEFAULT_MQTT_ENABLED" in
  "")
    if [[ -n "$DEFAULT_MQTT_HOST" ]]; then
      DEFAULT_MQTT_ENABLED_CODE=1
    else
      DEFAULT_MQTT_ENABLED_CODE=0
    fi
    ;;
  0|false|no) DEFAULT_MQTT_ENABLED_CODE=0 ;;
  1|true|yes) DEFAULT_MQTT_ENABLED_CODE=1 ;;
  *)
    echo "DEFAULT_MQTT_ENABLED must be '0'/'false'/'no' or '1'/'true'/'yes'." >&2
    exit 1
    ;;
esac

if (( DEFAULT_MQTT_ENABLED_CODE == 1 )) && [[ -z "$DEFAULT_MQTT_HOST" ]]; then
  echo "DEFAULT_MQTT_ENABLED=1 needs DEFAULT_MQTT_HOST." >&2
  exit 1
fi

case "$DEFAULT_MAP_PROVIDER" in
  none|0) DEFAULT_MAP_PROVIDER_CODE=0 ;;
  stadia|1) DEFAULT_MAP_PROVIDER_CODE=1 ;;
  *)
    echo "DEFAULT_MAP_PROVIDER must be 'none' or 'stadia'." >&2
    exit 1
    ;;
esac

FQBN="esp32:esp32:esp32s3:UploadSpeed=921600,USBMode=hwcdc,CDCOnBoot=default,MSCOnBoot=default,DFUOnBoot=default,UploadMode=default,CPUFreq=240,FlashMode=qio,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,DebugLevel=$CORE_DEBUG_LEVEL,PSRAM=opi,LoopCore=1,EventsCore=1,EraseFlash=none,JTAGAdapter=default,ZigbeeMode=default"

c_define_string() {
  local value="$1"
  value="${value//\\/\\\\}"
  value="${value//\"/\\\"}"
  printf '"%s"' "$value"
}

COMMON_FLAGS="-I$PROJECT_DIR -I$PROJECT_DIR/src -DPNG_MAX_BUFFERED_PIXELS=8322"
CPP_FLAGS="$COMMON_FLAGS"
CPP_FLAGS+=" -DPLANE_RADAR_LOG_LEVEL=$APP_LOG_LEVEL"
CPP_FLAGS+=" -DPLANE_RADAR_RGB_BOUNCE_LINES=$RGB_BOUNCE_LINES"
if [[ -n "$RGB_7B_PCLK_MHZ" ]]; then
  CPP_FLAGS+=" -DPLANE_RADAR_RGB_7B_PCLK_HZ=$((RGB_7B_PCLK_MHZ * 1000000))"
fi
CPP_FLAGS+=" -DPLANE_RADAR_REQUIRE_HIGH_PERF=$REQUIRE_HIGH_PERF"
CPP_FLAGS+=" -DDEFAULT_WIFI_SSID=$(c_define_string "$DEFAULT_WIFI_SSID")"
CPP_FLAGS+=" -DDEFAULT_WIFI_PASSWORD=$(c_define_string "$DEFAULT_WIFI_PASSWORD")"
CPP_FLAGS+=" -DDEFAULT_LAT=$DEFAULT_LAT"
CPP_FLAGS+=" -DDEFAULT_LON=$DEFAULT_LON"
CPP_FLAGS+=" -DDEFAULT_MAP_PROVIDER=$DEFAULT_MAP_PROVIDER_CODE"
CPP_FLAGS+=" -DDEFAULT_STADIA_API_KEY=$(c_define_string "$DEFAULT_STADIA_API_KEY")"
CPP_FLAGS+=" -DDEFAULT_MQTT_ENABLED=$DEFAULT_MQTT_ENABLED_CODE"
CPP_FLAGS+=" -DDEFAULT_MQTT_HOST=$(c_define_string "$DEFAULT_MQTT_HOST")"
CPP_FLAGS+=" -DDEFAULT_MQTT_PORT=$DEFAULT_MQTT_PORT"
CPP_FLAGS+=" -DDEFAULT_MQTT_USER=$(c_define_string "$DEFAULT_MQTT_USER")"
CPP_FLAGS+=" -DDEFAULT_MQTT_PASSWORD=$(c_define_string "$DEFAULT_MQTT_PASSWORD")"

mkdir -p "$BUILD_PATH"

args=(
  compile
  -b "$FQBN"
  --libraries "$WAVESHARE_LIB_DIR"
  --libraries "$PROJECT_DIR/lib"
  --build-path "$BUILD_PATH"
  --build-property "compiler.cpp.extra_flags=$CPP_FLAGS"
  --build-property "compiler.c.extra_flags=$COMMON_FLAGS"
)

cli=("$ARDUINO_CLI_BIN")
if [[ -n "$ARDUINO_CLI_CONFIG_FILE" ]]; then
  cli+=(--config-file "$ARDUINO_CLI_CONFIG_FILE")
fi

if [[ "$CLEAN" == "1" ]]; then
  args+=(--clean)
fi

if [[ "$UPLOAD" == "1" ]]; then
  args+=(--upload -p "$PORT")
fi

args+=("$PROJECT_DIR")

"${cli[@]}" "${args[@]}"
