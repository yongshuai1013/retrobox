//! The fake BTServer shape: `com.apple.server.bluetooth`, the MIG service
//! MobileBluetooth / BluetoothManager talk to. Without anyone answering,
//! the guest Settings Bluetooth page stays Unavailable/grey even though
//! the status bar shape is drawn. This answers the session and local
//! device calls with a powered-on controller (the guest's own switch
//! state), an empty paired/connected/discovered list, and no real
//! pairing, matching the Android guests' simulated Bluetooth.

use super::{Mach, NDR, SEND_INVALID_DATA};
use crate::macho::word;
use crate::wifi_state::WifiState;
use std::rc::Rc;

const SERVICE: &[u8] = b"com.apple.server.bluetooth";
/// MIG subsystem base for com.apple.server.bluetooth.
const BASE: u32 = 0xFA300;
const SESSION_ATTACH: u32 = 0;
const ADD_CALLBACKS: u32 = 3;
const GET_PAIRED: u32 = 16;
const GET_CONNECTED: u32 = 18;
const GET_CONNECTING: u32 = 19;
const DISCOVERY_GET_DEVICES: u32 = 52;
/// The name the guest shows for itself, as in Settings > General > About.
const NAME: &[u8] = b"iPhone\0";

#[derive(Default)]
pub(super) struct Bluetooth {
    port: Option<u32>,
    state: Rc<WifiState>,
    next_token: u32,
    logged: u32,
}

impl Bluetooth {
    pub(super) fn owns(&self, port: u32) -> bool {
        self.port == Some(port)
    }
}

impl Mach {
    pub(crate) fn install_bluetooth(&mut self, state: Rc<WifiState>) -> Option<()> {
        let name = self.allocate_name()?;
        self.bluetooth.port = Some(name);
        self.bluetooth.state = state;
        self.bluetooth.next_token = 0x1000;
        self.services.insert(SERVICE.to_vec(), name);
        Some(())
    }

    pub(super) fn bluetooth_oneway(&mut self, id: u32, data: &[u8]) -> Result<(), u32> {
        self.bluetooth_apply(id, data);
        Ok(())
    }

    pub(super) fn bluetooth_request(&mut self, id: u32, data: &[u8]) -> Result<Vec<u8>, u32> {
        let Some(function) = id.checked_sub(BASE) else {
            return Err(SEND_INVALID_DATA);
        };
        if self.bluetooth.logged < 40 {
            self.bluetooth.logged += 1;
            let words: Vec<String> = (0..data.len() / 4)
                .map(|index| format!("{:x}", word(data, index * 4)))
                .collect();
            eprintln!("[bluetooth] fn={function} body=[{}]", words.join(" "));
        }
        self.bluetooth_apply(function, data);
        let powered = u32::from(self.wifi.bluetooth);
        // MIG reply: NDR, return code, then the out parameters. The
        // local-device getters read a power/enabled/available word and
        // the device-list getters a count, so answer those shapes: a
        // session token for attach, zero devices for the lists, and
        // powered words elsewhere, with the local name inline for the
        // name getters.
        let mut reply = NDR.to_vec();
        reply.extend(0u32.to_le_bytes());
        match function {
            SESSION_ATTACH => {
                self.bluetooth.next_token += 1;
                reply.extend(self.bluetooth.next_token.to_le_bytes());
                reply.extend([0u8; 60]);
            }
            GET_PAIRED | GET_CONNECTED | GET_CONNECTING | DISCOVERY_GET_DEVICES => {
                reply.extend(0u32.to_le_bytes());
                reply.extend([0u8; 252]);
            }
            ADD_CALLBACKS => reply.extend([0u8; 64]),
            _ => {
                for value in [powered, powered, 1, powered, 1, 0, 0, 0] {
                    reply.extend(value.to_le_bytes());
                }
                let mut name = [0u8; 248];
                name[..NAME.len()].copy_from_slice(NAME);
                reply.extend(name);
            }
        }
        Ok(reply)
    }

    /// A setter among the local-device calls carries the new switch
    /// state as a 0/1 word after the session token. Persist it to the
    /// guest's Bluetooth preferences so the status bar and the next
    /// boot follow the guest's own switch, as with the Android guests.
    fn bluetooth_apply(&mut self, function: u32, data: &[u8]) {
        if !(4..=15).contains(&function) || data.len() < 16 || data[..8] != NDR {
            return;
        }
        let value = word(data, 12);
        if value > 1 || u32::from(self.wifi.bluetooth) == value {
            return;
        }
        if self.bluetooth.state.set_bluetooth(value != 0).is_ok() {
            self.wifi.bluetooth = value != 0;
            self.status_bar_changed();
        }
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn attach_and_lists_answer() {
        let mut mach = super::Mach::new(false);
        mach.install_bluetooth(std::rc::Rc::default()).unwrap();
        let reply = mach.bluetooth_request(super::BASE, &super::NDR).unwrap();
        assert_eq!(crate::macho::word(&reply, 8), 0);
        assert_ne!(crate::macho::word(&reply, 12), 0);
        let reply = mach
            .bluetooth_request(super::BASE + super::GET_PAIRED, &super::NDR)
            .unwrap();
        assert_eq!(crate::macho::word(&reply, 12), 0);
    }
}
