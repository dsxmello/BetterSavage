//! RomFS image of a folder (layout as runtime/romfs_build.c's romfs_layout, reads as runtime/romfs_image.c).
//! Layout: a 0x50-byte header in the first 0x200 bytes, file data from 0x200 (each file 16-byte aligned), then the
//! directory hash table, directory entries, file hash table and file entries. Directories and files are sorted by
//! name (bytes); table order is the root, then each directory's files and subdirectories, children before the
//! siblings' children (flatten in romfs_build.c).

use crate::sys::{self, Fd, Kind, Lock};
use alloc::format;
use alloc::string::String;
use alloc::sync::Arc;
use alloc::vec;
use alloc::vec::Vec;

pub const DATA_START: u64 = 0x200;
const EMPTY: u32 = 0xFFFF_FFFF;
const OPEN_FILES: usize = 32; // descriptors kept open (as romfs_image.c)

struct Dir {
    name: Vec<u8>,
    parent: Option<usize>,
    dirs: Vec<usize>,  // indices into the dir arena, sorted by name
    files: Vec<usize>, // indices into the file arena, sorted by name
    off: u32,
}

struct FileEnt {
    name: Vec<u8>,
    path: String,
    size: u64,
    parent: usize,
    off: u32,
    data_off: u64,
}

struct Tree {
    dirs: Vec<Dir>,
    files: Vec<FileEnt>,
}

fn scan(t: &mut Tree, path: &str, name: &[u8], parent: Option<usize>, depth: u32) -> Option<usize> {
    if depth > 32 {
        return None;
    }
    let rd = sys::read_dir(path)?;
    let me = t.dirs.len();
    t.dirs.push(Dir { name: name.to_vec(), parent, dirs: vec![], files: vec![], off: 0 });
    let mut subdirs: Vec<(Vec<u8>, String)> = vec![];
    let mut files: Vec<(Vec<u8>, String, u64)> = vec![];
    for (nb, kind) in rd {
        let p = format!("{}/{}", path, sys::lossy(&nb));
        match kind {
            Kind::Dir => subdirs.push((nb, p)),
            Kind::File(size) => files.push((nb, p, size)),
            Kind::Other => {}
        }
    }
    subdirs.sort_by(|a, b| a.0.cmp(&b.0));
    files.sort_by(|a, b| a.0.cmp(&b.0));
    for (n, p) in subdirs {
        if let Some(c) = scan(t, &p, &n, Some(me), depth + 1) {
            t.dirs[me].dirs.push(c);
        }
    }
    for (n, p, size) in files {
        let i = t.files.len();
        t.files.push(FileEnt { name: n, path: p, size, parent: me, off: 0, data_off: 0 });
        t.dirs[me].files.push(i);
    }
    Some(me)
}

// table order (romfs_build.c flatten): a directory's files, its subdirectories, then each subdirectory's turn
fn flatten(t: &Tree, d: usize, dirs: &mut Vec<usize>, files: &mut Vec<usize>) {
    files.extend_from_slice(&t.dirs[d].files);
    dirs.extend_from_slice(&t.dirs[d].dirs);
    for &c in &t.dirs[d].dirs {
        flatten(t, c, dirs, files);
    }
}

fn name_hash(parent: u32, name: &[u8]) -> u32 {
    let mut h = parent ^ 123456789;
    for &c in name {
        h = h.rotate_right(5) ^ c as u32;
    }
    h
}

fn bucket_count(n: u32) -> u32 {
    if n < 3 {
        return 3;
    }
    if n < 19 {
        return n | 1;
    }
    let mut c = n;
    while [2, 3, 5, 7, 11, 13, 17].iter().any(|p| c % p == 0) {
        c += 1;
    }
    c
}

fn align4(x: u32) -> u32 {
    (x + 3) & !3
}
fn align16(x: u64) -> u64 {
    (x + 15) & !15
}
fn put32(b: &mut [u8], at: usize, v: u32) {
    b[at..at + 4].copy_from_slice(&v.to_le_bytes());
}
fn put64(b: &mut [u8], at: usize, v: u64) {
    b[at..at + 8].copy_from_slice(&v.to_le_bytes());
}

pub struct LayoutFile {
    pub start: u64,
    pub size: u64,
    pub path: String,
}

pub struct Layout {
    pub header: [u8; DATA_START as usize],
    pub tables_off: u64,
    pub tables: Vec<u8>,
    pub files: Vec<LayoutFile>, // sorted by start
    pub size: u64,
}

