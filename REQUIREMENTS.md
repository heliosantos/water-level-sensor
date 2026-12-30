# Water level sensor: requirements

Status: firmware tested on hardware by the user and working. Items marked **TBC** are open; items marked *(proposed)* are defaults not yet confirmed.

## Overview
Battery-powered Matter-over-Thread sensor, based on an ESP32-H2, that reports a tank's water level to Home Assistant as a single percentage.

## Sensing
- S1. 8 levels, one probe each, plus one common drive probe at the tank bottom.
- S2. Digital inputs only for level sensing; no calibration.
- S3. Each level uses the bench-tested circuit: drive GPIO -> water -> sense GPIO, with 470 kΩ from the sense GPIO to GND. Internal pulls disabled.
- S4. 9 GPIOs: 1 drive, 8 sense, plus 1 for the battery ADC (P4). See the pin map.
- S5. The drive pin is high only while reading (about 0.2 ms, 3 times per sample). No polarity reversal: the 470 kΩ resistor limits the current to about 7 µA in this direction, but nothing would limit it in reverse, so reversing would add corrosion.
- S6. Drive and sense pins are low or high impedance during sleep, so no current flows through the water.
- S7. 1 kΩ in series with the drive line only; the sense lines have none. *(proposed)* ESD protection, stainless steel or graphite probes.
- S8. Must work with roof-collected rainwater, which can conduct poorly. Guaranteed wet detection needs a water resistance below 1/3 of the pulldown: about 157 kΩ with 470 kΩ, or 333 kΩ with 1 MΩ. Final pulldown value **TBC** after V1.
- S9. Plastic tank, indoors; probe cables up to 20 cm. Electronics are kept above the highest water level and protected from splashes and condensation.
- S10. Probes are 1 cm apart vertically (7 cm from level 1 to level 8). The common probe is about 2 cm from them.
- S11. *(proposed)* Each sense probe has at most 5 mm of exposed metal and is insulated elsewhere. The common probe is a rod parallel to the probe column, exposed from below level 1 up to level 8.
- S12. *(proposed)* Sense probes are staggered sideways or separated by ribs, so droplets do not bridge neighbours.

## Pin map
Board: Tenstar ESP32-H2 SuperMini (USB-C, charge LED). 4 MB flash per published specs; confirm on the actual board.

| Function | GPIO |
|---|---|
| Drive (common probe) | 11 |
| Sense, levels 1-8 (bottom to top) | 24, 23, 0, 4, 5, 14, 12, 10 |
| Battery ADC | 1 |
| Factory reset (BOOT button) | 9 |
| Spare | 22 (inner pad) |

![Circuit diagram](docs/circuit.svg)

- GPIO 13 is unused: the on-board LED would disturb a 470 kΩ sense input.
- GPIO 23/24 are the UART pins, so the console uses USB. GPIO 24 is briefly an output during boot, with no series resistor to limit the current: never short the level 1 probe to GND.
- GPIO 2, 3, 8, 9 and 25 are strapping pins; 26/27 are USB.

## Level logic
- L1. Level = number of consecutive wet probes counted from the bottom, x 12.5 % (0-100 %).
- L2. The sampling period is configurable: 1 s, 10 s, 1 min or 10 min. *(proposed)* Default 1 min.
- L4. *(proposed)* Each sample takes 3 readings in quick succession, which must match. A change must then still be present about 3 s later before it is reported, to reject ripples and splashes.
- L3. *(proposed)* A wet probe above a dry one is a fault: apply L1 and log it to the console only. It is not shown in Home Assistant (decided).

## Matter
- M1. Matter over Thread, as a sleepy end device (Intermittently Connected Device).
- M2. Level exposed as a relative humidity sensor for compatibility. It will appear in Home Assistant as humidity unless customised there.
- M3. Report on change, plus the periodic reports the subscription requires.
- M4. Battery level is reported through the Power Source cluster (see P4-P6).
- M5. Commissioning over BLE. Holding the BOOT button for 10 s does a factory reset.
- M6. Firmware can be updated over Matter (see Firmware updates).
- M7. *(proposed)* The sampling period is set from Home Assistant through a Matter Mode Select endpoint with 4 options. It applies without a restart and survives restarts and updates.
- M8. The sampling period does not change how often the device reports (M3) or checks in with Thread.

