//! Pack the installed iOS 6 guest into one standard IPSW archive: a zip
//! holding Restore.plist / BuildManifest.plist and one encrcdsa-encrypted
//! UDZO root image (the rootfs dmg component), the same shape the
//! importer reads. When user data is included it is written into that
//! same root image under /private/var; imported app archives live under
//! /private/var/RetroBoxDocuments. Restore.plist records whether user
//! data is present. No marker file, no second archive.
//!
//! The HFS+ volume and the UDIF container are written by fstool
//! (KarpelesLab/fstool, MIT); the encrcdsa wrapper uses the fixed,
//! public RetroBox key below — it is format compatibility, not
//! protection. This is not an Apple-signed restore image and cannot be
//! restored onto real hardware; RetroBox's own importer recognises the
//! BuildManifest variant and skips the stock size/checksum/key lookup.

use aes::cipher::{block_padding::NoPadding, BlockEncryptMut, KeyIvInit};
use hmac::{Hmac, Mac};
use sha1::{Digest, Sha1};
use std::collections::HashSet;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::os::unix::fs::MetadataExt;
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::Path;

/// Marker entry older RetroBox-packed IPSWs carry. New backups do not
/// write it; the importer still recognises it for those archives.
pub(crate) const MARKER: &str = "RetroBoxIPSW.plist";

/// Imported app archives inside the root image's user data area.
pub(crate) const DOCUMENTS_DIR: &str = "RetroBoxDocuments";

/// Fixed encrcdsa key (16-byte AES key + 20-byte HMAC key) for
/// RetroBox-packed root images. Public by design; see module docs.
pub(crate) const RETROBOX_KEY: [u8; 36] = *b"RetroBoxIPSW-rootfs-key-v1-000000000";

const BLOCK: u64 = 4096;
const HEADER: u64 = 76;

pub fn export_ipsw(
    root: &Path,
    data: &Path,
    documents: &Path,
    output: &Path,
    scratch: &Path,
    include_data: bool,
) -> io::Result<String> {
    crate::archive::validate_firmware(root)?;
    let work = tempfile::Builder::new()
        .prefix(".retrobox-ipsw-")
        .tempdir_in(scratch)?;
    // Stage a merged tree: the system, with /private/var replaced by the
    // guest's user data when requested. Hard links keep staging cheap;
    // entries are only added or removed, never written through.
    let staged = work.path().join("rootfs");
    copy_tree(root, &staged)?;
    if include_data {
        let var = staged.join("private/var");
        remove_entry(&var)?;
        if let Some(parent) = var.parent() {
            fs::create_dir_all(parent)?;
        }
        if data.is_dir() {
            copy_tree(data, &var)?;
        } else {
            fs::create_dir_all(&var)?;
        }
        if documents.is_dir() {
            copy_tree(documents, &var.join(DOCUMENTS_DIR))?;
        }
    }
    let tree = tree_bytes(&staged)?;
    let raw = work.path().join("rootfs.raw");
    build_hfs(&staged, &raw, tree)?;
    let dmg = work.path().join("rootfs.dmg");
    write_udif(&raw, &dmg)?;
    let _ = fs::remove_file(&raw);
    let encrypted = work.path().join("rootfs.enc");
    encrypt(&dmg, &encrypted)?;
    let _ = fs::remove_file(&dmg);
    write_zip(&encrypted, output, include_data)?;
    let bytes = output.metadata()?.len();
    Ok(format!("{:.0} MB", bytes as f64 / 1_000_000.0))
}

/// Copy a tree preserving symlinks and modes; regular files are hard
/// linked when possible so staging a whole rootfs stays cheap.
pub(crate) fn copy_tree(source: &Path, destination: &Path) -> io::Result<()> {
    let meta = source.symlink_metadata()?;
    if meta.file_type().is_symlink() {
        if let Some(parent) = destination.parent() {
            fs::create_dir_all(parent)?;
        }
        return symlink(fs::read_link(source)?, destination);
    }
    if meta.is_dir() {
        fs::create_dir_all(destination)?;
        for entry in fs::read_dir(source)? {
            let entry = entry?;
            copy_tree(&entry.path(), &destination.join(entry.file_name()))?;
        }
        fs::set_permissions(destination, fs::Permissions::from_mode(meta.permissions().mode()))?;
        return Ok(());
    }
    if let Some(parent) = destination.parent() {
        fs::create_dir_all(parent)?;
    }
    if fs::hard_link(source, destination).is_err() {
        fs::copy(source, destination)?;
        fs::set_permissions(destination, fs::Permissions::from_mode(meta.permissions().mode()))?;
    }
    Ok(())
}

