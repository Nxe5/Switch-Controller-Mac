# Switch Lite -> Mac Controller Bridge

Turns a homebrew-enabled Nintendo Switch Lite into a wireless game controller for a Mac,
using [OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver)'s
already-signed virtual gamepad as the output, instead of writing our own DriverKit
extension.

```
Switch Lite (homebrew)  --Wi-Fi/UDP-->  mac-receiver  --OJD SDK Endpoint-->  virtual gamepad
switch-client/                          mac-receiver/                       any Mac app/game
```

## Status

| Piece | State |
| --- | --- |
| Wire protocol (`mac-receiver/src/protocol.rs`) | Done, unit tested |
| Mac receiver + OJD feed client (`mac-receiver/`) | Done, runnable now |
| `switch-sim` test tool (stands in for the Switch) | Done, runnable now |
| Switch homebrew client (`switch-client/`) | Written, **not yet build-tested** — needs devkitPro + real hardware |

## Protocol

See the doc comment at the top of `mac-receiver/src/protocol.rs` for the exact byte
layout. Short version:

- **Hello** (Switch -> Mac, 6 bytes): magic + a 4-digit pairing code, repeated until
  acknowledged. Prevents another device on the LAN from feeding your controller.
- **State** (Switch -> Mac, 14 bytes): the *entire* controller state every tick (buttons
  bitmask + both sticks), not per-button deltas. A dropped packet just means the next one
  re-asserts the truth, so nothing can get stuck held down.
- The Mac receiver has a 250ms watchdog: no packets for that long and it zeroes every
  input, so a lost Wi-Fi connection never leaves a button stuck in-game.

## Try it right now (no Switch needed yet)

This exercises the full Mac-side pipeline — pairing handshake, packet decoding, button
mapping — using `switch-sim` in place of a real Switch.

```sh
cd mac-receiver
cargo test                 # protocol encode/decode unit tests

# Terminal 1: the receiver, in print-only mode (no OJD required yet)
cargo run --bin mac-receiver -- --port 58123 --code 1234 --print

# Terminal 2: the simulator, pretending to be a Switch
cargo run --bin switch-sim -- --target 127.0.0.1:58123 --code 1234
```

You should see the receiver print live button/stick state, and see it print
`No packets for 250ms, releasing all inputs` a moment after you Ctrl+C the simulator.

## Driving a real virtual gamepad (once OJD is installed)

1. Install [OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver).
2. One-time setup:
   ```sh
   ojd access enable
   ojd access grant --token switch-lite --scope control
   # copy the printed token
   export OJD_TOKEN=ojd_...
   ```
3. Run the receiver with `--feed`:
   ```sh
   cargo run --bin mac-receiver -- --port 58123 --code 1234 --feed
   ```
4. Point `switch-sim` (or eventually the real Switch client) at it, same as above.
5. Any app using `GCController` (or Steam Input, with the usual caveats about generic vs.
   named controllers) should now see a gamepad moving.

## Building the real Switch client

Needs [devkitPro](https://devkitpro.org/) with the `switch-dev` package group.

```sh
cd switch-client
export DEVKITPRO=/opt/devkitpro   # wherever you installed it
make
```

Copy the resulting `switch-lite-controller.nro` to `/switch/` on the SD card and launch it
from the homebrew menu. On start it generates and displays a 4-digit pairing code and a
DPAD-driven IP entry screen (same pattern NXInput uses, since broadcast discovery is
unreliable behind most routers) — enter your Mac's local IP, then type the pairing code
into whichever Mac-side tool you're running (`switch-sim`'s `--code` or, eventually, a
real GUI app's pairing screen).

**This half is untested** — I don't have a devkitPro toolchain or real Switch hardware in
this environment. The C code mirrors `protocol.rs`'s byte layout exactly and reuses
libnx APIs the same way NXInput does (`padUpdate`, `padGetButtons`, `padGetStickPos`), but
treat it as a first draft to compile and debug on real hardware, not as verified.

## Next steps

- Swap the `--print` CLI flow for a small SwiftUI menu-bar app (connect/disconnect,
  button remapping, calibration) once the core pipeline is proven on real hardware.
- Touchscreen-as-trackpad is not implemented yet — it needs a second OJD feed concept (a
  mouse/digitizer, not a gamepad) or a separate path; see conversation notes.
- Consider proposing a native "Switch Lite" input source directly in OpenJoystickDriver's
  own Settings UI as a follow-up PR, once this standalone version is validated.
