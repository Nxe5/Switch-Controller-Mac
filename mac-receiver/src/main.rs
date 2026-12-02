use switch_lite_controller::ojd;
use switch_lite_controller::protocol::{self, decode_hello, ControllerState, DEFAULT_PORT, HELLO_ACK, HELLO_NACK};
use std::net::{SocketAddr, UdpSocket};
use std::time::{Duration, Instant, SystemTime};

struct Args {
    port: u16,
    code: String,
    print: bool,
    json: bool,
    feed: bool,
    token_name: String,
    socket: Option<String>,
}

fn parse_args() -> Args {
    let mut port = DEFAULT_PORT;
    let mut code = None;
    let mut print = false;
    let mut json = false;
    let mut feed = false;
    let mut token_name = "switch-lite".to_string();
    let mut socket = None;

    let mut it = std::env::args().skip(1);
    while let Some(arg) = it.next() {
        match arg.as_str() {
            "--port" => port = it.next().expect("--port needs a value").parse().expect("bad port"),
            "--code" => code = Some(it.next().expect("--code needs a value")),
            "--print" => print = true,
            "--json" => json = true,
            "--feed" => feed = true,
            "--token-name" => token_name = it.next().expect("--token-name needs a value"),
            "--socket" => socket = Some(it.next().expect("--socket needs a value")),
            other => eprintln!("ignoring unknown argument: {other}"),
        }
    }

    let code = code.unwrap_or_else(random_code);
    Args { port, code, print, json, feed, token_name, socket }
}

/// Emits one JSON line on stdout for the companion UI to parse, when `--json` is passed.
/// Kept entirely separate from the human-readable `--print` output so either or both can
/// be on at once without interleaving garbled lines.
fn emit(args: &Args, value: serde_json::Value) {
    if args.json {
        println!("{value}");
    }
}

fn button_names(state: &ControllerState) -> Vec<&'static str> {
    use protocol::button;
    let names = [
        (button::UP, "UP"), (button::DOWN, "DOWN"), (button::LEFT, "LEFT"), (button::RIGHT, "RIGHT"),
        (button::MINUS, "MINUS"), (button::PLUS, "PLUS"), (button::L3, "L3"), (button::R3, "R3"),
        (button::L, "L"), (button::R, "R"), (button::ZL, "ZL"), (button::ZR, "ZR"),
        (button::A, "A"), (button::B, "B"), (button::X, "X"), (button::Y, "Y"),
    ];
    names.iter().filter(|(mask, _)| state.pressed(*mask)).map(|(_, name)| *name).collect()
}

