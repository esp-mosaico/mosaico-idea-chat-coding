# ESP-Mosaico Hardware Overview

ESP-Mosaico is an **ESP32-S31** development board. The hardware revision is stored in eFuse `USER_DATA` and must be detected before peripheral initialization.

## Building

Iris recovery and Vibe Mode retention (`MOSAICO_IRIS`) are enabled by default for `esp_mosaico`. Use `mosaico.py build` to prepare `.deps`, set `IDF_EXTENSION_ALLOW_UNTRUSTED=1`, select the board, and build:

```bash
. $IDF_PATH/export.sh
cd application/edge_agent
python3 boards/espressif/esp_mosaico/mosaico.py build
```

Pass `--bundle update`, `--bundle install`, or `--bundle all` to also generate `.irisfw` release bundles.

Direct `idf.py` build with Iris enabled (default):

```bash
. $IDF_PATH/export.sh
cd application/edge_agent
python3 boards/espressif/esp_mosaico/mosaico.py setup
IDF_EXTENSION_ALLOW_UNTRUSTED=1 idf.py bmgr -c ./boards -b esp_mosaico
IDF_EXTENSION_ALLOW_UNTRUSTED=1 idf.py build
```

Optional build without Iris (no `.deps` setup or untrusted extension flags required):

```bash
. $IDF_PATH/export.sh
cd application/edge_agent
idf.py bmgr -c ./boards -b esp_mosaico
idf.py -DMOSAICO_IRIS=OFF build
```

## Onboard Hardware

| Function | Device / specification |
| --- | --- |
| Display | CO5300, 480 × 480, QSPI, RGB565 |
| Touch | CST9217 capacitive touch controller |
| Audio | ES8311 with onboard microphone and speaker amplifier |
| Motion sensing | BMI270 6-axis IMU |
| Magnetic sensing | 2 × BMM150 |
| Battery monitoring | BQ27220 fuel gauge |
| Storage | SPI NAND flash |
| Input / feedback | AI and BOOT buttons, vibration motor; status LED on v1.0 only |
| Interfaces | USB OTG and two hot-pluggable expansion slots |

There is no onboard camera or SD card. A camera module can be connected through the left expansion slot.

Claw mounts the read-only `system` partition as FATFS and stores writable files in
`/nand/claw` on the SPI NAND LittleFS volume provisioned by Vibe Mode. Storage
reset clears the Claw directory and restores the built-in recovery seeds from
`/system/.recovery`.

The product cell is rated 3.7 V nominal / 65 mAh. Application gauge startup
preserves learned FCC when the stored design capacity matches. The BQ27220
driver is resolved through the BSP and used without a build-local source
replacement.

Qualified charge termination synchronizes remaining capacity with FCC (CSYNC).
`CONFIG_MOSAICO_BATTERY_OVERRIDE_CHARGE_TERMINATION` defaults off: nominal cell
voltage/capacity alone do not establish Charging Voltage, Taper Current or Taper
Voltage. Enable it only with characterized cell/charger values and charge-cycle
validation; the existing gauge thresholds are retained otherwise.

## Main Buses and GPIOs

All I2C addresses below are 7-bit addresses.

| Function | GPIO / address |
| --- | --- |
| Mainboard I2C0 | v1.0: SDA 0, SCL 1; v1.1/v1.2: SDA 56, SCL 3 |
| Touch | Mainboard I2C, INT 6 |
| ES8311 | I2C `0x19`; MCLK 54, BCLK 37, WS 49, DOUT 52, DIN 40, PA_EN 45 |
| BMI270 | I2C `0x69`, INT 2 |
| BMM150 | I2C `0x11` and `0x12`, shared INT 2 |
| BQ27220 | I2C `0x55` |
| LCD QSPI (SPI3) | CS 50, D0 36, D1 51, D2 35, D3 9, TE 43 |
| LCD clock / reset | v1.0: SCLK 44, RST 42; v1.1/v1.2: SCLK 42, RST 44 |
| SPI NAND (SPI2) | CLK 20, MOSI 21, MISO 22, CS 23, HOLD 24, WP 25 |
| Buttons / motor | AI 7 and BOOT 61 (active-low); motor 8 (active-high) |
| Power control | 3.3 V rail 60 (active-low), shutdown 57 (open-drain, active-low); v1.0 codec rail 56 (active-high) |
| Status LED | v1.0 only: GPIO3, active-low |

## Expansion Slots

- Both slots use SDA 0 and SCL 1. They share mainboard I2C0 on v1.0; v1.1/v1.2 use dedicated I2C1.
- On v1.0 mainboards, the expansion module power rail shares `codec_3v3` (`GPIO56`), which `mosaico_modules.claim()` enables automatically (no-op on v1.2).
- The right slot is physically rotated by 180°, mirroring H1..H15 signals relative to the left slot; standard AT24C02 descriptor EEPROMs sit at `0x50` on the left (`GPIO14=0`) and `0x51` on the right (`GPIO39=1`).
- Right-slot `H1`/`H3`/`H5`/`H7`/`H9` (`GPIO49`/`GPIO52`/`GPIO54`/`GPIO37`/`GPIO40`) are exclusively occupied by the onboard ES8311 I2S bus.
- Right-slot `H13`/`H15` (`GPIO59`/`GPIO58`) are reserved by the default UART0 console.
- Camera modules (`0x07`) are supported only in the left slot (fixed EEPROM `0x50`), where native firmware services claim the slot automatically; some DVP signals conflict with USB Serial/JTAG.
- For dynamic slot discovery, exclusive `claim()`/`release()`, exact `H1..H15` pin mapping, I2C addresses, and Lua recipes across supported expansion modules, see [`components/lua_module_mosaico_modules/README.md`](components/lua_module_mosaico_modules/README.md) and the built-in `mosaico_expansion` Skill.

## Education subboards

Open **子板实验室** (Subboard Lab, `edu_hub`) from the Launcher or ask Xiaozhi to open it. Only the hub is available to voice among the education Apps. The hub watches without claiming. After a stable single match it returns the slot and generation to the host, which selects a built-in App from the firmware table. Two boards require an explicit selection. Child Apps run in independent foreground jobs and can also be launched directly with a matching board. A return or disconnect releases the driver before the hub resumes. Stopping the foreground job or launching another App ends the flow.

The [driver API and board table](components/lua_module_mosaico_modules/README.md#education-subboards) cover ten configurations. The right connector keeps UART0, disabling the key backlight and servos 3–4. Touch expansion requires the left connector.

### Verification

* Run the `app_test` and `edu_test` Linux test projects with the repository test runner. They check foreground handoff, writable overrides, slot changes, App controls and resource release. The education tests use the real LVGL runtime and a simulated module manager.
* On hardware, start with empty slots. Insert a board on each supported side, check the indicated slot and return without unplugging. Ensure the hub waits. Insert both boards, choose one manually, then unplug it and confirm the lease is released. Check that a camera, invalid EEPROM, unrecognized 0x22 revision or occupied slot never starts a child.
* Verify both key layouts and ring sizes, both matrix patterns, the three PWM channels, battery telemetry and an IR learn/replay cycle. Check the touch modes on the left. Exercise motor stop, servo release and harvest mode with unloaded actuators. Verify all outputs after exit or disconnect. Use a disposable NFC tag to check cancellation, page 4 readback and reader/emulator switching.
