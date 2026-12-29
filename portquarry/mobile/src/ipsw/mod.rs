mod disk;
pub(crate) mod export;
mod hfs;

pub use export::export_ipsw;

use aes::cipher::{block_padding::NoPadding, BlockDecryptMut, KeyIvInit};
use hmac::{Hmac, Mac};
use sha1::{Digest, Sha1};
use std::fmt;
use std::fs::{self, File};
use std::io::{self, BufReader, Read, Seek, Write};
use std::path::Path;

const IPSW_SIZE: u64 = 930_637_985;
const WRONG_SIZE: DamagedDownload =
    DamagedDownload("expected the 930637985-byte iPhone3,1 (10A403) restore IPSW");
const IPSW_SHA1: [u8; 20] = [
    0x45, 0x53, 0x07, 0x7c, 0x61, 0xfd, 0x9c, 0x48, 0x7c, 0x90, 0x6e, 0xe4, 0x19, 0xd2, 0x15, 0x9f,
    0x80, 0x7a, 0x00, 0xfb,
];

#[derive(Clone, Copy)]
#[repr(u32)]
pub enum InstallStage {
    Verify,
    Decrypt,
    Unpack,
}

#[derive(Debug)]
pub(crate) struct DamagedDownload(&'static str);

impl fmt::Display for DamagedDownload {
    fn fmt(&self, output: &mut fmt::Formatter<'_>) -> fmt::Result {
        output.write_str(self.0)
    }
}

impl std::error::Error for DamagedDownload {}

pub fn install_ipsw(
    source: &Path,
    root_key: &str,
    logo_key: Option<(&str, &str)>,
    destination: &Path,
    scratch: &Path,
    full: bool,
    progress: impl FnMut(InstallStage, u64, u64),
) -> io::Result<()> {
    install_file(
        File::open(source)?,
        root_key,
        logo_key,
        destination,
        scratch,
        full,
        progress,
    )
}

pub(crate) fn install_file(
    mut source: File,
    root_key: &str,
    logo_key: Option<(&str, &str)>,
    destination: &Path,
    scratch: &Path,
    full: bool,
    mut progress: impl FnMut(InstallStage, u64, u64),
) -> io::Result<()> {
    let parent = destination
        .parent()
        .filter(|path| !path.as_os_str().is_empty())
        .unwrap_or(Path::new("."));
    if destination.symlink_metadata().is_ok() {
        return Err(io::Error::new(
            io::ErrorKind::AlreadyExists,
            "firmware destination already exists",
        ));
    }
    if source.rewind().is_err() {
        // Document providers may supply a pipe instead of a seekable local file.
        let mut copy = tempfile::tempfile_in(scratch)?;
        let length = io::copy(&mut source.take(4 * 1024 * 1024 * 1024 + 1), &mut copy)?;
        if length > 4 * 1024 * 1024 * 1024 {
            return Err(invalid("the firmware archive is too large"));
        }
        copy.rewind()?;
        source = copy;
    }
    // A RetroBox-packed IPSW (see export.rs) uses a fixed public key:
    // no stock size/checksum to verify and no key lookup. Anything else
    // must be the stock restore image.
    let retrobox = is_retrobox_ipsw(&source);
    let key = if retrobox {
        export::RETROBOX_KEY
    } else {
        parse_key(root_key)?
    };
    let mut source = BufReader::new(source);
    if retrobox {
        let length = source.get_ref().metadata()?.len();
        progress(InstallStage::Verify, length, length);
    } else {
        verify(&mut source, |done, total| {
            progress(InstallStage::Verify, done, total)
        })?;
    }
    let staging = tempfile::Builder::new()
        .prefix(".portquarry-ipsw-")
        .tempdir_in(parent)?;
    let mut image = tempfile::tempfile_in(scratch)?;
    let mut source = source.into_inner();
    // The boot logo is cosmetic next to the root file system: extract the
    // firmware's own applelogo image when its key is known, and let the
    // host fall back to the root file system's copy when it is not.
    let boot_logo = logo_key.and_then(|(iv, key)| {
        source.rewind().ok()?;
        extract_boot_logo(&mut source, iv, key).ok()
    });
    source.rewind()?;
    decrypt_zip(source, &key, &mut image, |done, total| {
        progress(InstallStage::Decrypt, done, total)
    })?;
    let mut volume = hfs::Volume::read(disk::Image::read(image)?)?;
    volume.extract(staging.path(), full, |done, total| {
        progress(InstallStage::Unpack, done, total)
    })?;
    crate::archive::validate_firmware(staging.path())?;
    if let Some(logo) = boot_logo {
        fs::write(staging.path().join(BOOT_LOGO_FILE), logo)?;
    }
    fs::rename(staging.path(), destination)
}

fn verify(source: &mut BufReader<File>, mut progress: impl FnMut(u64, u64)) -> io::Result<()> {
    if source.get_ref().metadata()?.len() != IPSW_SIZE {
        return Err(invalid(WRONG_SIZE));
    }
    let mut digest = Sha1::new();
    let mut buffer = vec![0; 1024 * 1024];
    let mut done = 0;
    loop {
        let count = source.read(&mut buffer)?;
        if count == 0 {
            break;
        }
        digest.update(&buffer[..count]);
        done += count as u64;
        progress(done, IPSW_SIZE);
    }
    if digest.finalize()[..] != IPSW_SHA1 {
        return Err(invalid(DamagedDownload(
            "the IPSW does not match the published iPhone3,1 (10A403) checksum",
        )));
    }
    Ok(())
}

fn is_retrobox_ipsw(source: &File) -> bool {
    let Ok(clone) = source.try_clone() else {
        return false;
    };
    let Ok(mut archive) = zip::ZipArchive::new(clone) else {
        return false;
    };
    if archive.by_name(export::MARKER).is_ok() {
        return true;
    }
    // New backups carry no marker file: the BuildManifest variant and
    // the Restore.plist user-data flag identify them.
    let mut manifest = String::new();
    archive
        .by_name("BuildManifest.plist")
        .and_then(|mut entry| entry.read_to_string(&mut manifest).map_err(io::Error::other))
        .is_ok()
        && manifest.contains("<string>RetroBox</string>")
}

/// Whether a RetroBox backup IPSW carries user data in /private/var.
fn backup_has_user_data(source: &File) -> bool {
    let Ok(clone) = source.try_clone() else {
        return false;
    };
    let Ok(mut archive) = zip::ZipArchive::new(clone) else {
        return false;
    };
    let mut restore = String::new();
    archive
        .by_name("Restore.plist")
        .and_then(|mut entry| entry.read_to_string(&mut restore).map_err(io::Error::other))
        .is_ok()
        && restore.contains("<key>RetroBoxUserData</key>")
        && restore.contains("<true/>")
}

/// Restore only the user data (/private/var, including imported apps)
/// from a RetroBox backup IPSW into the existing guest. The system is
/// untouched. Returns false when the backup carries no user data, in
/// which case nothing is overwritten. Everything is staged and checked
/// first; a bad archive leaves the current data in place.
pub fn restore_user_data(
    source: File,
    files_dir: &Path,
    scratch: &Path,
    mut progress: impl FnMut(u64, u64),
) -> io::Result<bool> {
    if !is_retrobox_ipsw(&source) {
        return Err(invalid("所選檔案不是 RetroBox 備份 IPSW"));
    }
    if !backup_has_user_data(&source) {
        return Ok(false);
    }
    let staging = tempfile::Builder::new()
        .prefix(".retrobox-restore-")
        .tempdir_in(scratch)?;
    let mut image = tempfile::tempfile_in(scratch)?;
    decrypt_zip(source, &export::RETROBOX_KEY, &mut image, &mut progress)?;
    let rootfs = staging.path().join("rootfs");
    let mut volume = hfs::Volume::read(disk::Image::read(image)?)?;
    volume.extract(&rootfs, true, |_, _| {})?;
    crate::archive::validate_firmware(&rootfs)?;
    let var = rootfs.join("private/var");
    if !var.is_dir() {
        return Err(invalid("備份裡沒有用戶資料"));
    }
    // Split the staged user data from the imported app archives.
    let staged_data = staging.path().join("ios6-data");
    let staged_documents = staging.path().join("Documents");
    export::copy_tree(&var, &staged_data)?;
    let documents = staged_data.join(export::DOCUMENTS_DIR);
    if documents.is_dir() {
        fs::rename(&documents, &staged_documents)?;
    } else {
        fs::create_dir_all(&staged_documents)?;
    }
    swap_tree(files_dir, "ios6-data", &staged_data)?;
    swap_tree(files_dir, "Documents", &staged_documents)?;
    Ok(true)
}

/// Replace files_dir/name with the staged tree, keeping the old tree
/// until the new one is in place.
fn swap_tree(files_dir: &Path, name: &str, staged: &Path) -> io::Result<()> {
    let current = files_dir.join(name);
    let trash = files_dir.join(format!(".retrobox-old-{name}"));
    if trash.symlink_metadata().is_ok() {
        remove_tree(&trash)?;
    }
    let had_current = current.symlink_metadata().is_ok();
    if had_current {
        fs::rename(&current, &trash)?;
    }
    // Staging may live on another file system; copy when rename fails.
    let placed = fs::rename(staged, &current).or_else(|_| {
        export::copy_tree(staged, &current).and_then(|()| remove_tree(staged))
    });
    match placed {
        Ok(()) => {
            if had_current {
                remove_tree(&trash)?;
            }
            Ok(())
        }
        Err(error) => {
            if had_current && current.symlink_metadata().is_err() {
                let _ = fs::rename(&trash, &current);
            }
            Err(error)
        }
    }
}

fn remove_tree(path: &Path) -> io::Result<()> {
    match path.symlink_metadata() {
        Ok(meta) if meta.is_dir() && !meta.file_type().is_symlink() => fs::remove_dir_all(path),
        Ok(_) => fs::remove_file(path),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
        Err(error) => Err(error),
    }
}

fn parse_key(text: &str) -> io::Result<[u8; 36]> {
    let mut key = [0; 36];
    let text = text.trim().as_bytes();
    if text.len() != key.len() * 2 {
        return Err(invalid(
            "the root file system key must contain 72 hexadecimal characters",
        ));
    }
    for (pair, byte) in text.chunks_exact(2).zip(&mut key) {
        let digit = |index: usize| {
            char::from(pair[index])
                .to_digit(16)
                .ok_or_else(|| invalid("invalid hexadecimal root file system key"))
        };
        *byte = ((digit(0)? << 4) | digit(1)?) as u8;
    }
    Ok(key)
}

fn decrypt_zip(
    source: File,
    key: &[u8; 36],
    mut image: impl Write,
    mut progress: impl FnMut(u64, u64),
) -> io::Result<()> {
    let mut archive = zip::ZipArchive::new(source).map_err(io::Error::other)?;
    let mut largest = (0, 0);
    for index in 0..archive.len() {
        let member = archive.by_index_raw(index).map_err(io::Error::other)?;
        if member.name().map_err(io::Error::other)?.ends_with(".dmg") && member.size() > largest.1 {
            largest = (index, member.size());
        }
    }
    if largest.1 == 0 {
        return Err(invalid("the restore IPSW has no disk image"));
    }
    let mut source = archive.by_index(largest.0).map_err(io::Error::other)?;
    let mut header = [0; 72];
    source.read_exact(&mut header)?;
    if &header[..8] != b"encrcdsa" || be32(&header, 8)? != 2 {
        return Err(invalid("expected an encrcdsa version 2 root image"));
    }
    let block = be32(&header, 52)? as u64;
    let size = be64(&header, 56)?;
    let start = be64(&header, 64)?;
    if !(512..=65536).contains(&block)
        || block % 16 != 0
        || size < 512
        || start < 72
        || start > largest.1
        || size > largest.1 - start
    {
        return Err(invalid("invalid encrypted root image block metadata"));
    }
    let skipped = io::copy(&mut (&mut source).take(start - 72), &mut io::sink())?;
    if skipped != start - 72 {
        return Err(invalid("truncated encrypted image header"));
    }
    let blocks = size.div_ceil(block);
    if blocks > u64::from(u32::MAX) || blocks * block > largest.1 - start {
        return Err(invalid("truncated encrypted root image"));
    }

    let mac = <Hmac<Sha1> as Mac>::new_from_slice(&key[16..]).map_err(io::Error::other)?;
    let mut buffer = vec![0; (1024 * 1024 / block * block) as usize];
    let mut tail = [0; 512];
    let mut written = 0;
    while written < size {
        let count = (size - written)
            .div_ceil(block)
            .min(buffer.len() as u64 / block)
            * block;
        let chunk = &mut buffer[..count as usize];
        source.read_exact(chunk)?;
        let first = written / block;
        for (index, bytes) in chunk.chunks_exact_mut(block as usize).enumerate() {
            let mut mac = mac.clone();
            let number = first as u32 + index as u32;
            mac.update(&number.to_be_bytes());
            let iv = mac.finalize().into_bytes();
            cbc::Decryptor::<aes::Aes128>::new_from_slices(&key[..16], &iv[..16])
                .map_err(io::Error::other)?
                .decrypt_padded_mut::<NoPadding>(bytes)
                .map_err(|_| invalid("invalid AES block length"))?;
        }
        let plain = &chunk[..count.min(size - written) as usize];
        if size - written <= count {
            let tail_bytes = plain.len().min(tail.len());
            let keep = tail.len() - tail_bytes;
            tail.copy_within(tail_bytes.., 0);
            tail[keep..].copy_from_slice(&plain[plain.len() - tail_bytes..]);
        } else {
            tail.copy_from_slice(&plain[plain.len() - 512..]);
        }
        image.write_all(plain)?;
        written += plain.len() as u64;
        progress(written, size);
    }
    if &tail[..4] != b"koly" {
        return Err(invalid("the root file system key does not match the IPSW"));
    }
    Ok(())
}

fn invalid(message: impl Into<Box<dyn std::error::Error + Send + Sync>>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

fn field(data: &[u8], offset: usize, length: usize) -> io::Result<&[u8]> {
    offset
        .checked_add(length)
        .and_then(|end| data.get(offset..end))
        .ok_or_else(|| invalid("truncated disk image structure"))
}

fn be16(data: &[u8], offset: usize) -> io::Result<u16> {
    Ok(u16::from_be_bytes(
        field(data, offset, 2)?.try_into().unwrap(),
    ))
}

fn be32(data: &[u8], offset: usize) -> io::Result<u32> {
    Ok(u32::from_be_bytes(
        field(data, offset, 4)?.try_into().unwrap(),
    ))
}

fn be64(data: &[u8], offset: usize) -> io::Result<u64> {
    Ok(u64::from_be_bytes(
        field(data, offset, 8)?.try_into().unwrap(),
    ))
}

fn le32(data: &[u8], offset: usize) -> io::Result<u32> {
    Ok(u32::from_le_bytes(
        field(data, offset, 4)?.try_into().unwrap(),
    ))
}

/// The firmware's own boot logo, extracted at import time next to the root
/// file system: magic, width, height, offsetX, offsetY (little-endian
/// u16/i16), then one ARGB u32 per pixel. The host draws it at the size
/// and offset the firmware itself specifies.
pub(crate) const BOOT_LOGO_FILE: &str = ".retrobox-boot-logo";

fn hex_bytes(text: &str, length: usize) -> io::Result<Vec<u8>> {
    let text = text.trim().as_bytes();
    if text.len() != length * 2 {
        return Err(invalid("firmware key has the wrong length"));
    }
    text.chunks_exact(2)
        .map(|pair| {
            let digit = |index: usize| {
                char::from(pair[index])
                    .to_digit(16)
                    .ok_or_else(|| invalid("invalid hexadecimal firmware key"))
            };
            Ok(((digit(0)? << 4) | digit(1)?) as u8)
        })
        .collect()
}

/// Pulls `applelogo@2x.s5l8930x.img3` out of the IPSW, decrypts its DATA
/// tag, and decodes the iBootIm image inside. Nothing is redrawn: the
/// pixels are the firmware's, at the firmware's size and offset.
fn extract_boot_logo(source: &mut File, iv: &str, key: &str) -> io::Result<Vec<u8>> {
    let iv = hex_bytes(iv, 16)?;
    let key = hex_bytes(key, 32)?;
    let mut archive = zip::ZipArchive::new(source.try_clone()?).map_err(io::Error::other)?;
    let mut member = None;
    for index in 0..archive.len() {
        let entry = archive.by_index_raw(index).map_err(io::Error::other)?;
        let name = entry.name().map_err(io::Error::other)?;
        if name.contains("applelogo") && name.ends_with(".img3") {
            member = Some(index);
            break;
        }
    }
    let index = member.ok_or_else(|| invalid("the IPSW has no applelogo image"))?;
    let mut img3 = Vec::new();
    archive
        .by_index(index)
        .map_err(io::Error::other)?
        .read_to_end(&mut img3)?;
    let data = img3_data(&img3)?;
    let plain = decrypt_img3_data(data, &iv, &key)?;
    decode_ibootim(&plain)
}

fn img3_data(img3: &[u8]) -> io::Result<&[u8]> {
    if img3.get(..4) != Some(b"3gmI".as_slice()) {
        return Err(invalid("applelogo is not an IMG3 image"));
    }
    let mut offset = 20usize;
    while offset + 12 <= img3.len() {
        let tag = &img3[offset..offset + 4];
        let total = le32(img3, offset + 4)? as usize;
        let length = le32(img3, offset + 8)? as usize;
        if total < 12 || offset + total > img3.len() || 12 + length > total {
            return Err(invalid("damaged IMG3 tag in applelogo"));
        }
        if tag == b"ATAD" {
            return Ok(&img3[offset + 12..offset + 12 + length]);
        }
        offset += total;
    }
    Err(invalid("applelogo IMG3 has no DATA tag"))
}

fn decrypt_img3_data(data: &[u8], iv: &[u8], key: &[u8]) -> io::Result<Vec<u8>> {
    // IMG3 encrypts whole AES blocks; a trailing partial block is stored
    // as-is.
    let blocks = data.len() / 16 * 16;
    let mut plain = data.to_vec();
    cbc::Decryptor::<aes::Aes256>::new_from_slices(key, iv)
        .map_err(io::Error::other)?
        .decrypt_padded_mut::<NoPadding>(&mut plain[..blocks])
        .map_err(|_| invalid("invalid applelogo AES block length"))?;
    Ok(plain)
}

fn decode_ibootim(image: &[u8]) -> io::Result<Vec<u8>> {
    if image.get(..8) != Some(b"iBootIm\0".as_slice()) {
        return Err(invalid("applelogo payload is not an iBootIm image"));
    }
    let compression = field(image, 12, 4)?;
    let format = field(image, 16, 4)?;
    let width = u16::from_le_bytes(field(image, 20, 2)?.try_into().unwrap()) as usize;
    let height = u16::from_le_bytes(field(image, 22, 2)?.try_into().unwrap()) as usize;
    let offset_x = i16::from_le_bytes(field(image, 24, 2)?.try_into().unwrap());
    let offset_y = i16::from_le_bytes(field(image, 26, 2)?.try_into().unwrap());
    let compressed = le32(image, 28)? as usize;
    if compression != b"sszl" || width == 0 || height == 0 || width > 4096 || height > 4096 {
        return Err(invalid("unsupported iBootIm boot logo"));
    }
    let pixels = match format {
        b"yerg" => 2,
        b"bgra" => 4,
        _ => return Err(invalid("unsupported iBootIm pixel format")),
    };
    let source = field(image, 64, compressed)?;
    let mut raw = lzss_decompress(source, width * height * pixels);
    // The stock stream can end a few transparent pixels short.
    raw.resize(width * height * pixels, 0);
    let mut output = Vec::with_capacity(12 + width * height * 4);
    output.extend_from_slice(b"RBL1");
    output.extend_from_slice(&(width as u16).to_le_bytes());
    output.extend_from_slice(&(height as u16).to_le_bytes());
    output.extend_from_slice(&offset_x.to_le_bytes());
    output.extend_from_slice(&offset_y.to_le_bytes());
    for pixel in raw.chunks_exact(pixels) {
        let argb: u32 = if pixels == 2 {
            // Grey level plus inverted coverage, composited on black.
            let coverage = 255 - u32::from(pixel[1]);
            let level = u32::from(pixel[0]) * coverage / 255;
            0xff00_0000 | level << 16 | level << 8 | level
        } else {
            u32::from(pixel[3]) << 24
                | u32::from(pixel[2]) << 16
                | u32::from(pixel[1]) << 8
                | u32::from(pixel[0])
        };
        output.extend_from_slice(&argb.to_le_bytes());
    }
    Ok(output)
}

/// Okumura LZSS as iBoot uses it: 4096-byte ring buffer primed with
/// spaces, flag bits low-first, a set bit is a literal byte.
fn lzss_decompress(source: &[u8], expected: usize) -> Vec<u8> {
    const N: usize = 4096;
    const F: usize = 18;
    let mut ring = [b' '; N];
    let mut r = N - F;
    let mut output = Vec::with_capacity(expected);
    let mut index = 0usize;
    let mut flags = 0u32;
    while index < source.len() && output.len() < expected {
        flags >>= 1;
        if flags & 0x100 == 0 {
            flags = u32::from(source[index]) | 0xff00;
            index += 1;
        }
        if flags & 1 != 0 {
            if index >= source.len() {
                break;
            }
            let byte = source[index];
            index += 1;
            output.push(byte);
            ring[r] = byte;
            r = (r + 1) % N;
        } else {
            if index + 1 >= source.len() {
                break;
            }
            let position =
                usize::from(source[index]) | (usize::from(source[index + 1] & 0xf0) << 4);
            let length = usize::from(source[index + 1] & 0x0f) + 2;
            index += 2;
            for step in 0..=length {
                if output.len() >= expected {
                    break;
                }
                let byte = ring[(position + step) % N];
                output.push(byte);
                ring[r] = byte;
                r = (r + 1) % N;
            }
        }
    }
    output
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_a_damaged_restore_without_creating_a_generation() {
        let directory = tempfile::tempdir().unwrap();
        let ipsw = directory.path().join("bad.ipsw");
        let previous = directory.path().join("current");
        let destination = directory.path().join("new");
        fs::write(&ipsw, b"truncated download").unwrap();
        fs::create_dir(&previous).unwrap();
        let error = install_ipsw(
            &ipsw,
            &"4a".repeat(36),
            None,
            &destination,
            directory.path(),
            false,
            |_, _, _| panic!("invalid download advanced to installation"),
        )
        .unwrap_err();
        assert!(error.get_ref().unwrap().is::<DamagedDownload>());
        assert!(!destination.exists());
        assert!(previous.is_dir());
    }
    #[test]
    fn decodes_ibootim_grey_logo_at_firmware_size() {
        // 2x1 grey image, literal-only LZSS: flag byte 0x0f, then pixels
        // (level 200, coverage 255) and (level 100, coverage 0).
        let compressed = [0x0fu8, 200, 0, 100, 255];
        let mut image = Vec::new();
        image.extend_from_slice(b"iBootIm\0");
        image.extend_from_slice(&0u32.to_le_bytes());
        image.extend_from_slice(b"sszl");
        image.extend_from_slice(b"yerg");
        image.extend_from_slice(&2u16.to_le_bytes());
        image.extend_from_slice(&1u16.to_le_bytes());
        image.extend_from_slice(&1i16.to_le_bytes());
        image.extend_from_slice(&(-72i16).to_le_bytes());
        image.extend_from_slice(&(compressed.len() as u32).to_le_bytes());
        image.resize(64, 0);
        image.extend_from_slice(&compressed);
        let logo = decode_ibootim(&image).unwrap();
        assert_eq!(&logo[..4], b"RBL1");
        assert_eq!(u16::from_le_bytes(logo[4..6].try_into().unwrap()), 2);
        assert_eq!(i16::from_le_bytes(logo[8..10].try_into().unwrap()), 1);
        assert_eq!(i16::from_le_bytes(logo[10..12].try_into().unwrap()), -72);
        assert_eq!(
            u32::from_le_bytes(logo[12..16].try_into().unwrap()),
            0xffc8_c8c8
        );
        assert_eq!(
            u32::from_le_bytes(logo[16..20].try_into().unwrap()),
            0xff00_0000
        );
    }
}
