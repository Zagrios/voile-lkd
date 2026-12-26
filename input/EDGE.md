# DualSense Edge over USB

`obelisk-input` uses SDL3 by default. To pass one wired DualSense Edge
directly to Wine as a USB HID gamepad, set `OBELISK_CONTROLLER_MODE` in
the macOS service's environment before it starts. Setting it only inside
the guest has no effect. The choice applies to all clients of that service.

| Service setting | Service input | Device presented by Wine |
|---|---|---|
| Unset, empty or unrecognized | SDL3 | Standard Obelisk gamepads |
| `usb-edge` | USB Edge | DualSense Edge (`054c:0df2`) |
| `dualsense` | USB Edge | DualSense (`054c:0ce6`) |

Both USB modes require the same physical Edge (`054c:0df2`). The service
sends that ID with event 110 (`usb-edge`) or 113 (`dualsense`). Only Wine
changes the product ID for compatibility. The USB modes skip SDL3 even
when the controller is disconnected. To restore SDL3, unset the variable
and restart the service.

## Build and select the service

Build from the voile-lkd checkout with Xcode, CMake and Ninja. The
resulting binary supports all three modes. For a standalone test, start
it with a fresh private socket directory and bind that directory at
`/run/obelisk` in the guest.

```sh
./input/build.sh
OBELISK_CONTROLLER_MODE=usb-edge ./input/bin/obelisk-input --dir sockets
```

For the Linux engine, use a development runtime with this binary in
`linux/engine/` and a matching [voile-wine](https://github.com/Zagrios/voile-wine)
build that understands the USB events in [edge_wire.h](edge_wire.h).
Build the Unix side of winebus for x86-64 Linux with the runtime's Wine
revision and ABI. Place `winebus.so` in `linux/wine/lib/wine/x86_64-unix/`.
Both USB modes use the same Wine build.

## Check the path

```sh
mkdir -p tests/input/bin
clang -Wall -Wextra -Werror -Iinput tests/input/test_overlay.c -o tests/input/bin/edge-overlay-test
tests/input/bin/edge-overlay-test
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Werror tests/input/edge_probe.c \
  -o tests/input/bin/edge-probe.exe -lhid -lsetupapi -lxinput
```

Run the probe under this Wine with the service's private socket directory
bound at `/run/obelisk`.
The probe expects a single USB Edge (054c:0df2), changing 64-byte input
reports and no XInput controller. Pass `--dualsense` first to expect
054c:0ce6. Add `--watch` to inspect axes and buttons or `--absent` to check
the disconnected case. A Windows pass alone does not establish game support.

For a hardware-free round trip, run the test peer in place of the service
from a checkout with no existing `sockets` directory. Bind the resulting
directory at `/run/obelisk` in an isolated test guest.

| Test peer command | Probe arguments |
|---|---|
| `OBELISK_CONTROLLER_MODE=usb-edge python3 tests/input/edge_fixture.py` | `--fixture` |
| `OBELISK_CONTROLLER_MODE=dualsense python3 tests/input/edge_fixture.py` | `--dualsense --fixture` |

The test peer defaults to `usb-edge`. Only the test peer returns the
firmware marker that permits the probe to send a test output. Stop the
fixture and remove its socket directory after use.

## USB access and limits

In either USB mode the service only opens USB 054c:0df2. It forwards the HID descriptor and
input reports, neutralizes controls under the Obelisk overlay and snapshots
feature reports 05, 09 and 20 when available. Applications in the guest
can read device pairing information from report 09. Use a trusted guest.
Wine's optional `+hid` trace can include that data. Redact it before sharing logs.
The service permits output 02 and rejects feature writes. Output delivery
to the socket does not prove rumble. USB modes do not support Bluetooth
or multiple controllers. Unlike SDL3, the USB path does not declare user
activity to macOS, so the display may sleep during long sessions.
