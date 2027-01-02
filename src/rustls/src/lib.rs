/*
 * Copyright (C) FreeUnit Community
 */

//! What src/nxt_rustls.c needs and the C API of rustls-ffi does not have:
//! the session cache with a timeout, session tickets with configured keys,
//! and SHA-256.

use std::collections::{HashMap, VecDeque};
use std::slice;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError, Weak};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use aws_lc_rs::aead::{Aad, LessSafeKey, Nonce, UnboundKey, AES_256_GCM};
use aws_lc_rs::{digest, hkdf, rand};
use rustls::server::{
    NoServerSessionStorage, ProducesTickets, StoresServerSessions,
};
use rustls::ServerConfig;
use rustls_ffi::server::rustls_server_config;

/// "session" of a listener.  C has the same structure in src/nxt_rustls.c.
#[repr(C)]
pub struct nxt_rustls_session_conf_t {
    cache_size: usize,
    /// In seconds, for the cache and for the tickets.
    timeout: u64,
    /// 0: no tickets.
    tickets: u8,
    /// The first key makes new tickets, all of them open old ones.  No keys
    /// with "tickets" set: one random key.
    keys: *const nxt_rustls_ticket_key_t,
    nkeys: usize,
    /// The digest of the certificates of the listener.
    context: [u8; CONTEXT],
    /// Key rotation: the seconds a key makes tickets for.  0: no rotation.
    ticket_lifetime: u64,
    /// The name of the listener that the rotated keys belong to.
    listener: *const u8,
    listener_length: usize,
    /// Logs that a generated key replaced a configured one that is too old.
    stale: extern "C" fn(listener: *const u8, length: usize),
}

/// A decoded key of "tickets": 48 or 80 bytes, the first 16 are its name.
#[repr(C)]
pub struct nxt_rustls_ticket_key_t {
    data: [u8; 80],
    size: usize,
}

/// Applies "session" to a config that no connection uses yet.  Returns 0, or
/// -1 if there is no random key.
///
/// # Safety
///
/// `config` comes from rustls_server_config_builder_build(), and `conf` and
/// its keys are valid for the call.
#[no_mangle]
pub unsafe extern "C" fn nxt_rustls_session_init(
    config: *mut *const rustls_server_config,
    conf: *const nxt_rustls_session_conf_t,
) -> i32 {
    let conf = &*conf;
    let timeout = Duration::from_secs(conf.timeout);

    let ticketer = if conf.tickets != 0 {
        let mut keys: Vec<_> = if conf.nkeys != 0 {
            slice::from_raw_parts(conf.keys, conf.nkeys)
                .iter()
                .map(|key| Arc::new(TicketKey::new(&key.data[..key.size])))
                .collect()
        } else {
            Vec::new()
        };

        let keys = if conf.ticket_lifetime != 0 {
            let listener =
                slice::from_raw_parts(conf.listener, conf.listener_length);

            TicketKeys::Ring(RingUser::new(
                listener,
                Duration::from_secs(conf.ticket_lifetime),
                keys,
                conf.stale,
            ))
        } else {
            if keys.is_empty() {
                let Some(key) = TicketKey::random() else {
                    return -1;
                };

                keys.push(Arc::new(key));
            }

            TicketKeys::Fixed(keys)
        };

        Some(Arc::new(Ticketer {
            keys,
            timeout,
            context: conf.context,
        }))
    } else {
        None
    };

    nxt_rustls_config_mut(config, |config| {
        config.session_storage = if conf.cache_size != 0 {
            Arc::new(SessionCache::new(conf.cache_size, timeout))
        } else {
            Arc::new(NoServerSessionStorage {})
        };

        if let Some(ticketer) = ticketer {
            config.ticketer = ticketer;
        } else if conf.cache_size == 0 {
            /* A session that cannot be resumed is not offered. */
            config.send_tls13_tickets = 0;
            config.max_tls13_tickets = 0;
        }
    });

    0
}

