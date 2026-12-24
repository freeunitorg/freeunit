//! Host side of `wasi:keyvalue` (0.2.0-draft).
//!
//! The module makes a new `Store` and a new instance for each request, so
//! the guest loses all of its memory when a request ends.  The data lives
//! on the host side instead, in a `KvBackend`, so a component can keep a
//! cache between requests.  The guest sees the same `store` and `batch`
//! interfaces whichever backend is behind them; "keyvalue": {"scope"}
//! picks one:
//!
//! * "process" (the default): `ProcessStore`, a `BTreeMap` in each worker
//!   process.  With more than one process, each one has its own data, and
//!   a worker restart empties it.  `atomics` is not linked: a counter
//!   would count the requests of one worker only.
//! * "host": `shm::HostStore`, one store in shared memory for all worker
//!   processes of the application.  The prototype maps it in `setup()`,
//!   before it forks the workers, so they all inherit the same mapping and
//!   the data outlives any one worker.  It goes away with the prototype (a
//!   new application configuration, an application restart, a `unitd`
//!   restart).  `atomics` is linked: one lock covers every worker.
//!
//! * "redis", "sqlite", "postgresql", "mysql": `redis::RedisStore` and
//!   `sql::SqlStore`.  The data lives in a server or a file and outlives
//!   the application.  `atomics` is linked.
//!
//! Why not `wasmtime-wasi-keyvalue`: its in-memory backend copies the preset
//! data into each bucket on `open()`, and writes go to that copy only.  The
//! copy is dropped with the request's `Store`, so nothing survives between
//! requests -- which is the one thing this is for.
//!
//! Common limits:
//! * `max_size` bounds the bytes the store may use; a write that does not
//!   fit fails with `error::other`.  Nothing is evicted.
//! * There is one bucket.  `open()` accepts only "" and "default" (the
//!   same bucket); any other identifier gives `no-such-store`.

pub mod redis;
pub mod shm;
pub mod sql;
#[cfg(test)]
mod suite;

use std::collections::BTreeMap;
use std::sync::{Mutex, MutexGuard};
use wasmtime::component::{
    HasData, Linker, Resource, ResourceTable, ResourceTableError,
};
use wasmtime::Result;

mod generated {
    wasmtime::component::bindgen!({
        path: "wit",
        world: "unit:wasm-wasi-component/keyvalue",
        imports: { default: trappable },
        with: {
            "wasi:keyvalue/store.bucket": crate::keyvalue::KvBucket,
        },
        trappable_error_type: {
            "wasi:keyvalue/store.error" => crate::keyvalue::KvError,
        },
    });
}

use generated::unit::keyvalue::expirable;
use generated::wasi::keyvalue;

/// The default for "keyvalue": {"max_size"}, in bytes.
pub const DEFAULT_MAX_SIZE: usize = 16 * 1024 * 1024;

/// About the most keys that one `list-keys` call returns.
const LIST_KEYS_PAGE: usize = 1000;

/// "keyvalue": {"scope"}.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Scope {
    Process,
    Host,
    Redis,
    Sqlite,
    PostgreSql,
    MySql,
}

/// Where the data of one application lives.  One bucket, so no bucket
/// argument.  Every method is one step under the backend's lock; nothing
/// spans two calls.
pub trait KvBackend: Send + Sync {
    fn get(&self, key: &str) -> Result<Option<Vec<u8>>, KvError>;

    fn set(&self, key: &str, value: &[u8]) -> Result<(), KvError>;

    fn delete(&self, key: &str) -> Result<(), KvError>;

    /// `set`, and the key is gone `ttl_ms` later.
    fn set_with_ttl(
        &self,
        _key: &str,
        _value: &[u8],
        _ttl_ms: u64,
    ) -> Result<(), KvError> {
        Err(KvError::Other("this store has no expiry".into()))
    }

    /// Set the key if its value is `expected`, `None` for no value.  One
    /// step.  `true` if it was set.
    fn set_if(
        &self,
        _key: &str,
        _expected: Option<&[u8]>,
        _value: &[u8],
        _ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        Err(KvError::Other("this store has no compare-and-set".into()))
    }

