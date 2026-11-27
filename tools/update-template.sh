#!/bin/bash
# Update the template app with the latest fakelib and headers from the graceloader.
#
# This copies:
#   - output/fakelib/liball.so → <template>/fakelib/liball.so
#   - headers from the build   → <template>/include/
#
# Only headers from components that apps actually use are exported.
# This ensures apps get a compile error (not a runtime error) if they
# try to use an API the graceloader doesn't provide.
#
# The template app path defaults to ../tanmatsu-template-grace (sibling directory).
# Override with: TEMPLATE_PATH=/path/to/template make update-template

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

TEMPLATE_PATH="${TEMPLATE_PATH:-$PROJECT_DIR/../tanmatsu-template-grace}"
DEVICE="${DEVICE:-tanmatsu}"
BUILD_DIR="$PROJECT_DIR/build/$DEVICE"
IDF_PATH="${IDF_PATH:-$PROJECT_DIR/esp-idf}"

if [ ! -d "$TEMPLATE_PATH" ]; then
    echo "ERROR: Template app not found at $TEMPLATE_PATH"
    echo "Set TEMPLATE_PATH to the tanmatsu-template-grace directory"
    exit 1
fi

TEMPLATE_PATH="$(cd "$TEMPLATE_PATH" && pwd)"
echo "Updating template at: $TEMPLATE_PATH"

# --- Copy fakelib ---
FAKELIB_SRC="$PROJECT_DIR/output/fakelib"
FAKELIB_DST="$TEMPLATE_PATH/fakelib"

if [ ! -d "$FAKELIB_SRC" ]; then
    echo "ERROR: $FAKELIB_SRC not found"
    echo "Run 'make regenerate-symbols' first"
    exit 1
fi

