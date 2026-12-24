//! "keyvalue": {"scope": "sqlite" | "postgresql" | "mysql"}: the data lives
//! in one table of an SQL database.  Like "redis", the host holds the
//! connections and the guest sees only `wasi:keyvalue`.
//!
//! "server" is a file path for SQLite and a URL for the other two:
//! "postgresql://user:password@host:port/database",
//! "mysql://user:password@host:port/database".
//!
//! Every operation is one SQL statement in autocommit mode, so no
//! transaction, lock or setting is left on a connection between two
//! requests.  The one exception is `increment` in SQLite, which reads and
//! writes in one `BEGIN IMMEDIATE` transaction.
//!
//! Expiry uses the clock of the database, as several machines can use one.
//! An expired row counts as missing at once; the rows themselves are
//! deleted by a write, at most once a minute per worker.
//!
//! PROTOTYPE: no TLS, one fixed table name, and nothing bounds the size of
//! the table: "max_size" does not apply.

use super::{KvBackend, KvError};
use std::sync::{Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};

#[cfg(feature = "kv-mysql")]
mod mysql;
#[cfg(feature = "kv-postgresql")]
mod postgresql;
#[cfg(feature = "kv-sqlite")]
mod sqlite;

/// How long one connect or one statement may take.
const TIMEOUT: Duration = Duration::from_secs(1);
/// The most connections of one worker process.
const POOL: usize = 4;
/// A connection that was not used for this long is checked before a
/// statement that must not run twice.
const CHECK_AFTER: Duration = Duration::from_secs(1);
/// How often a worker deletes expired rows, and how many at once.
const SWEEP_EVERY: Duration = Duration::from_secs(60);
const SWEEP_ROWS: usize = 1000;
/// The longest key with its bucket name.  An index entry of PostgreSQL ends
/// at 2704 bytes, one of InnoDB at 3072.
const MAX_KEY: usize = 1024;
/// The most rows, and bytes of values, in one statement of a batch.
const BATCH_ROWS: usize = 256;
const BATCH_BYTES: usize = 4 * 1024 * 1024;
/// A TTL is cut to 100 years, which keeps the sum with the time in an i64.
const MAX_TTL: u64 = 100 * 365 * 86400 * 1000;
/// How often a statement that lost a deadlock is tried again.
const RETRIES: usize = 5;

