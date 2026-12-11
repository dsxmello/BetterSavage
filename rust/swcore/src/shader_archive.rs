//! The containers and shader files of the game's RomFS (runtime/nvn/shader_archive.c's scan_data and what it calls:
//! Yaz0, SARC, BNSH, agl SHARCB), read here with every offset checked against the slice. The set they fill (shader
//! table, programs, sources) stays in C: its functions come in as hooks, so this crate needs no new symbols.
//! Same results as the C parsers, shader for shader (tools/test_shader_archive_rust.c).

use alloc::vec;
use alloc::vec::Vec;
use core::ffi::{c_char, c_int, c_void};

// maxwell/shader.h
const STAGE_VERTEX: c_int = 0;
const STAGE_FRAGMENT: c_int = 1;
const STAGE_GEOMETRY: c_int = 2;
const STAGE_TESS_CTRL: c_int = 3;
const STAGE_TESS_EVAL: c_int = 4;
const STAGE_COMPUTE: c_int = 5;

/// The C side's set functions (runtime/nvn/shader_archive.c, SaHooks there)
#[repr(C)]
pub struct Hooks {
    pub set: *mut c_void,
    /// a stage binary into the set: its index, -1 if unusable
    pub add_shader: extern "C" fn(*mut c_void, c_int, *const u8, usize, *const u8, usize, c_int) -> c_int,
    pub add_program: extern "C" fn(*mut c_void, c_int, c_int, c_int, c_int),
    /// path: NUL-terminated
    pub add_source: extern "C" fn(*mut c_void, *const c_char) -> c_int,
}

fn rd32(d: &[u8], at: usize) -> Option<u32> {
    d.get(at..at.checked_add(4)?).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
}
fn rd64(d: &[u8], at: usize) -> Option<u64> {
    let b = d.get(at..at.checked_add(8)?)?;
    Some(u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]))
}
fn be32(d: &[u8], at: usize) -> Option<u32> {
    d.get(at..at.checked_add(4)?).map(|b| u32::from_be_bytes([b[0], b[1], b[2], b[3]]))
}

fn shader(h: &Hooks, stage: c_int, code: &[u8], ctl: &[u8], source: c_int) -> c_int {
    (h.add_shader)(h.set, stage, code.as_ptr(), code.len(), ctl.as_ptr(), ctl.len(), source)
}

fn source(h: &Hooks, path: &[u8]) -> c_int {
    let mut p = Vec::with_capacity(path.len() + 1);
    p.extend_from_slice(path);
    p.push(0);
    (h.add_source)(h.set, p.as_ptr() as *const c_char)
}

// ------------------------------------------------------------------ BNSH (nn::gfx shader file)
// Offsets relative to its start. grsc: +0x1C variation count, +0x20 variation array (0x40 bytes each, +0x10 the
// program). Program: +8 + 8 * stage the code of vertex, hull, domain, geometry, pixel, compute. Code: +8 control,
// +0x10 data, +0x18 data size, +0x1C control size.
fn bnsh(h: &Hooks, d: &[u8], src: c_int) {
    let n = d.len();
    let mut g = None;
    let mut o = 4;
    while o + 0x30 <= n && o < 0x200 {
        if &d[o..o + 4] == b"grsc" {
            g = Some(o);
            break;
        }
        o += 4;
    }
    let Some(g) = g else { return };
    let (Some(nvar), Some(varr)) = (rd32(d, g + 0x1C), rd64(d, g + 0x20)) else { return };
    if varr > n as u64 || nvar as u64 > (n as u64 - varr) / 0x40 {
        return;
    }
    const STAGE_OF: [c_int; 6] = [STAGE_VERTEX, STAGE_TESS_CTRL, STAGE_TESS_EVAL, STAGE_GEOMETRY, STAGE_FRAGMENT, STAGE_COMPUTE];
    for v in 0..nvar as usize {
        let prog = rd64(d, varr as usize + v * 0x40 + 0x10).unwrap_or(0);
        if prog == 0 || prog + 0x38 > n as u64 {
            continue;
        }
        let prog = prog as usize;
        let mut idx = [-1 as c_int; 6];
        for s in 0..6 {
            let c = rd64(d, prog + 8 + 8 * s).unwrap_or(0);
            if c == 0 || c + 0x20 > n as u64 {
                continue;
            }
            let c = c as usize;
            let (ctl, dat) = (rd64(d, c + 8).unwrap(), rd64(d, c + 0x10).unwrap());
            let (dsz, csz) = (rd32(d, c + 0x18).unwrap() as u64, rd32(d, c + 0x1C).unwrap() as u64);
            if ctl > n as u64 || dat > n as u64 || dsz > n as u64 - dat || csz > n as u64 - ctl {
                continue;
            }
            if s == 0 || s == 4 || s == 5 {
                let code = &d[dat as usize..(dat + dsz) as usize];
                let ctl = &d[ctl as usize..(ctl + csz) as usize];
                idx[s] = shader(h, STAGE_OF[s], code, ctl, src);
            }
        }
        if idx[0] >= 0 && idx[4] >= 0 {
            (h.add_program)(h.set, idx[0], idx[4], -1, src);
        } else if idx[5] >= 0 {
            (h.add_program)(h.set, -1, -1, idx[5], src);
        }
    }
}

