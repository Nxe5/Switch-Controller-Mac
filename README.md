# Switch Lite -> Mac Controller Bridge

Turns a homebrew-enabled Nintendo Switch Lite into a wireless game controller for a Mac.
Confirmed working end-to-end on real hardware: every button, both sticks, and real
in-game input (tested in nxnative's Ocarina of Time, which joined the Switch as player 1
and responded to live input).

## How it works

As of [OpenJoystickDriver](https://gitlab.com/xte/openjoystickdriver/OpenJoystickDriver)
(OJD) **0.7.0+**, OJD listens for the Switch directly — no Mac-side receiver required:

```
Switch Lite (homebrew)  --Wi-Fi/UDP-->  OpenJoystickDriver  -->  virtual gamepad
switch-client/                          (Network Controller)     any Mac app/game
```

- **`switch-client/`** — a libnx homebrew app. Reads buttons/sticks each frame and streams
  a full-state UDP packet to the Mac (see [Protocol](#protocol) below). Unchanged —
  OJD's native listener speaks the exact same wire format.
- **`mac-receiver/`** and **`mac-app/`** — our original Rust/SwiftUI bridge, kept in the
  repo as an optional fallback (see [Legacy bridge](#legacy-bridge-mac-receiver--mac-app)).
  Not needed for normal use anymore.

## Why OpenJoystickDriver

macOS blocks third-party apps from creating a virtual game controller at all, unless
Apple has granted that app's developer a restricted entitlement
(`com.apple.developer.hid.virtual.device`) after manual review. We don't have that
entitlement, and getting one just to reinvent what already exists isn't worth it.

OJD is a signed, notarized, open-source app whose maintainer already has that
entitlement, and — as of 0.7.0 — a built-in **Network Controller** listener that speaks
our exact wire protocol (OJD's maintainer modeled it on our documented format; this
repository has no license, so OJD shares no code with it, only the protocol shape).

> [!NOTE]
> OpenJoystickDriver moved from GitHub to GitLab in early December 2026 after GitHub
> suspended the maintainer's account without explanation. Use the GitLab links below —
> old GitHub links/issue numbers no longer resolve.

### A bug we hit before, now fixed

Earlier OJD builds (0.6.0-alpha.3 through 0.6.0) had a bug where a software-driven virtual
gamepad feed would connect and be listed by consumers (`GCController`, raw HID) but never
actually deliver live input values. Fixed as of **0.6.2**. Not relevant to the native
Network Controller path below, but still worth knowing if you fall back to the legacy
bridge on an older OJD build.

## Status

| Piece | State |
| --- | --- |
| Wire protocol (`mac-receiver/src/protocol.rs`) | Done, unit tested |
| Switch homebrew client (`switch-client/`) | **Confirmed working on real hardware** — all buttons, both sticks, pairing |
| Remembers last-used IP/code (`switch-client/`) | Done — saved on successful pairing, prefilled next launch |
| Auto-reconnect after console sleep (`switch-client/`) | Done — re-pairs automatically on wake, no restart needed |
| OJD Network Controller (native, 0.7.0+) | **Primary path** — no Mac-side build required |
| Legacy Mac receiver + OJD feed client (`mac-receiver/`) | Kept as a fallback, still functional |
| Legacy SwiftUI menu-bar app (`mac-app/`) | Kept as a fallback (view-only: status + live visualization, no remapping yet) |
| Touchscreen-as-trackpad | Not implemented |
| Remapping / stick calibration UI | Not implemented |

## Setup

### 1. Install OpenJoystickDriver 0.7.1+

Download the latest signed release from
[OJD's GitLab releases](https://gitlab.com/xte/openjoystickdriver/OpenJoystickDriver/-/releases)
(0.7.1 or later — earlier than 0.7.0 doesn't have the Network Controller listener; 0.6.2+
is required if you fall back to the legacy bridge instead).

### 2. Enable the Network Controller listener

It's off by default. Either through the app's settings, or via the `ojd` CLI:

```sh
ojd network-controller enable
ojd network-controller status      # shows the UDP port and the 4-digit pairing code
```

Note the **port** (default `58123`) and the **pairing code** — you'll enter both on the
Switch. Run `ojd network-controller regenerate-code` any time to rotate the code, which
unpairs whatever was previously connected.

### 3. Find your Mac's local IP

```sh
ipconfig getifaddr en0   # Wi-Fi; try en1/en0 depending on your setup
```

Or System Settings -> Wi-Fi -> Details -> TCP/IP. You'll enter this on the Switch too.

### 4. Build and run the Switch client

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
  Enter the Mac's local IP first (step 3), then the pairing code from step 2. After your
  first successful pairing, both screens default to the IP/code that worked last time
  (saved to `sdmc:/switch/switch-lite-controller.cfg`), so most launches just need you to
  confirm through both screens rather than re-enter everything.
- **While streaming**: press `+` and `-` together to disconnect. Hold **L3+R3** (click
  both sticks) together to toggle the screen off/on — the LCD backlight only, not sleep,
  so input keeps streaming the whole time; useful once you're not looking at the handheld's
  own screen anymore. (Note: L3+R3 still reaches the game as pressed in that same instant.)
- **Console sleep**: if the Switch itself goes to sleep (not the backlight toggle above)
  and wakes back up, the client detects the wake event, tears down the now-dead socket,
  and automatically re-pairs with the same IP/code — no restart needed. You'll briefly see
  "Woke from sleep, reconnecting..." on screen while it does.

Once paired, OJD exposes a virtual gamepad immediately — any app reading `GCController` or
raw HID gamepads (Steam, `GCController`-based games, nxnative, tested directly) sees it as
a real connected controller. No Mac-side process needs to be running beyond OJD itself.

### Limits (enforced by OJD's listener)

- Only accepts senders on private/local addresses (LAN, link-local, loopback) — this is a
  local-network feature, not internet-facing.
- 5 wrong pairing-code attempts in 60 seconds triggers a lockout window.
- 250ms of silence from the paired sender releases every input, so a dropped Wi-Fi
  connection never leaves a button stuck in-game.
- A new pairing code immediately unpairs the previous sender.

## Legacy bridge: `mac-receiver` + `mac-app`

Our original approach, before OJD supported the Network Controller natively. Still works,
and is a useful fallback if you ever need the extra visualization UI or hit a regression
in OJD's native listener.

### Install OJD and grant SDK Endpoint access

Launch OJD once, then in its main window's **Access** sidebar area:

1. Turn on the **Local endpoint**.
2. Under **Tokens**, create one (name it anything, e.g. `switch-lite`, grant it the
   **Control** scope). Copy the token — it's shown only once.

Or via CLI: `ojd access enable` and `ojd access grant --token switch-lite --scope control`.

### Build and run the Mac receiver

```sh
cd mac-receiver
cargo build
export OJD_TOKEN=ojd_...   # the token from the step above
cargo run --bin mac-receiver -- --print --feed
```

It prints a UDP port (default 58123) and a random 4-digit pairing code — enter both on the
Switch exactly as in the native setup above. Build and run `switch-client/` the same way
described in step 4 above — the NRO doesn't know or care whether it's talking to OJD
natively or to `mac-receiver`.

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
- Both OJD's native listener and `mac-receiver` apply a 250ms watchdog: no packets for
  that long and every input is zeroed, so a lost Wi-Fi connection never leaves a button
  stuck in-game.

## Not yet built

- **Touchscreen-as-trackpad.** Doesn't need OJD at all — moving the system cursor only
  needs Accessibility permission (`CGEventPost`), so this would be a separate addition and
  a new packet type, not a gamepad feature.
- **Remapping and stick calibration UI**, in `mac-app`.
- **Rumble pass-through** — OJD already sends `RumbleCommand` events when a game rumbles
  the pad; we don't forward them to the Switch's own HD rumble hardware yet.
- **Linux port** — would be simpler than the Mac story: Linux's `uinput` lets any
  permitted process create a virtual input device directly, no entitlement needed. The
  Switch-side app and wire protocol would carry over unchanged.