## Firmware updates
- U1. The device is a Matter OTA Requestor. Home Assistant's Matter server is the provider.
- U2. Two app slots, no factory app slot. Needs 4 MB flash; the app must fit in one slot (about 1.9 MB at most).
- U3. Every release increases the software version number and is packaged as a Matter `.ota` image with matching vendor and product IDs.
- U4. *(proposed)* New firmware must join Thread within 30 minutes, or the previous version is restored. A crash or restart before then also restores it.
- U5. *(proposed)* Do not start an update when the battery is at 20 % or below.
- U6. Matter pairing and settings survive an update.
- U7. USB flashing remains available for development and recovery.

## Build and versioning
- B1. Builds run in the `espressif/esp-matter` Docker image through `tools/build.sh`; no local toolchain needed. Options: `--bump`, `--pack`, `--no-clean`, `--simulate` (level changes by itself, for testing without probes). It never touches the device.
- B2. Clean builds by default (removes `build/` and `sdkconfig`), so changes to `sdkconfig.defaults` always take effect.
- B3. `tools/version.py` manages the version: `show` (default), `bump`, `reset`, `pack`. Versions are `1.N`, where N is the Matter software version number.
- B4. The version must agree in `CMakeLists.txt`, `sdkconfig.defaults`, `sdkconfig` (if present) and `README.md`; `bump` and `pack` refuse to run otherwise.
- B5. `pack` checks that the built binary carries the current version, then writes `water-level-sensor-v1.N.ota`. A version number is never reused.
- B6. Vendor ID 0xFFF1 (test), product ID 0x8005 *(proposed)*. The product ID must not be used by any other device in the home, so updates cannot be offered to the wrong one.
- B7. The Docker image is pinned by digest in `tools/build.sh`, for repeatable builds.

## Power
- P1. At least 1 week per charge. *(proposed)* Single-cell Li-ion/LiPo of 1000 mAh or more, with built-in protection circuit, using the charger the board appears to have. Not LiFePO4: a Li-ion charger would overcharge it. The cell connects to the board's `+` and `-` pads.
- P2. Sleep between samples while staying attached to the Thread network.
- P3. Average current of 4 mA or less from the battery (1 week = 168 h, about 670 mAh; leaves margin on a 1000 mAh cell).
- P4. Battery voltage is measured with a voltage divider from battery positive (not the 3V3 pin) into GPIO 1. Uses the chip's factory ADC calibration; no user calibration.
- P5. Divider of 2 x 1 MΩ with 100 nF from the ADC pin to GND (fitted): 2.1 V at the pin and about 2.1 µA at 4.2 V.
- P6. *(proposed)* Measure once an hour and at boot. Report a percentage and a low-battery warning, using a voltage curve for the chosen battery. The measured voltage is always reported, even when no battery is detected, so that Home Assistant creates its entity.

## External dependencies
- Home Assistant with the Matter integration.
- A Thread border router (available).
- Home Assistant's Matter server (matter.js based) accepts uploaded custom `.ota` files. It keeps every uploaded version, so older ones for this product ID are deleted after each upload; it may otherwise serve an old one.

## Out of scope for now
- Per-level entities, "low"/"full" contact sensors, pump or valve control, Matter certification.

## To verify
- V1. With only the tip of the top probe wet, in rainwater from the actual tank (ideally after heavy rain), the sense pin is at least 0.75 x VDD.
- V2. After the water drops, each probe returns to dry within 1 min, including with its neighbour below still wet.
- V3. Home Assistant shows the percentage and battery status, and stays available while the device sleeps.
- V4. Average current is measured at all 4 sampling periods and meets P3, including at 1 s.
- V5. An update from Home Assistant completes on battery, keeps the pairing, and a deliberately broken image rolls back.
- V6. App size fits its slot with room to grow.

## Open questions
1. Board: whether the on-board charger works and its charge current; measured sleep current.