    /// Delete the key if its value is `expected`.  One step.
    fn delete_if(&self, _key: &str, _expected: &[u8]) -> Result<bool, KvError> {
        Err(KvError::Other(
            "this store has no compare-and-delete".into(),
        ))
    }

    fn exists(&self, key: &str) -> Result<bool, KvError> {
        Ok(self.get(key)?.is_some())
    }

    /// One page of keys, starting at `cursor` (0 for the first page), and
    /// the cursor of the next page, `None` after the last one.  The cursor
    /// comes from the guest: a value past the end gives an empty last page.
    fn list_keys(
        &self,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError>;

    /// One page of the keys that start with `prefix`.  A page can be empty
    /// and still have a next one.
    fn list_bucket(
        &self,
        prefix: &str,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        let (mut keys, next) = self.list_keys(cursor)?;
        keys.retain(|k| k.starts_with(prefix));
        Ok((keys, next))
    }

    /// Delete every key that starts with `prefix`.
    fn delete_bucket(&self, prefix: &str) -> Result<(), KvError> {
        let mut cursor = Some(0);
        while let Some(c) = cursor {
            let (keys, next) = self.list_bucket(prefix, c)?;
            for k in keys {
                self.delete(&k)?;
            }
            cursor = next;
        }
        Ok(())
    }

    /// The values of `keys`, in their order.  A store behind a connection
    /// asks for all of them at once.
    fn get_many(
        &self,
        keys: &[String],
    ) -> Result<Vec<Option<Vec<u8>>>, KvError> {
        keys.iter().map(|k| self.get(k)).collect()
    }

    fn set_many(&self, pairs: &[(String, Vec<u8>)]) -> Result<(), KvError> {
        pairs.iter().try_for_each(|(k, v)| self.set(k, v))
    }

    fn delete_many(&self, keys: &[String]) -> Result<(), KvError> {
        keys.iter().try_for_each(|k| self.delete(k))
    }

    /// `atomics::increment`: the value is a decimal number in ASCII, as in
    /// `wasmtime-wasi-keyvalue`; a missing key counts as 0.
    fn increment(&self, key: &str, delta: u64) -> Result<u64, KvError>;
}

/// The new value of `atomics::increment`, as a number and as bytes.
fn incremented(
    old: Option<&[u8]>,
    delta: u64,
) -> Result<(u64, Vec<u8>), KvError> {
    let old = match old {
        None => 0,
        Some(v) => std::str::from_utf8(v)
            .ok()
            .and_then(|s| s.parse::<u64>().ok())
            .ok_or_else(|| {
                KvError::Other("the value is not a decimal u64".into())
            })?,
    };
    let new = old
        .checked_add(delta)
        .ok_or_else(|| KvError::Other("overflow incrementing value".into()))?;
    Ok((new, new.to_string().into_bytes()))
}

fn full(used: usize, max_size: usize) -> KvError {
    KvError::Other(format!(
        "the keyvalue store is full ({used} of {max_size} bytes used)"
    ))
}

/// "scope": "process": the store of one worker process, shared by all of
/// its requests.
pub struct ProcessStore {
    inner: Mutex<Inner>,
}

struct Inner {
    /// A `BTreeMap` keeps the keys in a stable order, which is what lets
    /// `list-keys` page through them with a cursor.
    data: BTreeMap<String, Vec<u8>>,
    /// Sum of key + value bytes over `data`.
    used: usize,
    max_size: usize,
}

impl ProcessStore {
    pub fn new(max_size: usize) -> ProcessStore {
        ProcessStore {
            inner: Mutex::new(Inner {
                data: BTreeMap::new(),
                used: 0,
                max_size,
            }),
        }
    }

    /// `panic = 'abort'` means a lock is never poisoned, but do not unwrap:
    /// a second panic would end the worker.
    fn lock(&self) -> MutexGuard<'_, Inner> {
        match self.inner.lock() {
            Ok(inner) => inner,
            Err(e) => e.into_inner(),
        }
    }
}

