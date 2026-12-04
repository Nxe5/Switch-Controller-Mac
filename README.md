# Switch Lite -> Mac Controller Bridge

Turns a homebrew-enabled Nintendo Switch Lite into a wireless game controller for a Mac.
Confirmed working end-to-end on real hardware: every button, both sticks, and real
in-game input (tested in nxnative's Ocarina of Time, which joined the Switch as player 1
and responded to live input).

## How it works

```
Switch Lite (homebrew)  --Wi-Fi/UDP-->  mac-receiver  --OJD SDK Endpoint-->  virtual gamepad
switch-client/                          mac-receiver/                       any Mac app/game
                                              ^
                                        mac-app/ (optional)
                                     SwiftUI status/visualization
```

- **`switch-client/`** — a libnx homebrew app. Reads buttons/sticks each frame and streams
  a full-state UDP packet to the Mac (see [Protocol](#protocol) below).
- **`mac-receiver/`** — a Rust program. Decodes those packets, applies a stuck-button
  watchdog, and forwards live state into OpenJoystickDriver's virtual gamepad feed.
- **`mac-app/`** — a SwiftUI menu-bar app that runs `mac-receiver` as a subprocess and
  shows live connection/button/stick status. Optional — `mac-receiver` works standalone
  from the command line.

## Why OpenJoystickDriver

macOS blocks third-party apps from creating a virtual game controller at all, unless
Apple has granted that app's developer a restricted entitlement
(`com.apple.developer.hid.virtual.device`) after manual review. We don't have that
entitlement, and getting one just to reinvent what already exists isn't worth it.

[OpenJoystickDriver](https://github.com/OpenJoystickDriver/OpenJoystickDriver) (OJD) is a
signed, notarized, open-source app whose maintainer already has that entitlement. It
exposes a public local SDK Endpoint (a Unix socket) specifically so other programs can
feed it input and get a real virtual gamepad out the other end — exactly what
`ojd virtual feed` does from the CLI, and what our `mac-receiver` does programmatically.

**OJD is a dependency, not a replacement for anything here.** Everything in this repo —
the wire protocol, pairing, watchdog, the Switch homebrew app, the Rust receiver, the
SwiftUI UI — is our own code. OJD just supplies the one piece macOS won't let us build
ourselves.

### A bug we found, and the fix

Earlier OJD builds (0.6.0-alpha.3 through 0.6.0) had a bug where a software-driven virtual
gamepad feed would connect and be listed by consumers (`GCController`, raw HID) but never
actually deliver live input values — confirmed with a raw `IOHIDManager` probe,
independent of our own code. Filed as
[OpenJoystickDriver#86](https://github.com/OpenJoystickDriver/OpenJoystickDriver/issues/86);
fixed as of **0.6.2**. If input seems "connected but frozen" in a game, check your OJD
version first.

### What's coming: native support

The OJD maintainer built a `NetworkController` feature matching our exact wire protocol
(same magic bytes, packet sizes, port, pairing scheme — see
[OpenJoystickDriver#87](https://github.com/OpenJoystickDriver/OpenJoystickDriver/issues/87)
and their [`docs/sdk/network-controller.md`](https://github.com/OpenJoystickDriver/OpenJoystickDriver/blob/main/docs/sdk/network-controller.md)),
slated for their `0.7.0` release. Once that ships, OJD can listen for the Switch's UDP
packets directly — `switch-client/` would work completely unchanged, and `mac-receiver`
becomes optional for the core gamepad path. Not available yet; `0.7.0` hasn't been tagged.

## Status

| Piece | State |
| --- | --- |
| Wire protocol (`mac-receiver/src/protocol.rs`) | Done, unit tested |
| Mac receiver + OJD feed client (`mac-receiver/`) | **Confirmed working on real hardware and in a real game** |
| Switch homebrew client (`switch-client/`) | **Confirmed working on real hardware** — all buttons, both sticks, pairing |
| SwiftUI menu-bar app (`mac-app/`) | Working (view-only: status + live visualization, no remapping yet) |
| Touchscreen-as-trackpad | Not implemented |
| Remapping / stick calibration UI | Not implemented |

## Setup

### 1. Install OpenJoystickDriver

Download the latest signed release from
[OpenJoystickDriver's releases](https://github.com/OpenJoystickDriver/OpenJoystickDriver/releases)
(0.6.2 or later — earlier builds have the bug above). Launch it once, then in its main
window's **Access** sidebar area:

1. Turn on the **Local endpoint**.
2. Under **Tokens**, create one (name it anything, e.g. `switch-lite`, grant it the
   **Control** scope). Copy the token — it's shown only once.

If you installed OJD's command-line tool too, you can do this via `ojd access enable` and
`ojd access grant --token switch-lite --scope control` instead.

### 2. Build and run the Mac receiver

```sh
cd mac-receiver
cargo build
export OJD_TOKEN=ojd_...   # the token from step 1
cargo run --bin mac-receiver -- --print --feed
```

It prints a UDP port (default 58123) and a random 4-digit pairing code — you'll enter
both on the Switch.

### 3. Build and run the Switch client

Needs [devkitPro](https://devkitpro.org/) with the `switch-dev` package group, and a
homebrew-enabled Switch (Atmosphère + hbmenu).

```sh
cd switch-client
export DEVKITPRO=/opt/devkitpro   # wherever you installed it
make
```

Copy the resulting `switch-lite-controller.nro` to `/switch/` on the SD card and launch it
from hbmenu.

- **Setup screens**: D-pad left/right selects an IP octet or pairing-code digit, up/down
  changes it — hold up/down to speed through the full range instead of one tick at a time.
  Enter the Mac's local IP first, then the pairing code the receiver printed.
- **While streaming**: press `+` and `-` together to disconnect. Hold **L3+R3** (click
  both sticks) together to toggle the screen off/on — the LCD backlight only, not sleep,
  so input keeps streaming the whole time; useful once you're not looking at the handheld's
  own screen anymore. (Note: L3+R3 still reaches the game as pressed in that same instant.)

Once paired, any app reading `GCController` or raw HID gamepads — Steam, `GCController`
-based games, nxnative (tested directly) — should see it as a real connected controller.

### Optional: the menu-bar app

```sh
cd mac-app
swift run
```

Shows live connection status, pairing code, and a button/stick visualization. It launches
its own `mac-receiver` subprocess — don't run both at once on the same port.

## Testing without a Switch

`mac-receiver` ships a `switch-sim` binary that pretends to be a Switch, for exercising
the whole pairing/decode/feed pipeline without real hardware:

```sh
cd mac-receiver
cargo test                                                  # protocol unit tests
cargo run --bin mac-receiver -- --print                     # terminal 1
cargo run --bin switch-sim -- --code <printed-code>          # terminal 2
```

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
- `mac-receiver` also only forwards a `Frame` to OJD immediately on state change (plus a
  periodic keepalive), so a button tap shorter than the keepalive interval is never missed.

## Not yet built

- **Touchscreen-as-trackpad.** Doesn't need OJD at all — moving the system cursor only
  needs Accessibility permission (`CGEventPost`), so this would be a separate addition to
  `mac-receiver` and a new packet type, not a gamepad feature.
- **Remapping and stick calibration UI**, in `mac-app`.
- **Rumble pass-through** — OJD already sends us `RumbleCommand` events when a game
  rumbles the pad; we don't forward them to the Switch's own HD rumble hardware yet.
- **Linux port** — would be simpler than the Mac story: Linux's `uinput` lets any
  permitted process create a virtual input device directly, no entitlement needed. The
  Switch-side app and wire protocol would carry over unchanged; only `mac-receiver`'s
  `ojd.rs` would be swapped for a `uinput`-based backend.
