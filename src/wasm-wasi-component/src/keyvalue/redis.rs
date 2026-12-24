//! "keyvalue": {"scope": "redis"}: the data lives in a Redis or Valkey
//! server.  The host holds the connection; the guest has no network access
//! and sees only `wasi:keyvalue`.
//!
//! "server" is "host:port" or "unix:/path"; "password" is sent with AUTH.
//!
//! PROTOTYPE: one blocking connection per worker, so a slow server stops
//! every request of that worker.  No TLS (the module has no TLS stack), no
//! database number, and no key prefix: two applications on one server share
//! keys.

use super::{KvBackend, KvError};
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpStream, ToSocketAddrs};
use std::os::unix::net::UnixStream;
use std::sync::Mutex;
use std::time::Duration;

const TIMEOUT: Duration = Duration::from_secs(1);
/// The largest reply that is read.
const MAX_REPLY: usize = 64 * 1024 * 1024;

trait Stream: std::io::Read + Write + Send {
    fn set_nonblocking(&self, on: bool) -> std::io::Result<()>;
}

impl Stream for TcpStream {
    fn set_nonblocking(&self, on: bool) -> std::io::Result<()> {
        TcpStream::set_nonblocking(self, on)
    }
}

impl Stream for UnixStream {
    fn set_nonblocking(&self, on: bool) -> std::io::Result<()> {
        UnixStream::set_nonblocking(self, on)
    }
}

type Conn = BufReader<Box<dyn Stream>>;