/// rustls-ffi gives a ServerConfig to C as the pointer of an Arc: see
/// "impl Castable for rustls_server_config" there.
unsafe fn nxt_rustls_config_mut(
    config: *mut *const rustls_server_config,
    change: impl FnOnce(&mut ServerConfig),
) {
    let mut arc = Arc::from_raw((*config).cast::<ServerConfig>());

    change(Arc::make_mut(&mut arc));

    *config = Arc::into_raw(arc).cast();
}

/// Writes the 32 bytes of SHA-256 of `data` to `out`.
///
/// # Safety
///
/// `data` has `size` bytes, and `out` has room for 32.
#[no_mangle]
pub unsafe extern "C" fn nxt_rustls_sha256(
    data: *const u8,
    size: usize,
    out: *mut u8,
) {
    let md = digest::digest(&digest::SHA256, slice::from_raw_parts(data, size));

    out.copy_from_nonoverlapping(md.as_ref().as_ptr(), 32);
}

/// "cache_size" sessions, the oldest is dropped first, each lives "timeout".
/// The router threads share it.
#[derive(Debug)]
struct SessionCache {
    size: usize,
    timeout: Duration,
    sessions: Mutex<Sessions>,
}

#[derive(Debug, Default)]
struct Sessions {
    map: HashMap<Vec<u8>, (Vec<u8>, Instant)>,
    /// The keys by age.  A key that was taken keeps its place here.
    order: VecDeque<Vec<u8>>,
}

impl SessionCache {
    fn new(size: usize, timeout: Duration) -> Self {
        Self {
            size,
            timeout,
            sessions: Mutex::default(),
        }
    }

    fn alive(&self, (value, created): (Vec<u8>, Instant)) -> Option<Vec<u8>> {
        (created.elapsed() < self.timeout).then_some(value)
    }
}

impl StoresServerSessions for SessionCache {
    fn put(&self, key: Vec<u8>, value: Vec<u8>) -> bool {
        let mut guard =
            self.sessions.lock().unwrap_or_else(PoisonError::into_inner);
        let sessions = &mut *guard;

        if sessions
            .map
            .insert(key.clone(), (value, Instant::now()))
            .is_some()
        {
            return true;
        }

        if sessions.order.len() >= self.size {
            if let Some(oldest) = sessions.order.pop_front() {
                sessions.map.remove(&oldest);
            }
        }

        sessions.order.push_back(key);

        true
    }

    fn get(&self, key: &[u8]) -> Option<Vec<u8>> {
        let sessions =
            self.sessions.lock().unwrap_or_else(PoisonError::into_inner);
        let session = sessions.map.get(key)?.clone();

        self.alive(session)
    }

    fn take(&self, key: &[u8]) -> Option<Vec<u8>> {
        let mut sessions =
            self.sessions.lock().unwrap_or_else(PoisonError::into_inner);
        let session = sessions.map.remove(key)?;

        self.alive(session)
    }

    fn can_cache(&self) -> bool {
        true
    }
}

const NAME: usize = 16;
const SALT: usize = 32;
const TIME: usize = 8;
const TAG: usize = 16;
const CONTEXT: usize = 32;

/// Session tickets:
///
///     key name (16) | salt (32) | AES-256-GCM (creation time (8) | session)
///
/// Every ticket has an AES key of its own, from HKDF-SHA-256 of the secret
/// and the random salt.  So a secret that many servers share for a long time
/// does not run into the limit of random GCM nonces.
///
/// A resumed handshake has no certificate exchange, so a ticket is only good
/// while the listener serves the certificates it was made with: their digest,
/// "context", is authenticated with the ticket.  The session cache needs no
/// such check, because every configuration of a listener has its own cache.
struct Ticketer {
    keys: TicketKeys,
    timeout: Duration,
    context: [u8; CONTEXT],
}

enum TicketKeys {
    /// The first key makes tickets.
    Fixed(Vec<Arc<TicketKey>>),
    Ring(RingUser),
}