fn remove_entry(path: &Path) -> io::Result<()> {
    match path.symlink_metadata() {
        Ok(meta) if meta.is_dir() && !meta.file_type().is_symlink() => fs::remove_dir_all(path),
        Ok(_) => fs::remove_file(path),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
        Err(error) => Err(error),
    }
}

/// Bytes the tree will occupy, counting hard links once and adding a
/// per-entry allowance for catalog records and allocation rounding.
fn tree_bytes(root: &Path) -> io::Result<u64> {
    let mut total = 0u64;
    let mut seen = HashSet::new();
    let mut pending = vec![root.to_path_buf()];
    while let Some(dir) = pending.pop() {
        for entry in fs::read_dir(&dir)? {
            let entry = entry?;
            let meta = entry.path().symlink_metadata()?;
            total += 4096;
            if meta.is_dir() {
                pending.push(entry.path());
            } else if meta.is_file() && seen.insert((meta.dev(), meta.ino())) {
                total += meta.len().next_multiple_of(4096);
            }
        }
    }
    Ok(total)
}

fn build_hfs(root: &Path, raw: &Path, tree: u64) -> io::Result<()> {
    let base = (tree * 28 / 25 + 192 * 1024 * 1024).next_multiple_of(16 * 1024 * 1024);
    let mut last = None;
    for size in [base, base * 5 / 4, base * 3 / 2] {
        let _ = fs::remove_file(raw);
        let source = root
            .to_str()
            .ok_or_else(|| super::invalid("firmware path is not valid UTF-8"))?
            .replace('\\', "\\\\")
            .replace('"', "\\\"");
        let spec = format!(
            "[filesystem]\ntype = \"hfsplus\"\nsource = \"{source}\"\nsize = \"{size}\"\n"
        );
        let parsed = fstool::spec::Spec::parse(&spec).map_err(io::Error::other)?;
        match fstool::spec::build(&parsed, raw) {
            Ok(()) => return Ok(()),
            Err(error) => last = Some(error),
        }
    }
    Err(io::Error::other(format!(
        "packing the root file system failed: {}",
        last.unwrap()
    )))
}

fn write_udif(raw: &Path, dmg: &Path) -> io::Result<()> {
    let length = raw.metadata()?.len();
    let source = File::open(raw)?;
    let sink = File::create(dmg)?;
    let options = fstool::block::dmg::UdifWriteOptions::default();
    fstool::block::dmg::write_udif_from_reader(source, length, sink, &options)
        .map_err(io::Error::other)?;
    Ok(())
}

