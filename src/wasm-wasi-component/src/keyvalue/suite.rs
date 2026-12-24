//! The same checks for every store that the workers share.  A store behind
//! a server runs only when its address is in the environment:
//! KV_REDIS, KV_SQLITE (a new file), KV_POSTGRESQL, KV_MYSQL.
//!
//! Each check uses keys of its own, so the checks can run side by side and
//! a store can keep the rows of an earlier run.

use super::{redis::RedisStore, shm::HostStore, sql::SqlStore, KvBackend};
use std::sync::Arc;
use std::time::Duration;

type Store = Arc<dyn KvBackend>;

/// A name and two handles of one store, as two workers have them.
fn stores() -> Vec<(&'static str, Store, Store)> {
    let host: Store = Arc::new(HostStore::create(64 << 20).unwrap());
    let mut all = vec![("host", host.clone(), host)];
    let mut add =
        |name, var: &str, new: &dyn Fn(String) -> Store| match std::env::var(
            var,
        ) {
            Ok(v) => all.push((name, new(v.clone()), new(v))),
            Err(_) => eprintln!("{name}: skipped, no {var}"),
        };
    add("redis", "KV_REDIS", &|a| Arc::new(RedisStore::new(a, None)));
    add("sqlite", "KV_SQLITE", &|a| Arc::new(SqlStore::sqlite(a)));
    add("postgresql", "KV_POSTGRESQL", &|a| {
        Arc::new(SqlStore::postgresql(a))
    });
    add("mysql", "KV_MYSQL", &|a| Arc::new(SqlStore::mysql(a)));
    all
}

/// A bucket prefix that no other check and no earlier run has used.
fn bucket(name: &str) -> String {
    let t = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .unwrap();
    format!("{name}-{}\0", t.as_nanos())
}

/// The value, or a panic that names the store and the error.
macro_rules! ok {
    ($n:expr, $e:expr) => {
        match $e {
            Ok(v) => v,
            Err(super::KvError::Other(m)) => panic!("{}: {m}", $n),
            Err(_) => panic!("{}: failed", $n),
        }
    };
}

fn wait(ms: u64) {
    std::thread::sleep(Duration::from_millis(ms));
}

#[test]
fn values_are_bytes_and_keys_are_exact() {
    for (n, a, b) in stores() {
        let p = bucket("bytes");
        let all: Vec<u8> = (0..=255).collect();
        let big = vec![0xa5u8; 1 << 20];
        for v in [&b""[..], b"\0", b"'; DROP TABLE x --", &all, &big] {
            ok!(n, a.set(&format!("{p}k"), v));
            assert!(
                ok!(n, b.get(&format!("{p}k"))).as_deref() == Some(v),
                "{n}"
            );
        }
        // Upper and lower case, a space at the end, an accent: four keys.
        for (i, k) in ["key", "KEY", "key ", "k\u{e9}y", "ключ", "\u{1f511}"]
            .iter()
            .enumerate()
        {
            ok!(n, a.set(&format!("{p}{k}"), &[i as u8]));
        }
        for (i, k) in ["key", "KEY", "key ", "k\u{e9}y", "ключ", "\u{1f511}"]
            .iter()
            .enumerate()
        {
            let v = ok!(n, b.get(&format!("{p}{k}")));
            assert_eq!(v, Some(vec![i as u8]), "{n}: {k:?}");
        }
        ok!(n, a.delete(&format!("{p}key")));
        ok!(n, a.delete(&format!("{p}key")));
        assert!(!ok!(n, b.exists(&format!("{p}key"))), "{n}");
        assert!(ok!(n, b.exists(&format!("{p}KEY"))), "{n}");
    }
}

#[test]
fn a_value_expires() {
    for (n, a, b) in stores() {
        let p = bucket("ttl");
        let k = |s: &str| format!("{p}{s}");
        ok!(n, a.set_with_ttl(&k("short"), b"1", 400));
        ok!(n, a.set_with_ttl(&k("long"), b"1", 60_000));
        ok!(n, a.set_with_ttl(&k("for ever"), b"1", u64::MAX / 4));
        ok!(n, a.set_with_ttl(&k("now"), b"1", 0));
        // A plain set takes the expiry away, set-many too.
        ok!(n, a.set_with_ttl(&k("kept"), b"1", 400));
        ok!(n, a.set(&k("kept"), b"2"));
        ok!(n, a.set_with_ttl(&k("kept2"), b"1", 400));
        ok!(n, a.set_many(&[(k("kept2"), b"2".to_vec())]));
        // A counter keeps it.
        ok!(n, a.set_with_ttl(&k("count"), b"5", 400));
        assert_eq!(ok!(n, a.increment(&k("count"), 1)), 6, "{n}");
        assert!(ok!(n, b.exists(&k("short"))), "{n}");
        assert!(!ok!(n, b.exists(&k("now"))), "{n}");
        wait(600);
        let names =
            ["short", "long", "for ever", "now", "kept", "kept2", "count"];
        let keys: Vec<String> = names.iter().map(|s| k(s)).collect();
        let there: Vec<bool> = ok!(n, b.get_many(&keys))
            .iter()
            .map(Option::is_some)
            .collect();
        let want = [false, true, true, false, true, true, false];
        assert_eq!(there, want, "{n}");
        let (mut listed, _) = ok!(n, b.list_bucket(&p, 0));
        listed.sort();
        let mut left = vec![k("long"), k("for ever"), k("kept"), k("kept2")];
        left.sort();
        assert!(n == "redis" || listed == left, "{n}: {listed:?}");
        // An expired counter starts again, with no expiry.
        assert_eq!(ok!(n, b.increment(&k("count"), 7)), 7, "{n}");
        assert_eq!(ok!(n, a.increment(&k("count"), 1)), 8, "{n}");
    }
}