fn random_code() -> String {
    let nanos = SystemTime::now()
        .duration_since(SystemTime::UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    format!("{:04}", nanos % 10000)
}

fn main() {
    let args = parse_args();

    let socket = UdpSocket::bind(("0.0.0.0", args.port)).expect("failed to bind UDP socket");
    socket
        .set_read_timeout(Some(Duration::from_millis(20)))
        .unwrap();

    if args.print {
        println!("Switch Lite receiver listening on UDP port {}", args.port);
        println!("Pairing code: {}  <- enter this on the Switch client", args.code);
        if args.feed {
            println!("OJD feed mode enabled (token name: {})", args.token_name);
        } else {
            println!("Running in print-only mode (pass --feed once OJD is set up)");
        }
    }
    emit(&args, serde_json::json!({"type": "listening", "port": args.port, "code": args.code}));

    let mut paired_peer: Option<SocketAddr> = None;
    let mut last_state = ControllerState::default();
    let mut last_seen = Instant::now();
    let mut zeroed_after_timeout = true; // avoid spamming zero-frames every idle tick
    let mut feed: Option<ojd::OjdFeed> = None;
    let mut last_frame_sent = Instant::now() - Duration::from_secs(10);
    let mut last_sent_state = ControllerState::default();
    let mut feed_connected = false;

    let mut buf = [0u8; 64];
    loop {
        match socket.recv_from(&mut buf) {
            Ok((len, peer)) => {
                let data = &buf[..len];
                if let Some(received_code) = decode_hello(data) {
                    let ok = received_code == args.code;
                    let _ = socket.send_to(&[if ok { HELLO_ACK } else { HELLO_NACK }], peer);
                    if ok {
                        if paired_peer != Some(peer) {
                            if args.print {
                                println!("Paired with Switch at {peer}");
                            }
                            emit(&args, serde_json::json!({"type": "paired", "peer": peer.to_string()}));
                        }
                        paired_peer = Some(peer);
                    } else {
                        if args.print {
                            println!("Rejected hello from {peer}: wrong pairing code");
                        }
                        emit(&args, serde_json::json!({"type": "rejected", "peer": peer.to_string()}));
                    }
                } else if paired_peer == Some(peer) {
                    if let Some(state) = ControllerState::decode(data) {
                        last_state = state;
                        last_seen = Instant::now();
                        zeroed_after_timeout = false;
                        if args.print {
                            print_state(&state);
                        }
                        emit(&args, serde_json::json!({
                            "type": "state",
                            "seq": state.seq,
                            "buttons": button_names(&state),
                            "lx": state.lx, "ly": state.ly,
                            "rx": state.rx, "ry": state.ry,
                        }));
                    }
                }
            }
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {}
            Err(e) if e.kind() == std::io::ErrorKind::TimedOut => {}
            Err(e) => eprintln!("UDP recv error: {e}"),
        }

        // Watchdog: release all inputs if the Switch goes quiet, so a dropped connection
        // never leaves a button stuck held down in-game.
        if !zeroed_after_timeout && last_seen.elapsed() > Duration::from_millis(250) {
            last_state = ControllerState::default();
            zeroed_after_timeout = true;
            if args.print {
                println!("No packets for 250ms, releasing all inputs");
                print_state(&last_state);
            }
            emit(&args, serde_json::json!({"type": "timeout"}));
        }

        if args.feed {
            service_feed(
                &args,
                &mut feed,
                &last_state,
                &mut last_frame_sent,
                &mut last_sent_state,
                &mut feed_connected,
            );
        }
    }
}

fn service_feed(
    args: &Args,
    feed: &mut Option<ojd::OjdFeed>,
    state: &ControllerState,
    last_frame_sent: &mut Instant,
    last_sent_state: &mut ControllerState,
    feed_connected: &mut bool,
) {
    if feed.is_none() {
        match connect_feed(args) {
            Ok(f) => {
                if args.print {
                    println!("Connected to OpenJoystickDriver's virtual gamepad feed");
                }
                *feed = Some(f);
                *feed_connected = true;
                emit(args, serde_json::json!({"type": "feed_connected"}));
            }
            Err(e) => {
                if *feed_connected {
                    emit(args, serde_json::json!({"type": "feed_error", "message": e.clone()}));
                }
                *feed_connected = false;
                eprintln!("OJD feed unavailable, retrying: {e}");
                std::thread::sleep(Duration::from_millis(500));
                return;
            }
        }
    }

    // Send the moment the state changes (so a tap shorter than the keepalive interval is
    // never missed), and otherwise still resend periodically, well under OJD's 2-second
    // idle timeout, so the feed doesn't get dropped while nothing is pressed.
    let changed = *state != *last_sent_state;
    let due = last_frame_sent.elapsed() > Duration::from_millis(500);
    if changed || due {
        if let Some(f) = feed {
            if let Err(e) = f.send_frame(state) {
                eprintln!("lost OJD feed: {e}");
                emit(args, serde_json::json!({"type": "feed_error", "message": e}));
                *feed = None;
                *feed_connected = false;
                return;
            }
            *last_frame_sent = Instant::now();
            *last_sent_state = *state;
            while let Ok(Some(event)) = f.try_read_event() {
                if event["kind"] == "RumbleCommand" {
                    if args.print {
                        println!("rumble: {event}");
                    }
                    emit(args, serde_json::json!({"type": "rumble", "detail": event}));
                } else if event["kind"] == "Status" {
                    eprintln!("endpoint status: {event}");
                }
            }
        }
    }
}

fn connect_feed(args: &Args) -> Result<ojd::OjdFeed, String> {
    let token = std::env::var("OJD_TOKEN")
        .map_err(|_| "set OJD_TOKEN to the token from `ojd access grant --token ...`".to_string())?;
    let socket_path = match &args.socket {
        Some(p) => p.clone(),
        None => ojd::discover_socket_path()?,
    };
    ojd::OjdFeed::connect(&socket_path, &args.token_name, &token)
}

fn print_state(state: &ControllerState) {
    println!(
        "seq={:5} buttons=[{}] L=({:6},{:6}) R=({:6},{:6})",
        state.seq,
        button_names(state).join(","),
        state.lx,
        state.ly,
        state.rx,
        state.ry
    );
}
