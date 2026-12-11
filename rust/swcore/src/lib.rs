//! BetterSavage core in Rust (pieces: the RomFS image; the Tegra block-linear layout, runtime/nvn/tegra.c; the shader
//! archive parsers, runtime/nvn/shader_archive.c; LZ4, runtime/lz4.h). First piece: the game's RomFS image served straight from the romfs/ folder
//! (the C version is runtime/romfs_image.c + romfs_layout in runtime/romfs_build.c; same C ABI as
//! runtime/romfs_image.h, so the runtime links either). The header and tables are laid out in memory exactly as the
//! C builder lays them out (byte-identical image), and each file's data is read from its own file.
//! no_std (core + alloc, the OS calls in runtime/swcore_sys.c): the same library links into the PC and PS4 builds.
#![no_std]

extern crate alloc;

pub mod lz4;
pub mod romfs;
pub mod shader_archive;
mod sys;
pub mod tegra;

use alloc::boxed::Box;
use alloc::format;
use core::ffi::{c_char, c_void, CStr};

pub use romfs::Image;

fn write_why(why: *mut c_char, cap: usize, msg: &str) {
    if why.is_null() || cap == 0 {
        return;
    }
    let n = msg.len().min(cap - 1);
    unsafe {
        core::ptr::copy_nonoverlapping(msg.as_ptr(), why as *mut u8, n);
        *why.add(n) = 0;
    }
}

/// RomfsImage *romfs_image_open(const char *dir, char *why, size_t why_size)
#[no_mangle]
pub extern "C" fn romfs_image_open(dir: *const c_char, why: *mut c_char, why_size: usize) -> *mut Image {
    if dir.is_null() {
        write_why(why, why_size, "no game data folder");
        return core::ptr::null_mut();
    }
    let dir = unsafe { CStr::from_ptr(dir) }.to_string_lossy().into_owned();
    match Image::open(&dir) {
        Ok(img) => Box::into_raw(Box::new(img)),
        Err(e) => {
            write_why(why, why_size, &e);
            core::ptr::null_mut()
        }
    }
}

/// uint64_t romfs_image_size(const RomfsImage *img)
#[no_mangle]
pub extern "C" fn romfs_image_size(img: *const Image) -> u64 {
    unsafe { img.as_ref() }.map_or(0, |i| i.size())
}

/// ssize_t romfs_image_pread(RomfsImage *img, void *dst, uint64_t n, uint64_t off)
#[no_mangle]
pub extern "C" fn romfs_image_pread(img: *const Image, dst: *mut c_void, n: u64, off: u64) -> isize {
    let Some(img) = (unsafe { img.as_ref() }) else { return -1 };
    if n == 0 {
        return 0;
    }
    if dst.is_null() {
        return -1;
    }
    let buf = unsafe { core::slice::from_raw_parts_mut(dst as *mut u8, n as usize) };
    match img.pread(buf, off) {
        Ok(()) => n as isize,
        Err(path) => {
            sys::log(&format!("[romfs] can't read {path}"));
            -1
        }
    }
}

/// void romfs_image_close(RomfsImage *img)
#[no_mangle]
pub extern "C" fn romfs_image_close(img: *mut Image) {
    if !img.is_null() {
        drop(unsafe { Box::from_raw(img) });
    }
}