/// Wrap the UDIF image in the encrcdsa v2 shape stock IPSW root images
/// use: fixed header, then AES-128-CBC chunks whose IVs are
/// HMAC-SHA1(key, chunk index), exactly what the importer decrypts.
fn encrypt(dmg: &Path, encrypted: &Path) -> io::Result<()> {
    let size = dmg.metadata()?.len();
    let mut source = File::open(dmg)?;
    let mut sink = io::BufWriter::new(File::create(encrypted)?);
    let mut header = [0u8; HEADER as usize];
    header[..8].copy_from_slice(b"encrcdsa");
    let put32 = |header: &mut [u8], at: usize, value: u32| {
        header[at..at + 4].copy_from_slice(&value.to_be_bytes());
    };
    put32(&mut header, 8, 2); // version
    put32(&mut header, 12, 16); // enc_iv_size
    put32(&mut header, 16, 5); // CBC_IV8
    put32(&mut header, 20, 0x8000_0001); // CSSM_ALGID_AES
    put32(&mut header, 24, 128); // key_bits
    let uuid = Sha1::digest(b"RetroBoxIPSW");
    header[36..52].copy_from_slice(&uuid[..16]);
    put32(&mut header, 52, BLOCK as u32);
    header[56..64].copy_from_slice(&size.to_be_bytes());
    header[64..72].copy_from_slice(&HEADER.to_be_bytes());
    // key_count at 72 stays 0: the key is external, as in a stock IPSW.
    sink.write_all(&header)?;

    let mac = <Hmac<Sha1> as Mac>::new_from_slice(&RETROBOX_KEY[16..])
        .map_err(io::Error::other)?;
    let mut buffer = vec![0u8; 1024 * 1024];
    let mut index = 0u32;
    loop {
        let mut filled = 0;
        while filled < buffer.len() {
            match source.read(&mut buffer[filled..])? {
                0 => break,
                count => filled += count,
            }
        }
        if filled == 0 {
            break;
        }
        let padded = filled.next_multiple_of(BLOCK as usize);
        buffer[filled..padded].fill(0);
        for chunk in buffer[..padded].chunks_exact_mut(BLOCK as usize) {
            let mut mac = mac.clone();
            mac.update(&index.to_be_bytes());
            let iv = mac.finalize().into_bytes();
            cbc::Encryptor::<aes::Aes128>::new_from_slices(&RETROBOX_KEY[..16], &iv[..16])
                .map_err(io::Error::other)?
                .encrypt_padded_mut::<NoPadding>(chunk, BLOCK as usize)
                .map_err(|_| super::invalid("invalid AES block length"))?;
            index += 1;
        }
        sink.write_all(&buffer[..padded])?;
        if filled < buffer.len() {
            break;
        }
    }
    sink.flush()
}

fn write_zip(encrypted: &Path, output: &Path, include_data: bool) -> io::Result<()> {
    use zip::write::SimpleFileOptions;
    use zip::{CompressionMethod, ZipWriter};
    let options = SimpleFileOptions::default()
        .compression_method(CompressionMethod::Stored)
        .large_file(true);
    let mut zip = ZipWriter::new(File::create(output)?);
    let restore = RESTORE_PLIST.replace(
        "USER_DATA_FLAG",
        if include_data { "<true/>" } else { "<false/>" },
    );
    for (name, text) in [
        ("Restore.plist", restore.as_str()),
        ("BuildManifest.plist", BUILD_MANIFEST_PLIST),
    ] {
        zip.start_file(name, options).map_err(io::Error::other)?;
        zip.write_all(text.as_bytes())?;
    }
    zip.start_file("rootfs.dmg", options)
        .map_err(io::Error::other)?;
    io::copy(&mut File::open(encrypted)?, &mut zip)?;
    zip.finish().map_err(io::Error::other)?;
    Ok(())
}

const RESTORE_PLIST: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>ProductType</key>
	<string>iPhone3,1</string>
	<key>ProductVersion</key>
	<string>6.0</string>
	<key>ProductBuildVersion</key>
	<string>10A403</string>
	<key>RestoreBehavior</key>
	<string>Erase</string>
	<key>SystemPartitionPadding</key>
	<integer>80</integer>
	<key>RetroBoxUserData</key>
	USER_DATA_FLAG
</dict>
</plist>
"#;

const BUILD_MANIFEST_PLIST: &str = r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>BuildIdentities</key>
	<array>
		<dict>
			<key>Info</key>
			<dict>
				<key>DeviceClass</key>
				<string>n90ap</string>
				<key>RestoreBehavior</key>
				<string>Erase</string>
				<key>Variant</key>
				<string>RetroBox</string>
			</dict>
			<key>Manifest</key>
			<dict>
				<key>OS</key>
				<dict>
					<key>Info</key>
					<dict>
						<key>Path</key>
						<string>rootfs.dmg</string>
					</dict>
				</dict>
			</dict>
		</dict>
	</array>
	<key>ProductBuildVersion</key>
	<string>10A403</string>
	<key>ProductVersion</key>
	<string>6.0</string>
	<key>SupportedProductTypes</key>
	<array>
		<string>iPhone3,1</string>
	</array>
</dict>
</plist>
"#;
