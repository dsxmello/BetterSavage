//! What the core needs from the OS: runtime/swcore_sys.c's calls, the C heap as the allocator, a spin lock, and the
//! panic handler (abort). no_std, so one static library serves the PC and the PS4.

use alloc::string::String;
use alloc::vec::Vec;
use core::alloc::{GlobalAlloc, Layout};
use core::cell::UnsafeCell;
use core::ffi::{c_char, c_int, c_void};
use core::ops::{Deref, DerefMut};
use core::sync::atomic::{AtomicBool, Ordering};

extern "C" {
    fn malloc(n: usize) -> *mut c_void;
    fn realloc(p: *mut c_void, n: usize) -> *mut c_void;
    fn free(p: *mut c_void);
    fn abort() -> !;
    fn swsys_dir_open(path: *const c_char) -> *mut c_void;
    fn swsys_dir_close(d: *mut c_void);
    fn swsys_dir_next(d: *mut c_void, dir: *const c_char, name: *mut c_char, cap: usize, kind: *mut c_int, size: *mut u64) -> c_int;
    fn swsys_is_dir(path: *const c_char) -> c_int;
    fn swsys_open(path: *const c_char) -> c_int;
    fn swsys_close(fd: c_int);
    fn swsys_fd_size(fd: c_int) -> i64;
    fn swsys_pread(fd: c_int, dst: *mut c_void, n: u64, off: u64) -> i64;
    fn swsys_log(msg: *const c_char);
}

// malloc's alignment (16 on x86-64) covers every type here; a larger one fails the allocation.
struct CHeap;
unsafe impl GlobalAlloc for CHeap {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        if l.align() > 16 { core::ptr::null_mut() } else { malloc(l.size().max(1)) as *mut u8 }
    }
    unsafe fn dealloc(&self, p: *mut u8, _: Layout) {
        free(p as *mut c_void)
    }
    unsafe fn realloc(&self, p: *mut u8, l: Layout, n: usize) -> *mut u8 {
        if l.align() > 16 { core::ptr::null_mut() } else { realloc(p as *mut c_void, n.max(1)) as *mut u8 }
    }
}
#[global_allocator]
static HEAP: CHeap = CHeap;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    unsafe { abort() }
}

/// s with a NUL, for C.
pub fn cstr(s: &str) -> Vec<u8> {
    let mut v = Vec::with_capacity(s.len() + 1);
    v.extend_from_slice(s.as_bytes());
    v.push(0);
    v
}

pub fn log(msg: &str) {
    unsafe { swsys_log(cstr(msg).as_ptr() as *const c_char) }
}

pub fn is_dir(path: &str) -> bool {
    unsafe { swsys_is_dir(cstr(path).as_ptr() as *const c_char) != 0 }
}

pub enum Kind {
    Dir,
    File(u64),
    Other,
}

/// The entries of dir (names starting with '.' skipped), links followed; None = can't be read.
pub fn read_dir(dir: &str) -> Option<Vec<(Vec<u8>, Kind)>> {
    let c = cstr(dir);
    let d = unsafe { swsys_dir_open(c.as_ptr() as *const c_char) };
    if d.is_null() {
        return None;
    }
    let mut out = Vec::new();
    let mut name = [0u8; 1024];
    let (mut kind, mut size) = (0 as c_int, 0u64);
    while unsafe { swsys_dir_next(d, c.as_ptr() as *const c_char, name.as_mut_ptr() as *mut c_char, name.len(), &mut kind, &mut size) } != 0 {
        let n = name.iter().position(|&b| b == 0).unwrap_or(name.len());
        out.push((name[..n].to_vec(), match kind { 1 => Kind::Dir, 2 => Kind::File(size), _ => Kind::Other }));
    }
    unsafe { swsys_dir_close(d) };
    Some(out)
}

/// A read-only file descriptor, closed when dropped.
pub struct Fd(c_int);
impl Fd {
    pub fn open(path: &str) -> Option<Fd> {
        let fd = unsafe { swsys_open(cstr(path).as_ptr() as *const c_char) };
        (fd >= 0).then_some(Fd(fd))
    }
    pub fn size(&self) -> Option<u64> {
        let n = unsafe { swsys_fd_size(self.0) };
        (n >= 0).then_some(n as u64)
    }
    /// Bytes at off into dst until it is full or the file ends: how many. None = a read error.
    pub fn read_at(&self, dst: &mut [u8], off: u64) -> Option<usize> {
        let mut done = 0usize;
        while done < dst.len() {
            let r = unsafe { swsys_pread(self.0, dst[done..].as_mut_ptr() as *mut c_void, (dst.len() - done) as u64, off + done as u64) };
            if r < 0 {
                return None;
            }
            if r == 0 {
                break;
            }
            done += r as usize;
        }
        Some(done)
    }
}
impl Drop for Fd {
    fn drop(&mut self) {
        unsafe { swsys_close(self.0) }
    }
}

/// A spin lock: held only to look a descriptor up (the reads and the opens run outside it).
pub struct Lock<T> {
    busy: AtomicBool,
    v: UnsafeCell<T>,
}
unsafe impl<T: Send> Sync for Lock<T> {}
unsafe impl<T: Send> Send for Lock<T> {}
pub struct Guard<'a, T>(&'a Lock<T>);
impl<T> Lock<T> {
    pub const fn new(v: T) -> Self {
        Lock { busy: AtomicBool::new(false), v: UnsafeCell::new(v) }
    }
    pub fn lock(&self) -> Guard<'_, T> {
        while self.busy.compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed).is_err() {
            core::hint::spin_loop();
        }
        Guard(self)
    }
}
impl<T> Deref for Guard<'_, T> {
    type Target = T;
    fn deref(&self) -> &T {
        unsafe { &*self.0.v.get() }
    }
}
impl<T> DerefMut for Guard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        unsafe { &mut *self.0.v.get() }
    }
}
impl<T> Drop for Guard<'_, T> {
    fn drop(&mut self) {
        self.0.busy.store(false, Ordering::Release)
    }
}

/// The lossy UTF-8 of b (paths are built as Rust strings).
pub fn lossy(b: &[u8]) -> String {
    String::from_utf8_lossy(b).into_owned()
}

// The prebuilt alloc refers to the unwinder's personality routine; with panic = "abort" nothing unwinds, so it is
// never called (std, absent here, would define it).
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}
