//! The MCP's own OpenVR driver, `mcp_eyegaze`, and the datagrams that feed it.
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

#[cfg(test)]
mod tests {
    use super::*;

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