/// The same key has the same secret too, not only the name: a new key can be
/// listed under the name of an old one.
#[derive(PartialEq)]
struct TicketKey {
    name: [u8; NAME],
    secret: Vec<u8>,
}

impl TicketKey {
    fn new(data: &[u8]) -> Self {
        let (name, secret) = data.split_at(NAME);

        Self {
            name: name.try_into().unwrap(),
            secret: secret.to_vec(),
        }
    }

    fn random() -> Option<Self> {
        let mut data = [0; 48];

        rand::fill(&mut data).ok()?;

        Some(Self::new(&data))
    }

    fn aead(&self, salt: &[u8]) -> Option<LessSafeKey> {
        let prk =
            hkdf::Salt::new(hkdf::HKDF_SHA256, salt).extract(&self.secret);
        let okm = prk.expand(&[b"FreeUnit ticket"], &AES_256_GCM).ok()?;

        Some(LessSafeKey::new(UnboundKey::from(okm)))
    }
}

impl Drop for TicketKey {
    fn drop(&mut self) {
        for byte in &mut self.secret {
            unsafe { std::ptr::write_volatile(byte, 0) };
        }
    }
}

impl std::fmt::Debug for Ticketer {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "Ticketer")
    }
}

impl Ticketer {
    fn aad(&self, key: &TicketKey) -> Aad<[u8; NAME + CONTEXT]> {
        let mut aad = [0; NAME + CONTEXT];

        aad[..NAME].copy_from_slice(&key.name);
        aad[NAME..].copy_from_slice(&self.context);

        Aad::from(aad)
    }

    fn now() -> u64 {
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map_or(0, |time| time.as_secs())
    }
}

impl ProducesTickets for Ticketer {
    fn enabled(&self) -> bool {
        true
    }

    fn lifetime(&self) -> u32 {
        u32::try_from(self.timeout.as_secs()).unwrap_or(u32::MAX)
    }

    fn encrypt(&self, plain: &[u8]) -> Option<Vec<u8>> {
        let key = match &self.keys {
            TicketKeys::Fixed(keys) => keys.first()?.clone(),
            TicketKeys::Ring(user) => user.issuer()?,
        };
        let mut salt = [0; SALT];

        rand::fill(&mut salt).ok()?;

        let mut ticket =
            Vec::with_capacity(NAME + SALT + TIME + plain.len() + TAG);

        ticket.extend_from_slice(&key.name);
        ticket.extend_from_slice(&salt);
        ticket.extend_from_slice(&Self::now().to_be_bytes());
        ticket.extend_from_slice(plain);

        let tag = key
            .aead(&salt)?
            .seal_in_place_separate_tag(
                Nonce::assume_unique_for_key([0; 12]),
                self.aad(&key),
                &mut ticket[NAME + SALT..],
            )
            .ok()?;

        ticket.extend_from_slice(tag.as_ref());

        Some(ticket)
    }

    fn decrypt(&self, ticket: &[u8]) -> Option<Vec<u8>> {
        if ticket.len() < NAME + SALT + TIME + TAG {
            return None;
        }

        let (name, rest) = ticket.split_at(NAME);
        let (salt, sealed) = rest.split_at(SALT);
        let key = match &self.keys {
            TicketKeys::Fixed(keys) => {
                keys.iter().find(|key| key.name == name)?.clone()
            }
            TicketKeys::Ring(user) => user.find(name)?,
        };

        let mut sealed = sealed.to_vec();
        let plain = key
            .aead(salt)?
            .open_in_place(
                Nonce::assume_unique_for_key([0; 12]),
                self.aad(&key),
                &mut sealed,
            )
            .ok()?;

        let (time, session) = plain.split_at(TIME);
        let created = u64::from_be_bytes(time.try_into().ok()?);

        /* Another server can have made it, with a clock that is ahead. */
        let age = Self::now().saturating_sub(created);

        (age < self.timeout.as_secs()).then(|| session.to_vec())
    }
}

