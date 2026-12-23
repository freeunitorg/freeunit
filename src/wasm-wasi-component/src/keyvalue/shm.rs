//! "keyvalue": {"scope": "host"}: one store in shared memory for all worker
//! processes of an application.
//!
//! The prototype creates the mapping in the module's `setup()`, before it
//! forks any worker, and every worker inherits it at the same address.
//! Nothing here runs a thread or opens a file: the mapping is anonymous,
//! so only the children of that prototype can see it.
//!
//! Layout of the mapping (every offset is from its start):
//!
//! ```text
//! Header | buckets: [u64; nbuckets] | order map: [u8; arena / UNIT] | arena
//! ```
//!
//! * The header holds a process-shared, robust `pthread_mutex_t`.  One lock
//!   covers the whole store.
//! * `buckets` is a chained hash table.  A bucket holds the arena offset of
//!   its first entry plus 1 (0 for an empty bucket).
//! * The arena is managed by a buddy allocator.  The smallest block is
//!   `UNIT` bytes; a block of order `k` is `UNIT << k` bytes.  The order map
//!   has one byte per unit: `k + 1` where a free block of order `k` starts,
//!   0 everywhere else.
//! * An entry is one block: `EntryHead`, then the key, then the value.
//!
//! `max_size` bounds the whole blocks in use (head, key, value, rounded up
//! to a power of two), so it bounds the memory the store can touch.  This
//! is stricter than "scope": "process", where only key + value count.
//!
//! A worker can die in the middle of a write (`SIGKILL`, a crash).  A write
//! sets `dirty` before it changes anything and clears it after.  The next
//! process to take the lock gets `EOWNERDEAD`; if `dirty` is set, it empties
//! the store before it marks the lock consistent.  This is a cache: losing
//! the data is allowed, a corrupt table is not.

use super::{full, incremented, KvBackend, KvError, LIST_KEYS_PAGE};
use anyhow::{bail, Result};

/// The smallest block, and the alignment of every block.
const UNIT: usize = 32;
const UNIT_SHIFT: u32 = UNIT.trailing_zeros();
/// Enough orders for any arena this module will map.
const ORDERS: usize = 48;
/// The smallest arena, so a tiny `max_size` still holds a few entries.
const MIN_ARENA: usize = 64 * 1024;
const MAGIC: u64 = 0x4655_4b56_5348_4d31; // "FUKVSHM1"

#[repr(C)]
struct Header {
    magic: u64,
    mutex: libc::pthread_mutex_t,
    /// Set while a write is in progress; see the module comment.
    dirty: std::sync::atomic::AtomicU32,
    /// Bytes of the blocks that hold entries.
    used: u64,
    max_size: u64,
    nbuckets: u64,
    arena_len: u64,
    max_order: u64,
    seed: u64,
    /// Bumped each time the store is emptied after a crash.
    generation: u64,
    /// Per order: arena offset of the first free block plus 1, or 0.
    free: [u64; ORDERS],
}

/// The start of every entry block.
#[repr(C)]
struct EntryHead {
    /// Arena offset of the next entry in the bucket plus 1, or 0.
    next: u64,
    hash: u64,
    klen: u32,
    vlen: u32,
    order: u64,
    /// The time of `now_ms()` at which the entry is gone, or 0 for never.
    expires: u64,
}

/// The start of every free block.
#[repr(C)]
struct FreeHead {
    next: u64,
    prev: u64,
}

const HEAD: usize = std::mem::size_of::<EntryHead>();

/// Milliseconds of a clock that every process of the host reads alike.
fn now_ms() -> u64 {
    let mut t = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: `t` is a valid timespec.
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut t) };
    t.tv_sec as u64 * 1000 + t.tv_nsec as u64 / 1_000_000
}

fn expired(expires: u64) -> bool {
    expires != 0 && now_ms() >= expires
}

pub struct HostStore {
    base: *mut u8,
    map_len: usize,
    buckets_off: usize,
    omap_off: usize,
    arena_off: usize,
    nbuckets: usize,
    arena_len: usize,
    max_order: u32,
    max_size: usize,
    /// Bytes of `max_size` that only counters and locks may use.
    reserve: usize,
}

// The mapping lives as long as the process, and every access to what is
// in it goes through the process-shared mutex in its header.
unsafe impl Send for HostStore {}
unsafe impl Sync for HostStore {}