#[test]
fn conditional_writes() {
    for (n, a, b) in stores() {
        let p = bucket("if");
        let k = format!("{p}lock");
        assert!(ok!(n, a.set_if(&k, None, b"a", Some(400))), "{n}");
        assert!(!ok!(n, b.set_if(&k, None, b"b", None)), "{n}");
        assert!(!ok!(n, b.delete_if(&k, b"b")), "{n}");
        assert!(!ok!(n, b.set_if(&k, Some(b"b"), b"c", None)), "{n}");
        assert_eq!(ok!(n, b.get(&k)).as_deref(), Some(&b"a"[..]), "{n}");
        wait(600);
        // Expired: the old owner has nothing, a new one gets it.
        assert!(!ok!(n, a.set_if(&k, Some(b"a"), b"a", None)), "{n}");
        assert!(!ok!(n, a.delete_if(&k, b"a")), "{n}");
        assert!(ok!(n, b.set_if(&k, None, b"b", None)), "{n}");
        // The same value again still is a success.
        assert!(ok!(n, b.set_if(&k, Some(b"b"), b"b", None)), "{n}");
        assert!(ok!(n, b.set_if(&k, Some(b"b"), b"B", Some(400))), "{n}");
        assert!(!ok!(n, b.set_if(&k, Some(b"b"), b"x", None)), "{n}");
        wait(600);
        assert!(!ok!(n, a.exists(&k)), "{n}");
        assert!(ok!(n, a.set_if(&k, None, b"", None)), "{n}");
        assert!(ok!(n, a.delete_if(&k, b"")), "{n}");
        assert!(!ok!(n, a.exists(&k)), "{n}");
    }
}

#[test]
fn counters() {
    for (n, a, b) in stores() {
        let p = bucket("count");
        let k = |s: &str| format!("{p}{s}");
        assert_eq!(ok!(n, a.increment(&k("c"), 5)), 5, "{n}");
        assert_eq!(ok!(n, b.increment(&k("c"), 3)), 8, "{n}");
        assert_eq!(ok!(n, b.increment(&k("c"), 0)), 8, "{n}");
        assert_eq!(ok!(n, b.increment(&k("zero"), 0)), 0, "{n}");
        assert_eq!(ok!(n, b.increment(&k("zero"), 0)), 0, "{n}");
        assert_eq!(ok!(n, a.get(&k("c"))).as_deref(), Some(&b"8"[..]), "{n}");
        for bad in [&b"x"[..], b"", b"-1", b"1.5", b" 1", b"\xff"] {
            ok!(n, a.set(&k("bad"), bad));
            // Redis counts below zero.
            assert!(
                n == "redis" || a.increment(&k("bad"), 1).is_err(),
                "{n}: {bad:?}"
            );
            assert!(
                n == "redis"
                    || ok!(n, b.get(&k("bad"))).as_deref() == Some(bad),
                "{n}: {bad:?}"
            );
        }
        let max = match n {
            "redis" | "mysql" => i64::MAX as u64,
            _ => u64::MAX,
        };
        let before = (max - 1).to_string();
        ok!(n, a.set(&k("max"), before.as_bytes()));
        assert_eq!(ok!(n, a.increment(&k("max"), 1)), max, "{n}");
        assert!(a.increment(&k("max"), 1).is_err(), "{n}");
        assert_eq!(
            ok!(n, a.get(&k("max"))),
            Some(max.to_string().into_bytes()),
            "{n}"
        );
        // An error leaves the store in working order.
        assert_eq!(ok!(n, a.increment(&k("c"), 1)), 9, "{n}");
    }
}