fn bnsh_all(h: &Hooks, d: &[u8], src: c_int) {  // (inside FSHA, VFXB)
    let mut o = 0;
    while o + 0x100 <= d.len() {
        if &d[o..o + 4] == b"BNSH" {
            bnsh(h, &d[o..], src);
        }
        o += 4;
    }
}

// ------------------------------------------------------------------ agl shader archive (SHARCB, "BAHS")
// +0x1C: where the code region starts. A stage record: +8 record size (s), +0xC stage (0 vertex, 1 fragment, 3
// compute), +0x14 s - 0x10, +0x18 code offset in the code region, +0x20 control size, +0x24 the control section
// (relative, signed, from +0x24, less 0xC). A program's vertex record comes right before its fragment record.
// Control +0x704: bytes of code.
fn sharcb(h: &Hooks, d: &[u8], src: c_int) {
    let n = d.len();
    if n < 0x40 {
        return;
    }
    let region = rd32(d, 0x1C).unwrap() as usize;
    if region >= n {
        return;
    }
    let mut last_vs: c_int = -1;
    let mut p = 0usize;
    while p + 0x28 <= region {
        let (rs, st) = (rd32(d, p + 8).unwrap(), rd32(d, p + 0xC).unwrap());
        if rs < 0x28 || rs > 0x10000 || rd32(d, p + 0x14).unwrap() != rs - 0x10 || (st != 0 && st != 1 && st != 3) {
            p += 4;
            continue;
        }
        let ctl = p as i64 + 0x24 + rd32(d, p + 0x24).unwrap() as i32 as i64 - 0xC;
        let csz = rd32(d, p + 0x20).unwrap() as usize;
        if csz < 0x760 || csz > 0x10000 || ctl < 0 || ctl as usize + csz > n || rd32(d, ctl as usize) != Some(0x98761234) {
            p += 4;
            continue;
        }
        let ctl = ctl as usize;
        let code = region as u64 + rd32(d, p + 0x18).unwrap() as u64;
        let size = rd32(d, ctl + 0x704).unwrap() as u64;
        if code > n as u64 || size > n as u64 - code {
            p += 4;
            continue;
        }
        let stage = match st { 0 => STAGE_VERTEX, 1 => STAGE_FRAGMENT, _ => STAGE_COMPUTE };
        let i = shader(h, stage, &d[code as usize..(code + size) as usize], &d[ctl..ctl + csz], src);
        if stage == STAGE_VERTEX {
            last_vs = i;
        } else if stage == STAGE_FRAGMENT && last_vs >= 0 && i >= 0 {
            (h.add_program)(h.set, last_vs, i, -1, src);
            last_vs = -1;
        } else if stage == STAGE_COMPUTE && i >= 0 {
            (h.add_program)(h.set, -1, -1, i, src);
        }
        p += rs as usize;  // (records do not overlap)
    }
}

// ------------------------------------------------------------------ containers
/// Yaz0: the bytes it decodes to (as many as the data allows when damaged)
pub fn yaz0(d: &[u8]) -> Vec<u8> {
    let n = d.len();
    let size = be32(d, 4).unwrap_or(0) as usize;
    let mut o = vec![0u8; size];
    let (mut s, mut w) = (16usize, 0usize);
    'out: while w < size && s < n {
        let code = d[s];
        s += 1;
        for b in 0..8 {
            if w >= size {
                break;
            }
            if code & (0x80 >> b) != 0 {
                if s >= n {
                    break 'out;
                }
                o[w] = d[s];
                w += 1;
                s += 1;
            } else {
                if s + 1 >= n {
                    break 'out;
                }
                let (b1, b2) = (d[s], d[s + 1]);
                s += 2;
                let dist = (((b1 & 0xF) as usize) << 8 | b2 as usize) + 1;
                let mut cnt = (b1 >> 4) as usize;
                if cnt == 0 {
                    if s >= n {
                        break 'out;
                    }
                    cnt = d[s] as usize + 0x12;
                    s += 1;
                } else {
                    cnt += 2;
                }
                if dist > w {
                    break 'out;  // (damaged)
                }
                for _ in 0..cnt {
                    if w >= size {
                        break;
                    }
                    o[w] = o[w - dist];
                    w += 1;
                }
            }
        }
    }
    o.truncate(w);
    o
}