fn align_up(n: usize, a: usize) -> usize {
    (n + a - 1) & !(a - 1)
}

impl HostStore {
    /// Map and initialise the store.  Call this in the prototype, before
    /// any worker is forked.
    pub fn create(max_size: usize) -> Result<HostStore> {
        if !cfg!(target_os = "linux") {
            bail!(
                "\"keyvalue\": {{\"scope\": \"host\"}} needs robust \
                 process-shared mutexes, which only the Linux build uses"
            );
        }

        let arena_len = max_size
            .max(MIN_ARENA)
            .checked_next_power_of_two()
            .filter(|n| n.trailing_zeros() - UNIT_SHIFT < ORDERS as u32)
            .ok_or_else(|| anyhow::anyhow!("\"max_size\" is too large"))?;
        let max_order = arena_len.trailing_zeros() - UNIT_SHIFT;
        let nbuckets = (max_size / 256).clamp(64, 1 << 22).next_power_of_two();

        let page = 4096;
        let buckets_off = align_up(std::mem::size_of::<Header>(), 64);
        let omap_off = buckets_off + nbuckets * 8;
        let arena_off = align_up(omap_off + arena_len / UNIT, page);
        let map_len = arena_off + arena_len;

        let base = map_shared(map_len)?;

        let store = HostStore {
            base,
            map_len,
            buckets_off,
            omap_off,
            arena_off,
            nbuckets,
            arena_len,
            max_order,
            max_size,
            reserve: 0,
        };

        // SAFETY: the mapping is new, zeroed and seen by this process only.
        unsafe {
            let h = store.header();
            (*h).magic = MAGIC;
            (*h).max_size = max_size as u64;
            (*h).nbuckets = nbuckets as u64;
            (*h).arena_len = arena_len as u64;
            (*h).max_order = u64::from(max_order);
            (*h).seed = random_seed();
            init_mutex(std::ptr::addr_of_mut!((*h).mutex))?;
            store.reset();
        }

        Ok(store)
    }

    /// Keep `bytes` for increment() and set_if(): a store that the cache
    /// has filled must still count tags and take locks.
    pub fn with_reserve(mut self, bytes: usize) -> HostStore {
        self.reserve = bytes.min(self.max_size);
        self
    }

    fn header(&self) -> *mut Header {
        self.base.cast()
    }

