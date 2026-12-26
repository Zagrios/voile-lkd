# DualSense Edge USB experiment

This is an optional test peer for the Linux engine. It needs the matching
`winebus.sys` changes in [voile-wine](https://github.com/Zagrios/voile-wine).
It is separate from the default SDL build. Use one wired DualSense Edge
and a disposable **development** runtime. Leave the installed release alone.

## Build and select the service

Build the Unix side of winebus from the companion branch for x86-64 Linux.
For the Rocket League experiment define `EDGE_AS_DUALSENSE` when compiling
`bus_obelisk.c`. Without it Windows sees the real Edge product ID.
Put the resulting `winebus.so` in the development runtime under
`linux/wine/lib/wine/x86_64-unix/`. Use the same Wine revision and ABI as
the rest of the development runtime.

From the voile-lkd checkout, set `ENGINE` to the absolute path of the
development runtime's `linux/engine` directory. Run once in a fresh copy.

```sh
(
  set -eu
  : "${ENGINE:?Set ENGINE to the development engine directory}"
  test -f "$ENGINE/obelisk-input"
  test ! -e "$ENGINE/obelisk-input.stock"
  clang -O2 -Wall -Wextra -Werror -Iinput input/edge_host.c \
    -framework IOKit -framework CoreFoundation -o "$ENGINE/edge-host"
  mv "$ENGINE/obelisk-input" "$ENGINE/obelisk-input.stock"
  install -m 755 input/dispatch-input.sh "$ENGINE/obelisk-input"
)
```

For the compatibility build only, `touch "$ENGINE/dualsense-mode"` labels
the launch log. The compiler define in Wine selects the actual product ID.
Start Rocket League from Epic with Wine Linux. The dispatcher checks the
normalized title and excludes Steam launches. Other titles use the original
service. To revert, close the game and deselect the development runtime.

## Check the path

```sh
clang -Wall -Wextra -Werror -Iinput tests/input/test_overlay.c -o /tmp/edge-overlay-test
/tmp/edge-overlay-test
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -Werror tests/input/edge_probe.c \
  -o /tmp/edge-probe.exe -lhid -lsetupapi -lxinput
```

Run the probe under this Wine with the service's private socket directory
bound at `/run/obelisk`. To run the service outside the game launcher,
use `"$ENGINE/edge-host" --dir sockets` in a fresh private directory.
The probe expects a single USB Edge (054c:0df2), changing 64-byte input
reports and no XInput controller. Pass `--dualsense` first to expect
054c:0ce6. Add `--watch` to inspect axes and buttons or `--absent` to check
the disconnected case. A Windows pass alone does not establish game support.

For a hardware-free round trip, run `python3 tests/input/edge_fixture.py`
from a checkout with no existing `sockets` directory, bind the resulting
directory in an isolated test prefix and run the probe with `--fixture`.
Use `--dualsense --fixture` for the compatibility build. Only the test
peer returns the firmware marker that permits the probe to send a test
output. Stop the fixture and remove its socket directory after use.

The service only opens USB 054c:0df2. It forwards the HID descriptor and
input reports, neutralizes controls under the Obelisk overlay and snapshots
feature reports 05, 09 and 20 when available. Applications in the guest
can read device pairing information from report 09. Use a trusted guest.
The service permits output 02, with
no feature writes. Output delivery to the socket does not prove rumble.
Bluetooth, multiple controllers and display sleep during long sessions
are outside this experiment.
