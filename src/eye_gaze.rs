//! The MCP's own OpenVR driver, `mcp_eyegaze`, and the datagrams that feed it: eye gaze, and the Steam Frame
//! controller buttons ALVR has no component for (its input table is fixed, server_openvr/cpp/alvr_server/Paths.cpp).
//!
//! Stock ALVR 21 publishes no `/eyetracking` component, and SteamVR advertises
//! XR_EXT_eye_gaze_interaction only from device 0 (ALVR's HMD). The driver, built by build.rs from
//! driver/mcp_eyegaze.cpp, attaches `/eyetracking` to that HMD and reads the gaze from a datagram
//! socket in its own directory. driver/mcp_eyegaze.cpp shares the wire format below.

pub const DRIVER_SO: &[u8] = include_bytes!(concat!(env!("OUT_DIR"), "/driver_mcp_eyegaze.so"));
pub const MANIFEST: &str = include_str!("../driver/driver.vrdrivermanifest");
/// The socket file in the driver's directory; the driver builds the same name.
pub const SOCKET: &str = "gaze.sock";
const MAGIC: u32 = 0x3147_434D; // "MCG1"

/// One gaze sample: magic, tracked, then the unit direction in head space (-Z forward, +Y up,
/// +X right), all little-endian.
pub fn packet(tracked: bool, dir: [f32; 3]) -> [u8; 20] {
    let mut p = [0; 20];
    p[0..4].copy_from_slice(&MAGIC.to_le_bytes());
    p[4..8].copy_from_slice(&(tracked as u32).to_le_bytes());
    for (i, v) in dir.iter().enumerate() {
        p[8 + 4 * i..12 + 4 * i].copy_from_slice(&v.to_le_bytes());
    }
    p
}

const FRAME_MAGIC: u32 = 0x3146_434D; // "MCF1"

/// The Steam Frame inputs the driver adds to ALVR's controllers, in the order of driver/mcp_eyegaze.cpp's kFrameInputs.
/// Input `i` owns bit `2 * i` (click) and `2 * i + 1` (touch) of a frame packet.
pub const FRAME_INPUTS: [&str; 10] = [
    "left/view",
    "left/dpad_up",
    "left/dpad_down",
    "left/dpad_left",
    "left/dpad_right",
    "left/bumper",
    "right/menu",
    "right/x",
    "right/y",
    "right/bumper",
];

/// The bit of `hand`'s input `suffix` (like "view/click"), None for an input ALVR carries.
pub fn frame_input(hand: &str, suffix: &str) -> Option<u32> {
    let (button, part) = suffix.split_once('/')?;
    let i = FRAME_INPUTS.iter().position(|p| p.split_once('/') == Some((hand, button)))?;
    Some(1 << (2 * i + usize::from(part == "touch")))
}

/// Every bit of `hand`.
pub fn frame_hand(hand: &str) -> u32 {
    let of_hand = |p: &str| p.split_once('/').is_some_and(|(h, _)| h == hand);
    (0..FRAME_INPUTS.len()).filter(|&i| of_hand(FRAME_INPUTS[i])).fold(0, |bits, i| bits | 0b11 << (2 * i))
}

/// The whole state of the driver-fed Steam Frame inputs: magic, then the bits, little-endian.
pub fn frame_packet(inputs: u32) -> [u8; 8] {
    let mut p = [0; 8];
    p[0..4].copy_from_slice(&FRAME_MAGIC.to_le_bytes());
    p[4..8].copy_from_slice(&inputs.to_le_bytes());
    p
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_packet_layout() {
        assert_eq!(frame_packet(0x0102_0304), *b"MCF1\x04\x03\x02\x01");
        assert_eq!(frame_input("left", "view/click"), Some(1));
        assert_eq!(frame_input("right", "bumper/touch"), Some(1 << 19));
        assert_eq!(frame_input("right", "view/click"), None);
        assert_eq!(frame_input("right", "a/click"), None);
        assert_eq!((frame_hand("left"), frame_hand("right")), (0xfff, 0xff000));
    }

    #[test]
    fn frame_inputs_match_the_driver() {
        let cpp = include_str!("../driver/mcp_eyegaze.cpp");
        let table = cpp.split_once("kFrameInputs[] = {").unwrap().1.split_once("};").unwrap().0;
        let rows: Vec<_> = table.lines().map(str::trim).filter(|l| !l.is_empty()).collect();
        let row = |p: &str| {
            let (hand, b) = p.split_once('/').unwrap();
            let hand = if hand == "left" { "kLeft" } else { "kRight" };
            format!("{{{hand}, \"/input/{b}/click\", \"/input/{b}/touch\"}},")
        };
        assert_eq!(rows, FRAME_INPUTS.map(row));
        assert!(cpp.contains(&format!("\"{}\"", crate::setup::FRAME_SERIAL)));
    }

    #[test]
    fn packet_layout() {
        let p = packet(true, [1.0, -0.5, 0.25]);
        assert_eq!(&p[0..4], b"MCG1");
        assert_eq!(&p[4..8], &1u32.to_le_bytes());
        assert_eq!(&p[8..12], &1.0f32.to_le_bytes());
        assert_eq!(&p[12..16], &(-0.5f32).to_le_bytes());
        assert_eq!(&p[16..20], &0.25f32.to_le_bytes());
        assert_eq!(&packet(false, [0.0; 3])[4..8], &0u32.to_le_bytes());
    }

    #[test]
    fn manifest_names_the_driver() {
        let m: serde_json::Value = serde_json::from_str(MANIFEST).unwrap();
        assert_eq!(m["name"], "mcp_eyegaze");
        assert_eq!(m["alwaysActivate"], true);
    }

    #[test]
    fn driver_is_an_elf_without_libstdcxx() {
        assert!(DRIVER_SO.starts_with(b"\x7fELF"));
        assert!(!DRIVER_SO.windows(9).any(|w| w == b"libstdc++"));
    }

    // register_driver drops every external_drivers entry whose path contains "alvr".
    #[test]
    fn names_avoid_alvr() {
        assert!(!"mcp_eyegaze".contains("alvr") && !SOCKET.contains("alvr"));
    }
}
