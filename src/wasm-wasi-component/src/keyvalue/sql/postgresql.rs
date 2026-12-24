//! PostgreSQL.  Each connection has a runtime of its own on the calling
//! thread, as in the `postgres` crate, and a time limit for each statement,
//! which that crate does not have.

use super::{Cell, Db, DbError, Out, Sql, P, TABLE, TIMEOUT};
use std::collections::HashMap;
use std::future::Future;
use std::pin::Pin;
use std::str::FromStr;
use std::task::Poll;
use tokio_postgres::error::SqlState;
use tokio_postgres::types::{ToSql, Type};
use tokio_postgres::{Client, Config, NoTls, Statement};

// Not clock_timestamp(): an index serves a comparison with a value that
// stays the same during the statement.
pub const NOW: &str =
    "(extract(epoch FROM statement_timestamp()) * 1000)::bigint";

pub const GET_MANY: &str = "SELECT k, v FROM unit_keyvalue \
     WHERE k = ANY($1::bytea[]) AND (expires IS NULL OR expires > \
     (extract(epoch FROM statement_timestamp()) * 1000)::bigint)";

pub const SET_MANY: &str = "INSERT INTO unit_keyvalue (k, v) \
     SELECT * FROM unnest($1::bytea[], $2::bytea[]) \
     ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
     expires = excluded.expires";

pub const DELETE_MANY: &str = "DELETE FROM unit_keyvalue WHERE id IN \
     (SELECT id FROM unit_keyvalue WHERE k = ANY($1::bytea[]) \
     ORDER BY k FOR UPDATE)";

pub fn sql() -> Sql {
    let live = format!("(expires IS NULL OR expires > {NOW})");
    let dead = format!("{TABLE}.expires <= {NOW}");
    Sql {
        get: format!("SELECT v FROM {TABLE} WHERE k = $1 AND {live}"),
        set: format!(
            "INSERT INTO {TABLE} (k, v, expires) \
             VALUES ($1, $2, {NOW} + $3::bigint) \
             ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
             expires = excluded.expires"
        ),
        delete: format!("DELETE FROM {TABLE} WHERE k = $1"),
        set_if_absent: format!(
            "INSERT INTO {TABLE} (k, v, expires) \
             VALUES ($1, $2, {NOW} + $3::bigint) \
             ON CONFLICT (k) DO UPDATE SET v = excluded.v, \
             expires = excluded.expires WHERE {dead}"
        ),
        compare_and_set: format!(
            "UPDATE {TABLE} SET v = $1, expires = {NOW} + $2::bigint \
             WHERE k = $3 AND v = $4 AND {live}"
        ),
        compare_and_delete: format!(
            "DELETE FROM {TABLE} WHERE k = $1 AND v = $2 AND {live}"
        ),
        // No row comes back when the value is not a number or the sum does
        // not fit in a u64.
        increment: format!(
            "INSERT INTO {TABLE} (k, v) \
             VALUES ($1, convert_to($2::text, 'UTF8')) \
             ON CONFLICT (k) DO UPDATE SET \
             v = CASE WHEN {dead} THEN excluded.v ELSE \
             convert_to((convert_from({TABLE}.v, 'UTF8')::numeric \
             + $2::text::numeric)::text, 'UTF8') END, \
             expires = CASE WHEN {dead} THEN NULL ELSE {TABLE}.expires END \
             WHERE {dead} OR CASE \
             WHEN encode({TABLE}.v, 'escape') ~ '^[0-9]{{1,20}}$' \
             THEN convert_from({TABLE}.v, 'UTF8')::numeric \
             + $2::text::numeric <= 18446744073709551615 ELSE false END \
             RETURNING v"
        ),
        list: format!(
            "SELECT id, k FROM {TABLE} WHERE k >= $1 AND k < $2 \
             AND id > $3 AND {live} ORDER BY id LIMIT {}",
            crate::keyvalue::LIST_KEYS_PAGE
        ),
        delete_bucket: format!("DELETE FROM {TABLE} WHERE k >= $1 AND k < $2"),
        sweep: format!(
            "DELETE FROM {TABLE} WHERE id IN (SELECT id FROM {TABLE} \
             WHERE expires <= {NOW} LIMIT {} FOR UPDATE SKIP LOCKED)",
            super::SWEEP_ROWS
        ),
    }
}

/// CREATE ... IF NOT EXISTS can still fail when two sessions run it at the
/// same moment, so the workers take turns.  A simple query with several
/// statements is one transaction, and the lock ends with it.
const CREATE: &str = "SELECT pg_advisory_xact_lock(1970171243); \
     CREATE TABLE IF NOT EXISTS unit_keyvalue (\
     id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, \
     k bytea NOT NULL UNIQUE, v bytea NOT NULL, expires bigint); \
     CREATE INDEX IF NOT EXISTS unit_keyvalue_expires \
     ON unit_keyvalue (expires) WHERE expires IS NOT NULL";

/// What reads and writes the socket.  `None` once it is closed: a future
/// that has ended must not be polled again.
type Socket = Option<Pin<Box<dyn Future<Output = ()> + Send>>>;