#[test]
fn batches_and_buckets() {
    for (n, a, b) in stores() {
        let p = bucket("many");
        let q = bucket("many-other");
        let k = |i: usize| format!("{p}{i:05}");
        let pairs: Vec<_> = (0..2300)
            .map(|i| (k(i), i.to_string().into_bytes()))
            .collect();
        ok!(n, a.set_many(&pairs));
        ok!(n, a.set_many(&[]));
        ok!(n, a.set(&format!("{q}x"), b"1"));

        // The same key twice: the last one counts.
        ok!(
            n,
            a.set_many(&[(k(1), b"first".to_vec()), (k(1), b"last".to_vec())])
        );
        let keys = [k(7), k(9999), k(1), k(7), format!("{q}x")];
        let got = ok!(n, b.get_many(&keys));
        let got: Vec<Option<&[u8]>> =
            got.iter().map(|v| v.as_deref()).collect();
        let want: [Option<&[u8]>; 5] =
            [Some(b"7"), None, Some(b"last"), Some(b"7"), Some(b"1")];
        assert_eq!(got, want, "{n}");
        assert!(ok!(n, b.get_many(&[])).is_empty(), "{n}");

        // Every key once, also when others are deleted between the pages.
        let mut seen = Vec::new();
        let mut cursor = Some(0);
        while let Some(c) = cursor {
            let (page, next) = ok!(n, b.list_bucket(&p, c));
            if n != "redis" {
                for i in 0..5 {
                    ok!(n, a.delete(&k(i)));
                }
            }
            seen.extend(page);
            cursor = next;
        }
        seen.sort();
        seen.dedup();
        seen.retain(|s| *s >= k(5));
        assert_eq!(seen.len(), 2295, "{n}");

        ok!(n, a.delete_many(&[k(10), k(11), k(10), k(9999)]));
        assert!(!ok!(n, b.exists(&k(11))), "{n}");
        assert!(ok!(n, b.exists(&k(12))), "{n}");
        ok!(n, a.delete_bucket(&p));
        assert!(!ok!(n, b.exists(&k(12))), "{n}");
        assert!(ok!(n, b.exists(&format!("{q}x"))), "{n}");
    }
}

/// Eight threads on two handles, each with its own connection.
#[test]
fn together() {
    for (n, a, b) in stores() {
        let p = bucket("together");
        std::thread::scope(|s| {
            for t in 0..8 {
                let db = if t % 2 == 0 { &a } else { &b };
                let p = &p;
                s.spawn(move || {
                    let me = format!("{t}").into_bytes();
                    for i in 0..60 {
                        ok!(n, db.increment(&format!("{p}hits"), 1));
                        // A read and a write under a lock: no update is lost.
                        let l = format!("{p}lock");
                        while !ok!(n, db.set_if(&l, None, &me, Some(30_000))) {
                            std::thread::yield_now();
                        }
                        let k = format!("{p}guarded");
                        let v = ok!(n, db.get(&k)).unwrap_or(b"0".to_vec());
                        let v: u64 =
                            String::from_utf8(v).unwrap().parse().unwrap();
                        ok!(n, db.set(&k, (v + 1).to_string().as_bytes()));
                        assert!(ok!(n, db.delete_if(&l, &me)), "{n}");
                        // The same keys in another order in every thread.
                        let mut batch: Vec<_> = (0..20)
                            .map(|j| (format!("{p}b{j}"), me.clone()))
                            .collect();
                        batch.rotate_left((t * 7 + i) % 20);
                        if t % 4 == 0 {
                            batch.reverse();
                        }
                        ok!(n, db.set_many(&batch));
                        let keys: Vec<_> =
                            batch[..5].iter().map(|b| b.0.clone()).collect();
                        ok!(n, db.delete_many(&keys));
                    }
                });
            }
        });
        for k in ["hits", "guarded"] {
            let v = ok!(n, a.get(&format!("{p}{k}")));
            assert_eq!(v.as_deref(), Some(&b"480"[..]), "{n}: {k}");
        }
        // One of sixteen wins each round.
        for r in 0..30 {
            let won = std::sync::atomic::AtomicUsize::new(0);
            std::thread::scope(|s| {
                for t in 0..16u8 {
                    let db = if t % 2 == 0 { &a } else { &b };
                    let (won, p) = (&won, &p);
                    s.spawn(move || {
                        let k = format!("{p}once{r}");
                        if ok!(n, db.set_if(&k, None, &[t], Some(60_000))) {
                            won.fetch_add(
                                1,
                                std::sync::atomic::Ordering::SeqCst,
                            );
                        }
                    });
                }
            });
            assert_eq!(won.into_inner(), 1, "{n}: round {r}");
        }
    }
}

/// What the index of the databases can hold.
#[test]
fn sql_rejects_long_keys() {
    for (n, a, _) in stores() {
        if n == "host" || n == "redis" {
            continue;
        }
        assert!(a.set(&"k".repeat(1025), b"").is_err(), "{n}");
        ok!(n, a.set(&"k".repeat(1024), b"v"));
        assert!(ok!(n, a.exists(&"k".repeat(1024))), "{n}");
        ok!(n, a.delete(&"k".repeat(1024)));
    }
}
