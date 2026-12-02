//! Minimal client for OpenJoystickDriver's public SDK Endpoint
//! (see https://github.com/OpenJoystickDriver/OpenJoystickDriver/blob/main/docs/sdk/endpoint.md).
//!
//! We authenticate with a token (so an ad-hoc-signed binary like this one works, per OJD's
//! own docs) and drive a single virtual gamepad feed with `Frame` lines translated from
//! `ControllerState` packets.
//!
//! Setup, once, with OJD installed and running (via its own menu-bar UI — no bundled CLI
//! on PATH in the distributed app): enable the SDK Endpoint, grant this app's token a
//! Control scope, then `export OJD_TOKEN=` the printed token.

use crate::protocol::{button, ControllerState};
use hmac::{Hmac, Mac};
use sha2::{Digest, Sha256};
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::process::Command;

const API_VERSION: &str = "openjoystickdriver/v1alpha3";

pub struct OjdFeed {
    stream: UnixStream,
    reader: BufReader<UnixStream>,
}

impl OjdFeed {
    /// Connects, authenticates with a token, and opens a `Generic` virtual gamepad feed.
    pub fn connect(socket_path: &str, token_name: &str, token: &str) -> Result<OjdFeed, String> {
        let stream = UnixStream::connect(socket_path)
            .map_err(|e| format!("connect {socket_path}: {e}"))?;
        let reader = BufReader::new(stream.try_clone().map_err(|e| e.to_string())?);
        let mut feed = OjdFeed { stream, reader };

        let challenge = feed.read_line()?;
        let nonce = challenge["nonce"]
            .as_str()
            .ok_or("Challenge had no nonce")?;
        let proof = token_proof(token, nonce, "", "");

        feed.write_line(&serde_json::json!({
            "apiVersion": API_VERSION,
            "kind": "Hello",
            "scopes": ["Control"],
            "tokenName": token_name,
            "proof": proof,
        }))?;

        let welcome = feed.read_line()?;
        if welcome["kind"] != "Welcome" {
            return Err(format!("handshake refused: {welcome}"));
        }

        // GameControllerCompatible is the persona that's actually meant to be listed by
        // Apple's GCController framework, but as of OJD 0.6.0-alpha.3 its live input values
        // never reach GCController for a software-driven feed (verified directly against
        // OJD's own `ojd virtual feed` CLI, independent of our client — filed upstream).
        // SDLCompatible is OJD's best-tested, Automatic-selected persona; it won't show up
        // via GCController, but apps with a raw-HID fallback (nxnative included) read it.
        feed.write_line(&serde_json::json!({
            "apiVersion": API_VERSION,
            "kind": "FeedRequest",
            "as": "SDLCompatible",
        }))?;

        let session = feed.read_line()?;
        if session["kind"] != "FeedSession" {
            return Err(format!("feed refused: {session}"));
        }

        Ok(feed)
    }

    /// Sends one full-state frame. Call at least every ~500ms to stay under the endpoint's
    /// 2-second idle timeout even when the Switch's state hasn't changed.
    pub fn send_frame(&mut self, state: &ControllerState) -> Result<(), String> {
        let buttons = controls_for(state);
        let dpad = dpad_for(state);
        let axes = axes_for(state);
        self.write_line(&serde_json::json!({
            "apiVersion": API_VERSION,
            "kind": "Frame",
            "buttons": buttons,
            "dpad": dpad,
            "axes": axes,
        }))
    }

    /// Drains any pending RumbleCommand/Status lines without blocking forever.
    /// Returns Err if the endpoint closed the connection.
    pub fn try_read_event(&mut self) -> Result<Option<serde_json::Value>, String> {
        self.stream
            .set_read_timeout(Some(std::time::Duration::from_millis(1)))
            .ok();
        let mut line = String::new();
        match self.reader.read_line(&mut line) {
            Ok(0) => Err("endpoint closed the connection".to_string()),
            Ok(_) => serde_json::from_str(&line)
                .map(Some)
                .map_err(|e| e.to_string()),
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => Ok(None),
            Err(e) if e.kind() == std::io::ErrorKind::TimedOut => Ok(None),
            Err(e) => Err(e.to_string()),
        }
    }

    fn write_line(&mut self, value: &serde_json::Value) -> Result<(), String> {
        let mut line = serde_json::to_string(value).map_err(|e| e.to_string())?;
        line.push('\n');
        self.stream
            .write_all(line.as_bytes())
            .map_err(|e| e.to_string())
    }