impl Inner {
    fn set(&mut self, key: &str, value: Vec<u8>) -> Result<(), KvError> {
        let new = key.len() + value.len();
        let old = self.data.get(key).map(|v| key.len() + v.len()).unwrap_or(0);

        let used = self.used - old + new;
        if used > self.max_size {
            return Err(full(self.used, self.max_size));
        }

        self.data.insert(key.to_string(), value);
        self.used = used;
        Ok(())
    }
}

impl KvBackend for ProcessStore {
    fn get(&self, key: &str) -> Result<Option<Vec<u8>>, KvError> {
        Ok(self.lock().data.get(key).cloned())
    }

    fn set(&self, key: &str, value: &[u8]) -> Result<(), KvError> {
        self.lock().set(key, value.to_vec())
    }

    fn delete(&self, key: &str) -> Result<(), KvError> {
        let mut inner = self.lock();
        if let Some(v) = inner.data.remove(key) {
            inner.used -= key.len() + v.len();
        }
        Ok(())
    }

    fn exists(&self, key: &str) -> Result<bool, KvError> {
        Ok(self.lock().data.contains_key(key))
    }

    /// The cursor is the number of keys already returned, so a write
    /// between two calls can move keys between pages.
    fn list_keys(
        &self,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        let inner = self.lock();
        let skip = usize::try_from(cursor).unwrap_or(usize::MAX);

        let mut keys: Vec<String> = inner
            .data
            .keys()
            .skip(skip)
            .take(LIST_KEYS_PAGE + 1)
            .cloned()
            .collect();

        let next = if keys.len() > LIST_KEYS_PAGE {
            keys.truncate(LIST_KEYS_PAGE);
            Some(skip.saturating_add(LIST_KEYS_PAGE) as u64)
        } else {
            None
        };
        Ok((keys, next))
    }

    fn increment(&self, key: &str, delta: u64) -> Result<u64, KvError> {
        let mut inner = self.lock();
        let (n, bytes) =
            incremented(inner.data.get(key).map(Vec::as_slice), delta)?;
        inner.set(key, bytes)?;
        Ok(n)
    }
}

/// The resource behind a guest's `bucket` handle: what goes before each key
/// in the backend.  The data stays in the backend.
pub struct KvBucket {
    prefix: String,
}

/// The longest bucket name.
const MAX_BUCKET_NAME: usize = 128;

#[doc(hidden)]
pub enum KvError {
    NoSuchStore,
    AccessDenied,
    Other(String),
}

impl From<ResourceTableError> for KvError {
    fn from(err: ResourceTableError) -> Self {
        Self::Other(err.to_string())
    }
}

/// What one request sees: the shared backend and its own resource table.
pub struct KvView<'a> {
    pub store: Option<&'a dyn KvBackend>,
    pub table: &'a mut ResourceTable,
    /// A shared store has any number of buckets; the store of one process
    /// has only "default".
    pub named_buckets: bool,
}

impl KvView<'_> {
    fn store(&self) -> Result<&dyn KvBackend, KvError> {
        self.store.ok_or(KvError::AccessDenied)
    }

    /// Check that the handle is one of ours, then return the backend and
    /// the bucket's key prefix.
    fn bucket(
        &self,
        bucket: &Resource<KvBucket>,
    ) -> Result<(&dyn KvBackend, &str), KvError> {
        let b = self.table.get(bucket)?;
        Ok((self.store()?, &b.prefix))
    }
}

impl keyvalue::store::Host for KvView<'_> {
    fn open(
        &mut self,
        identifier: String,
    ) -> Result<Resource<KvBucket>, KvError> {
        self.store()?;
        let name = match identifier.as_str() {
            "" => "default",
            n => n,
        };
        let prefix = if self.named_buckets {
            if name.len() > MAX_BUCKET_NAME || name.contains('\0') {
                return Err(KvError::NoSuchStore);
            }
            format!("{name}\0")
        } else if name == "default" {
            String::new()
        } else {
            return Err(KvError::NoSuchStore);
        };
        Ok(self.table.push(KvBucket { prefix })?)
    }

    fn convert_error(
        &mut self,
        err: KvError,
    ) -> Result<keyvalue::store::Error> {
        Ok(match err {
            KvError::NoSuchStore => keyvalue::store::Error::NoSuchStore,
            KvError::AccessDenied => keyvalue::store::Error::AccessDenied,
            KvError::Other(e) => keyvalue::store::Error::Other(e),
        })
    }
}