mkdir -p "$FAKELIB_DST"
cp "$FAKELIB_SRC"/*.so "$FAKELIB_DST/"
echo "  Copied fakelib"

# --- Extract and copy headers ---
INCLUDE_DST="$TEMPLATE_PATH/include"

if [ ! -f "$BUILD_DIR/compile_commands.json" ]; then
    echo "ERROR: compile_commands.json not found in $BUILD_DIR"
    echo "Build the graceloader first: make build"
    exit 1
fi

echo "  Extracting headers..."
rm -rf "$INCLUDE_DST"
mkdir -p "$INCLUDE_DST"

# Components whose headers should be exported to apps.
# Matches the APIs the graceloader actually provides symbols for.
#
# Categories:
#   - Exported component APIs (BSP, PAX, WiFi, NVS, coprocessor)
#   - ESP-IDF platform essentials (libc, FreeRTOS, logging, types)
#   - Drivers apps use directly (gpio, i2s, i2c, spi, sdmmc, ledc)
#   - Filesystem (vfs, fatfs — graceloader mounts, apps read/write)
#   - Display types (esp_lcd — used in BSP display signatures)
#   - Timer, heap, event (common app utilities)
HEADER_COMPONENTS=(
    # Exported component APIs
    badgeteam__badge-bsp
    badgeteam__custom-certificates
    kbelf
    robotman2412__pax-gfx
    robotman2412__pax-codecs
    nicolaielectronics__tanmatsu_coprocessor
    nicolaielectronics__tanmatsu-settings
    nvs_flash
    gl_input
    espressif__esp_h264   # the hardware H.264 encoder API

    # ESP-IDF platform essentials
    newlib
    esp_libc     # ESP-IDF 6 renamed "newlib" -> "esp_libc" (holds esp_newlib.h)
    esp_stdio
    freertos
    esp_common
    esp_system
    log
    hal
    soc
    esp_rom
    riscv
    esp_hw_support
    heap
    esp_timer
    esp_event
    pthread

    # ESP-IDF 6 split the monolithic "hal" component into esp_hal_*
    esp_hal_lcd
    esp_hal_gpio
    esp_hal_i2c
    esp_hal_i2s
    esp_hal_gpspi
    esp_hal_ledc
    esp_hal_sd
    esp_hal_dma
    esp_hal_clock
    esp_hal_ppa
    esp_hal_jpeg
    esp_hal_ana_conv           # hal/temperature_sensor_types.h, pulled in by driver/temperature_sensor.h
    esp_hal_timg
    esp_hal_usb
    esp_driver_dma

    esp_blockdev
    # Drivers apps use directly
    driver
    esp_driver_gpio
    esp_driver_i2s
    esp_driver_i2c
    esp_driver_spi
    esp_driver_ledc
    esp_driver_sdmmc
    esp_driver_gptimer
    esp_driver_uart
    esp_driver_ppa
    esp_driver_usb_serial_jtag   # driver/usb_serial_jtag.h (console RX for test automation)
    esp_driver_tsens              # driver/temperature_sensor.h (SoC die temperature)
    esp_mm
    sdmmc

    # Filesystem
    vfs
    fatfs
    wear_levelling
    esp_partition
    spi_flash

    # Display types (needed by BSP display API signatures)
    esp_lcd

    # Other utilities apps use
    esp_ringbuf
    esp_pm
)

# Headers whose API the loader deliberately does not export. Copying them would let an
# app compile against a call that resolves to NULL at runtime, which is exactly what
# the header allow-list exists to prevent.
SKIP_HEADERS=(
    driver/temperature_sensor_etm.h   # temperature_sensor_new_etm_task/event need the ETM component
)
# The IDF "ulp" component is deliberately NOT in HEADER_COMPONENTS above.
# Apps reach the LP core through graceloader_ulp.h only. ulp_lp_core.h would
# compile fine and then resolve to NULL at load time, because none of IDF's
# ulp_lp_core_* calls are in the export table -- and they must not be: the
# loader owns the one resident ULP binary, and an app calling
# ulp_lp_core_load_binary() directly would replace it behind our back.

# Extract all -I include paths from compile_commands.json
ALL_DIRS=$(grep -oP '(?<=-I)[^ "]+' "$BUILD_DIR/compile_commands.json" | sort -u)

# Filter to only directories belonging to allowed components
dir_count=0
for dir in $ALL_DIRS; do
    if [ ! -d "$dir" ]; then
        continue
    fi

    # Check if this directory belongs to an allowed component
    allowed=false
    for comp in "${HEADER_COMPONENTS[@]}"; do
        if echo "$dir" | grep -qE "(components|managed_components)/(${comp})[/]?" ; then
            allowed=true
            break
        fi
    done

    # Also allow the build config directory (sdkconfig.h etc.)
    if echo "$dir" | grep -q "/build/.*/config$"; then
        allowed=true
    fi

    if [ "$allowed" = false ]; then
        continue
    fi

    (cd "$dir" && find . -type f \( -name "*.h" -o -name "*.inc" -o -name "*.hpp" \) -print0) | \
    while IFS= read -r -d '' file; do
        rel="${file#./}"
        skip=false
        for skip_header in "${SKIP_HEADERS[@]}"; do
            if [ "$rel" = "$skip_header" ]; then
                skip=true
                break
            fi
        done
        if [ "$skip" = true ]; then
            continue
        fi

        dest_dir="$INCLUDE_DST/$(dirname "$file")"
        mkdir -p "$dest_dir"
        cp "$dir/$file" "$dest_dir/"
    done
    dir_count=$((dir_count + 1))
done

echo "  Processed $dir_count include directories (from ${#HEADER_COMPONENTS[@]} allowed components)"

# Copy sdkconfig.h from the build
if [ -f "$BUILD_DIR/config/sdkconfig.h" ]; then
    cp "$BUILD_DIR/config/sdkconfig.h" "$INCLUDE_DST/"
    echo "  Copied sdkconfig.h"
fi

# Copy graceloader's own exported headers
cp "$PROJECT_DIR/main/graceloader.h" "$INCLUDE_DST/"
echo "  Copied graceloader.h"
cp "$PROJECT_DIR/main/graceloader_imu.h" "$INCLUDE_DST/"
echo "  Copied graceloader_imu.h"
# The LP-core coprocessor ABI. Both sides compile this exact file: the app's
# HP-side code through the template's include/, and the app's ULP binary
# through the same path, so the mailbox layout cannot drift between them.
cp "$PROJECT_DIR/main/graceloader_ulp.h" "$INCLUDE_DST/"
echo "  Copied graceloader_ulp.h"

header_count=$(find "$INCLUDE_DST" -type f \( -name "*.h" -o -name "*.inc" \) | wc -l)
echo ""
echo "Done. Updated template with:"
echo "  - fakelib/*.so"
echo "  - $header_count header files (including graceloader.h)"
