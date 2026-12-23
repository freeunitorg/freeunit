//! "keyvalue": {"scope": "redis"}: the data lives in a Redis or Valkey
//! server.  The host holds the connection; the guest has no network access
//! and sees only `wasi:keyvalue`.
//!
//! PROTOTYPE: one blocking TCP connection per worker, so a slow server
//! stops every request of that worker.  No AUTH, no TLS, no database
//! number, and no key prefix: two applications on one server share keys.

use super::{KvBackend, KvError};
use std::io::{BufRead, BufReader, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::sync::Mutex;
use std::time::Duration;

const TIMEOUT: Duration = Duration::from_secs(1);
/// The largest reply that is read.
const MAX_REPLY: usize = 64 * 1024 * 1024;

pub struct RedisStore {
    addr: String,
    conn: Mutex<Option<BufReader<TcpStream>>>,
}

enum Reply {
    Nil,
    Simple(Vec<u8>),
    Array(Vec<Reply>),
    Error(String),
}

fn invalid(what: &str) -> std::io::Error {
    std::io::Error::new(std::io::ErrorKind::InvalidData, what.to_string())
}

fn read_reply(
    r: &mut BufReader<TcpStream>,
    depth: u8,
) -> std::io::Result<Reply> {
    let mut line = Vec::new();
    r.read_until(b'\n', &mut line)?;
    let line = line
        .strip_suffix(b"\r\n")
        .filter(|l| !l.is_empty())
        .ok_or_else(|| invalid("short reply"))?;
    let (kind, rest) = (line[0], &line[1..]);
    let number = || {
        std::str::from_utf8(rest)
            .ok()
            .and_then(|s| s.parse::<i64>().ok())
            .ok_or_else(|| invalid("bad number"))
    };
    Ok(match kind {
        b'+' | b':' => Reply::Simple(rest.to_vec()),
        b'-' => Reply::Error(String::from_utf8_lossy(rest).into_owned()),
        b'$' => match usize::try_from(number()?) {
            Err(_) => Reply::Nil,
            Ok(n) if n <= MAX_REPLY => {
                let mut v = vec![0; n + 2];
                std::io::Read::read_exact(r, &mut v)?;
                v.truncate(n);
                Reply::Simple(v)
            }
            Ok(_) => return Err(invalid("reply too long")),
        },
        b'*' if depth < 2 => match usize::try_from(number()?) {
            Err(_) => Reply::Nil,
            Ok(n) if n <= MAX_REPLY / 16 => Reply::Array(
                (0..n)
                    .map(|_| read_reply(r, depth + 1))
                    .collect::<std::io::Result<_>>()?,
            ),
            Ok(_) => return Err(invalid("reply too long")),
        },
        _ => return Err(invalid("unknown reply")),
    })
}

impl RedisStore {
    pub fn new(addr: String) -> RedisStore {
        RedisStore {
            addr,
            conn: Mutex::new(None),
        }
    }

    fn connect(&self) -> std::io::Result<BufReader<TcpStream>> {
        let addr = self
            .addr
            .to_socket_addrs()?
            .next()
            .ok_or_else(|| invalid("no address"))?;
        let s = TcpStream::connect_timeout(&addr, TIMEOUT)?;
        s.set_read_timeout(Some(TIMEOUT))?;
        s.set_write_timeout(Some(TIMEOUT))?;
        s.set_nodelay(true)?;
        Ok(BufReader::new(s))
    }

    /// Send one command.  A failed connection is dropped and the next call
    /// makes a new one; the command is not sent twice, as INCRBY must not
    /// count twice.
    fn call(&self, args: &[&[u8]]) -> Result<Reply, KvError> {
        let mut req = format!("*{}\r\n", args.len()).into_bytes();
        for a in args {
            req.extend_from_slice(format!("${}\r\n", a.len()).as_bytes());
            req.extend_from_slice(a);
            req.extend_from_slice(b"\r\n");
        }
        let mut guard = match self.conn.lock() {
            Ok(g) => g,
            Err(e) => e.into_inner(),
        };
        let io = |e: std::io::Error| KvError::Other(format!("redis: {e}"));
        let mut conn = match guard.take() {
            Some(c) => c,
            None => self.connect().map_err(io)?,
        };
        conn.get_mut().write_all(&req).map_err(io)?;
        let reply = read_reply(&mut conn, 0).map_err(io)?;
        *guard = Some(conn);
        match reply {
            Reply::Error(e) => Err(KvError::Other(format!("redis: {e}"))),
            r => Ok(r),
        }
    }
}

fn unexpected() -> KvError {
    KvError::Other("redis: unexpected reply".into())
}

impl KvBackend for RedisStore {
    fn get(&self, key: &str) -> Result<Option<Vec<u8>>, KvError> {
        match self.call(&[b"GET", key.as_bytes()])? {
            Reply::Nil => Ok(None),
            Reply::Simple(v) => Ok(Some(v)),
            _ => Err(unexpected()),
        }
    }

    fn set(&self, key: &str, value: &[u8]) -> Result<(), KvError> {
        self.call(&[b"SET", key.as_bytes(), value]).map(drop)
    }

    fn set_with_ttl(
        &self,
        key: &str,
        value: &[u8],
        ttl_ms: u64,
    ) -> Result<(), KvError> {
        if ttl_ms == 0 {
            return self.delete(key);
        }
        let ttl = ttl_ms.to_string();
        self.call(&[b"SET", key.as_bytes(), value, b"PX", ttl.as_bytes()])
            .map(drop)
    }

    fn delete(&self, key: &str) -> Result<(), KvError> {
        self.call(&[b"DEL", key.as_bytes()]).map(drop)
    }

    fn list_keys(
        &self,
        cursor: u64,
    ) -> Result<(Vec<String>, Option<u64>), KvError> {
        let c = cursor.to_string();
        let Reply::Array(mut a) =
            self.call(&[b"SCAN", c.as_bytes(), b"COUNT", b"1000"])?
        else {
            return Err(unexpected());
        };
        let (Some(Reply::Array(keys)), Some(Reply::Simple(next))) =
            (a.pop(), a.pop())
        else {
            return Err(unexpected());
        };
        let keys = keys
            .into_iter()
            .filter_map(|k| match k {
                Reply::Simple(k) => {
                    Some(String::from_utf8_lossy(&k).into_owned())
                }
                _ => None,
            })
            .collect();
        let next = std::str::from_utf8(&next)
            .ok()
            .and_then(|s| s.parse::<u64>().ok())
            .ok_or_else(unexpected)?;
        Ok((keys, (next != 0).then_some(next)))
    }

    fn increment(&self, key: &str, delta: u64) -> Result<u64, KvError> {
        let d = delta.to_string();
        match self.call(&[b"INCRBY", key.as_bytes(), d.as_bytes()])? {
            Reply::Simple(v) => std::str::from_utf8(&v)
                .ok()
                .and_then(|s| s.parse().ok())
                .ok_or_else(unexpected),
            _ => Err(unexpected()),
        }
    }
}
