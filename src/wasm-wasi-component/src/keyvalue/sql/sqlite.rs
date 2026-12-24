//! SQLite: a file on this machine, one for all workers.  Write-ahead
//! logging lets readers go on while a worker writes.

use super::{Cell, Db, DbError, Out, Sql, P, TABLE, TIMEOUT};
use crate::keyvalue::{incremented, KvError};
use rusqlite::types::{Assign, ValueRef};
use rusqlite::{params_from_iter, Connection, TransactionBehavior};

pub const NOW: &str = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";

pub fn sql() -> Sql {
    let live = format!("(expires IS NULL OR expires > {NOW})");
    Sql {
        get: format!("SELECT v FROM {TABLE} WHERE k = ? AND {live}"),
        set: format!(
            "INSERT INTO {TABLE} (k, v, expires) VALUES (?, ?, {NOW} + ?) \
             ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
             expires = excluded.expires"
        ),
        delete: format!("DELETE FROM {TABLE} WHERE k = ?"),
        set_if_absent: format!(
            "INSERT INTO {TABLE} (k, v, expires) VALUES (?, ?, {NOW} + ?) \
             ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
             expires = excluded.expires WHERE {TABLE}.expires <= {NOW}"
        ),
        compare_and_set: format!(
            "UPDATE {TABLE} SET v = ?, expires = {NOW} + ? \
             WHERE k = ? AND v = ? AND {live}"
        ),
        compare_and_delete: format!(
            "DELETE FROM {TABLE} WHERE k = ? AND v = ? AND {live}"
        ),
        // Reads the counter with its expiry; see Conn::increment().
        increment: format!(
            "SELECT v, expires FROM {TABLE} WHERE k = ? AND {live}"
        ),
        list: format!(
            "SELECT id, k FROM {TABLE} WHERE k >= ? AND k < ? AND id > ? \
             AND {live} ORDER BY id LIMIT {}",
            crate::keyvalue::LIST_KEYS_PAGE
        ),
        delete_bucket: format!("DELETE FROM {TABLE} WHERE k >= ? AND k < ?"),
        sweep: format!(
            "DELETE FROM {TABLE} WHERE id IN (SELECT id FROM {TABLE} \
             WHERE expires <= {NOW} LIMIT {})",
            super::SWEEP_ROWS
        ),
    }
}

pub struct Conn(Connection);

impl From<rusqlite::Error> for DbError {
    fn from(e: rusqlite::Error) -> DbError {
        DbError {
            mesg: e.to_string(),
            lost: false,
            late: false,
            again: false,
        }
    }
}

impl Conn {
    pub fn open(path: &str) -> Result<Conn, DbError> {
        let db = Connection::open(path)?;
        db.busy_timeout(TIMEOUT)?;
        db.set_prepared_statement_cache_capacity(64);
        // With a write-ahead log, "normal" can lose the last writes when
        // the machine stops, never the file.
        db.query_row("PRAGMA journal_mode = WAL", [], |_| Ok(()))?;
        db.pragma_update(None, "synchronous", "NORMAL")?;
        db.execute_batch(&format!(
            "CREATE TABLE IF NOT EXISTS {TABLE} (\
             id INTEGER PRIMARY KEY, k BLOB NOT NULL UNIQUE, \
             v BLOB NOT NULL, expires INTEGER); \
             CREATE INDEX IF NOT EXISTS {TABLE}_expires ON {TABLE} (expires) \
             WHERE expires IS NOT NULL"
        ))?;
        Ok(Conn(db))
    }
}

impl rusqlite::ToSql for P<'_> {
    fn to_sql(&self, a: Assign) -> rusqlite::Result<()> {
        match self {
            P::Bytes(b) => ValueRef::Blob(b),
            P::Text(s) => ValueRef::Text(s.as_bytes()),
            P::Int(Some(n)) => ValueRef::Integer(*n),
            P::Int(None) | P::Array(_) => ValueRef::Null,
        }
        .to_sql(a)
    }
}

impl Db for Conn {
    fn run(&mut self, sql: &str, params: &[P]) -> Result<Out, DbError> {
        let mut stmt = self.0.prepare_cached(sql)?;
        let columns = stmt.column_count();
        let mut out = Out::default();
        if columns == 0 {
            out.matched = stmt.execute(params_from_iter(params))? as u64;
            return Ok(out);
        }
        let mut rows = stmt.query(params_from_iter(params))?;
        while let Some(row) = rows.next()? {
            let mut cells = Vec::with_capacity(columns);
            for i in 0..columns {
                cells.push(match row.get_ref(i)? {
                    ValueRef::Integer(n) => Cell::Int(n),
                    ValueRef::Blob(b) | ValueRef::Text(b) => {
                        Cell::Bytes(b.to_vec())
                    }
                    _ => Cell::Null,
                });
            }
            out.rows.push(cells);
        }
        Ok(out)
    }

    fn check(&mut self) -> bool {
        true
    }

    /// SQLite has no unsigned 64-bit number, so the sum is made here, under
    /// the write lock that "immediate" takes.
    fn increment(
        &mut self,
        sql: &Sql,
        key: &str,
        delta: u64,
    ) -> Result<Result<u64, KvError>, DbError> {
        let tx = self
            .0
            .transaction_with_behavior(TransactionBehavior::Immediate)?;
        let old: Option<(Vec<u8>, Option<i64>)> = {
            let mut stmt = tx.prepare_cached(&sql.increment)?;
            let mut rows = stmt.query([key.as_bytes()])?;
            match rows.next()? {
                Some(r) => Some((r.get(0)?, r.get(1)?)),
                None => None,
            }
        };
        let (value, expires) = match &old {
            Some((v, e)) => (Some(v.as_slice()), *e),
            None => (None, None),
        };
        let (n, bytes) = match incremented(value, delta) {
            Ok(r) => r,
            Err(e) => return Ok(Err(e)),
        };
        tx.prepare_cached(&format!(
            "INSERT INTO {TABLE} (k, v, expires) VALUES (?, ?, ?) \
             ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
             expires = excluded.expires"
        ))?
        .execute((key.as_bytes(), bytes, expires))?;
        tx.commit()?;
        Ok(Ok(n))
    }
}