pub struct Conn {
    // Dropped in this order: the runtime goes last.
    statements: HashMap<String, Statement>,
    client: Client,
    socket: Socket,
    rt: tokio::runtime::Runtime,
}

fn failed(mesg: impl Into<String>, late: bool) -> DbError {
    DbError {
        mesg: mesg.into(),
        lost: true,
        late,
        again: false,
    }
}

impl From<tokio_postgres::Error> for DbError {
    fn from(e: tokio_postgres::Error) -> DbError {
        let again = matches!(
            e.code(),
            Some(&SqlState::T_R_DEADLOCK_DETECTED)
                | Some(&SqlState::T_R_SERIALIZATION_FAILURE)
        );
        // The message of `Error` alone is only "db error".
        let mesg = match e.as_db_error() {
            Some(d) => format!("{} ({})", d.message(), d.code().code()),
            None => e.to_string(),
        };
        let gone = e.as_db_error().is_some_and(|d| {
            matches!(d.severity(), "FATAL" | "PANIC")
                || d.code().code().starts_with("57P")
        });
        DbError {
            mesg,
            lost: gone || e.as_db_error().is_none(),
            late: false,
            again,
        }
    }
}

/// Drive the connection while waiting for `f`, for at most `TIMEOUT`.
async fn drive<T>(
    socket: &mut Socket,
    f: impl Future<Output = Result<T, tokio_postgres::Error>>,
) -> Result<T, DbError> {
    let mut f = std::pin::pin!(f);
    let both = std::future::poll_fn(|cx| {
        // The socket first, as it is what makes an answer ready, and again
        // after `f`, to send what `f` has just queued.
        for _ in 0..2 {
            if socket
                .as_mut()
                .is_some_and(|s| s.as_mut().poll(cx).is_ready())
            {
                *socket = None;
            }
            if let Poll::Ready(r) = f.as_mut().poll(cx) {
                return Poll::Ready(r.map_err(DbError::from));
            }
            if socket.is_none() {
                return Poll::Ready(Err(failed("closed", false)));
            }
        }
        Poll::Pending
    });
    match tokio::time::timeout(TIMEOUT, both).await {
        Ok(r) => r,
        Err(_) => Err(failed("no answer in time", true)),
    }
}

impl Conn {
    pub fn open(url: &str) -> Result<Conn, DbError> {
        let mut config = Config::from_str(url)?;
        config
            .connect_timeout(TIMEOUT)
            .application_name("unit keyvalue");
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .map_err(|e| failed(e.to_string(), false))?;
        let (client, connection) = rt.block_on(async {
            tokio::time::timeout(TIMEOUT, config.connect(NoTls))
                .await
                .map_err(|_| failed("no connection in time", true))?
                .map_err(DbError::from)
        })?;
        let mut conn = Conn {
            statements: HashMap::new(),
            client,
            // An error shows up in the statement that waits for it.
            socket: Some(Box::pin(async { drop(connection.await) })),
            rt,
        };
        let there =
            conn.run("SELECT to_regclass('unit_keyvalue')::text::bytea", &[])?;
        if !matches!(there.rows[0][0], Cell::Bytes(_)) {
            let Conn {
                client, socket, rt, ..
            } = &mut conn;
            rt.block_on(drive(socket, client.batch_execute(CREATE)))?;
        }
        Ok(conn)
    }
}

impl Db for Conn {
    fn run(&mut self, sql: &str, params: &[P]) -> Result<Out, DbError> {
        let Conn {
            statements,
            client,
            socket,
            rt,
        } = self;
        let stmt = match statements.get(sql) {
            Some(s) => s.clone(),
            None => {
                let s = rt.block_on(drive(socket, client.prepare(sql)))?;
                statements.insert(sql.to_string(), s.clone());
                s
            }
        };
        let params: Vec<&(dyn ToSql + Sync)> = params
            .iter()
            .map(|p| match p {
                P::Bytes(b) => b as &(dyn ToSql + Sync),
                P::Text(s) => s,
                P::Int(n) => n,
                P::Array(a) => a,
            })
            .collect();
        let mut out = Out::default();
        if stmt.columns().is_empty() {
            out.matched =
                rt.block_on(drive(socket, client.execute(&stmt, &params)))?;
            return Ok(out);
        }
        let rows = rt.block_on(drive(socket, client.query(&stmt, &params)))?;
        for row in rows {
            let mut cells = Vec::with_capacity(row.len());
            for (i, column) in row.columns().iter().enumerate() {
                cells.push(if *column.type_() == Type::INT8 {
                    row.try_get::<_, Option<i64>>(i)?
                        .map_or(Cell::Null, Cell::Int)
                } else {
                    row.try_get::<_, Option<Vec<u8>>>(i)?
                        .map_or(Cell::Null, Cell::Bytes)
                });
            }
            out.rows.push(cells);
        }
        Ok(out)
    }

    fn check(&mut self) -> bool {
        self.rt
            .block_on(drive(&mut self.socket, self.client.simple_query("")))
            .is_ok()
    }
}
