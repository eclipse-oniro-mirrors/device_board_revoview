# WUKONG100 input routing

This patch targets the WUKONG100 Linux 6.6 source tree after the p7885
platform patch and this board's HDF patch. It replaces the RK3568 board
integration for the S9 input-routing change; RK805-specific changes do not apply.

## Configuration

Set `CONFIG_INPUT_HDF_ROUTE_TYPES` in `wukong100_defconfig`, or override it
at boot using `input_core.hdf_types=<mask>`. The parameter is read-only after
boot. Each registered `input_dev` retains its route until removal.

| Bit | Device type |
| --- | --- |
| 0x01 | Touch |
| 0x02 | Encoder |
| 0x04 | Mouse |
| 0x08 | Keyboard |
| 0x10 | Joystick/gamepad |
| 0x20 | Trackball |

A set bit selects HDF; a clear bit selects Linux input handlers. The generic
Kconfig default is `0x00`. WUKONG100 explicitly selects `0x3f` in its defconfig.
Use `0x00` for Linux, or `0x3b` to send mice through Linux and the other recognized
types through HDF. Classification uses capabilities and the existing device-name
fallbacks. Unrecognized devices and failed HDF registrations use Linux. This
setting does not control independently implemented HDF drivers.

The MMI `input_feature_raw_event` feature defaults to `false`. WUKONG100 enables
it explicitly in its product configuration to consume HDF events directly. With
the feature disabled, MMI retains libinput and the existing HDF-to-uinput bridge.

## Frame and state handling

The native input core maintains key, switch and multi-touch state, including
slot selection, internally generated releases and inhibition. The completed
core event batch goes to exactly one destination: HDF or Linux input handlers.
HID registration and direct SYN reporting are removed to prevent duplicates.
HDF-routed devices that advertise EV_REP retain native input-core autorepeat.
HidReportInputEvent() enqueues completed events without starting the legacy
HDF repeat timer. Linux handlers are skipped, while key presses and releases
still start and stop core autorepeat; generated repeats follow the same HDF
route. Output injections still reach hardware callbacks;
input injections on the HDF route are consumed without changing input state
or being echoed to HDF. Devices routed through Linux retain native injection.

The HDF pointer is published/detached under the input event lock. A removed HDF
device cannot fall back to Linux for late events. This lock does not replace
the HDF backend's own timer/lifetime synchronization.

## Board keys

WUKONG100's `ums9620-base.dts` defines power and volume keys in one `gpio-keys`
device with wakeup enabled. That device does not match the six routed types and
therefore retains Linux input reporting. All its keys and synchronization events
stay together. GPIO wakeup configuration remains in the platform driver/DTS.
Screen state changes are handled by the power/display services.

## Build

```sh
cd /home/longdiye/S9
ulimit -n 65535
./build.sh --product-name wukong100 --build-target kernel --ccache --ninja-args=-j48
./build.sh --product-name wukong100 --build-target images --ccache --gn-args make_pac_format_image=true --ninja-args=-j48
```

The kernel is built from `kernel/linux/linux-6.6`; WUKONG100 does not use a
prebuilt kernel in this build path. Boot packing depends on the newly built
Image, DTB/DTBO and ramdisk. The updater reuses the DTB produced by normal boot
packing. Input-consuming modules, including `gslx680.ko`, must be rebuilt with
the same kernel configuration and headers because modversions is enabled.

Local compile, static-check and host regression results are recorded separately
from this source guide. They do not establish device behavior or online PR gate
results. Verify touch press/move/release, board keys, suspend/wakeup and hotplug
on hardware before treating runtime adaptation as complete.