    fn lock(&self) -> Result<Guard<'_>, KvError> {
        // SAFETY: the header and its mutex were set up in create().
        unsafe {
            let h = self.header();
            let m = std::ptr::addr_of_mut!((*h).mutex);
            match libc::pthread_mutex_lock(m) {
                0 => {}
                libc::EOWNERDEAD => {
                    if (*h).dirty.load(std::sync::atomic::Ordering::SeqCst) != 0
                    {
                        self.reset();
                    }
                    libc::pthread_mutex_consistent(m);
                }
                e => {
                    return Err(KvError::Other(format!(
                        "the keyvalue store lock failed: {}",
                        std::io::Error::from_raw_os_error(e)
                    )))
                }
            }
        }
        Ok(Guard {
            store: self,
            writing: false,
        })
    }

    /// Empty the store.  Under the lock, or before anyone else can see it.
    unsafe fn reset(&self) {
        let h = self.header();
        std::ptr::write_bytes(
            self.base.add(self.buckets_off),
            0,
            self.nbuckets * 8,
        );
        std::ptr::write_bytes(
            self.base.add(self.omap_off),
            0,
            self.arena_len / UNIT,
        );
        (*h).free = [0; ORDERS];
        (*h).used = 0;
        (*h).generation = (*h).generation.wrapping_add(1);
        self.push_free(0, self.max_order);
        (*h).dirty.store(0, std::sync::atomic::Ordering::SeqCst);
    }

    fn hash(&self, key: &str) -> u64 {
        use std::hash::{Hash, Hasher};
        // SAFETY: seed is written once in create(), before any fork.
        let seed = unsafe { (*self.header()).seed };
        #[allow(deprecated)]
        let mut h = std::hash::SipHasher::new_with_keys(seed, !seed);
        key.hash(&mut h);
        h.finish()
    }

    unsafe fn bucket(&self, hash: u64) -> *mut u64 {
        let i = (hash as usize) & (self.nbuckets - 1);
        self.base.add(self.buckets_off).cast::<u64>().add(i)
    }

    unsafe fn omap(&self, off: usize) -> *mut u8 {
        self.base.add(self.omap_off + (off >> UNIT_SHIFT))
    }

    unsafe fn at<T>(&self, off: usize) -> *mut T {
        self.base.add(self.arena_off + off).cast()
    }

    unsafe fn push_free(&self, off: usize, order: u32) {
        let h = self.header();
        let f = self.at::<FreeHead>(off);
        let head = (*h).free[order as usize];
        (*f).next = head;
        (*f).prev = 0;
        if head != 0 {
            (*self.at::<FreeHead>(head as usize - 1)).prev = off as u64 + 1;
        }
        (*h).free[order as usize] = off as u64 + 1;
        *self.omap(off) = order as u8 + 1;
    }

    unsafe fn unlink_free(&self, off: usize, order: u32) {
        let h = self.header();
        let f = self.at::<FreeHead>(off);
        let (next, prev) = ((*f).next, (*f).prev);
        if prev == 0 {
            (*h).free[order as usize] = next;
        } else {
            (*self.at::<FreeHead>(prev as usize - 1)).next = next;
        }
        if next != 0 {
            (*self.at::<FreeHead>(next as usize - 1)).prev = prev;
        }
        *self.omap(off) = 0;
    }

    unsafe fn alloc(&self, order: u32) -> Option<usize> {
        let h = self.header();
        let mut k = order;
        while k <= self.max_order && (*h).free[k as usize] == 0 {
            k += 1;
        }
        if k > self.max_order {
            return None;
        }
        let off = (*h).free[k as usize] as usize - 1;
        self.unlink_free(off, k);
        while k > order {
            k -= 1;
            self.push_free(off + (UNIT << k), k);
        }
        Some(off)
    }

    unsafe fn free(&self, mut off: usize, mut order: u32) {
        while order < self.max_order {
            let buddy = off ^ (UNIT << order);
            if *self.omap(buddy) != order as u8 + 1 {
                break;
            }
            self.unlink_free(buddy, order);
            off = off.min(buddy);
            order += 1;
        }
        self.push_free(off, order);
    }

    fn order_for(&self, klen: usize, vlen: usize) -> Option<u32> {
        let need =
            (HEAD + klen + vlen).max(UNIT).checked_next_power_of_two()?;
        let order = need.trailing_zeros() - UNIT_SHIFT;
        (order <= self.max_order).then_some(order)
    }

    /// The entry for `key`: its offset and the link that points to it.
    unsafe fn find(&self, key: &str, hash: u64) -> Option<(usize, *mut u64)> {
        let mut link = self.bucket(hash);
        while *link != 0 {
            let off = *link as usize - 1;
            let e = self.at::<EntryHead>(off);
            if (*e).hash == hash
                && (*e).klen as usize == key.len()
                && self.key_of(off) == key.as_bytes()
            {
                return Some((off, link));
            }
            link = std::ptr::addr_of_mut!((*e).next);
        }
        None
    }

    unsafe fn key_of(&self, off: usize) -> &[u8] {
        let e = self.at::<EntryHead>(off);
        std::slice::from_raw_parts(
            self.at::<u8>(off + HEAD),
            (*e).klen as usize,
        )
    }

    unsafe fn value_of(&self, off: usize) -> &[u8] {
        let e = self.at::<EntryHead>(off);
        std::slice::from_raw_parts(
            self.at::<u8>(off + HEAD + (*e).klen as usize),
            (*e).vlen as usize,
        )
    }

    /// Remove the entry at `off`, which `link` points to.
    unsafe fn remove(&self, off: usize, link: *mut u64) {
        let h = self.header();
        let e = self.at::<EntryHead>(off);
        let order = (*e).order as u32;
        *link = (*e).next;
        (*h).used -= (UNIT << order) as u64;
        self.free(off, order);
    }
}

/// The lock on the store.  A write calls `writing()` first; dropping the
/// guard clears `dirty` again and unlocks.
struct Guard<'a> {
    store: &'a HostStore,
    writing: bool,
}

