//! Host side of `wasi:keyvalue` (0.2.0-draft): one in-memory store per
//! worker process.
//!
//! The module makes a new `Store` and a new instance for each request, so
//! the guest loses all of its memory when a request ends.  This store lives
//! in the worker process instead, so a component can keep a cache between
//! requests for as long as the worker runs.
//!
//! Why not `wasmtime-wasi-keyvalue`: its in-memory backend copies the preset
//! data into each bucket on `open()`, and writes go to that copy only.  The
//! copy is dropped with the request's `Store`, so nothing survives between
//! requests -- which is the one thing this is for.
//!
//! Limits:
//! * The data is per worker process.  With more than one process, each one
//!   has its own store, and a restart or a reconfiguration empties it.
//! * `max_size` bounds the sum of bucket name, key and value bytes over all
//!   entries.  A write that does not fit fails with `error::other`; nothing
//!   is evicted.
//! * There is one bucket.  `open()` accepts only "" and "default" (the
//!   same bucket); any other identifier gives `no-such-store`.
//! * Only `store` and `batch` are linked.  `atomics` is not: with more than
//!   one process, each one has its own store, so an atomic counter would
//!   not count all requests.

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

use generated::wasi::keyvalue;

/// The default for "keyvalue": {"max_size"}, in bytes.
pub const DEFAULT_MAX_SIZE: usize = 16 * 1024 * 1024;

/// The most keys that one `list-keys` call returns.
const LIST_KEYS_PAGE: usize = 1000;

/// The store of one worker process, shared by all of its requests.
pub struct KvStore {
    inner: Mutex<Inner>,
}

struct Inner {
    /// Keyed by (bucket identifier, key).  A `BTreeMap` keeps the keys of
    /// one bucket next to each other and in a stable order, which is what
    /// lets `list-keys` page through them with a cursor.
    data: BTreeMap<(String, String), Vec<u8>>,
    /// Sum of `cost()` over `data`.
    used: usize,
    max_size: usize,
}

fn cost(bucket: &str, key: &str, value: &[u8]) -> usize {
    bucket.len() + key.len() + value.len()
}

impl KvStore {
    pub fn new(max_size: usize) -> KvStore {
        KvStore {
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
    fn get(&self, bucket: &str, key: String) -> Option<&Vec<u8>> {
        self.data.get(&(bucket.to_string(), key))
    }

    fn set(
        &mut self,
        bucket: &str,
        key: String,
        value: Vec<u8>,
    ) -> Result<(), KvError> {
        let new = cost(bucket, &key, &value);
        let k = (bucket.to_string(), key);
        let old = self.data.get(&k).map(|v| cost(&k.0, &k.1, v)).unwrap_or(0);

        let used = self.used - old + new;
        if used > self.max_size {
            return Err(KvError::Other(format!(
                "the keyvalue store is full ({} of {} bytes used)",
                self.used, self.max_size
            )));
        }

        self.data.insert(k, value);
        self.used = used;
        Ok(())
    }

    fn delete(&mut self, bucket: &str, key: String) {
        let k = (bucket.to_string(), key);
        if let Some(v) = self.data.remove(&k) {
            self.used -= cost(&k.0, &k.1, &v);
        }
    }
}

/// The resource behind a guest's `bucket` handle.  It holds only the name;
/// the data stays in `KvStore`.
pub struct KvBucket {
    name: String,
}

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

/// What one request sees: the shared store and its own resource table.
pub struct KvView<'a> {
    pub store: Option<&'a KvStore>,
    pub table: &'a mut ResourceTable,
}

impl KvView<'_> {
    fn store(&self) -> Result<&KvStore, KvError> {
        self.store.ok_or(KvError::AccessDenied)
    }

    fn bucket(&self, bucket: &Resource<KvBucket>) -> Result<String, KvError> {
        Ok(self.table.get(bucket)?.name.clone())
    }
}

