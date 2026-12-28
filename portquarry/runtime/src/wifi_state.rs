use std::cell::{Cell, RefCell};
use std::fs::OpenOptions;
use std::io::{self, Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};

/// The guest's own radio switches, as its Settings app leaves them in the
/// data volume's preference plists. The host sets no master switch: what
/// the guest turns on shows, what it turns off disappears.
#[derive(Clone, Copy, PartialEq)]
pub(crate) struct GuestRadios {
    pub(crate) airplane: bool,
    pub(crate) bluetooth: bool,
    /// The cellular bearer. The guest's Cellular Data toggle talks to
    /// CommCenter, which this runtime does not fake yet, so the bearer
    /// follows airplane mode alone until that daemon shape lands.
    pub(crate) cellular: bool,
}

impl Default for GuestRadios {
    fn default() -> Self {
        Self { airplane: false, bluetooth: true, cellular: true }
    }
}

#[derive(Default)]
pub(crate) struct WifiState {
    path: Option<PathBuf>,
    powered: Cell<Option<bool>>,
    preferences: Option<PathBuf>,
    radios: RefCell<Option<(std::time::Instant, GuestRadios)>>,
}

impl WifiState {
    pub(crate) fn mount(volume: &Path) -> io::Result<Self> {
        let path = volume.join(".portquarry-wifi");
        let powered = match OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK)
            .open(&path)
        {
            Ok(file) if file.metadata()?.is_file() => {
                let mut saved = Vec::with_capacity(5);
                file.take(5).read_to_end(&mut saved)?;
                match saved.as_slice() {
                    b"on\n" => Some(true),
                    b"off\n" => Some(false),
                    _ => None,
                }
            }
            Ok(_) => None,
            Err(error)
                if error.kind() == io::ErrorKind::NotFound
                    || error.raw_os_error() == Some(libc::ELOOP) =>
            {
                None
            }
            Err(error) => return Err(error),
        };
        Ok(Self {
            path: Some(path),
            powered: Cell::new(powered),
            preferences: Some(volume.join("preferences")),
            radios: RefCell::new(None),
        })
    }

    pub(crate) fn powered(&self, default: bool) -> bool {
        self.powered.get().unwrap_or(default)
    }

    /// The guest's radio switches right now, re-read from its preference
    /// plists at most four times a second: airplane mode from
    /// com.apple.radios.plist (where RadiosPreferences stores it) and
    /// Bluetooth from com.apple.Bluetooth.plist's ControllerPowerState.
    pub(crate) fn radios(&self) -> GuestRadios {
        let Some(preferences) = &self.preferences else {
            return GuestRadios::default();
        };
        if let Some((checked, radios)) = *self.radios.borrow() {
            if checked.elapsed() < std::time::Duration::from_millis(250) {
                return radios;
            }
        }
        let airplane = plist_flag(&preferences.join("com.apple.radios.plist"),
            &["AirplaneMode", "airplaneMode"]).unwrap_or(false);
        let bluetooth = plist_flag(&preferences.join("com.apple.Bluetooth.plist"),
            &["ControllerPowerState"]).unwrap_or(true);
        let radios = GuestRadios { airplane, bluetooth, cellular: !airplane };
        *self.radios.borrow_mut() = Some((std::time::Instant::now(), radios));
        radios
    }

    /// Persists the guest Bluetooth switch into its own preferences,
    /// where radios() reads it back for the status bar shape.
    pub(crate) fn set_bluetooth(&self, powered: bool) -> io::Result<()> {
        let Some(preferences) = &self.preferences else {
            return Ok(());
        };
        std::fs::create_dir_all(preferences)?;
        let path = preferences.join("com.apple.Bluetooth.plist");
        let mut dictionary = plist::Value::from_file(&path)
            .ok()
            .and_then(|value| value.into_dictionary())
            .unwrap_or_default();
        dictionary.insert(
            "ControllerPowerState".to_owned(),
            plist::Value::Integer(i64::from(powered).into()),
        );
        let mut staged = tempfile::NamedTempFile::new_in(preferences)?;
        plist::Value::Dictionary(dictionary)
            .to_writer_binary(&mut staged)
            .map_err(io::Error::other)?;
        staged.persist(path)?;
        *self.radios.borrow_mut() = None;
        Ok(())
    }

    pub(crate) fn set_power(&self, powered: bool) -> io::Result<()> {
        if self.powered.get() == Some(powered) {
            return Ok(());
        }
        if let Some(path) = &self.path {
            let mut staged = tempfile::NamedTempFile::new_in(path.parent().unwrap())?;
            staged.write_all(if powered { b"on\n" } else { b"off\n" })?;
            staged.persist(path)?;
        }
        self.powered.set(Some(powered));
        Ok(())
    }
}

fn plist_flag(path: &Path, keys: &[&str]) -> Option<bool> {
    let value = plist::Value::from_file(path).ok()?;
    let dictionary = value.as_dictionary()?;
    keys.iter().find_map(|key| match dictionary.get(*key)? {
        plist::Value::Boolean(flag) => Some(*flag),
        plist::Value::Integer(number) => number.as_signed().map(|n| n != 0),
        _ => None,
    })
}