impl Guard<'_> {
    fn writing(&mut self) {
        self.writing = true;
        // SAFETY: under the lock.
        unsafe {
            (*self.store.header())
                .dirty
                .store(1, std::sync::atomic::Ordering::SeqCst);
        }
    }

    /// The value and the expiry of `key`.  An expired entry is removed.
    fn get(&mut self, key: &str) -> Option<(Vec<u8>, u64)> {
        let s = self.store;
        // SAFETY: under the lock.
        unsafe {
            let (off, link) = s.find(key, s.hash(key))?;
            let expires = (*s.at::<EntryHead>(off)).expires;
            if expired(expires) {
                self.writing();
                s.remove(off, link);
                return None;
            }
            Some((s.value_of(off).to_vec(), expires))
        }
    }

    /// Remove every expired entry.  `true` if there was one.
    fn sweep(&mut self) -> bool {
        let s = self.store;
        let mut found = false;
        // SAFETY: under the lock.
        unsafe {
            for i in 0..s.nbuckets {
                let mut link = s.base.add(s.buckets_off).cast::<u64>().add(i);
                while *link != 0 {
                    let off = *link as usize - 1;
                    let e = s.at::<EntryHead>(off);
                    if expired((*e).expires) {
                        self.writing();
                        s.remove(off, link);
                        found = true;
                    } else {
                        link = std::ptr::addr_of_mut!((*e).next);
                    }
                }
            }
        }
        found
    }

    /// Store the value.  A store that is full drops its expired entries,
    /// which nothing else does for a key that is not read again.
    fn set(
        &mut self,
        key: &str,
        value: &[u8],
        expires: u64,
        limit: usize,
    ) -> Result<(), KvError> {
        match self.put(key, value, expires, limit) {
            Err(_) if self.sweep() => self.put(key, value, expires, limit),
            r => r,
        }
    }

    fn put(
        &mut self,
        key: &str,
        value: &[u8],
        expires: u64,
        limit: usize,
    ) -> Result<(), KvError> {
        let s = self.store;
        let too_long = || KvError::Other("the key or value is too long".into());
        let klen = u32::try_from(key.len()).map_err(|_| too_long())?;
        let vlen = u32::try_from(value.len()).map_err(|_| too_long())?;
        let order = s.order_for(key.len(), value.len()).ok_or_else(|| {
            KvError::Other("the entry is larger than the store".into())
        })?;
        let hash = s.hash(key);

        // SAFETY: under the lock; every offset comes from the allocator or
        // from a link the allocator's blocks hold.
        unsafe {
            let h = s.header();
            let old = s.find(key, hash);

            // Same block size: write the value in place.
            if let Some((off, _)) = old {
                let e = s.at::<EntryHead>(off);
                if (*e).order as u32 == order {
                    self.writing();
                    std::ptr::copy_nonoverlapping(
                        value.as_ptr(),
                        s.at::<u8>(off + HEAD + key.len()),
                        value.len(),
                    );
                    (*e).vlen = vlen;
                    (*e).expires = expires;
                    return Ok(());
                }
            }

            let freed = old.map_or(0, |(off, _)| {
                (UNIT << (*s.at::<EntryHead>(off)).order) as u64
            });
            let want = (UNIT << order) as u64;
            let used = (*h).used;
            if used - freed + want > limit as u64 {
                return Err(full(used as usize, s.max_size));
            }

            self.writing();
            if let Some((off, link)) = old {
                s.remove(off, link);
            }
            let Some(off) = s.alloc(order) else {
                // Fragmented: the old value is already gone, which a cache
                // may do; report the write as failed.
                return Err(full((*h).used as usize, s.max_size));
            };

            let e = s.at::<EntryHead>(off);
            let bucket = s.bucket(hash);
            *e = EntryHead {
                next: *bucket,
                hash,
                klen,
                vlen,
                order: u64::from(order),
                expires,
            };
            std::ptr::copy_nonoverlapping(
                key.as_ptr(),
                s.at::<u8>(off + HEAD),
                key.len(),
            );
            std::ptr::copy_nonoverlapping(
                value.as_ptr(),
                s.at::<u8>(off + HEAD + key.len()),
                value.len(),
            );
            *bucket = off as u64 + 1;
            (*h).used += want;
        }
        Ok(())
    }

    fn delete(&mut self, key: &str) {
        let s = self.store;
        // SAFETY: under the lock.
        unsafe {
            if let Some((off, link)) = s.find(key, s.hash(key)) {
                self.writing();
                s.remove(off, link);
            }
        }
    }
}

