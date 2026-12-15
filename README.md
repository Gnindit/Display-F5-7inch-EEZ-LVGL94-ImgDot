# GUITION JC1060F570C 7-inch Dashboard

PlatformIO project for the GUITION JC1060F570C_I_W_Y ESP32-S31 1024×600 touch display, built on ESP-IDF, LVGL 9.4.0, and ESP-NOW.

![Dashboard image](docs/Dashboardimage.png)

## What It Does

This firmware brings up the LCD, GT911 touch panel, and LVGL UI, then listens for incoming sensor data over ESP-NOW and renders it on the dashboard.

The current generated UI contains one main LVGL screen (`SCREEN_ID_MAIN`) with RPM, fuel, pressure, CHT, and EGT widgets.

The project includes an EEZ Studio project. If you change layout or widgets there, export the generated files back into `src/ui/` and rebuild the firmware.

## Gauge And Data Handling Notes

The dashboard uses range checks, threshold bands, and update-rate limiting:

- Pressure and temperature channels are validated against plausibility windows before rendering.
- Temperature scale color bands are configured from threshold constants and clamped to each scale's runtime range.
- Fuel and water pressure low-band (yellow) thresholds ramp linearly with engine RPM instead of jumping.
- RPM and fuel level use fixed caution and danger thresholds.
- An animated dot travels along the RPM arc, smoothly interpolating toward the latest received RPM.
- UI refresh for different value groups is rate-limited on separate intervals to reduce redraw load and flicker.

The complete thresholds and rendering behavior are documented in [docs/architecture.md](docs/architecture.md).

Implementation is split across a few files:

- [src/app_config.h](src/app_config.h) — shared packet structs, sensor indexes, thresholds, and UI update intervals
- [src/display_setup.cpp](src/display_setup.cpp) — LCD/LVGL bring-up, GT911 touch, GPIO52 backlight control
- [src/espnow_rx.cpp](src/espnow_rx.cpp) — ESP-NOW receive handling and `updateUiFromEspNow()`
- [src/ui_scale_helpers.cpp](src/ui_scale_helpers.cpp) — scale color bands and the RPM dot animation
- [src/main.cpp](src/main.cpp) — `app_main()` boot sequence and memory diagnostics

## Key Pieces

- `src/main.cpp` starts the system and prints memory diagnostics
- `src/display_setup.cpp` / `.h` sets up the display, LVGL, touch, and backlight toggle
- `src/espnow_rx.cpp` / `.h` handles ESP-NOW receive and applies values to UI widgets
- `src/ui_scale_helpers.cpp` / `.h` configures gauge scale bands and the RPM dot indicator
- `src/app_config.h` holds shared constants and packet structs
- `src/ui/` contains generated EEZ Studio LVGL code
- `EEZ_studio-Boat_Dashboard-lvgl94/` contains the EEZ project files
- `docs/architecture.md` explains the runtime flow in more detail

At startup the firmware follows this order:

1. Initialize the display system (`initializeDisplaySystem()`: I2C, LCD/LVGL, GPIO52 backlight, UI init, touch)
2. Start the ESP-NOW receiver (`setupEspNowReceiver()`)

After that, the main loop polls touch input, runs `lv_timer_handler()`/`ui_tick()`,
and calls `updateUiFromEspNow()` and `OtaUpdate::tick()`. Updates download in a
separate task; LVGL remains on the main task. The UI path applies RS485 readings for water pressure, fuel pressure, cylinder-head temperatures, and exhaust temperatures, and it applies fuel level, RPM, and bus voltage from the second ESP32 sender.

## Build And Flash

Run these commands from the directory containing `platformio.ini` (Linux):

```sh
pio run -e Guition_7
pio run -e Guition_7 -t upload
pio device monitor -e Guition_7
```

The build uses pioarduino platform **61.04.00** and ESP-IDF **6.1.1**, with a
project-local S31 board definition and `sdkconfig.s31`. The build environment is named `Guition_7`; local port settings use the same name.
The S3 sdkconfig and board definition are historical and are not used by this build.
The application binary is
`.pio/build/Guition_7/firmware.bin`.

PlatformIO detects the USB port automatically. To select a specific port, copy
`platformio.local.ini.example` to `platformio.local.ini` and set the local ports there.
The local file is ignored by Git. VS Code with the PlatformIO extension can also build,
upload, and monitor this environment.

## Build Troubleshooting

LVGL sources are discovered from the local component tree. No generated source list
from another computer is required. After moving or renaming the project, remove the
`.pio/build/Guition_7/` directory and rebuild if CMake reports stale paths.