pub fn layout(dir: &str) -> Result<Layout, String> {
    let mut t = Tree { dirs: vec![], files: vec![] };
    let root = scan(&mut t, dir, b"", None, 0).ok_or_else(|| format!("can't read {dir}"))?;
    let mut dl = vec![root];
    let mut fl = vec![];
    flatten(&t, root, &mut dl, &mut fl);
    if fl.is_empty() {
        return Err(format!("no files in {dir}"));
    }
    let (mut dsize, mut fsize) = (0u32, 0u32);
    for &d in &dl {
        t.dirs[d].off = dsize;
        dsize += 0x18 + align4(t.dirs[d].name.len() as u32);
    }
    for &f in &fl {
        t.files[f].off = fsize;
        fsize += 0x20 + align4(t.files[f].name.len() as u32);
    }
    let mut data = 0u64;
    for &f in &fl {
        data = align16(data);
        t.files[f].data_off = data;
        data += t.files[f].size;
    }
    let nbd = bucket_count(dl.len() as u32);
    let nbf = bucket_count(fl.len() as u32);
    let mut dbuckets = vec![EMPTY; nbd as usize];
    let mut fbuckets = vec![EMPTY; nbf as usize];
    let mut dtab = vec![0u8; dsize as usize];
    let mut ftab = vec![0u8; fsize as usize];
    for &d in &dl {
        let dd = &t.dirs[d];
        let e = dd.off as usize;
        let parent = dd.parent.map_or(0, |p| t.dirs[p].off);
        let mut sib = EMPTY;
        if let Some(p) = dd.parent {
            let s = &t.dirs[p].dirs;
            if let Some(k) = s.iter().position(|&x| x == d) {
                if k + 1 < s.len() {
                    sib = t.dirs[s[k + 1]].off;
                }
            }
        }
        let h = (name_hash(parent, &dd.name) % nbd) as usize;
        put32(&mut dtab, e, parent);
        put32(&mut dtab, e + 4, sib);
        put32(&mut dtab, e + 8, dd.dirs.first().map_or(EMPTY, |&c| t.dirs[c].off));
        put32(&mut dtab, e + 12, dd.files.first().map_or(EMPTY, |&c| t.files[c].off));
        put32(&mut dtab, e + 16, dbuckets[h]);
        put32(&mut dtab, e + 20, dd.name.len() as u32);
        dtab[e + 0x18..e + 0x18 + dd.name.len()].copy_from_slice(&dd.name);
        dbuckets[h] = dd.off;
    }
    for &f in &fl {
        let ff = &t.files[f];
        let e = ff.off as usize;
        let pd = &t.dirs[ff.parent];
        let mut sib = EMPTY;
        if let Some(k) = pd.files.iter().position(|&x| x == f) {
            if k + 1 < pd.files.len() {
                sib = t.files[pd.files[k + 1]].off;
            }
        }
        let h = (name_hash(pd.off, &ff.name) % nbf) as usize;
        put32(&mut ftab, e, pd.off);
        put32(&mut ftab, e + 4, sib);
        put64(&mut ftab, e + 8, ff.data_off);
        put64(&mut ftab, e + 16, ff.size);
        put32(&mut ftab, e + 24, fbuckets[h]);
        put32(&mut ftab, e + 28, ff.name.len() as u32);
        ftab[e + 0x20..e + 0x20 + ff.name.len()].copy_from_slice(&ff.name);
        fbuckets[h] = ff.off;
    }
    let dhash_off = (DATA_START + data + 3) & !3;
    let dmeta_off = dhash_off + 4 * nbd as u64;
    let fhash_off = dmeta_off + dsize as u64;
    let fmeta_off = fhash_off + 4 * nbf as u64;
    let hv: [u64; 10] = [0x50, dhash_off, 4 * nbd as u64, dmeta_off, dsize as u64, fhash_off, 4 * nbf as u64, fmeta_off, fsize as u64, DATA_START];
    let mut header = [0u8; DATA_START as usize];
    for (i, v) in hv.iter().enumerate() {
        header[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
    }
    let mut tables = Vec::with_capacity((fmeta_off + fsize as u64 - dhash_off) as usize);
    for b in &dbuckets {
        tables.extend_from_slice(&b.to_le_bytes());
    }
    tables.extend_from_slice(&dtab);
    for b in &fbuckets {
        tables.extend_from_slice(&b.to_le_bytes());
    }
    tables.extend_from_slice(&ftab);
    let files = fl
        .iter()
        .map(|&f| LayoutFile { start: DATA_START + t.files[f].data_off, size: t.files[f].size, path: core::mem::take(&mut t.files[f].path) })
        .collect();
    Ok(Layout { header, tables_off: dhash_off, tables, files, size: fmeta_off + fsize as u64 })
}

struct OpenFile {
    file: usize,
    fd: Arc<Fd>,
    used: u64,
}

enum Source {
    Folder { layout: Layout, open: Lock<(Vec<OpenFile>, u64)> },
    Bin(Fd), // an older version's romfs.bin
}

pub struct Image {
    src: Source,
    size: u64,
}

impl Image {
    /// The image of the folder dir (extracted/romfs), or, with no folder there, dir.bin.
    /// A dir.bin larger than the folder's image wins: the folder is then a partial copy (the PS4's holds only the
    /// files read outside the image, such as the movies), and its image would lack the game's data.
    pub fn open(dir: &str) -> Result<Image, String> {
        let mut layout_why = String::new();
        let bin = format!("{dir}.bin");
        let bin_fd = Fd::open(&bin).and_then(|f| f.size().map(|n| (f, n)));
        if sys::is_dir(dir) {
            match layout(dir) {
                Ok(l) => match bin_fd {
                    Some((f, n)) if n > l.size => {
                        sys::log(&format!("[romfs] {dir} lays out {} MB, {bin} has {} MB: reading {bin}", l.size >> 20, n >> 20));
                        return Ok(Image { size: n, src: Source::Bin(f) });
                    }
                    _ => {
                        let size = l.size;
                        return Ok(Image { src: Source::Folder { layout: l, open: Lock::new((Vec::with_capacity(OPEN_FILES), 0)) }, size });
                    }
                },
                Err(e) => layout_why = e,
            }
        }
        if let Some((f, size)) = bin_fd {
            return Ok(Image { size, src: Source::Bin(f) });
        }
        Err(if layout_why.is_empty() { "no game data folder".into() } else { layout_why })
    }

    pub fn size(&self) -> u64 {
        self.size
    }

    // The descriptor of file i: from the open list (least recently used one replaced). Shared handle: a read in
    // progress keeps its descriptor alive even when another thread replaces its slot.
    fn fd(&self, open: &Lock<(Vec<OpenFile>, u64)>, l: &Layout, i: usize) -> Option<Arc<Fd>> {
        {
            let mut g = open.lock();
            let (list, tick) = &mut *g;
            *tick += 1;
            let now = *tick;
            if let Some(o) = list.iter_mut().find(|o| o.file == i) {
                o.used = now;
                return Some(o.fd.clone());
            }
        }
        let fd = Arc::new(Fd::open(&l.files[i].path)?); // (opened outside the lock)
        let mut g = open.lock();
        let (list, tick) = &mut *g;
        *tick += 1;
        let entry = OpenFile { file: i, fd: fd.clone(), used: *tick };
        if list.len() < OPEN_FILES {
            list.push(entry);
        } else if let Some(k) = (0..list.len()).min_by_key(|&k| list[k].used) {
            list[k] = entry;
        }
        Some(fd)
    }

    /// dst.len() bytes at off (past the end: zeros). Err(path) when a file couldn't be read.
    pub fn pread(&self, dst: &mut [u8], off: u64) -> Result<(), String> {
        match &self.src {
            Source::Bin(f) => {
                dst.fill(0);
                let mut done = 0usize;
                while done < dst.len() {
                    match f.read_at(&mut dst[done..], off + done as u64) {
                        Some(0) => break,
                        Some(n) => done += n,
                        None => return Err("romfs.bin".into()),
                    }
                }
                Ok(())
            }
            Source::Folder { layout: l, open } => {
                let n = dst.len() as u64;
                let end = off + n;
                dst.fill(0);
                if off < DATA_START {
                    let b = end.min(DATA_START);
                    dst[..(b - off) as usize].copy_from_slice(&l.header[off as usize..b as usize]);
                }
                let (ta, tb) = (l.tables_off, l.tables_off + l.tables.len() as u64);
                if off < tb && end > ta {
                    let (a, b) = (off.max(ta), end.min(tb));
                    dst[(a - off) as usize..(b - off) as usize].copy_from_slice(&l.tables[(a - ta) as usize..(b - ta) as usize]);
                }
                // the files overlapping [off, end): the first by binary search, then in order
                let first = l.files.partition_point(|f| f.start + f.size <= off);
                for i in first..l.files.len() {
                    let f = &l.files[i];
                    if f.start >= end {
                        break;
                    }
                    let (a, b) = (off.max(f.start), end.min(f.start + f.size));
                    if a >= b {
                        continue;
                    }
                    let fd = self.fd(open, l, i).ok_or_else(|| f.path.clone())?;
                    let out = &mut dst[(a - off) as usize..(b - off) as usize];
                    if fd.read_at(out, a - f.start) != Some(out.len()) {
                        return Err(f.path.clone());
                    }
                }
                Ok(())
            }
        }
    }
}
