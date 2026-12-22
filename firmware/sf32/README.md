# VoiceStick SF32 firmware

English · [简体中文](README_ZH.md)

A0 and A1 share an SF32LB52 image. Use the onboard USB-C port for application updates and a 3.3 V debug UART for the first installation on a blank board.

## Recording and power

- On an unpaired board, startup opens the pairing window. On a paired board, press the main button while disconnected, or hold the right cancel button for three seconds while running. The blue light stops when pairing succeeds or the 60-second window expires.
- As on C3, the main button wakes the board or opens pairing while disconnected. With the desktop app connected, hold to record and release to stop. Audio passes through a 32 KiB on-chip SRAM ring buffer to the Opus encoder and is sent over Bluetooth.
- On battery, the USB controller shuts down and the main core enters DeepSleep between events. The low-power core maintains the Bluetooth connection. Recording keeps the main core active. Reconnecting a USB data cable restores CDC and keeps the application available for flashing.
- After the app subscribes, both boards request a 45-60 ms connection interval. macOS rejects requests whose minimum equals the maximum. The SF32LB52 A3 first-packet scheduling fix allows peripheral latency 30. Both use latency 1 without the fix. Read the negotiated values with `LNK?`. Buttons, USB changes and Bluetooth requests wake the main loop. Idle operation has no 500 ms poll. At normal voltage, battery sampling runs every 60 seconds. After each sample the GPADC is held in reset with its clock off; otherwise a conversion can leave about 1 mA flowing in DeepSleep. On earlier boards VOUT2 supplies the microphone, optional IMU and charger status pull-ups. It turns off when unplugged and idle. Starting an IMU stream restores its supply and configuration as needed.
- A0 and A1 use a BQ25185 charger. Both the application and the USB loader drive PA11 low to enable charging at startup. Charging stays enabled after DeepSleep. On USB, the application reads charger status on PA39/PA40.
- At startup, a paired board advertises for reconnection every 100 ms for up to 60 seconds. If the host is absent, or the link later disconnects, the interval is about 1.8 seconds. Pressing the main button opens a 60-second pairing window with a 100 ms advertising interval. When the window closes, paired boards resume slow advertising and unpaired boards stop advertising.
- After three consecutive battery samples below 3.5 V, the application stops streaming, disconnects Bluetooth and stops advertising. The main core continues using DeepSleep.
- The desktop app selects hold, toggle or immediate recording with `stream.start`. The device sends button events and 60 ms Opus frames over BLE. On A0, press, release, audio start and audio end events have been verified and the audio decoded to WAV on the host.
- PA41/PA42 connect to side buttons on A0 and to a BMI270 on A1. A BMI270 chip ID selects active-low USB detection on PA44 with an internal pull-up. The side-button assembly uses active-high detection without a pull-up. USB stays available while the probe is inconclusive. Sensor configuration runs after USB startup, and only a working IMU is advertised. Normal USB enumeration and six-axis sampling have been verified on an A1 prototype. Acceleration and angular velocity use StickS3 axes: +X toward USB, +Y right, +Z out of the front. Standby power consumption still needs hardware verification.

### Status LED (D2)

| State | Indication |
|---|---|
| Waiting for a paired host | Off |
| Power-on or application restart | One dim white flash, about 100 ms |
| Pairing window | Blue for 80 ms every 1.6 seconds |
| Authorized Bluetooth connection | One green flash, about 300 ms |
| App ready | Off |
| Recording | Dim red breathing on a two-second cycle, solid red with older apps. Recording takes priority over pairing. |
| Processing or awaiting confirmation | Green breathing on a two-second cycle after release. At confirmation the app turns the LED off and keeps renewing the NOP window until confirmation ends. Older apps flash purple during processing. |
| Update transfer or write | Dim green, 250 ms on and 250 ms off. Brief white light after a BLE update while waiting to restart. |
| Error | Solid purple, or red with older apps |

Low battery has no LED indication. The app reports the battery level.