/// "ticket_lifetime": rotating ticket keys, with the rules of the rings in
/// src/nxt_openssl.c.
///
/// A ring belongs to a listener name, not to a configuration: the keys have to
/// outlive a reconfiguration.  The newest key makes tickets until it is one
/// lifetime old.  Then a new key is generated, and the old one only opens
/// tickets, until it is two lifetimes old.  rustls renews the ticket in every
/// resumed handshake, so a client moves to the newest key by itself.
#[derive(Default)]
struct Ring {
    /// The number of the last configuration made, and of the one whose policy
    /// the ring has.
    made: u64,
    applied: u64,
    lifetime: Duration,
    /// The newest configuration, unless the router has freed it.
    last: Weak<Policy>,
    /// The configured key that made tickets aged out before a generated key
    /// took over: that is still to be logged.
    expired_issuer: bool,
    /// The key that was added last is first; only it makes tickets.
    keys: Vec<RingKey>,
    /// The configured keys that are gone.  Such a key is not taken back while
    /// the configuration lists it: its old tickets would work again.
    dead: Vec<Arc<TicketKey>>,
}

struct RingKey {
    key: Arc<TicketKey>,
    born: Instant,
    configured: bool,
    /// A configured key that left the configuration: it only opens tickets.
    retired: bool,
}

/// What a configuration asks of the ring of its listener.  The ring takes it
/// when the configuration is first used or when the next one is made, so a
/// configuration that the router rejects, and frees, changes nothing.
struct Policy {
    number: u64,
    lifetime: Duration,
    time: Instant,
    /// The first key is the one that the configuration wants to make tickets.
    keys: Vec<Arc<TicketKey>>,
}

/// A configuration and the ring that it shares with the others.
struct RingUser {
    listener: Vec<u8>,
    ring: Arc<Mutex<Ring>>,
    policy: Arc<Policy>,
    stale: extern "C" fn(*const u8, usize),
}

type Rings = Vec<(Vec<u8>, Weak<Mutex<Ring>>)>;

static RINGS: Mutex<Rings> = Mutex::new(Vec::new());

const RING_KEYS: usize = 16;

impl RingKey {
    fn age(&self, now: Instant) -> Duration {
        now.saturating_duration_since(self.born)
    }
}

impl RingUser {
    fn new(
        listener: &[u8],
        lifetime: Duration,
        keys: Vec<Arc<TicketKey>>,
        stale: extern "C" fn(*const u8, usize),
    ) -> Self {
        let mut rings = RINGS.lock().unwrap_or_else(PoisonError::into_inner);

        /* A ring is freed with the last configuration that uses it. */
        rings.retain(|(_, ring)| ring.strong_count() != 0);

        let ring = rings
            .iter()
            .find(|(name, _)| name == listener)
            .and_then(|(_, ring)| ring.upgrade())
            .unwrap_or_else(|| {
                let ring = Arc::default();
                rings.push((listener.to_vec(), Arc::downgrade(&ring)));
                ring
            });

        let policy = ring
            .lock()
            .unwrap_or_else(PoisonError::into_inner)
            .attach(lifetime, keys, Instant::now());

        Self {
            listener: listener.to_vec(),
            ring,
            policy,
            stale,
        }
    }

    /// The clock is read under the lock: no key is born after "now".
    fn lock(&self) -> (MutexGuard<'_, Ring>, Instant) {
        let ring = self.ring.lock().unwrap_or_else(PoisonError::into_inner);

        (ring, Instant::now())
    }

    fn issuer(&self) -> Option<Arc<TicketKey>> {
        let (mut ring, now) = self.lock();
        let (key, stale) = ring.issuer(&self.policy, now)?;

        drop(ring);

        if stale {
            (self.stale)(self.listener.as_ptr(), self.listener.len());
        }

        Some(key)
    }

    fn find(&self, name: &[u8]) -> Option<Arc<TicketKey>> {
        let (mut ring, now) = self.lock();

        ring.find(&self.policy, name, now)
    }
}