/// A parameter of a statement.
enum P<'a> {
    Bytes(&'a [u8]),
    Text(&'a str),
    Int(Option<i64>),
    /// An array, PostgreSQL only.
    Array(Vec<&'a [u8]>),
}

/// A column of a row.
enum Cell {
    Null,
    Int(i64),
    Bytes(Vec<u8>),
}

#[derive(Default)]
struct Out {
    rows: Vec<Vec<Cell>>,
    /// The rows that the statement matched, also where it changed nothing.
    matched: u64,
    /// MySQL: the value of LAST_INSERT_ID().
    last_id: u64,
}

#[derive(Debug)]
struct DbError {
    mesg: String,
    /// The connection cannot be used again.
    lost: bool,
    /// The server did not answer in time.
    late: bool,
    /// The database rolled the statement back; it can run again.
    again: bool,
}

/// One connection.
trait Db: Send {
    fn run(&mut self, sql: &str, params: &[P]) -> Result<Out, DbError>;

    /// `true` if the server answers.
    fn check(&mut self) -> bool;

    /// `increment`, where one statement cannot do it.
    fn increment(
        &mut self,
        _sql: &Sql,
        _key: &str,
        _delta: u64,
    ) -> Result<Result<u64, KvError>, DbError> {
        Err(DbError {
            mesg: "not used".into(),
            lost: false,
            late: false,
            again: false,
        })
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Dialect {
    #[cfg(feature = "kv-sqlite")]
    Sqlite,
    #[cfg(feature = "kv-postgresql")]
    PostgreSql,
    #[cfg(feature = "kv-mysql")]
    MySql,
}

/// The statements of one dialect.  `list` and `delete_bucket` take the key
/// range of a bucket.
struct Sql {
    get: String,
    set: String,
    delete: String,
    set_if_absent: String,
    compare_and_set: String,
    compare_and_delete: String,
    increment: String,
    list: String,
    delete_bucket: String,
    sweep: String,
}

const TABLE: &str = "unit_keyvalue";

struct Idle {
    db: Box<dyn Db>,
    since: Instant,
}

struct Pool {
    idle: Vec<Idle>,
    /// Connections that exist, idle or in use.
    open: usize,
}

pub struct SqlStore {
    name: &'static str,
    server: String,
    dialect: Dialect,
    sql: Sql,
    pool: Mutex<Pool>,
    free: Condvar,
    swept: Mutex<Instant>,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    match m.lock() {
        Ok(g) => g,
        Err(e) => e.into_inner(),
    }
}

/// Run a call that waits for the network.  Other requests of this worker go
/// on meanwhile.
fn blocking<T>(f: impl FnOnce() -> T) -> T {
    match tokio::runtime::Handle::try_current() {
        Ok(_) => tokio::task::block_in_place(f),
        Err(_) => f(),
    }
}

fn ttl(ttl_ms: Option<u64>) -> P<'static> {
    P::Int(ttl_ms.map(|t| t.min(MAX_TTL) as i64))
}

/// The first key after every key that starts with `prefix`, which ends
/// with NUL.
fn end_of(prefix: &str) -> String {
    let mut s = prefix.trim_end_matches('\0').to_string();
    s.push('\u{1}');
    s
}

/// `n` rounded up, so that batches of any length need few statements.
fn padded(n: usize) -> usize {
    n.next_power_of_two().min(BATCH_ROWS)
}

fn placeholders(one: &str, n: usize) -> String {
    vec![one; n].join(",")
}

impl SqlStore {
    #[cfg(feature = "kv-sqlite")]
    pub fn sqlite(path: String) -> SqlStore {
        SqlStore::new("sqlite", path, Dialect::Sqlite, sqlite::sql())
    }

    #[cfg(feature = "kv-postgresql")]
    pub fn postgresql(url: String) -> SqlStore {
        SqlStore::new("postgresql", url, Dialect::PostgreSql, postgresql::sql())
    }

    #[cfg(feature = "kv-mysql")]
    pub fn mysql(url: String) -> SqlStore {
        SqlStore::new("mysql", url, Dialect::MySql, mysql::sql())
    }

    fn new(
        name: &'static str,
        server: String,
        dialect: Dialect,
        sql: Sql,
    ) -> SqlStore {
        SqlStore {
            name,
            server,
            dialect,
            sql,
            pool: Mutex::new(Pool {
                idle: Vec::new(),
                open: 0,
            }),
            free: Condvar::new(),
            swept: Mutex::new(Instant::now()),
        }
    }

    fn connect(&self) -> Result<Box<dyn Db>, DbError> {
        Ok(match self.dialect {
            #[cfg(feature = "kv-sqlite")]
            Dialect::Sqlite => Box::new(sqlite::Conn::open(&self.server)?),
            #[cfg(feature = "kv-postgresql")]
            Dialect::PostgreSql => {
                Box::new(postgresql::Conn::open(&self.server)?)
            }
            #[cfg(feature = "kv-mysql")]
            Dialect::MySql => Box::new(mysql::Conn::open(&self.server)?),
        })
    }

    /// An idle connection, or `None` when the caller may open a new one.
    fn take(&self) -> Result<Option<Idle>, DbError> {
        let mut pool = lock(&self.pool);
        let end = Instant::now() + TIMEOUT;
        loop {
            if let Some(i) = pool.idle.pop() {
                return Ok(Some(i));
            }
            if pool.open < POOL {
                pool.open += 1;
                return Ok(None);
            }
            let left = end.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return Err(DbError {
                    mesg: "every connection is busy".into(),
                    lost: false,
                    late: false,
                    again: false,
                });
            }
            pool = match self.free.wait_timeout(pool, left) {
                Ok((g, _)) => g,
                Err(e) => e.into_inner().0,
            };
        }
    }

    /// Give a connection back, or its place in the pool if it is lost.
    fn put(&self, db: Option<Box<dyn Db>>) {
        let mut pool = lock(&self.pool);
        match db {
            Some(db) => pool.idle.push(Idle {
                db,
                since: Instant::now(),
            }),
            None => pool.open -= 1,
        }
        drop(pool);
        self.free.notify_one();
    }

    fn close_idle(&self) {
        let mut pool = lock(&self.pool);
        let idle = std::mem::take(&mut pool.idle);
        pool.open -= idle.len();
        drop(pool);
        self.free.notify_all();
    }

    /// Run `f` on a connection.  `repeat` says that it may run twice, which
    /// is what happens when a connection that was idle turns out to be
    /// closed.  A step that must run once gets a connection that was used a
    /// moment ago or has just been checked.
    fn with<T>(
        &self,
        repeat: bool,
        mut f: impl FnMut(&mut dyn Db) -> Result<T, DbError>,
    ) -> Result<T, KvError> {
        let mut deadlocks = 0;
        let r = blocking(|| loop {
            let (mut db, reused) = match self.take()? {
                Some(mut i) => {
                    if !repeat
                        && i.since.elapsed() >= CHECK_AFTER
                        && !i.db.check()
                    {
                        drop(i);
                        self.put(None);
                        continue;
                    }
                    (i.db, true)
                }
                None => match self.connect() {
                    Ok(db) => (db, false),
                    Err(e) => {
                        self.put(None);
                        return Err(e);
                    }
                },
            };
            let r = f(db.as_mut());
            match r {
                Err(e) if e.lost => {
                    drop(db);
                    self.put(None);
                    // The others are older and will be no better.
                    self.close_idle();
                    if !repeat || !reused || e.late {
                        return Err(e);
                    }
                }
                Err(e) if e.again && deadlocks < RETRIES => {
                    self.put(Some(db));
                    // Not all of them at the same moment again.
                    let part = std::time::SystemTime::now()
                        .duration_since(std::time::UNIX_EPOCH)
                        .map_or(0, |t| u64::from(t.subsec_nanos()) % 1000);
                    std::thread::sleep(Duration::from_micros(
                        (500 + part) << deadlocks,
                    ));
                    deadlocks += 1;
                }
                r => {
                    self.put(Some(db));
                    return r;
                }
            }
        });
        r.map_err(|e| KvError::Other(format!("{}: {}", self.name, e.mesg)))
    }

    fn run(
        &self,
        repeat: bool,
        sql: &str,
        params: &[P],
    ) -> Result<Out, KvError> {
        self.with(repeat, |db| db.run(sql, params))
    }

    /// A write to a key: check the key, and now and then delete the expired
    /// rows, which nobody reads again.
    fn writing(&self, key: &str) -> Result<(), KvError> {
        if key.len() > MAX_KEY {
            return Err(KvError::Other(format!(
                "the key is longer than {MAX_KEY} bytes"
            )));
        }
        {
            let mut swept = lock(&self.swept);
            if swept.elapsed() < SWEEP_EVERY {
                return Ok(());
            }
            *swept = Instant::now();
        }
        self.sweep().map(drop)
    }

    fn sweep(&self) -> Result<u64, KvError> {
        Ok(self.run(true, &self.sql.sweep, &[])?.matched)
    }
}

/// The value in the first column of the only row.
fn value(out: Out) -> Option<Vec<u8>> {
    match out.rows.into_iter().next()?.into_iter().next()? {
        Cell::Bytes(v) => Some(v),
        _ => None,
    }
}

impl KvBackend for SqlStore {
    fn get(&self, key: &str) -> Result<Option<Vec<u8>>, KvError> {
        let out = self.run(true, &self.sql.get, &[P::Bytes(key.as_bytes())])?;
        Ok(value(out))
    }

    fn set(&self, key: &str, v: &[u8]) -> Result<(), KvError> {
        self.writing(key)?;
        let p = [P::Bytes(key.as_bytes()), P::Bytes(v), P::Int(None)];
        self.run(true, &self.sql.set, &p).map(drop)
    }

    fn set_with_ttl(
        &self,
        key: &str,
        v: &[u8],
        ttl_ms: u64,
    ) -> Result<(), KvError> {
        self.writing(key)?;
        let p = [P::Bytes(key.as_bytes()), P::Bytes(v), ttl(Some(ttl_ms))];
        self.run(true, &self.sql.set, &p).map(drop)
    }

    fn delete(&self, key: &str) -> Result<(), KvError> {
        self.run(true, &self.sql.delete, &[P::Bytes(key.as_bytes())])
            .map(drop)
    }

    fn set_if(
        &self,
        key: &str,
        expected: Option<&[u8]>,
        v: &[u8],
        ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        self.writing(key)?;
        let k = P::Bytes(key.as_bytes());
        let out = match expected {
            None => self.run(
                false,
                &self.sql.set_if_absent,
                &[k, P::Bytes(v), ttl(ttl_ms)],
            )?,
            Some(e) => self.run(
                false,
                &self.sql.compare_and_set,
                &[P::Bytes(v), ttl(ttl_ms), k, P::Bytes(e)],
            )?,
        };
        Ok(out.matched != 0)
    }

    fn delete_if(&self, key: &str, expected: &[u8]) -> Result<bool, KvError> {
        let out = self.run(
            false,
            &self.sql.compare_and_delete,
            &[P::Bytes(key.as_bytes()), P::Bytes(expected)],
        )?;
        Ok(out.matched != 0)
    }

    fn list_keys(
        &self,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        self.list_bucket("", cursor)
    }

    /// The cursor is the row number of the last key.  A row keeps its number
    /// while it exists, so a write between two calls moves no key.
    fn list_bucket(
        &self,
        prefix: &str,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        let Ok(cursor) = i64::try_from(cursor) else {
            return Ok((Vec::new(), None));
        };
        let end = if prefix.is_empty() {
            // No key in UTF-8 has this byte.
            vec![0xff]
        } else {
            end_of(prefix).into_bytes()
        };
        let p = [
            P::Bytes(prefix.as_bytes()),
            P::Bytes(&end),
            P::Int(Some(cursor)),
        ];
        let out = self.run(true, &self.sql.list, &p)?;
        let mut last = None;
        let mut keys = Vec::with_capacity(out.rows.len());
        for row in out.rows {
            if let [Cell::Int(id), Cell::Bytes(k)] = row.as_slice() {
                last = Some(*id as u64);
                keys.push(String::from_utf8_lossy(k).into_owned());
            }
        }
        let next = last.filter(|_| keys.len() == super::LIST_KEYS_PAGE);
        Ok((keys, next))
    }

    fn delete_bucket(&self, prefix: &str) -> Result<(), KvError> {
        let end = end_of(prefix);
        let p = [P::Bytes(prefix.as_bytes()), P::Bytes(end.as_bytes())];
        self.run(true, &self.sql.delete_bucket, &p).map(drop)
    }

    fn get_many(
        &self,
        keys: &[String],
    ) -> Result<Vec<Option<Vec<u8>>>, KvError> {
        let mut found = std::collections::HashMap::new();
        for part in keys.chunks(BATCH_ROWS) {
            let mut p: Vec<&[u8]> = part.iter().map(|k| k.as_bytes()).collect();
            let out = match self.dialect {
                #[cfg(feature = "kv-postgresql")]
                Dialect::PostgreSql => {
                    self.run(true, postgresql::GET_MANY, &[P::Array(p)])?
                }
                #[allow(unreachable_patterns)]
                _ => {
                    p.resize(padded(p.len()), p[0]);
                    let sql = format!(
                        "SELECT k, v FROM {TABLE} WHERE k IN ({}) \
                         AND (expires IS NULL OR expires > {})",
                        placeholders("?", p.len()),
                        self.now(),
                    );
                    let p: Vec<P> = p.into_iter().map(P::Bytes).collect();
                    self.run(true, &sql, &p)?
                }
            };
            for row in out.rows {
                let mut row = row.into_iter();
                if let (Some(Cell::Bytes(k)), Some(Cell::Bytes(v))) =
                    (row.next(), row.next())
                {
                    found.insert(k, v);
                }
            }
        }
        Ok(keys
            .iter()
            .map(|k| found.get(k.as_bytes()).cloned())
            .collect())
    }

    /// One statement for each part of the batch.  The rows go in the order
    /// of their keys, so two batches do not wait for each other in a circle.
    fn set_many(&self, pairs: &[(String, Vec<u8>)]) -> Result<(), KvError> {
        let mut last = std::collections::BTreeMap::new();
        for (k, v) in pairs {
            self.writing(k)?;
            last.insert(k.as_bytes(), v.as_slice());
        }
        let rows: Vec<(&[u8], &[u8])> = last.into_iter().collect();
        let mut rest = rows.as_slice();
        while !rest.is_empty() {
            let mut bytes = 0;
            let n = rest
                .iter()
                .take(BATCH_ROWS)
                .take_while(|(_, v)| {
                    bytes += v.len();
                    bytes <= BATCH_BYTES
                })
                .count()
                .max(1);
            let (part, tail) = rest.split_at(n);
            rest = tail;
            match self.dialect {
                #[cfg(feature = "kv-postgresql")]
                Dialect::PostgreSql => {
                    let p = [
                        P::Array(part.iter().map(|r| r.0).collect()),
                        P::Array(part.iter().map(|r| r.1).collect()),
                    ];
                    self.run(true, postgresql::SET_MANY, &p)?;
                }
                #[allow(unreachable_patterns)]
                _ => {
                    // Only whole statements of a few lengths, so that the
                    // cache of prepared statements can hold them all.
                    let mut part = part;
                    while !part.is_empty() {
                        let len = 1 << part.len().ilog2();
                        let (now, later) = part.split_at(len);
                        part = later;
                        let sql = format!(
                            "INSERT INTO {TABLE} (k, v) VALUES {} {}",
                            placeholders("(?,?)", len),
                            self.overwrite(),
                        );
                        let p: Vec<P> = now
                            .iter()
                            .flat_map(|r| [P::Bytes(r.0), P::Bytes(r.1)])
                            .collect();
                        self.run(true, &sql, &p)?;
                    }
                }
            }
        }
        Ok(())
    }

    fn delete_many(&self, keys: &[String]) -> Result<(), KvError> {
        for part in keys.chunks(BATCH_ROWS) {
            let mut p: Vec<&[u8]> = part.iter().map(|k| k.as_bytes()).collect();
            p.sort_unstable();
            match self.dialect {
                #[cfg(feature = "kv-postgresql")]
                Dialect::PostgreSql => {
                    self.run(true, postgresql::DELETE_MANY, &[P::Array(p)])?
                }
                #[allow(unreachable_patterns)]
                _ => {
                    p.resize(padded(p.len()), p[0]);
                    let sql = format!(
                        "DELETE FROM {TABLE} WHERE k IN ({})",
                        placeholders("?", p.len())
                    );
                    let p: Vec<P> = p.into_iter().map(P::Bytes).collect();
                    self.run(true, &sql, &p)?
                }
            };
        }
        Ok(())
    }

    fn increment(&self, key: &str, delta: u64) -> Result<u64, KvError> {
        self.writing(key)?;
        let invalid = || {
            KvError::Other(
                "the value is not a decimal u64, or the sum is too large"
                    .into(),
            )
        };
        let d = delta.to_string();
        let k = P::Bytes(key.as_bytes());
        match self.dialect {
            #[cfg(feature = "kv-sqlite")]
            Dialect::Sqlite => {
                self.with(false, |db| db.increment(&self.sql, key, delta))?
            }
            #[cfg(feature = "kv-postgresql")]
            Dialect::PostgreSql => {
                let p = [k, P::Text(&d)];
                value(self.run(false, &self.sql.increment, &p)?)
                    .and_then(|v| String::from_utf8(v).ok()?.parse().ok())
                    .ok_or_else(invalid)
            }
            #[cfg(feature = "kv-mysql")]
            Dialect::MySql => {
                let p = [k, P::Text(&d), P::Text(&d)];
                let out = self.run(false, &self.sql.increment, &p)?;
                // One row is an insert; an update counts as two, or none if
                // the value stays the same.
                Ok(if out.matched == 1 { delta } else { out.last_id })
            }
        }
    }
}

impl SqlStore {
    /// The time in milliseconds, in the words of the dialect.
    #[allow(unused)]
    fn now(&self) -> &'static str {
        match self.dialect {
            #[cfg(feature = "kv-sqlite")]
            Dialect::Sqlite => sqlite::NOW,
            #[cfg(feature = "kv-postgresql")]
            Dialect::PostgreSql => postgresql::NOW,
            #[cfg(feature = "kv-mysql")]
            Dialect::MySql => mysql::NOW,
        }
    }

    #[allow(unused)]
    fn overwrite(&self) -> &'static str {
        match self.dialect {
            #[cfg(feature = "kv-mysql")]
            Dialect::MySql => mysql::OVERWRITE,
            #[allow(unreachable_patterns)]
            _ => {
                "ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
                 expires = excluded.expires"
            }
        }
    }
}