Updating the app via USB-C leaves the loader unchanged. Install a loader with LED support once over UART for USB DFU transfer indications. See the [BLE protocol](../../docs/protocol.md) and [board schematics](https://github.com/78/voicestick-sf32).

## Shared 8 MiB firmware for A2.2, A2.5 and A3 R11

The default image samples PA33 three times at 50 µs intervals with a weak pull-up, then parks the pin in analog mode. R11 pulls PA33 low through R26 (1 kΩ). PA37 and PA38 remain free. Three low readings select A3. A2.2 and A2.5 leave it open and follow legacy detection. The boot log identifies A3 while USB and factory protocols retain the A1 family code. Only use an explicit `--imu-rail` override for A3 prototypes without R26 (including the older PA38 strap).

A3 sets two buttons and active-low USB before probing the BMI270. Failed initialization retries after 100, 500 and 2000 ms, then once per PTT release. Run `python3 firmware/sf32/tools/test_a3_probe.py` for the host regression.

Source SiFli SDK v2.5.2 and run `python3 firmware/sf32/tools/build_a3.py` from the repository root. The default P25Q64SH profile has two 3 MiB slots at `0x12100000` and `0x12400000`. Use the images and tools from the same `build_a3_8mb/run-*/` tree. See `A3-8MB.json` for the checksums. Select `--size 2` or `--size 4` explicitly for earlier smaller parts.

A3 detection enables the VOUT2 LED and rear BMI270 mapping (Y, X, −Z). R11 powers the BMI270 and I²C pull-ups from VOUT1 with the NOR. Switching VOUT2 leaves the sensor alone. Each start checks INTERNAL_STATUS before reusing the configuration. Verify the first-frame log shows reload=0 after battery idle. Use `--imu-rail vout2` for R10F and other switched boards (the default for 2/4 MiB). PA40 reads only STAT2, so some charger faults are ambiguous. A2 and A3 share the 8 MiB layout but use different hardware policies. Verify six orientations, first gesture latency, USB insertion, updates and rollback on hardware.

R11 keeps VOUT1 enabled during normal DeepSleep. PA44 uses an internal pull-up and both GPIO edges to detect USB insertion and removal. R22 is unpopulated. Firmware polls PA40 only with USB present. R8 connects to VOUT2. SW5 disconnects the MCU supply. USB wake from shutdown is not implemented.

A3 uses only the AW86224AFCR. PA06 is an INTN input with a pull-up. PA24 and PA25 use analog mode to avoid toggling near the 32 kHz crystal. A failed probe skips the current vibration and retries on the next request. Run `python3 firmware/sf32/tools/test_a3_haptic.py` to exercise the A3 and legacy paths.

Starting with 0.7.3, boards with a motor give one short tap when the application boots after power-on or reset. The AW86224 uses its initial resonance calibration for the tap. The DRV8837 drives the motor for about 30 ms. Deep sleep wake-ups and BLE reconnections do not repeat it.

## Flash layout (default 8 MiB)

The product uses an 8 MiB NOR window from `0x12000000` through `0x127FFFFF`. The upper 8 MiB of a 16 MiB module are unused. The application, USB loader and current bootloader builds run without PSRAM.

| Region | Start | Size |
|---|---|---:|
| Firmware table (ftab) | `0x12000000` | 32 KiB |
| USB DFU loader (last 4 KiB hold update flags) | `0x12008000` | 512 KiB |
| Bootloader | `0x12088000` | 64 KiB |
| DFU KVDB | `0x12098000` | 16 KiB |
| BLE KVDB | `0x1209C000` | 16 KiB |
| Unallocated | `0x120A0000` | 384 KiB |
| App A (execution and install target) | `0x12100000` | 3 MiB |
| App B (BLE staging) | `0x12400000` | 3 MiB |
| Unallocated | `0x12700000` | 1 MiB |

USB DFU writes slot A directly. During BLE updates, firmware advertising `"ota"` in `device.get_info` accepts 4 KiB sector-sized bursts of write-without-response frames and emits a `progress` notification after each sector is erased and written to B (older SF32 firmware falls back to per-packet write acknowledgement). The final partial sector is written at its actual length. After the end command it checks the length and image layout, reads back B and verifies the full CRC32 before marking the image for installation. A cancelled or interrupted transfer leaves A bootable. The loader copies a verified B image to A and clears the flag after verifying A. If copying loses power, the loader revalidates and resumes installation on restart. The app always runs from A.

Starting with loader 1.4.0, the board's `ptab.json` generates both the SiFli boot table and the VoiceStick layout descriptor at offset `0x7000` inside the factory `ftab.bin`. Boards can share a loader binary if they share SF32LB52 boot conventions, the 8 MiB NOR window, loader link address and update flag location. The app and boot table must match the target layout. Install the matching table and loader on older boards over UART. A web application update preserves the layout.

The loader checks the descriptor version, CRC32, sector alignment, roles, overlaps, bounds and boot-critical regions against the SiFli table. USB `MAP?` returns `VSM1`, a little-endian uint16 version and uint16 entry count, then four little-endian uint32 values per entry (role, flags, absolute start, length), followed by the CRC32 of the preceding bytes. Roles 1–7 are the table, loader, bootloader, DFU KV, BLE KV, App A and App B. Give extra NOR regions a unique integer `vs_role` of 8 or greater. Use `vs_read_only: true` to protect a region from raw writes. `PART` retains the original seven start/length pairs. A missing or invalid descriptor yields `NMAP`; offset-based `READ` remains available, and the loader rejects `WRIT` and image installation. Layout queries do not parse configuration records inside a partition.

For boards migrating from another layout, install the matching table, bootloader, USB loader and application together over UART. Moving KVDB or the application can require pairing again.

## Build and provision

From the repository root, using SiFli SDK v2.5.2:

```bash
source ~/OpenSiFli/SiFli-SDK/export.sh
cd firmware/sf32/app/project
scons --board=sf32lb52-lcd_n16r8_hcpu -j8
```

Power the board by battery or USB-C. Connect the 3.3 V UART adapter's RX to TP1, TX to TP2 and GND to TP3. From the repository root run:

```bash
python firmware/sf32/tools/provision.py --port /dev/ttyUSB0
```

The tool verifies four images, checks application startup and reads the running controller patch status for each board. A board qualifies for the dim green confirmation light only after the A3 fast-TX patch is installed. Set aside boards that report a patch fault. Add `--once` to exit after verifying one board.

## USB updates and diagnostics

The CDC devices are named `VoiceStick` (app) and `VoiceStick Updater` (loader). Both use the chip's eFuse UID as their USB serial number. After the first selection, the web flasher uses the UID to reconnect and verify the board. Older boards may require manual selection again.

The loader version is maintained separately in `loader/project/loader_version.h`. Send `LVR?` on a freshly opened CDC port to receive ASCII `VLV1` followed by three bytes for major, minor and patch. The website displays the version before writing and continues using DFU if an older loader times out.

Starting with loader 1.1.0 and the matching app, open USB CDC, assert DTR and send the four bytes `HELP` without a newline. The response is one line of JSON listing the mode and available management commands. Open CDC afresh for each management command and send it as the first write. Both modes support `VER?` (running version text), `PART` (seven little-endian uint32 start/length pairs in the order given by HELP) and `RST!` (restart into the app). The app also supports `DFU!` to enter the loader. Restart requests return `OK` or `BUSY`. The loader accepts `RST!` only when safe to exit. Firmware transfer uses SiFli DFU V2.

Loader 1.2.0 introduced `READ` across the product NOR window. Append two little-endian uint32 values to ASCII `READ`: the byte offset from `0x12000000` and length (1–508). Success returns `DATA` plus the requested bytes. Invalid ranges or lengths return `RANG` and an update in progress returns `BUSY`. Open CDC for each chunk. Use `PART` to locate a region or use the offset directly. Raw configuration data can contain Bluetooth pairing information.

Loader 1.3.0 added offset-based writes. With the board in loader mode, run:

```bash
python firmware/sf32/tools/write_flash.py --port /dev/ttyACM0 <offset> <file>
```

Offsets are relative to `0x12000000`. The tool reads, merges, writes and verifies whole 4 KiB sectors to preserve surrounding data. Keep power connected. Each sector commits independently, so reverify after a power loss. Use debug UART to update the table, executing loader and bootloader. The website's **Start flashing** button uses the application DFU flow.

For raw maintenance, send `WRIT` on a fresh CDC connection followed by two little-endian uint32 values (4 KiB-aligned offset and full-sector CRC32). Check the returned `PLAN` and two little-endian uint32 values (offset and erase length), then send 4096 bytes on that connection. `RCVD` acknowledges reception. Reopen CDC and send `WSTA` for the result. Erase starts after CRC validation and `DONE` follows byte-for-byte verification. Other results include `BUSY`, `CRC!` (input CRC mismatch) and `FAIL`. Use `READ` for independent verification. Closing the port mid-transfer discards incomplete input.

For routine updates run this from the repository root:

```bash
python firmware/sf32/tools/update_usb.py
```

The tool reads the application layout, checks the image and physical USB port, enters DFU and compares the restarted application's CRC with the supplied image. A single connected board is selected automatically. Use `--port` when several are connected.

## USB recovery when the application cannot start

Install the recovery-capable bootloader once on existing A0 boards using the UART procedure above. The `main.bin` used for routine USB updates contains only the app.

1. With the battery connected, hold the right cancel button (SW4) while powering or resetting the main controller. The bootloader checks that PA34 stays high for about 30 ms, then starts the independent USB loader. Release once the device appears. Holding for about ten seconds triggers a hardware reset.
2. Select SF32 on the website, click **Start flashing** and select the board. The site detects loader mode and writes directly. The current loader double-flashes green while waiting. To exit before writing, release the right button, then press and release it once. This restarts a valid app. Exit is locked once erase/write begins.
3. Alternatively, from the project directory above, substitute the enumerated loader port and run the SDK tool. Omit `--trigger` when already in loader mode.

   ```bash
   python "$SIFLI_SDK/example/dfu_v2/cdc/app/dfu_v2_cdc_tool.py" \
     --port /dev/ttyACM0 --addr 0x12100000 \
     --firmware build_sf32lb52-lcd_n16r8_hcpu/main.bin
   ```

With the cancel button released, normal power-on starts the app. App-triggered and pending updates still follow the SDK boot flow. Manual recovery requires an intact partition table, bootloader and USB loader.