## Public Repository And Release Preparation

See [docs/public-release.md](docs/public-release.md) for the local audit findings,
publication checklist, and release artifact commands. Private credentials belong in
ignored local files, never in source files or release binaries.

Hold the **Update** button for **3 seconds**, then release to open the update menu.
Wi-Fi setup uses the same router as the sensors (2.4 GHz, fixed channel 1).
Release checks are disabled until this board has its own release URL. Credentials
stay on the device. GitHub Actions packages this board's firmware for future releases. See
[docs/OTA.md](docs/OTA.md) for first USB installation, operation, and release steps.

## License

The original dashboard application is licensed under the [MIT License](LICENSE).

## Third-party Licenses

Keep the bundled component license files when redistributing source or binaries.
The generated JetBrains Mono fonts use the [SIL Open Font License](licenses/JetBrainsMono-OFL.txt).
See [THIRD_PARTY.md](THIRD_PARTY.md) for component notices and outstanding licensing decisions.

## UI Workflow

When you edit the dashboard in EEZ Studio:

1. Open one of the `.eez-project` files under `EEZ_studio-Boat_Dashboard-lvgl94/`
2. Make your UI changes and export generated LVGL files
3. Copy/export those generated files into `src/ui/`
4. Rebuild and reflash the firmware

If the UI looks unchanged after an edit, the usual cause is that generated files were not copied into `src/ui/` before rebuilding.

## Image Format Tips

Recommended settings for dashboard background images:

- Use RGB565 for opaque images.
- Pre-scale each image to its final on-screen size before export.
- Avoid runtime zooming or scaling in LVGL for large images.

This matches the project display color format and helps reduce CPU usage.

## Code Overview

- `app_main()` in [src/main.cpp](src/main.cpp) starts the system: `initializeDisplaySystem()` then `setupEspNowReceiver()`, followed by the main loop
- `initializeDisplaySystem()` in [src/display_setup.cpp](src/display_setup.cpp) sets up the RGB display, LVGL, draw buffers, tick timer, GPIO52 backlight control, UI initialization, and touch
- `touchInitialize()` connects the GT911 touch controller to LVGL
- `setupEspNowReceiver()` in [src/espnow_rx.cpp](src/espnow_rx.cpp) starts the shared Wi-Fi/ESP-NOW radio for incoming sensor packets
- `onEspNowReceive()` validates and stores the newest incoming sensor packet
- `updateUiFromEspNow()` applies RS485 and ESP32_2 values to dashboard widgets with per-group rate limiting
- `configureScaleBandsFromThresholds()` and friends in [src/ui_scale_helpers.cpp](src/ui_scale_helpers.cpp) configure gauge color bands and drive the animated RPM dot

For a more detailed beginner-friendly explanation, see [docs/architecture.md](docs/architecture.md).

## JC1060F570C hardware migration

RGB GPIOs and 34 MHz timings follow Guition's `jc1060f570c` board definitions
at commit `3dd044478e934a574df4e44d9cf5fde19171d0f8`:
https://github.com/Guition-JC/Guition/tree/3dd044478e934a574df4e44d9cf5fde19171d0f8/components/board/guition_boards/jc1060f570c

- RGB565, 1024×600, two PSRAM framebuffers and RGB bounce buffers.
- Backlight: GPIO52, active high (corrected by Guition in commit
  `2646b2670ade0fe0cc2463982504c912e777cee4`; GPIO17 is the Ethernet PHY reset).
  The Dim button toggles it off/on, restoring the selected brightness.
  The Dim50 button toggles between 100% and 50% duty using 20 kHz, 10-bit hardware PWM.
- GT911: SDA GPIO2, SCL GPIO3; probe 0x5D then 0x14, without GPIO reset/interrupt.
- 16 MB QIO flash, octal PSRAM with Guition's 200 MHz/XIP settings.
- ESP-NOW packet definitions and fixed channel 1 are preserved.
- `src/ui/` and the EEZ project are maintained in EEZ Studio. No scaling is applied
  by the board migration; export the intended 1024×600 layout from EEZ.
- OTA uses a new board/project/chip identity. The release URL is intentionally
  empty until this project has its own releases; checks show a configuration message.

The copied `.pio` build output and old release binaries were cleared. Rebuilding
regenerates dependencies and VS Code compiler metadata. Driver changes require
physical verification of colors, touch coordinates, backlight, frame stability,
and sensor reception before publication.
