//! Stands in for the real Switch client so the Mac receiver pipeline can be exercised
//! end-to-end without a modded Switch Lite on hand. Sends the same wire protocol a real
//! Switch client would: a Hello handshake, then full-state packets at ~60Hz with buttons
//! cycling and sticks sweeping, so you can see it show up either in --print mode or as
//! real input once OJD's virtual gamepad is wired up.
//!
//! Usage: switch-sim --target 127.0.0.1:58123 --code 1234

use std::net::UdpSocket;
use std::time::{Duration, Instant};
use switch_lite_controller::protocol::{button, encode_hello, ControllerState};

fn main() {
    let mut target = "127.0.0.1:58123".to_string();
    let mut code = None;

    let mut it = std::env::args().skip(1);
    while let Some(arg) = it.next() {
        match arg.as_str() {
            "--target" => target = it.next().expect("--target needs a value"),
            "--code" => code = Some(it.next().expect("--code needs a value")),
            other => eprintln!("ignoring unknown argument: {other}"),
        }
    }
    let code = code.expect("pass --code <the 4-digit code the receiver printed>");
    let hello = encode_hello(&code).expect("--code must be exactly 4 digits");

    let socket = UdpSocket::bind("0.0.0.0:0").expect("bind failed");
    socket
        .set_read_timeout(Some(Duration::from_millis(500)))
        .unwrap();

    println!("Pairing with {target} using code {code}...");
    let mut ack = [0u8; 1];
    loop {
        socket.send_to(&hello, &target).expect("send hello failed");
        match socket.recv_from(&mut ack) {
            Ok((_, _)) if ack[0] == 1 => break,
            Ok((_, _)) => {
                eprintln!("receiver rejected the pairing code");
                std::process::exit(1);
            }
            Err(_) => println!("...still waiting for the receiver"),
        }
    }
    println!("Paired. Streaming synthetic input, Ctrl+C to stop.");

    let start = Instant::now();
    let mut seq: u16 = 0;
    loop {
        let t = start.elapsed().as_secs_f64();

        // Sweep both sticks in slow circles so movement is obvious on the receiver side.
        let lx = (t.sin() * 32000.0) as i16;
        let ly = (t.cos() * 32000.0) as i16;
        let rx = ((t * 0.5).cos() * 32000.0) as i16;
        let ry = ((t * 0.5).sin() * 32000.0) as i16;

        // Cycle through the face buttons one at a time, 1 second each, to exercise the
        // button bitmask and the OJD control mapping.
        let cycle = [button::A, button::B, button::X, button::Y, button::DOWN, button::UP];
        let buttons = cycle[(t as usize) % cycle.len()];

        let state = ControllerState { seq, buttons, lx, ly, rx, ry };
        seq = seq.wrapping_add(1);

        socket
            .send_to(&state.encode(), &target)
            .expect("send state failed");
        std::thread::sleep(Duration::from_millis(16));
    }
}