impl keyvalue::store::HostBucket for KvView<'_> {
    fn get(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
    ) -> Result<Option<Vec<u8>>, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.get(&format!("{p}{key}"))
    }

    fn set(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        value: Vec<u8>,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.set(&format!("{p}{key}"), &value)
    }

    fn delete(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.delete(&format!("{p}{key}"))
    }

    fn exists(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
    ) -> Result<bool, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.exists(&format!("{p}{key}"))
    }

    fn list_keys(
        &mut self,
        bucket: Resource<KvBucket>,
        cursor: Option<u64>,
    ) -> Result<keyvalue::store::KeyResponse, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        let (mut keys, cursor) = store.list_bucket(p, cursor.unwrap_or(0))?;
        keys.iter_mut().for_each(|k| drop(k.drain(..p.len())));
        Ok(keyvalue::store::KeyResponse { keys, cursor })
    }

    fn drop(&mut self, bucket: Resource<KvBucket>) -> Result<()> {
        self.table.delete(bucket)?;
        Ok(())
    }
}

impl keyvalue::batch::Host for KvView<'_> {
    fn get_many(
        &mut self,
        bucket: Resource<KvBucket>,
        keys: Vec<String>,
    ) -> Result<Vec<Option<(String, Vec<u8>)>>, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        let full: Vec<String> =
            keys.iter().map(|k| format!("{p}{k}")).collect();
        let values = store.get_many(&full)?;
        Ok(keys
            .into_iter()
            .zip(values)
            .map(|(k, v)| v.map(|v| (k, v)))
            .collect())
    }

    /// Not all-or-nothing: the batch interface is eventually consistent,
    /// so when the store fills up part way, the pairs before that one stay.
    fn set_many(
        &mut self,
        bucket: Resource<KvBucket>,
        key_values: Vec<(String, Vec<u8>)>,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        let pairs: Vec<_> = key_values
            .into_iter()
            .map(|(k, v)| (format!("{p}{k}"), v))
            .collect();
        store.set_many(&pairs)
    }

    fn delete_many(
        &mut self,
        bucket: Resource<KvBucket>,
        keys: Vec<String>,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        let keys: Vec<_> = keys.iter().map(|k| format!("{p}{k}")).collect();
        store.delete_many(&keys)
    }
}

impl keyvalue::atomics::Host for KvView<'_> {
    fn increment(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        delta: u64,
    ) -> Result<u64, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.increment(&format!("{p}{key}"), delta)
    }
}

impl expirable::Host for KvView<'_> {
    fn set_with_ttl(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        value: Vec<u8>,
        ttl_ms: u64,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.set_with_ttl(&format!("{p}{key}"), &value, ttl_ms)
    }

    fn set_if_absent(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        value: Vec<u8>,
        ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.set_if(&format!("{p}{key}"), None, &value, ttl_ms)
    }

    fn compare_and_set(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        expected: Vec<u8>,
        value: Vec<u8>,
        ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.set_if(&format!("{p}{key}"), Some(&expected), &value, ttl_ms)
    }

    fn compare_and_delete(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        expected: Vec<u8>,
    ) -> Result<bool, KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.delete_if(&format!("{p}{key}"), &expected)
    }

    fn delete_all(
        &mut self,
        bucket: Resource<KvBucket>,
    ) -> Result<(), KvError> {
        let (store, p) = self.bucket(&bucket)?;
        store.delete_bucket(p)
    }
}

struct HasKv;

impl HasData for HasKv {
    type Data<'a> = KvView<'a>;
}