impl Drop for Guard<'_> {
    fn drop(&mut self) {
        // SAFETY: this guard holds the lock.
        unsafe {
            let h = self.store.header();
            if self.writing {
                (*h).dirty.store(0, std::sync::atomic::Ordering::SeqCst);
            }
            libc::pthread_mutex_unlock(std::ptr::addr_of_mut!((*h).mutex));
        }
    }
}

impl KvBackend for HostStore {
    fn get(&self, key: &str) -> Result<Option<Vec<u8>>, KvError> {
        Ok(self.lock()?.get(key).map(|(v, _)| v))
    }

    fn set(&self, key: &str, value: &[u8]) -> Result<(), KvError> {
        let limit = self.max_size - self.reserve;
        self.lock()?.set(key, value, 0, limit)
    }

    fn set_with_ttl(
        &self,
        key: &str,
        value: &[u8],
        ttl_ms: u64,
    ) -> Result<(), KvError> {
        let limit = self.max_size - self.reserve;
        let expires = now_ms().saturating_add(ttl_ms);
        self.lock()?.set(key, value, expires, limit)
    }

    fn delete(&self, key: &str) -> Result<(), KvError> {
        self.lock()?.delete(key);
        Ok(())
    }

    /// The cursor is a bucket number.  A page ends at a bucket boundary,
    /// so it can hold a few more than `LIST_KEYS_PAGE` keys.  A write
    /// between two calls can move a key between pages.
    fn list_keys(
        &self,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        let _g = self.lock()?;
        let mut keys = Vec::new();
        let mut i = usize::try_from(cursor).unwrap_or(usize::MAX);
        // SAFETY: under the lock.
        unsafe {
            while i < self.nbuckets && keys.len() < LIST_KEYS_PAGE {
                let mut next =
                    *self.base.add(self.buckets_off).cast::<u64>().add(i);
                while next != 0 {
                    let off = next as usize - 1;
                    if !expired((*self.at::<EntryHead>(off)).expires) {
                        keys.push(
                            String::from_utf8_lossy(self.key_of(off))
                                .into_owned(),
                        );
                    }
                    next = (*self.at::<EntryHead>(off)).next;
                }
                i += 1;
            }
        }
        let next = (i < self.nbuckets).then_some(i as u64);
        Ok((keys, next))
    }

    fn set_if(
        &self,
        key: &str,
        expected: Option<&[u8]>,
        value: &[u8],
        ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        let mut g = self.lock()?;
        if g.get(key).as_ref().map(|(v, _)| v.as_slice()) != expected {
            return Ok(false);
        }
        let expires = ttl_ms.map_or(0, |t| now_ms().saturating_add(t));
        g.set(key, value, expires, self.max_size)?;
        Ok(true)
    }

    fn delete_if(&self, key: &str, expected: &[u8]) -> Result<bool, KvError> {
        let mut g = self.lock()?;
        if g.get(key).as_ref().map(|(v, _)| v.as_slice()) != Some(expected) {
            return Ok(false);
        }
        g.delete(key);
        Ok(true)
    }

    fn increment(&self, key: &str, delta: u64) -> Result<u64, KvError> {
        let mut g = self.lock()?;
        // A counter with an expiry keeps it: that is a rate limit.
        let old = g.get(key);
        let (n, bytes) =
            incremented(old.as_ref().map(|(v, _)| v.as_slice()), delta)?;
        let expires = old.map_or(0, |(_, expires)| expires);
        g.set(key, &bytes, expires, self.max_size)?;
        Ok(n)
    }
}

fn map_shared(len: usize) -> Result<*mut u8> {
    #[cfg(target_os = "linux")]
    let flags = libc::MAP_SHARED | libc::MAP_ANONYMOUS | libc::MAP_NORESERVE;
    #[cfg(not(target_os = "linux"))]
    let flags = libc::MAP_SHARED | libc::MAP_ANON;

    // SAFETY: a new anonymous mapping; nothing else refers to it.
    let p = unsafe {
        libc::mmap(
            std::ptr::null_mut(),
            len,
            libc::PROT_READ | libc::PROT_WRITE,
            flags,
            -1,
            0,
        )
    };
    if p == libc::MAP_FAILED {
        bail!(
            "mmap({len}) for the keyvalue store failed: {}",
            std::io::Error::last_os_error()
        );
    }
    Ok(p.cast())
}