#[cfg(all(
    test,
    feature = "kv-sqlite",
    feature = "kv-postgresql",
    feature = "kv-mysql"
))]
mod tests {
    use super::*;

    /// Expired rows leave the table, a part at a time, and the others stay.
    #[test]
    fn sweep_deletes_expired_rows() {
        type New = fn(String) -> SqlStore;
        let all: [(&str, New); 3] = [
            ("KV_SQLITE", SqlStore::sqlite),
            ("KV_POSTGRESQL", SqlStore::postgresql),
            ("KV_MYSQL", SqlStore::mysql),
        ];
        for (var, new) in all {
            let Ok(server) = std::env::var(var) else {
                eprintln!("skipped, no {var}");
                continue;
            };
            let s = new(server);
            // What other checks have left.
            while s.sweep().unwrap_or(0) != 0 {}
            assert!(s.set("sweep\0stays", b"1").is_ok());
            assert!(s.set_with_ttl("sweep\0later", b"1", 60_000).is_ok());
            for i in 0..SWEEP_ROWS + 50 {
                let k = format!("sweep\0{i}");
                assert!(s.set_with_ttl(&k, b"1", 0).is_ok(), "{var}");
            }
            let mut n = Vec::new();
            loop {
                match s.sweep() {
                    Ok(0) => break,
                    Ok(some) => n.push(some),
                    Err(KvError::Other(e)) => panic!("{var}: {e}"),
                    Err(_) => panic!("{var}"),
                }
            }
            // Another check may add a few.
            assert_eq!(n[0], SWEEP_ROWS as u64, "{var}");
            assert!((50..80).contains(&n[1]), "{var}: {n:?}");
            assert!(matches!(s.exists("sweep\0stays"), Ok(true)), "{var}");
            assert!(matches!(s.exists("sweep\0later"), Ok(true)), "{var}");
        }
    }
}