impl Ring {
    fn attach(
        &mut self,
        lifetime: Duration,
        keys: Vec<Arc<TicketKey>>,
        now: Instant,
    ) -> Arc<Policy> {
        /*
         * The router frees a rejected configuration before it makes the next
         * one.  So if the previous one is still there, it was applied.
         */
        if let Some(last) = self.last.upgrade() {
            self.apply(&last, now);
        }

        self.made += 1;

        let policy = Arc::new(Policy {
            number: self.made,
            lifetime,
            time: now,
            keys,
        });

        self.last = Arc::downgrade(&policy);

        policy
    }

    /// Takes the policy, unless the ring has that of a newer configuration.
    fn apply(&mut self, policy: &Policy, now: Instant) {
        if policy.number <= self.applied {
            return;
        }

        /*
         * What had expired by the old lifetime when the configuration was
         * made does not get a new one.
         */
        self.prune(policy.time.min(now));

        if policy.keys.is_empty() {
            /* A generated key is what the new configuration asks for. */
            self.expired_issuer = false;
        }

        self.applied = policy.number;
        self.lifetime = policy.lifetime;

        /* A dead key that left the configuration is forgotten. */
        self.dead.retain(|key| policy.keys.contains(key));

        /*
         * A ticket carries only the name of its key.  So an old key whose name
         * the configuration gives to a new one is dropped.
         */
        self.keys.retain_mut(|key| {
            let configured = policy.keys.contains(&key.key);

            key.retired = !configured && (key.configured || key.retired);
            key.configured = configured;

            configured || policy.keys.iter().all(|new| new.name != key.key.name)
        });

        for key in policy.keys.iter().rev() {
            if !self.keys.iter().any(|old| old.key == *key)
                && !self.dead.contains(key)
            {
                self.push(key.clone(), policy.time, true);
            }
        }

        /*
         * The key that the configuration wants to make tickets can be in the
         * ring already, behind another one.  It moves to the front, with its
         * own age, if it is not too old to make tickets.
         */
        let Some(first) = policy.keys.first() else {
            return;
        };

        if let Some(i) = self.keys.iter().position(|key| key.key == *first) {
            if self.keys[i].age(now) < self.lifetime {
                self.keys[..=i].rotate_right(1);
            }
        }
    }

    /// Drops the keys that are two lifetimes old.
    fn prune(&mut self, now: Instant) {
        let limit = self.lifetime * 2;

        if let Some(first) = self.keys.first() {
            if first.configured && first.age(now) >= limit {
                self.expired_issuer = true;
            }
        }

        let dead = &mut self.dead;

        self.keys.retain(|key| {
            let alive = key.age(now) < limit;

            if !alive && key.configured {
                dead.push(key.key.clone());
            }

            alive
        });
    }

    fn push(&mut self, key: Arc<TicketKey>, born: Instant, configured: bool) {
        if self.keys.len() == RING_KEYS {
            /*
             * The oldest key that the configuration does not list gives way.
             * There is one: the validation allows at most 8 listed keys.
             */
            let oldest = (0..RING_KEYS)
                .rev()
                .filter(|&i| !self.keys[i].configured)
                .min_by_key(|&i| self.keys[i].born);

            self.keys.remove(oldest.unwrap_or(RING_KEYS - 1));
        }

        self.keys.insert(
            0,
            RingKey {
                key,
                born,
                configured,
                retired: false,
            },
        );
    }

    /// The key that makes tickets now, and whether it is a generated one that
    /// has just replaced a configured key.
    fn issuer(
        &mut self,
        policy: &Policy,
        now: Instant,
    ) -> Option<(Arc<TicketKey>, bool)> {
        self.apply(policy, now);
        self.prune(now);

        if let Some(first) = self.keys.first() {
            if !first.retired && first.age(now) < self.lifetime {
                return Some((first.key.clone(), false));
            }
        }

        let key = Arc::new(TicketKey::random()?);
        let stale = self.expired_issuer
            || self.keys.first().is_some_and(|first| first.configured);

        self.expired_issuer = false;
        self.push(key.clone(), now, false);

        Some((key, stale))
    }