impl keyvalue::store::Host for KvView<'_> {
    fn open(
        &mut self,
        identifier: String,
    ) -> Result<Resource<KvBucket>, KvError> {
        self.store()?;
        if !identifier.is_empty() && identifier != "default" {
            return Err(KvError::NoSuchStore);
        }
        Ok(self.table.push(KvBucket { name: String::new() })?)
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
        let name = self.bucket(&bucket)?;
        Ok(self.store()?.lock().get(&name, key).cloned())
    }

    fn set(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
        value: Vec<u8>,
    ) -> Result<(), KvError> {
        let name = self.bucket(&bucket)?;
        self.store()?.lock().set(&name, key, value)
    }

    fn delete(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
    ) -> Result<(), KvError> {
        let name = self.bucket(&bucket)?;
        self.store()?.lock().delete(&name, key);
        Ok(())
    }

    fn exists(
        &mut self,
        bucket: Resource<KvBucket>,
        key: String,
    ) -> Result<bool, KvError> {
        let name = self.bucket(&bucket)?;
        Ok(self.store()?.lock().get(&name, key).is_some())
    }

    fn list_keys(
        &mut self,
        bucket: Resource<KvBucket>,
        cursor: Option<u64>,
    ) -> Result<keyvalue::store::KeyResponse, KvError> {
        let name = self.bucket(&bucket)?;
        let inner = self.store()?.lock();

        // The cursor is the number of keys already returned.  It comes from
        // the guest, so a value past the end just gives an empty page.
        let skip = usize::try_from(cursor.unwrap_or(0)).unwrap_or(usize::MAX);

        let mut keys: Vec<String> = inner
            .data
            .range((name.clone(), String::new())..)
            .take_while(|((b, _), _)| *b == name)
            .skip(skip)
            .take(LIST_KEYS_PAGE + 1)
            .map(|((_, k), _)| k.clone())
            .collect();

        let cursor = if keys.len() > LIST_KEYS_PAGE {
            keys.truncate(LIST_KEYS_PAGE);
            Some(skip.saturating_add(LIST_KEYS_PAGE) as u64)
        } else {
            None
        };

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
        let name = self.bucket(&bucket)?;
        let inner = self.store()?.lock();
        Ok(keys
            .into_iter()
            .map(|k| inner.get(&name, k.clone()).map(|v| (k, v.clone())))
            .collect())
    }

    /// Not all-or-nothing: the batch interface is eventually consistent,
    /// so when the store fills up part way, the pairs before that one stay.
    fn set_many(
        &mut self,
        bucket: Resource<KvBucket>,
        key_values: Vec<(String, Vec<u8>)>,
    ) -> Result<(), KvError> {
        let name = self.bucket(&bucket)?;
        let mut inner = self.store()?.lock();
        for (k, v) in key_values {
            inner.set(&name, k, v)?;
        }
        Ok(())
    }

    fn delete_many(
        &mut self,
        bucket: Resource<KvBucket>,
        keys: Vec<String>,
    ) -> Result<(), KvError> {
        let name = self.bucket(&bucket)?;
        let mut inner = self.store()?.lock();
        for k in keys {
            inner.delete(&name, k);
        }
        Ok(())
    }
}

struct HasKv;

impl HasData for HasKv {
    type Data<'a> = KvView<'a>;
}

/// Link `wasi:keyvalue/{store,batch}`.
pub fn add_to_linker<T: Send + 'static>(
    linker: &mut Linker<T>,
    f: fn(&mut T) -> KvView<'_>,
) -> Result<()> {
    keyvalue::store::add_to_linker::<_, HasKv>(linker, f)?;
    keyvalue::batch::add_to_linker::<_, HasKv>(linker, f)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use keyvalue::store::{Host as _, HostBucket as _};

    fn open<'a>(
        store: &'a KvStore,
        table: &'a mut ResourceTable,
    ) -> (KvView<'a>, Resource<KvBucket>) {
        let mut kv = KvView {
            store: Some(store),
            table,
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
        let store = KvStore::new(1024);

        // First "request".
        let mut t1 = ResourceTable::new();
        let (mut kv, b) = open(&store, &mut t1);
        assert!(kv.set(rep(&b), "k".into(), b"v".to_vec()).is_ok());

        // Second "request": a new resource table, the same store.
        let mut t2 = ResourceTable::new();
        let (mut kv, b) = open(&store, &mut t2);
        match kv.get(rep(&b), "k".into()) {
            Ok(Some(v)) => assert_eq!(v, b"v"),
            _ => panic!("value lost"),
        }
    }

    #[test]
    fn max_size_is_enforced_and_freed() {
        let store = KvStore::new(10);
        let mut t = ResourceTable::new();
        let (mut kv, b) = open(&store, &mut t);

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
        let store = KvStore::new(usize::MAX);
        let mut t = ResourceTable::new();
        let (mut kv, b) = open(&store, &mut t);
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
