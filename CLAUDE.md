# Working on this repo

Battery-powered ESP32-H2 sensor that reports a rainwater tank's level (8 probes,
one percentage) to Home Assistant over Matter/Thread.

`REQUIREMENTS.md` is the source of truth for scope, pin map and design decisions.
Read it first. Items marked *(proposed)* are not confirmed by the user, and **TBC**
items are open. Update it when a decision changes.

**Status:** scoping done, no firmware yet. The build files and tools described below
are planned and do not exist until the prototype is created.

## Hard rule: do not touch the device

Never flash, monitor, run `esptool.py` or otherwise open the serial port. The user
does that. Building and packing are fine.

## Build and release (planned)

- `tools/build.sh` builds in the `espressif/esp-matter` Docker image (uses `sudo docker`).
  Clean build by default. Options: `--bump`, `--pack`, `--no-clean`.
- `tools/version.py` has `show` (default, read-only), `bump`, `reset` and `pack`.
  Do not edit version numbers by hand; they live in several files that must agree.
- Always bump before a build that will be released. The device only accepts a strictly
  higher version number, so never reuse one.
- After a build, run `tools/version.py show` and report the actual result.
- After uploading a new `.ota` to Home Assistant's Matter server (matter.js based),
  delete the older versions for this product ID. It may otherwise serve an old one.

## Design constraints that are easy to break

- Level sensing is digital only, with no calibration. The ADC is only for the battery.
- Never leave DC across the probes: drive only while reading, then reverse polarity for
  an equal time. Probe pins are low or high impedance during sleep.
- Keep internal pull-ups and pull-downs off on sense pins; the external pulldown sets
  the threshold.
- GPIO 13 has an on-board LED, so it cannot be a sense pin.
- The device is a sleepy Thread end device. Avoid anything that keeps it awake, and
  check changes against the current budget in P3.
- `sdkconfig` is generated. Change `sdkconfig.defaults` and do a clean build, or the
  change will not take effect.

## Style

- Comments explain a non-obvious *why*, not *what*.
- State what was tested and what was not. Hardware behaviour is only confirmed by the
  user's measurements.