#[cfg(target_os = "linux")]
unsafe fn init_mutex(m: *mut libc::pthread_mutex_t) -> Result<()> {
    let mut attr: libc::pthread_mutexattr_t = std::mem::zeroed();
    let mut rc = libc::pthread_mutexattr_init(&mut attr);
    if rc == 0 {
        rc = libc::pthread_mutexattr_setpshared(
            &mut attr,
            libc::PTHREAD_PROCESS_SHARED,
        );
    }
    if rc == 0 {
        rc = libc::pthread_mutexattr_setrobust(
            &mut attr,
            libc::PTHREAD_MUTEX_ROBUST,
        );
    }
    if rc == 0 {
        rc = libc::pthread_mutex_init(m, &attr);
    }
    libc::pthread_mutexattr_destroy(&mut attr);
    if rc != 0 {
        bail!(
            "the keyvalue store lock: {}",
            std::io::Error::from_raw_os_error(rc)
        );
    }
    Ok(())
}

#[cfg(not(target_os = "linux"))]
unsafe fn init_mutex(_m: *mut libc::pthread_mutex_t) -> Result<()> {
    bail!("robust process-shared mutexes are not supported here")
}

/// A per-application hash seed, so a guest cannot pick keys that all land
/// in one bucket.
fn random_seed() -> u64 {
    use std::hash::{BuildHasher, Hasher};
    let mut h = std::collections::hash_map::RandomState::new().build_hasher();
    h.write_u64(std::process::id().into());
    h.finish()
}

impl Drop for HostStore {
    fn drop(&mut self) {
        // SAFETY: only reached in tests; a worker keeps its store for life.
        unsafe {
            libc::munmap(self.base.cast(), self.map_len);
        }
    }
}

#[cfg(all(test, target_os = "linux"))]
mod tests {
    use super::*;

    #[test]
    fn set_get_delete_and_space_is_freed() {
        let s = HostStore::create(64 * 1024).unwrap();
        assert!(s.set("k", b"v").is_ok());
        assert_eq!(s.get("k").ok().flatten().as_deref(), Some(&b"v"[..]));
        assert!(matches!(s.exists("k"), Ok(true)));

        // Same block size: in place.  Larger: moved.
        assert!(s.set("k", b"w").is_ok());
        assert!(s.set("k", &[7u8; 1000]).is_ok());
        assert_eq!(s.get("k").ok().flatten().map(|v| v.len()), Some(1000));

        assert!(s.delete("k").is_ok());
        assert!(matches!(s.get("k"), Ok(None)));
        // Everything merged back into one free block.
        unsafe {
            assert_eq!((*s.header()).used, 0);
            assert_ne!((*s.header()).free[s.max_order as usize], 0);
        }
    }

    #[test]
    fn full_store_refuses_and_recovers() {
        let s = HostStore::create(64 * 1024).unwrap();
        // Head + key + value fits a 1 KiB block.
        let v = vec![0u8; 900];
        let mut n = 0;
        while s.set(&format!("k{n}"), &v).is_ok() {
            n += 1;
        }
        assert_eq!(n, 64);
        assert!(s.delete("k0").is_ok());
        assert!(s.set("again", &v).is_ok());
        // Larger than the whole store.
        assert!(s.set("big", &vec![0u8; 128 * 1024]).is_err());
    }

    #[test]
    fn list_keys_sees_every_key_once() {
        let s = HostStore::create(16 * 1024 * 1024).unwrap();
        for i in 0..2500 {
            assert!(s.set(&format!("{i:05}"), b"").is_ok());
        }
        let mut seen = Vec::new();
        let mut cursor = Some(0);
        while let Some(c) = cursor {
            let Ok((keys, next)) = s.list_keys(c) else {
                panic!("list")
            };
            seen.extend(keys);
            cursor = next;
        }
        seen.sort();
        seen.dedup();
        assert_eq!(seen.len(), 2500);
        let Ok((past, None)) = s.list_keys(u64::MAX) else {
            panic!("list")
        };
        assert!(past.is_empty());
    }