pub struct RedisStore {
    addr: String,
    password: Option<String>,
    conn: Mutex<Option<Conn>>,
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

/// Whether a kept connection can take the next command.  A server that was
/// restarted or that drops idle clients has closed its end, and that shows
/// here without sending anything.  No reply is due, so bytes to read mean
/// the connection is out of step.
fn usable(conn: &mut Conn) -> bool {
    if !conn.buffer().is_empty()
        || conn.get_ref().set_nonblocking(true).is_err()
    {
        return false;
    }
    let idle = matches!(
        conn.get_mut().read(&mut [0]),
        Err(e) if e.kind() == std::io::ErrorKind::WouldBlock
    );
    idle && conn.get_ref().set_nonblocking(false).is_ok()
}

/// Write one command and read its reply.
fn exchange(conn: &mut Conn, args: &[&[u8]]) -> std::io::Result<Reply> {
    let mut req = format!("*{}\r\n", args.len()).into_bytes();
    for a in args {
        req.extend_from_slice(format!("${}\r\n", a.len()).as_bytes());
        req.extend_from_slice(a);
        req.extend_from_slice(b"\r\n");
    }
    conn.get_mut().write_all(&req)?;
    read_reply(conn, 0)
}

fn read_reply(r: &mut Conn, depth: u8) -> std::io::Result<Reply> {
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
                r.read_exact(&mut v)?;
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
    pub fn new(addr: String, password: Option<String>) -> RedisStore {
        RedisStore {
            addr,
            password,
            conn: Mutex::new(None),
        }
    }

    fn open(&self) -> std::io::Result<Box<dyn Stream>> {
        if let Some(path) = self.addr.strip_prefix("unix:") {
            let s = UnixStream::connect(path)?;
            s.set_read_timeout(Some(TIMEOUT))?;
            s.set_write_timeout(Some(TIMEOUT))?;
            return Ok(Box::new(s));
        }
        let addr = self
            .addr
            .to_socket_addrs()?
            .next()
            .ok_or_else(|| invalid("no address"))?;
        let s = TcpStream::connect_timeout(&addr, TIMEOUT)?;
        s.set_read_timeout(Some(TIMEOUT))?;
        s.set_write_timeout(Some(TIMEOUT))?;
        s.set_nodelay(true)?;
        Ok(Box::new(s))
    }

    fn connect(&self) -> std::io::Result<Conn> {
        let mut conn = BufReader::new(self.open()?);
        if let Some(p) = &self.password {
            if let Reply::Error(e) =
                exchange(&mut conn, &[b"AUTH", p.as_bytes()])?
            {
                return Err(invalid(&e));
            }
        }
        Ok(conn)
    }

    /// Send one command.  A kept connection that the server has closed is
    /// replaced first.  A connection that fails during a command is dropped
    /// and the next call makes a new one; the command is not sent twice, as
    /// INCRBY must not count twice.
    fn call(&self, args: &[&[u8]]) -> Result<Reply, KvError> {
        let mut guard = match self.conn.lock() {
            Ok(g) => g,
            Err(e) => e.into_inner(),
        };
        let io = |e: std::io::Error| KvError::Other(format!("redis: {e}"));
        let mut conn =
            match guard.take().and_then(|mut c| usable(&mut c).then_some(c)) {
                Some(c) => c,
                None => self.connect().map_err(io)?,
            };
        let reply = exchange(&mut conn, args).map_err(io)?;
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

    fn set_if(
        &self,
        key: &str,
        expected: Option<&[u8]>,
        value: &[u8],
        ttl_ms: Option<u64>,
    ) -> Result<bool, KvError> {
        // A script runs as one step.  "PX 0" is an error in Redis, and a
        // value that expires at once is the same as none.
        let ttl = ttl_ms.map(|t| t.max(1).to_string());
        let ttl = ttl.as_deref().unwrap_or("").as_bytes();
        let k = key.as_bytes();
        let set: &[u8] = b"local t = ARGV[2] ~= '' \
            local ok; if t then ok = redis.call('SET', KEYS[1], ARGV[1], \
            'PX', ARGV[2]) else ok = redis.call('SET', KEYS[1], ARGV[1]) end";
        let mut script = match expected {
            None => b"if redis.call('EXISTS', KEYS[1]) == 1 then return 0 \
                      end "
                .to_vec(),
            Some(_) => b"if redis.call('GET', KEYS[1]) ~= ARGV[3] then \
                         return 0 end "
                .to_vec(),
        };
        script.extend_from_slice(set);
        script.extend_from_slice(b" return 1");
        let expected = expected.unwrap_or(b"");
        let reply =
            self.call(&[b"EVAL", &script, b"1", k, value, ttl, expected])?;
        Ok(matches!(reply, Reply::Simple(v) if v == b"1"))
    }

    fn delete_if(&self, key: &str, expected: &[u8]) -> Result<bool, KvError> {
        let script: &[u8] = b"if redis.call('GET', KEYS[1]) ~= ARGV[1] then \
            return 0 end return redis.call('DEL', KEYS[1])";
        let reply =
            self.call(&[b"EVAL", script, b"1", key.as_bytes(), expected])?;
        Ok(matches!(reply, Reply::Simple(v) if v == b"1"))
    }

    /// One command for the whole batch.
    fn get_many(
        &self,
        keys: &[String],
    ) -> Result<Vec<Option<Vec<u8>>>, KvError> {
        if keys.is_empty() {
            return Ok(Vec::new());
        }
        let mut args: Vec<&[u8]> = vec![b"MGET"];
        args.extend(keys.iter().map(|k| k.as_bytes()));
        match self.call(&args)? {
            Reply::Array(a) if a.len() == keys.len() => Ok(a
                .into_iter()
                .map(|v| match v {
                    Reply::Simple(v) => Some(v),
                    _ => None,
                })
                .collect()),
            _ => Err(unexpected()),
        }
    }

    fn set_many(&self, pairs: &[(String, Vec<u8>)]) -> Result<(), KvError> {
        if pairs.is_empty() {
            return Ok(());
        }
        let mut args: Vec<&[u8]> = vec![b"MSET"];
        for (k, v) in pairs {
            args.extend([k.as_bytes(), v.as_slice()]);
        }
        self.call(&args).map(drop)
    }

    fn delete_many(&self, keys: &[String]) -> Result<(), KvError> {
        if keys.is_empty() {
            return Ok(());
        }
        let mut args: Vec<&[u8]> = vec![b"DEL"];
        args.extend(keys.iter().map(|k| k.as_bytes()));
        self.call(&args).map(drop)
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

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;

    /// A server that answers one command on each connection, then closes it,
    /// as a restart or an idle timeout does.
    #[test]
    fn a_connection_closed_between_commands_is_not_an_error() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap().to_string();
        let (closed, wait) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            for conn in listener.incoming() {
                let mut conn = conn.unwrap();
                let mut buf = [0; 256];
                if conn.read(&mut buf).unwrap() > 0 {
                    conn.write_all(b":1\r\n").unwrap();
                }
                drop(conn);
                closed.send(()).unwrap();
            }
        });

        let store = RedisStore::new(addr, None);
        for _ in 0..3 {
            assert!(matches!(store.increment("k", 1), Ok(1)));
            wait.recv().unwrap();
        }
    }
}
