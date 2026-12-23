[![Build](https://github.com/CANnectivity/cannectivity/actions/workflows/build.yml/badge.svg)](https://github.com/CANnectivity/cannectivity/actions/workflows/build.yml?query=branch%3Amain)
[![Docs](https://github.com/CANnectivity/cannectivity/actions/workflows/docs.yml/badge.svg)](https://github.com/CANnectivity/cannectivity/actions/workflows/docs.yml?query=branch%3Amain)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/CANnectivity/cannectivity/badge)](https://scorecard.dev/viewer/?uri=github.com/CANnectivity/cannectivity)
[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/10191/badge)](https://www.bestpractices.dev/projects/10191)

# CANnectivity

## Overview

CANnectivity is an open source firmware for Universal Serial Bus (USB) to Controller Area Network
(CAN) adapters.

The firmware implements the Geschwister Schneider USB/CAN device protocol (often referred to as
"gs_usb").  This protocol is supported by the Linux kernel SocketCAN [gs_usb
driver](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/drivers/net/can/usb/gs_usb.c),
by [python-can](https://python-can.readthedocs.io/en/stable/interfaces/gs_usb.html), and by many
other software packages.

The firmware, which is based on the [Zephyr RTOS](https://www.zephyrproject.org), allows turning
your favorite microcontroller development board into a full-fledged USB to CAN adapter.

CANnectivity is licensed under the [Apache-2.0 license](LICENSE). The CANnectivity documentation is
licensed under the [CC BY 4.0 license](doc/LICENSE).

## Firmware Features

The CANnectivity firmware supports the following features, some of which depend on hardware support:

- CAN classic
- CAN FD (flexible data rate)
- Fast-speed and Hi-speed USB
- Multiple, independent CAN channels
- LEDs:
  - CAN channel state LEDs
  - CAN channel activity LEDs
  - CAN channel error LEDs
  - Visual CAN channel identification
- GPIO-controlled CAN bus termination resistors
- Hardware timestamping of received and transmitted CAN frames
- CAN bus state reporting
- CAN bus error reporting
- Automatic gs_usb driver loading under Linux using custom [udev rules](99-cannectivity.rules)
- Automatic WinUSB driver installation under Microsoft Windows 8.1 and newer
- USB Device Firmware Upgrade (DFU) mode

## Hardware Requirements

Since the CANnectivity firmware is based on the Zephyr RTOS, it requires Zephyr support for the
board it is to run on. The board configuration must support both an USB device driver and at least
one CAN controller.

Check the list of [supported boards](https://docs.zephyrproject.org/latest/boards/index.html) in the
Zephyr documentation to see if your board is already supported. If not, have a look at the
instructions in the [board porting
guide](https://docs.zephyrproject.org/latest/hardware/porting/board_porting.html).

## Board Configuration

By default, CANnectivity relies on the
[devicetree](https://docs.zephyrproject.org/latest/build/dts/index.html) `zephyr,canbus` chosen node
property for specifying the CAN controller to use. If a devicetree alias for `led0` is present, it
is used as status LED. This means that virtually any Zephyr board configuration supporting USB
device, a CAN controller, and an optional user LED will work without any further configuration.

Advanced board configuration (e.g. multiple CAN controllers, multiple LEDs, hardware timestamp
counter) is also supported via devicetree overlays. Check the description for the
[cannectivity](app/dts/bindings/cannectivity.yaml) devicetree binding and [example devicetree
overlays](app/boards).

## Workspace Setup

Building the CANnectivity firmware requires a proper Zephyr development environment. This repository
can either be used as a stand-alone Zephyr workspace or it can be added to an existing Zephyr
workspace as a module.

### Stand-alone Workspace

Follow the official [Zephyr Getting Started
Guide](https://docs.zephyrproject.org/latest/develop/getting_started/index.html) until the "Get the
Zephyr source code" step.

Replace the instructions for getting the Zephyr source code with the command below. This will clone
the CANnectivity firmware repository and download the necessary Zephyr modules:

```shell
west init -m https://github.com/CANnectivity/cannectivity --mr main <workspace directory>
cd <workspace directory>
west update
```

After performing the step above, continue with installing the Zephyr SDK according to the
instructions found in the Zephyr Getting Started Guide.

### CANnectivity as a Zephyr Module

The CANnectivity firmware repository is a [Zephyr
module](https://docs.zephyrproject.org/latest/develop/modules.html) which allows for adding it to an
existing Zephyr workspace, either for building the CANnectivity firmware as part of an existing
workspace, or for reuse of its components (i.e. the "gs_usb" protocol implementation) outside of the
CANnectivity firmware application.

To pull in CANnectivity as a Zephyr module, either add it as a West project in the `west.yaml` file
or pull it in by adding a submanifest (e.g. `zephyr/submanifests/cannectivity.yaml`) file with the
following content and run `west update`:

```yaml
manifest:
  projects:
    - name: cannectivity
      url: https://github.com/CANnectivity/cannectivity.git
      revision: main
      path: custom/cannectivity # adjust the path as needed
```

Some boards require patches to Zephyr modules, which are listed in
[zephyr/patches.yml](zephyr/patches.yml) (e.g. a Renesas HAL fix for USB OUT transfers needed by
`ek_ra4l1`). Apply them using [`west
patch`](https://docs.zephyrproject.org/latest/develop/west/zephyr-cmds.html#working-with-patches-west-patch)
after running `west update`:

```shell
west patch apply
```

When using CANnectivity as a Zephyr module, run `west patch --src-module cannectivity apply` instead.

### Building and Running

After setting up a workspace, build the CANnectivity firmware in its default configuration for your
board (here `lpcxpresso55s16`) using `west`:

```shell
west build -b lpcxpresso55s16/lpc55s16 cannectivity/app/
```

To use the `debug` configuration, which has logging enabled, set `FILE_SUFFIX=debug`:

```shell
west build -b lpcxpresso55s16/lpc55s16 cannectivity/app/ -- -DFILE_SUFFIX=debug
```

After building, the firmware can be flashed to the board by running the `west flash` command.

## USB Device Firmware Upgrade (DFU) Mode

CANnectivity supports USB Device Firmware Upgrade
([DFU](https://docs.zephyrproject.org/latest/services/device_mgmt/dfu.html)) via the
[MCUboot](https://www.trustedfirmware.org/projects/mcuboot/) bootloader. This is intended for use
with boards without an on-board programmer.

To build CANnectivity with MCUboot integration for USB DFU use
[sysbuild](https://docs.zephyrproject.org/latest/build/sysbuild/index.html) when building for your
board (here `frdm_k64f`):

```shell
west build -b frdm_k64f/mk64f12 --sysbuild cannectivity/app/
```

After building, MCUboot and the CANnectivity firmware can be flashed to the board by running the
`west flash` command.

Subsequent CANnectivity firmware updates can be applied via USB DFU using
[dfu-util](https://dfu-util.sourceforge.net/):

```shell
dfu-util -D build/app/zephyr/zephyr.signed.bin.dfu
```

The `dfu-util` command will automatically switch the firmware into DFU mode and reboot into the new
firmware once completed.

If your board has a dedicated DFU button (identified by the `mcuboot-button0` devicetree alias), it
can also be used to force the firmware into DFU mode by pressing and holding it for 5 seconds. If
your board has a DFU LED (identified by the `mcuboot-led0` devicetree alias), the LED will flash
while the DFU button is being held and change to constant on once DFU mode is activated. Refer to
your board documentation for further details.
