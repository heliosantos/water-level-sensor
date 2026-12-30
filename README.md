# Water Level Sensor

Battery-powered ESP32-H2 sensor that reports a tank's water level to Home Assistant
over Matter/Thread: 8 probes, one percentage in 12.5 % steps, a sampling period
dropdown, battery status and updates over Matter. Design and wiring are in
[REQUIREMENTS.md](REQUIREMENTS.md).

![Circuit diagram](docs/circuit.svg)

## Build

Needs only Docker. The first build downloads a large image.

```bash
tools/build.sh                    # clean build
tools/build.sh --simulate         # level steps up and down by itself, no probes needed
tools/build.sh --bump --pack      # release: new version and .ota image
```

## Flash

From this folder, with the board connected over USB:

```bash
IMAGE=$(sed -n 's/^IMAGE="\(.*\)"/\1/p' tools/build.sh)  # same image as the build
docker run --rm -it --device /dev/ttyACM0 -v "$PWD":/workspace \
  "$IMAGE" bash -c "cd /workspace && idf.py -p /dev/ttyACM0 flash monitor"
```

If the board is not detected, hold BOOT, press RST, then release BOOT.
The device does not sleep while a computer is connected over USB.

## Pair

The setup code and QR link are printed on the serial console at boot. They are the
SDK's test codes, shared by all test devices, so pair one device at a time.

Hold BOOT for 10 seconds to factory reset. Do not hold it while powering up; that
starts the bootloader instead.

## Update over Matter

The firmware currently builds as version 1.2 (`CONFIG_DEVICE_SOFTWARE_VERSION_NUMBER=2`).
Release with `tools/build.sh --bump --pack`, then upload the resulting
`water-level-sensor-v1.2.ota` in the Matter server's dashboard. `pack` runs:

```bash
ota_image_tool.py create -v 0xFFF1 -p 0x8005 -vn 2 -vs "1.2" -da sha256 build/water-level-sensor.bin <image>.ota
```

The server needs test-net DCL enabled to accept custom images. Delete older versions
for product `8005` from its store after each upload; it may otherwise serve an old one.

New firmware must join Thread within 30 minutes or the previous version is restored.
Updates are not started when the battery is at 20 % or below.
