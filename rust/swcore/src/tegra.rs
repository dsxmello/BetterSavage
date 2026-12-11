//! Tegra X1 block-linear layout (runtime/nvn/tegra.c, same C ABI as runtime/nvn/tegra.h). A GOB is 64 bytes x 8
//! rows; blocks stack GOBs vertically (block height) and in depth (block depth). Levels shrink their block height as
//! they shrink.

use core::ffi::c_char;

#[repr(C)]
pub struct FormatInfo {
    pub bpb: u8, // bytes per block (per texel for uncompressed)
    pub bw: u8,
    pub bh: u8,
    pub kind: u8,
    pub name: *const c_char,
}

#[repr(C)]
pub struct TexLayout {
    pub width: u32,
    pub height: u32,
    pub depth: u32,
    pub layers: u32,
    pub levels: u32,
    pub fmt: *const FormatInfo,
    pub block_height_log2: u32,
    pub block_depth_log2: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct LevelLayout {
    pub offset: u64,
    pub w: u32,
    pub h: u32,
    pub d: u32,
    pub wb: u32,
    pub hb: u32,
    pub block_height_log2: u32,
    pub block_depth_log2: u32,
}

fn div_up(a: u32, b: u32) -> u32 {
    a.wrapping_add(b - 1) / b // (u32 arithmetic as the C's)
}

fn fmt(t: &TexLayout) -> &FormatInfo {
    unsafe { &*t.fmt }
}

#[no_mangle]
pub extern "C" fn tegra_default_block_height_log2(height_in_blocks: u32) -> u32 {
    let gobs = div_up(height_in_blocks, 8);
    let mut log2 = 0;
    while (1u32 << log2) < gobs && log2 < 4 {
        log2 += 1;
    }
    log2
}

fn block_depth_for(depth: u32) -> u32 {
    let mut log2 = 0;
    while (1u32 << log2) < depth && log2 < 5 {
        log2 += 1;
    }
    log2
}

/// A block holds at most 16 GOBs when it can: for 3D textures the depth takes them first and the block height gives
/// way (BOTW's 256x32x16 sky scattering table is 1 GOB tall and 16 deep).
#[no_mangle]
pub extern "C" fn tegra_layout_init(t: *mut TexLayout) {
    let t = unsafe { &mut *t };
    let hb = div_up(t.height, fmt(t).bh as u32);
    t.block_height_log2 = tegra_default_block_height_log2(hb);
    t.block_depth_log2 = if t.depth > 1 { block_depth_for(t.depth) } else { 0 };
    if t.block_height_log2 + t.block_depth_log2 > 4 {
        t.block_height_log2 = if t.block_depth_log2 >= 4 { 0 } else { 4 - t.block_depth_log2 };
    }
}

// Block height shrinks with the level so a block never exceeds the level height.
fn level_block_height(mut bh: u32, hb: u32) -> u32 {
    while bh > 0 && (8u32 << (bh - 1)) >= hb {
        bh -= 1;
    }
    bh
}

fn level_block_depth(mut bd: u32, d: u32) -> u32 {
    while bd > 0 && (1u32 << (bd - 1)) >= d {
        bd -= 1;
    }
    bd
}

fn level_size(t: &TexLayout, level: u32, out: Option<&mut LevelLayout>) -> u64 {
    let f = fmt(t);
    let w = (t.width >> level).max(1);
    let h = (t.height >> level).max(1);
    let d = (t.depth >> level).max(1);
    let (wb, hb) = (div_up(w, f.bw as u32), div_up(h, f.bh as u32));
    let bh = level_block_height(t.block_height_log2, hb);
    let bd = level_block_depth(t.block_depth_log2, d);
    let (gob_rows, gob_depth) = (8u32 << bh, 1u32 << bd);
    // (u32 like the C: wb * bpb, then the product widened)
    let width_gobs = div_up(wb.wrapping_mul(f.bpb as u32), 64) as u64;
    let size = width_gobs * 512 * (1u64 << bh) * (1u64 << bd) * div_up(hb, gob_rows) as u64 * div_up(d, gob_depth) as u64;
    if let Some(o) = out {
        *o = LevelLayout { offset: o.offset, w, h, d, wb, hb, block_height_log2: bh, block_depth_log2: bd };
    }
    size
}

#[no_mangle]
pub extern "C" fn tegra_level(t: *const TexLayout, level: u32) -> LevelLayout {
    let t = unsafe { &*t };
    let mut l = LevelLayout::default();
    let off: u64 = (0..level).map(|i| level_size(t, i, None)).sum();
    level_size(t, level, Some(&mut l));
    l.offset = off;
    l
}

#[no_mangle]
pub extern "C" fn tegra_layer_size(t: *const TexLayout) -> u64 {
    let t = unsafe { &*t };
    let mut size: u64 = (0..t.levels).map(|i| level_size(t, i, None)).sum();
    if t.layers > 1 {
        // layers are aligned to the level-0 block size
        let b = 512u64 << t.block_height_log2;
        size = size.div_ceil(b) * b;
    }
    size
}

#[no_mangle]
pub extern "C" fn tegra_total_size(t: *const TexLayout) -> u64 {
    let layers = unsafe { (*t).layers };
    tegra_layer_size(t) * if layers != 0 { layers as u64 } else { 1 }
}

// Offset of byte (x bytes, y rows, z slices) within a block-linear surface.
#[inline(always)]
fn gob_offset(xb: u32, y: u32, z: u32, width_gobs: u32, bh: u32, bd: u32, slice_blocks_rows: u64) -> u64 {
    let (gob_x, gob_y) = (xb >> 6, y >> 3);
    let (block_y, gob_in_block_y) = (gob_y >> bh, gob_y & ((1 << bh) - 1));
    let (block_z, z_in_block) = (z >> bd, z & ((1 << bd) - 1));
    let block_size = 512u64 << (bh + bd);
    let mut off = (block_z as u64 * slice_blocks_rows + block_y as u64) * width_gobs as u64 * block_size;
    off += gob_x as u64 * block_size;
    off += (((z_in_block as u64) << bh) | gob_in_block_y as u64) * 512;
    // within the GOB: 64x8 bytes arranged in 16-byte sectors
    let (xi, yi) = (xb & 63, y & 7);
    off + ((((xi >> 5) << 8) | ((yi >> 1) << 6) | (((xi >> 4) & 1) << 5) | ((yi & 1) << 4) | (xi & 0x0F)) as u64)
}

#[allow(clippy::too_many_arguments)]
unsafe fn copy_surface(src: *const u8, dst: *mut u8, wb: u32, hb: u32, d: u32, bpb: u32, bh: u32, bd: u32, to_linear: bool) {
    let row_bytes = wb.wrapping_mul(bpb);
    let width_gobs = row_bytes.wrapping_add(63) / 64;
    let gob_rows = 8u32 << bh;
    let blocks_rows = (hb as u64 + gob_rows as u64 - 1) / gob_rows as u64;
    for z in 0..d {
        for y in 0..hb {
            let lin = (z as u64 * hb as u64 + y as u64) * row_bytes as u64;
            // 16-byte runs are contiguous in both layouts
            let mut x = 0;
            while x < row_bytes {
                let n = (row_bytes - x).min(16) as usize;
                let o = gob_offset(x, y, z, width_gobs, bh, bd, blocks_rows);
                if to_linear {
                    core::ptr::copy_nonoverlapping(src.add(o as usize), dst.add((lin + x as u64) as usize), n);
                } else {
                    core::ptr::copy_nonoverlapping(src.add((lin + x as u64) as usize), dst.add(o as usize), n);
                }
                x += 16;
            }
        }
    }
}

/// Copy a block-linear level slice into a linear buffer (row pitch = wb * bpb).
#[no_mangle]
pub unsafe extern "C" fn tegra_deswizzle(src: *const u8, dst: *mut u8, wb: u32, hb: u32, d: u32, bpb: u32, bh: u32, bd: u32) {
    copy_surface(src, dst, wb, hb, d, bpb, bh, bd, true)
}

#[no_mangle]
pub unsafe extern "C" fn tegra_swizzle(src: *const u8, dst: *mut u8, wb: u32, hb: u32, d: u32, bpb: u32, bh: u32, bd: u32) {
    copy_surface(src, dst, wb, hb, d, bpb, bh, bd, false)
}