fn wanted(name: &[u8]) -> bool {
    const EXT: [&[u8]; 10] = [b".pack", b".sbfsha", b".bfsha", b".sesetlist", b".ssarc", b".sarc", b".sblarc", b".bnsh",
                              b".sharcb", b".sbeventpack"];
    match name.iter().rposition(|&c| c == b'.') {
        Some(i) => EXT.contains(&&name[i..]),
        None => false,
    }
}

fn sarc(h: &Hooks, path: &[u8], d: &[u8], depth: u32) {
    let n = d.len();
    if n < 0x14 {
        return;
    }
    let be = d[6] == 0xFE && d[7] == 0xFF;
    let r16 = |at: usize| -> u16 { if be { u16::from_be_bytes([d[at], d[at + 1]]) } else { u16::from_le_bytes([d[at], d[at + 1]]) } };
    let r32 = |at: usize| -> u32 { if be { be32(d, at).unwrap() } else { rd32(d, at).unwrap() } };
    let (hs, data) = (r16(4) as usize, r32(0xC) as usize);
    if hs + 0xC > n || &d[hs..hs + 4] != b"SFAT" {
        return;
    }
    let nodes = r16(hs + 6) as usize;
    let nt = hs + 0xC;
    let sfnt = nt + nodes * 16;
    if sfnt + 8 > n || &d[sfnt..sfnt + 4] != b"SFNT" {
        return;
    }
    let names = sfnt + 8;
    for i in 0..nodes {
        let e = nt + i * 16;
        let (attr, a, b) = (r32(e + 4), r32(e + 8) as usize, r32(e + 12) as usize);
        if attr >> 24 == 0 || data + b > n || a > b {
            continue;
        }
        let no = names + (attr & 0xFFFFFF) as usize * 4;
        if no >= n {
            continue;
        }
        let Some(nl) = d[no..].iter().position(|&c| c == 0) else { continue };
        let name = &d[no..no + nl];
        if !wanted(name) {
            continue;
        }
        // (the C version's char sub[1024] and snprintf: cut at 1023 bytes)
        let mut sub = Vec::with_capacity(path.len() + 1 + nl);
        sub.extend_from_slice(path);
        sub.push(b'/');
        sub.extend_from_slice(name);
        sub.truncate(1023);
        scan(h, &sub, &d[data + a..data + b], depth + 1);
    }
}

/// A file's bytes: containers opened, shader files read into the set
pub fn scan(h: &Hooks, path: &[u8], d: &[u8], depth: u32) {
    if d.len() < 16 || depth > 4 {
        return;
    }
    match &d[..4] {
        b"Yaz0" => {
            let u = yaz0(d);
            scan(h, path, &u, depth + 1);
        }
        b"SARC" => sarc(h, path, d, depth),
        b"BAHS" => sharcb(h, d, source(h, path)),
        b"BNSH" => bnsh(h, d, source(h, path)),
        b"FSHA" | b"VFXB" => bnsh_all(h, d, source(h, path)),
        _ => {}
    }
}

/// void sw_shader_archive_scan(const SaHooks *h, const char *path, const uint8_t *d, size_t n, int depth)
#[no_mangle]
pub extern "C" fn sw_shader_archive_scan(h: *const Hooks, path: *const c_char, d: *const u8, n: usize, depth: c_int) {
    let Some(h) = (unsafe { h.as_ref() }) else { return };
    if path.is_null() || (d.is_null() && n != 0) {
        return;
    }
    let path = unsafe { core::ffi::CStr::from_ptr(path) }.to_bytes();
    let d = if n == 0 { &[][..] } else { unsafe { core::slice::from_raw_parts(d, n) } };
    scan(h, path, d, depth.max(0) as u32);
}

/// void sw_shader_archive_bnsh_all(const SaHooks *h, const uint8_t *d, size_t n, int source): the BNSH files anywhere
/// in d (the executable's data segments)
#[no_mangle]
pub extern "C" fn sw_shader_archive_bnsh_all(h: *const Hooks, d: *const u8, n: usize, src: c_int) {
    let Some(h) = (unsafe { h.as_ref() }) else { return };
    if d.is_null() || n == 0 {
        return;
    }
    bnsh_all(h, unsafe { core::slice::from_raw_parts(d, n) }, src);
}