/// Link `wasi:keyvalue/{store,batch}`; `atomics` and
/// `unit:keyvalue/expirable` too when the backend is shared by every worker
/// of the application.
pub fn add_to_linker<T: Send + 'static>(
    linker: &mut Linker<T>,
    f: fn(&mut T) -> KvView<'_>,
    atomics: bool,
) -> Result<()> {
    keyvalue::store::add_to_linker::<_, HasKv>(linker, f)?;
    keyvalue::batch::add_to_linker::<_, HasKv>(linker, f)?;
    if atomics {
        keyvalue::atomics::add_to_linker::<_, HasKv>(linker, f)?;
        expirable::add_to_linker::<_, HasKv>(linker, f)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use keyvalue::store::{Host as _, HostBucket as _};

    fn open<'a>(
        store: &'a dyn KvBackend,
        table: &'a mut ResourceTable,
    ) -> (KvView<'a>, Resource<KvBucket>) {
        let mut kv = KvView {
            store: Some(store),
            table,
            named_buckets: false,
        };
        let Ok(b) = kv.open(String::new()) else {
            panic!("open")
        };
        (kv, b)
    }

    fn rep(b: &Resource<KvBucket>) -> Resource<KvBucket> {
        Resource::new_borrow(b.rep())
    }

    #[test]
    fn data_survives_a_new_table() {
        let store = ProcessStore::new(1024);

        // First "request".
        let mut t1 = ResourceTable::new();
        let (mut kv, b) = open(&store as &dyn KvBackend, &mut t1);
        assert!(kv.set(rep(&b), "k".into(), b"v".to_vec()).is_ok());

        // Second "request": a new resource table, the same store.
        let mut t2 = ResourceTable::new();
        let (mut kv, b) = open(&store as &dyn KvBackend, &mut t2);
        match kv.get(rep(&b), "k".into()) {
            Ok(Some(v)) => assert_eq!(v, b"v"),
            _ => panic!("value lost"),
        }
    }

    #[test]
    fn max_size_is_enforced_and_freed() {
        let store = ProcessStore::new(10);
        let mut t = ResourceTable::new();
        let (mut kv, b) = open(&store as &dyn KvBackend, &mut t);

        // "k" + 9 bytes = 10: fits exactly.
        assert!(kv.set(rep(&b), "k".into(), vec![0; 9]).is_ok());
        // One byte more does not fit.
        assert!(kv.set(rep(&b), "x".into(), vec![]).is_err());
        // Overwrite with a smaller value frees room.
        assert!(kv.set(rep(&b), "k".into(), vec![0; 1]).is_ok());
        assert!(kv.set(rep(&b), "x".into(), vec![]).is_ok());
        assert!(kv.delete(rep(&b), "k".into()).is_ok());
        assert_eq!(store.lock().used, 1);
    }

    #[test]
    fn list_keys_pages_and_one_bucket() {
        let store = ProcessStore::new(usize::MAX);
        let mut t = ResourceTable::new();
        let (mut kv, b) = open(&store as &dyn KvBackend, &mut t);
        assert!(matches!(kv.open("other".into()), Err(KvError::NoSuchStore)));
        let Ok(other) = kv.open("default".into()) else {
            panic!("open")
        };

        for i in 0..(LIST_KEYS_PAGE + 5) {
            assert!(kv.set(rep(&b), format!("{i:05}"), vec![]).is_ok());
        }
        // "" and "default" are the same bucket.
        assert!(matches!(kv.exists(rep(&other), "00000".into()), Ok(true)));

        let Ok(page) = kv.list_keys(rep(&b), None) else {
            panic!("list")
        };
        assert_eq!(page.keys.len(), LIST_KEYS_PAGE);
        let Ok(rest) = kv.list_keys(rep(&b), page.cursor) else {
            panic!("list")
        };
        assert_eq!(rest.keys.len(), 5);
        assert_eq!(rest.cursor, None);

        let Ok(past) = kv.list_keys(rep(&b), Some(u64::MAX)) else {
            panic!("list")
        };
        assert!(past.keys.is_empty());
    }
}