    fn read_line(&mut self) -> Result<serde_json::Value, String> {
        let mut line = String::new();
        self.reader
            .read_line(&mut line)
            .map_err(|e| e.to_string())?;
        if line.is_empty() {
            return Err("endpoint closed the connection".to_string());
        }
        serde_json::from_str(&line).map_err(|e| format!("{e}: {line}"))
    }
}

/// The endpoint socket's path is fixed by OJD's own spec (docs/development/public-endpoint-design.md):
/// `$(getconf DARWIN_USER_TEMP_DIR)com.openjoystickdriver.endpoint.sock`. Computed directly
/// rather than shelling out to an `ojd` CLI, since the GUI app doesn't put one on PATH.
pub fn discover_socket_path() -> Result<String, String> {
    let output = Command::new("getconf")
        .arg("DARWIN_USER_TEMP_DIR")
        .output()
        .map_err(|e| format!("could not run getconf: {e}"))?;
    if !output.status.success() {
        return Err("getconf DARWIN_USER_TEMP_DIR failed".to_string());
    }
    let dir = String::from_utf8_lossy(&output.stdout).trim().to_string();
    let path = format!("{dir}com.openjoystickdriver.endpoint.sock");
    if !std::path::Path::new(&path).exists() {
        return Err(format!(
            "no socket at {path} — enable the SDK Endpoint in OpenJoystickDriver's own \
             settings and grant this app a Control-scope token first"
        ));
    }
    Ok(path)
}

/// HMAC-SHA256, keyed with SHA256(token), of the four newline-terminated lines the endpoint
/// spec defines. Origin and port are empty strings on the Unix socket.
fn token_proof(token: &str, nonce: &str, origin: &str, port: &str) -> String {
    let key = Sha256::digest(token.as_bytes());
    let mut mac = Hmac::<Sha256>::new_from_slice(&key).expect("HMAC accepts any key length");
    for part in ["OpenJoystickDriver endpoint hello 1", nonce, origin, port] {
        mac.update(part.as_bytes());
        mac.update(b"\n");
    }
    let bytes = mac.finalize().into_bytes();
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn controls_for(state: &ControllerState) -> Vec<&'static str> {
    let mut out = Vec::new();
    // Positional mapping, not label mapping: Switch B (bottom) -> South, A (right) -> East,
    // Y (left) -> West, X (top) -> North, matching how Xbox-style bridges map Switch pads.
    if state.pressed(button::B) {
        out.push("South");
    }
    if state.pressed(button::A) {
        out.push("East");
    }
    if state.pressed(button::Y) {
        out.push("West");
    }
    if state.pressed(button::X) {
        out.push("North");
    }
    if state.pressed(button::L) {
        out.push("LeftShoulder");
    }
    if state.pressed(button::R) {
        out.push("RightShoulder");
    }
    if state.pressed(button::MINUS) {
        out.push("Back");
    }
    if state.pressed(button::PLUS) {
        out.push("Start");
    }
    if state.pressed(button::L3) {
        out.push("LeftStickClick");
    }
    if state.pressed(button::R3) {
        out.push("RightStickClick");
    }
    out
}

fn dpad_for(state: &ControllerState) -> Vec<&'static str> {
    let mut out = Vec::new();
    if state.pressed(button::UP) {
        out.push("DpadUp");
    }
    if state.pressed(button::DOWN) {
        out.push("DpadDown");
    }
    if state.pressed(button::LEFT) {
        out.push("DpadLeft");
    }
    if state.pressed(button::RIGHT) {
        out.push("DpadRight");
    }
    out
}

fn axes_for(state: &ControllerState) -> serde_json::Value {
    // i16 full range -> -1.0..1.0. OJD's axes use positive Y = down; libnx sticks report
    // positive Y = up, so we invert Y here.
    let norm = |v: i16| (v as f64 / 32768.0).clamp(-1.0, 1.0);
    serde_json::json!({
        "LeftStickX": norm(state.lx),
        "LeftStickY": -norm(state.ly),
        "RightStickX": norm(state.rx),
        "RightStickY": -norm(state.ry),
        "LeftTrigger": if state.pressed(button::ZL) { 1.0 } else { 0.0 },
        "RightTrigger": if state.pressed(button::ZR) { 1.0 } else { 0.0 },
    })
}