/// Seeds the network preferences of a new guest data volume with the one Wi-Fi service on `en0`,
/// which the iOS 6 Wi-Fi settings look up before they show the joined network. The firmware's
/// /Library/Preferences leads to /private/var/preferences, so the file lives on the data volume.
/// A guest's own preferences are left as they are.
pub(crate) fn seed_network_service(volume: &Path) -> io::Result<()> {
    let mut directory = volume.to_path_buf();
    for name in ["preferences", "SystemConfiguration"] {
        directory.push(name);
        match std::fs::create_dir(&directory) {
            Ok(()) => (),
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
                if !directory.symlink_metadata()?.is_dir() {
                    return Ok(()); // The guest put something else there.
                }
            }
            Err(error) => return Err(error),
        }
    }
    let mut file = match OpenOptions::new()
        .write(true)
        .create_new(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(directory.join("preferences.plist"))
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => return Ok(()),
        Err(error) => return Err(error),
    };
    file.write_all(&network_service())
}

fn network_service() -> Vec<u8> {
    use plist::{Dictionary, Value};
    fn dictionary<const N: usize>(entries: [(&str, Value); N]) -> Value {
        Value::Dictionary(entries.into_iter().map(|(key, value)| (key.to_owned(), value)).collect::<Dictionary>())
    }
    fn string(text: &str) -> Value {
        Value::String(text.to_owned())
    }
    let service = "PortQuarry"; // The service the dynamic store names for en0.
    let link = dictionary([("__LINK__", Value::String(format!("/NetworkServices/{service}")))]);
    let interface = dictionary([
        ("DeviceName", string("en0")),
        ("Hardware", string("AirPort")),
        ("Type", string("Ethernet")),
    ]);
    let settings = dictionary([("Interface", interface), ("IPv4", dictionary([("ConfigMethod", string("DHCP"))]))]);
    let set = dictionary([("Network", dictionary([("Service", dictionary([(service, link)]))]))]);
    let preferences = dictionary([
        ("CurrentSet", Value::String(format!("/Sets/{service}"))),
        ("NetworkServices", dictionary([(service, settings)])),
        ("Sets", dictionary([(service, set)])),
    ]);
    let mut bytes = Vec::new();
    preferences.to_writer_binary(&mut bytes).expect("a plist in memory");
    bytes
}

#[cfg(test)]
mod tests {
    #[test]
    fn radios_follow_the_guest_preference_plists() {
        let volume = tempfile::tempdir().unwrap();
        let preferences = volume.path().join("preferences");
        std::fs::create_dir(&preferences).unwrap();
        let write = |name: &str, key: &str, value: plist::Value| {
            let dictionary: plist::Dictionary =
                [(key.to_owned(), value)].into_iter().collect();
            plist::Value::Dictionary(dictionary)
                .to_file_binary(preferences.join(name)).unwrap();
        };
        write("com.apple.radios.plist", "AirplaneMode", plist::Value::Boolean(true));
        write("com.apple.Bluetooth.plist", "ControllerPowerState",
            plist::Value::Integer(0.into()));
        let state = super::WifiState::mount(volume.path()).unwrap();
        let radios = state.radios();
        assert!(radios.airplane && !radios.bluetooth && !radios.cellular);
    }

    #[test]
    fn network_service_is_seeded_once() {
        let volume = tempfile::tempdir().unwrap();
        super::seed_network_service(volume.path()).unwrap();
        let path = volume.path().join("preferences/SystemConfiguration/preferences.plist");
        let seeded = plist::Value::from_file(&path).unwrap();
        let current = seeded.as_dictionary().unwrap().get("CurrentSet").unwrap().as_string().unwrap();
        assert_eq!(current, "/Sets/PortQuarry");
        std::fs::write(&path, b"guest").unwrap();
        super::seed_network_service(volume.path()).unwrap();
        assert_eq!(std::fs::read(&path).unwrap(), b"guest");
    }
}

/// Seeds the Bluetooth preferences with the controller powered on, matching the
/// guest Bluetooth switch's default. A guest's own preferences are left as they are.
pub(crate) fn seed_bluetooth(volume: &Path) -> io::Result<()> {
    let directory = volume.join("preferences");
    match std::fs::create_dir(&directory) {
        Ok(()) => (),
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {
            if !directory.symlink_metadata()?.is_dir() {
                return Ok(());
            }
        }
        Err(error) => return Err(error),
    }
    let mut file = match OpenOptions::new()
        .write(true)
        .create_new(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(directory.join("com.apple.Bluetooth.plist"))
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => return Ok(()),
        Err(error) => return Err(error),
    };
    let preferences: plist::Dictionary = [
        ("ControllerPowerState".to_owned(), plist::Value::Integer(1.into())),
        ("DiscoverableState".to_owned(), plist::Value::Integer(1.into())),
    ]
    .into_iter()
    .collect();
    let mut bytes = Vec::new();
    plist::Value::Dictionary(preferences)
        .to_writer_binary(&mut bytes)
        .expect("a plist in memory");
    file.write_all(&bytes)
}
