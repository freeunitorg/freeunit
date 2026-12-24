//! MariaDB and MySQL.

use super::{Cell, Db, DbError, Out, Sql, P, TABLE, TIMEOUT};
use mysql::prelude::Queryable;
use mysql::{Error, Opts, OptsBuilder, Params, Value};

// UNIX_TIMESTAMP(NOW()) would depend on the time zone of the session, and
// go back an hour when summer time ends.
pub const NOW: &str = "(TIMESTAMPDIFF(MICROSECOND, '1970-01-01', \
     UTC_TIMESTAMP(3)) DIV 1000)";

pub const OVERWRITE: &str = "ON DUPLICATE KEY UPDATE v = VALUES(v), \
     expires = VALUES(expires)";

pub fn sql() -> Sql {
    let live = format!("(expires IS NULL OR expires > {NOW})");
    let dead = format!("expires <= {NOW}");
    let insert = format!(
        "INSERT INTO {TABLE} (k, v, expires) VALUES (?, ?, {NOW} + ?) \
         ON DUPLICATE KEY UPDATE"
    );
    Sql {
        get: format!("SELECT v FROM {TABLE} WHERE k = ? AND {live}"),
        set: format!("{insert} v = VALUES(v), expires = VALUES(expires)"),
        delete: format!("DELETE FROM {TABLE} WHERE k = ?"),
        // The assignments run from left to right, so "expires" goes last.
        set_if_absent: format!(
            "{insert} v = IF({dead}, VALUES(v), v), \
             expires = IF({dead}, VALUES(expires), expires)"
        ),
        compare_and_set: format!(
            "UPDATE {TABLE} SET v = ?, expires = {NOW} + ? \
             WHERE k = ? AND v = ? AND {live}"
        ),
        compare_and_delete: format!(
            "DELETE FROM {TABLE} WHERE k = ? AND v = ? AND {live}"
        ),
        // A value that is no number becomes NULL, which the column refuses.
        // LAST_INSERT_ID(x) gives x back in the answer to the statement;
        // MariaDB refuses an x above 2^63 - 1, so counters end there.
        increment: format!(
            "INSERT INTO {TABLE} (k, v) VALUES (?, ?) \
             ON DUPLICATE KEY UPDATE v = LAST_INSERT_ID(\
             IF({dead}, 0, IF(v REGEXP '^[0-9]{{1,20}}$', \
             CAST(v AS UNSIGNED), NULL)) + CAST(? AS UNSIGNED)), \
             expires = IF({dead}, NULL, expires)"
        ),
        list: format!(
            "SELECT id, k FROM {TABLE} WHERE k >= ? AND k < ? AND id > ? \
             AND {live} ORDER BY id LIMIT {}",
            crate::keyvalue::LIST_KEYS_PAGE
        ),
        delete_bucket: format!("DELETE FROM {TABLE} WHERE k >= ? AND k < ?"),
        sweep: format!(
            "DELETE FROM {TABLE} WHERE {dead} LIMIT {}",
            super::SWEEP_ROWS
        ),
    }
}

pub struct Conn(mysql::Conn);

impl From<Error> for DbError {
    fn from(e: Error) -> DbError {
        let (lost, again) = match &e {
            Error::MySqlError(e) => (
                // Shutdown, and a connection that was killed.
                matches!(e.code, 1053 | 1077 | 1927 | 3169),
                // Deadlock, and a row that changed since it was read.
                matches!(e.code, 1213 | 1020),
            ),
            Error::FromValueError(_) | Error::FromRowError(_) => (false, false),
            _ => (true, false),
        };
        // The driver gives a time-out only as text.
        let mesg = e.to_string();
        DbError {
            late: lost && mesg.contains("os error 11)"),
            mesg,
            lost,
            again,
        }
    }
}

impl Conn {
    pub fn open(url: &str) -> Result<Conn, DbError> {
        let opts =
            OptsBuilder::from_opts(Opts::from_url(url).map_err(|e| {
                DbError {
                    mesg: e.to_string(),
                    lost: false,
                    late: false,
                    again: false,
                }
            })?)
            .prefer_socket(false)
            .tcp_connect_timeout(Some(TIMEOUT))
            .read_timeout(Some(TIMEOUT))
            .write_timeout(Some(TIMEOUT))
            .stmt_cache_size(64)
            // Strict: a value that does not fit is an error, not cut short.
            .init(vec![
                "SET SESSION sql_mode = 'STRICT_ALL_TABLES'",
                "SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED",
            ]);
        let mut db = mysql::Conn::new(opts)?;
        // The key is the primary key on purpose.  With the number as the
        // primary key and a unique index on the key, a lock that many
        // workers take and release made 289 deadlocks in 2.5 seconds, and
        // none with this table.
        db.query_drop(format!(
            "CREATE TABLE IF NOT EXISTS {TABLE} (\
             id BIGINT NOT NULL AUTO_INCREMENT, \
             k VARBINARY({}) NOT NULL PRIMARY KEY, v LONGBLOB NOT NULL, \
             expires BIGINT, KEY (id), KEY (expires)) ENGINE = InnoDB",
            super::MAX_KEY
        ))?;
        Ok(Conn(db))
    }
}

impl Db for Conn {
    fn run(&mut self, sql: &str, params: &[P]) -> Result<Out, DbError> {
        let params: Vec<Value> = params
            .iter()
            .map(|p| match p {
                P::Bytes(b) => Value::Bytes(b.to_vec()),
                P::Text(s) => Value::Bytes(s.as_bytes().to_vec()),
                P::Int(Some(n)) => Value::Int(*n),
                P::Int(None) | P::Array(_) => Value::NULL,
            })
            .collect();
        let params = if params.is_empty() {
            Params::Empty
        } else {
            Params::Positional(params)
        };
        let rows: Vec<mysql::Row> = self.0.exec(sql, params)?;
        let matched = self
            .0
            .info_str()
            // An UPDATE counts only the rows that it changed, and setting
            // the same value again changes none.
            .strip_prefix("Rows matched: ")
            .and_then(|s| s.split_whitespace().next()?.parse().ok())
            .unwrap_or_else(|| self.0.affected_rows());
        Ok(Out {
            rows: rows
                .into_iter()
                .map(|r| {
                    r.unwrap()
                        .into_iter()
                        .map(|v| match v {
                            Value::Int(n) => Cell::Int(n),
                            Value::UInt(n) => Cell::Int(n as i64),
                            Value::Bytes(b) => Cell::Bytes(b),
                            _ => Cell::Null,
                        })
                        .collect()
                })
                .collect(),
            matched,
            last_id: self.0.last_insert_id(),
        })
    }

    fn check(&mut self) -> bool {
        self.0.ping().is_ok()
    }
}