    #[test]
    fn expired_entries_are_gone_and_make_room() {
        let s = HostStore::create(64 * 1024).unwrap();
        let v = vec![0u8; 900];
        let mut n = 0;
        while s.set_with_ttl(&format!("k{n}"), &v, 200).is_ok() {
            n += 1;
        }
        assert_eq!(n, 64);
        assert!(matches!(s.exists("k0"), Ok(true)));
        assert!(s.set("new", &v).is_err());
        std::thread::sleep(std::time::Duration::from_millis(250));
        // Nobody reads k1..k63 again: the write that finds no room drops them.
        assert!(s.set("new", &v).is_ok());
        assert!(matches!(s.get("k0"), Ok(None)));
        let Ok((keys, None)) = s.list_keys(0) else {
            panic!("list")
        };
        assert_eq!(keys, ["new"]);
        assert!(s.set_with_ttl("c", b"1", 60_000).is_ok());
        assert!(matches!(s.increment("c", 1), Ok(2)));
        assert!(s.lock().ok().unwrap().get("c").unwrap().1 != 0);
    }

    #[test]
    fn set_if_and_delete_if_are_a_lock() {
        let s = HostStore::create(64 * 1024).unwrap();
        assert!(matches!(s.set_if("l", None, b"me", Some(200)), Ok(true)));
        assert!(matches!(s.set_if("l", None, b"you", None), Ok(false)));
        assert!(matches!(s.delete_if("l", b"you"), Ok(false)));
        assert!(matches!(
            s.set_if("l", Some(b"me"), b"me", Some(200)),
            Ok(true)
        ));
        std::thread::sleep(std::time::Duration::from_millis(250));
        // An expired lock is free, and its old owner does not hold it.
        assert!(matches!(s.delete_if("l", b"me"), Ok(false)));
        assert!(matches!(s.set_if("l", None, b"you", None), Ok(true)));
        assert!(matches!(s.delete_if("l", b"you"), Ok(true)));
        assert!(matches!(s.get("l"), Ok(None)));
    }

    #[test]
    fn a_full_cache_leaves_room_for_counters_and_locks() {
        let s = HostStore::create(64 * 1024).unwrap().with_reserve(4096);
        let v = vec![0u8; 900];
        let mut n = 0;
        while s.set(&format!("k{n}"), &v).is_ok() {
            n += 1;
        }
        assert_eq!(n, 60);
        assert!(matches!(s.increment("tag", 1), Ok(1)));
        assert!(matches!(s.set_if("lock", None, b"me", None), Ok(true)));
        assert!(s.set("more", &v).is_err());
    }

    #[test]
    fn increment_is_decimal_and_checked() {
        let s = HostStore::create(64 * 1024).unwrap();
        assert!(matches!(s.increment("c", 2), Ok(2)));
        assert!(matches!(s.increment("c", 3), Ok(5)));
        assert_eq!(s.get("c").ok().flatten().as_deref(), Some(&b"5"[..]));
        assert!(s.set("c", b"18446744073709551615").is_ok());
        assert!(s.increment("c", 1).is_err());
        assert!(s.set("x", b"nope").is_ok());
        assert!(s.increment("x", 1).is_err());
    }

    /// The point of "host": a child process writes, the parent reads; a
    /// child killed while it holds the lock mid-write empties the store
    /// instead of leaving it locked or corrupt.
    #[test]
    fn shared_across_fork_and_survives_a_dead_writer() {
        let s = HostStore::create(64 * 1024).unwrap();
        assert!(s.set("before", b"1").is_ok());

        unsafe {
            let pid = libc::fork();
            if pid == 0 {
                let ok = s.increment("count", 41).is_ok();
                libc::_exit(if ok { 0 } else { 1 });
            }
            let mut status = 0;
            libc::waitpid(pid, &mut status, 0);
            assert_eq!(libc::WEXITSTATUS(status), 0);
        }
        assert_eq!(s.get("count").ok().flatten().as_deref(), Some(&b"41"[..]));

        unsafe {
            let pid = libc::fork();
            if pid == 0 {
                // Take the lock, start a write, and die holding it.
                let mut g = s.lock().ok().unwrap();
                g.writing();
                std::mem::forget(g);
                libc::_exit(0);
            }
            let mut status = 0;
            libc::waitpid(pid, &mut status, 0);
        }

        // The lock is not stuck, and the half-done write emptied the store.
        assert!(matches!(s.get("before"), Ok(None)));
        assert!(s.set("after", b"2").is_ok());
        assert_eq!(s.get("after").ok().flatten().as_deref(), Some(&b"2"[..]));
        unsafe {
            assert!((*s.header()).generation >= 2);
        }
    }
}
