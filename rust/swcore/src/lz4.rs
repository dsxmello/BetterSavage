//! LZ4 block decompression (runtime/lz4.h: NSO segments, loader.c and nvn/shader_archive.c). The same bytes out as the
//! C one on good data; on damaged data it stops at the first bad sequence instead of reading past the source.

/// Bytes written to dst: fewer than dst.len() when src is short or damaged.
pub fn decompress(src: &[u8], dst: &mut [u8]) -> usize {
    let (mut s, mut d) = (0usize, 0usize);
    let len = |s: &mut usize, mut n: usize| -> Option<usize> {
        loop {
            let b = *src.get(*s)?;
            *s += 1;
            n += b as usize;
            if b != 255 {
                return Some(n);
            }
        }
    };
    while s < src.len() {
        let tok = src[s];
        s += 1;
        let mut lit = (tok >> 4) as usize;
        if lit == 15 {
            match len(&mut s, lit) {
                Some(n) => lit = n,
                None => break,
            }
        }
        if lit > dst.len() - d || lit > src.len() - s {
            break;
        }
        dst[d..d + lit].copy_from_slice(&src[s..s + lit]);
        d += lit;
        s += lit;
        if s >= src.len() || s + 2 > src.len() {
            break;
        }
        let off = src[s] as usize | (src[s + 1] as usize) << 8;
        s += 2;
        let mut ml = (tok & 15) as usize;
        if ml == 15 {
            match len(&mut s, ml) {
                Some(n) => ml = n,
                None => break,
            }
        }
        ml += 4;
        if off > d || ml > dst.len() - d {
            break;
        }
        for i in 0..ml {
            dst[d + i] = dst[d - off + i];  // (overlapping: byte by byte, as the format wants)
        }
        d += ml;
    }
    d
}

/// size_t sw_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen)
#[no_mangle]
pub extern "C" fn sw_lz4_decompress(src: *const u8, srclen: usize, dst: *mut u8, dstlen: usize) -> usize {
    if src.is_null() || dst.is_null() {
        return 0;
    }
    let (src, dst) = unsafe { (core::slice::from_raw_parts(src, srclen), core::slice::from_raw_parts_mut(dst, dstlen)) };
    decompress(src, dst)
}