    fn find(
        &mut self,
        policy: &Policy,
        name: &[u8],
        now: Instant,
    ) -> Option<Arc<TicketKey>> {
        self.apply(policy, now);
        self.prune(now);

        self.keys
            .iter()
            .find(|key| key.key.name == name)
            .map(|key| key.key.clone())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const KEY: [u8; 48] = [1; 48];
    const KEY80: [u8; 80] = [2; 80];

    fn ticketer(keys: &[&[u8]], timeout: u64) -> Ticketer {
        Ticketer {
            keys: TicketKeys::Fixed(ring_keys(keys)),
            timeout: Duration::from_secs(timeout),
            context: [0; CONTEXT],
        }
    }

    fn ring_keys(keys: &[&[u8]]) -> Vec<Arc<TicketKey>> {
        keys.iter()
            .map(|key| Arc::new(TicketKey::new(key)))
            .collect()
    }

    const SEC: Duration = Duration::from_secs(1);

    #[test]
    fn ticket_keys() {
        let old = ticketer(&[&KEY], 300).encrypt(b"session").unwrap();
        let both = ticketer(&[&KEY80, &KEY], 300);

        assert_eq!(both.decrypt(&old).unwrap(), b"session");

        let new = both.encrypt(b"session").unwrap();

        assert_eq!(both.decrypt(&new).unwrap(), b"session");
        assert!(ticketer(&[&KEY], 300).decrypt(&new).is_none());
    }

    #[test]
    fn ticket_damaged() {
        let ticketer = ticketer(&[&KEY], 300);
        let ticket = ticketer.encrypt(b"session").unwrap();

        for i in 0..ticket.len() {
            let mut bad = ticket.clone();
            bad[i] ^= 1;

            assert!(ticketer.decrypt(&bad).is_none(), "byte {i}");
            assert!(ticketer.decrypt(&ticket[..i]).is_none(), "length {i}");
        }
    }

    #[test]
    fn ticket_expired() {
        let ticketer = ticketer(&[&KEY], 0);
        let ticket = ticketer.encrypt(b"session").unwrap();

        assert!(ticketer.decrypt(&ticket).is_none());
    }

    #[test]
    fn ticket_context() {
        let ticket = ticketer(&[&KEY], 300).encrypt(b"session").unwrap();
        let mut other = ticketer(&[&KEY], 300);

        other.context = [1; CONTEXT];

        assert!(other.decrypt(&ticket).is_none());
    }

    #[test]
    fn ring_windows() {
        let start = Instant::now();
        let mut ring = Ring::default();
        let conf = ring.attach(SEC * 10, Vec::new(), start);

        let (first, stale) = ring.issuer(&conf, start).unwrap();
        assert!(!stale);

        let (key, _) = ring.issuer(&conf, start + SEC * 9).unwrap();
        assert_eq!(key.name, first.name);

        let (second, stale) = ring.issuer(&conf, start + SEC * 10).unwrap();
        assert_ne!(second.name, first.name);
        assert!(!stale);

        let now = start + SEC * 20 - Duration::from_millis(1);
        assert!(ring.find(&conf, &first.name, now).is_some());

        let now = start + SEC * 20;
        assert!(ring.find(&conf, &first.name, now).is_none());
        assert!(ring.find(&conf, &second.name, now).is_some());
    }

    #[test]
    fn ring_rejected_configuration() {
        let start = Instant::now();
        let mut ring = Ring::default();
        let conf = ring.attach(SEC * 10, ring_keys(&[&KEY]), start);

        drop(ring.attach(SEC, ring_keys(&[&KEY80]), start));

        let next = ring.attach(SEC * 10, ring_keys(&[&KEY]), start);

        for conf in [&conf, &next] {
            let (key, _) = ring.issuer(conf, start + SEC * 5).unwrap();
            assert_eq!(key.name, KEY[..NAME]);
        }

        assert!(ring.find(&next, &KEY80[..NAME], start).is_none());
    }

    #[test]
    fn ring_configured_keys() {
        let start = Instant::now();
        let mut ring = Ring::default();
        let conf = ring.attach(SEC * 10, ring_keys(&[&KEY80, &KEY]), start);

        let (key, _) = ring.issuer(&conf, start).unwrap();
        assert_eq!(key.name, KEY80[..NAME]);

        /* The issuing key leaves the configuration and still opens. */
        let conf = ring.attach(SEC * 10, ring_keys(&[&KEY]), start + SEC);

        let (key, _) = ring.issuer(&conf, start + SEC).unwrap();
        assert_eq!(key.name, KEY[..NAME]);
        assert!(ring.find(&conf, &KEY80[..NAME], start + SEC).is_some());

        /* A generated key takes over, and that is reported once. */
        let (key, stale) = ring.issuer(&conf, start + SEC * 20).unwrap();
        assert_ne!(key.name, KEY[..NAME]);
        assert!(stale);
        assert!(!ring.issuer(&conf, start + SEC * 20).unwrap().1);

        /* A dead key does not come back while it is listed. */
        let now = start + SEC * 21;
        let conf = ring.attach(SEC * 100, ring_keys(&[&KEY]), now);
        assert!(ring.find(&conf, &KEY[..NAME], now).is_none());

        let conf = ring.attach(SEC * 100, Vec::new(), now);
        assert!(ring.find(&conf, &KEY[..NAME], now).is_none());

        let conf = ring.attach(SEC * 100, ring_keys(&[&KEY]), now);
        assert!(ring.find(&conf, &KEY[..NAME], now).is_some());
    }

    #[test]
    fn ring_same_name() {
        let now = Instant::now();
        let mut new_key = KEY;
        new_key[NAME..].fill(3);

        let mut ring = Ring::default();
        let conf = ring.attach(SEC * 10, ring_keys(&[&KEY]), now);
        ring.issuer(&conf, now).unwrap();

        let conf = ring.attach(SEC * 10, ring_keys(&[&new_key]), now);

        let (key, _) = ring.issuer(&conf, now).unwrap();
        assert_eq!(key.secret, new_key[NAME..]);

        let key = ring.find(&conf, &KEY[..NAME], now).unwrap();
        assert_eq!(key.secret, new_key[NAME..]);

        /* The old key comes back: the new one is dropped for good. */
        let conf = ring.attach(SEC * 10, ring_keys(&[&KEY]), now + SEC);

        let key = ring.find(&conf, &KEY[..NAME], now + SEC).unwrap();
        assert_eq!(key.secret, KEY[NAME..]);
        assert_eq!(ring.keys.len(), 1);
    }

    #[test]
    fn ring_full() {
        let now = Instant::now();
        let mut ring = Ring::default();
        let mut conf = ring.attach(SEC * 300, ring_keys(&[&KEY]), now);

        for i in 0..20 {
            ring.issuer(&conf, now).unwrap();
            conf = ring.attach(
                SEC * 300,
                ring_keys(&[&[i + 100; 48], &KEY]),
                now + SEC * i.into(),
            );
        }

        let now = now + SEC * 20;

        assert!(ring.find(&conf, &KEY[..NAME], now).is_some());
        assert!(ring.find(&conf, &[119; NAME], now).is_some());
        assert!(ring.find(&conf, &[100; NAME], now).is_none());
        assert_eq!(ring.keys.len(), RING_KEYS);
    }

    #[test]
    fn cache_size() {
        let cache = SessionCache::new(2, Duration::from_secs(300));

        for key in [b"1", b"2", b"3"] {
            assert!(cache.put(key.to_vec(), b"session".to_vec()));
        }

        assert!(cache.get(b"1").is_none());
        assert!(cache.get(b"2").is_some());
        assert!(cache.take(b"3").is_some());
        assert!(cache.take(b"3").is_none());
    }

    #[test]
    fn cache_timeout() {
        let cache = SessionCache::new(2, Duration::ZERO);

        cache.put(b"1".to_vec(), b"session".to_vec());

        assert!(cache.get(b"1").is_none());
    }
}
