//! A blocking HTTP/1.1 client for one request per connection.
//!
//! unitctl sends one request at a time, to the control API or to the Docker
//! daemon, and waits for the answer.  It needs no pool, no executor and no
//! second request on a connection.  Every request says "Connection: close",
//! so the body of a response ends where its framing says or where the peer
//! closes the connection.
//!
//! The response head is parsed by httparse.  The body is framed by chunked
//! transfer coding, by Content-Length or by the end of the connection, in that
//! order of precedence (RFC 9112, section 6.3).

use std::io::{self, BufRead, BufReader, Chain, Cursor, Read, Write};

/// The longest response head this client accepts.  The control API and the
/// Docker daemon send a few hundred bytes.
const MAX_HEAD_SIZE: usize = 64 * 1024;

/// The most header fields this client accepts in one response head.
const MAX_HEADERS: usize = 100;

/// The longest chunk-size line or trailer line this client accepts.
const MAX_LINE_SIZE: usize = 4096;

/// The most bytes reserved up front for a body.  Content-Length is the peer's
/// word, so a larger body grows the buffer as it arrives.
const MAX_RESERVE: usize = 1024 * 1024;

fn invalid_data(message: String) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

/// The parts of a request this client writes.
pub struct Request<'a> {
    pub method: &'a str,
    /// The request target: an absolute path with an optional query.
    pub target: &'a str,
    /// The value of the Host header.
    pub host: &'a str,
    /// Header fields to send in addition to Host, Content-Length and
    /// Connection.
    pub headers: &'a [(&'a str, &'a str)],
    pub body: &'a [u8],
}

/// Writes a request with its body and flushes it.
///
/// The request carries "Content-Length" even when the body is empty, as the
/// hyper client unitctl used before did, and "Connection: close".
pub fn write_request<W: Write>(writer: &mut W, request: &Request) -> io::Result<()> {
    for (what, value) in [
        ("method", request.method),
        ("target", request.target),
        ("host", request.host),
    ] {
        if value.is_empty() || value.bytes().any(|byte| byte.is_ascii_control() || byte == b' ') {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("invalid request {}: {:?}", what, value),
            ));
        }
    }

    let mut head = format!(
        "{} {} HTTP/1.1\r\nHost: {}\r\n",
        request.method, request.target, request.host
    );

    for (name, value) in request.headers {
        if value.bytes().any(|byte| byte == b'\r' || byte == b'\n') {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("invalid value of request header {}: {:?}", name, value),
            ));
        }
        head.push_str(&format!("{}: {}\r\n", name, value));
    }

    head.push_str(&format!(
        "Content-Length: {}\r\nConnection: close\r\n\r\n",
        request.body.len()
    ));

    let mut message = head.into_bytes();
    message.extend_from_slice(request.body);
    writer.write_all(&message)?;
    writer.flush()
}

/// How the body of a response is delimited.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Framing {
    None,
    Length(u64),
    Chunked,
    Eof,
}

/// A response whose head has been read.  Its body is read through `body`.
pub struct Response<R: Read> {
    pub status: u16,
    pub body: Body<Chain<Cursor<Vec<u8>>, R>>,
}

impl<R: Read> Response<R> {
    /// Reads the whole body.
    pub fn into_body_bytes(mut self, length_hint: usize) -> io::Result<Vec<u8>> {
        let mut body = Vec::with_capacity(length_hint.min(MAX_RESERVE));
        self.body.read_to_end(&mut body)?;
        Ok(body)
    }

    /// The number of body bytes the head announced, if it announced one.
    pub fn content_length(&self) -> Option<u64> {
        match self.body.state {
            State::Length { remaining } => Some(remaining),
            _ => None,
        }
    }
}

/// Reads a response head from `reader` and returns the response, ready for
/// its body to be read.
///
/// An interim 1xx response is skipped.  `method` is the method of the
/// request: the response to a HEAD has no body, whatever its head says.
pub fn read_response<R: Read>(mut reader: R, method: &str) -> io::Result<Response<R>> {
    let mut buffer: Vec<u8> = Vec::with_capacity(1024);

    loop {
        let (status, framing, head_length) = loop {
            if let Some(parsed) = parse_head(&buffer, method)? {
                break parsed;
            }

            if buffer.len() >= MAX_HEAD_SIZE {
                return Err(invalid_data(format!(
                    "the response head is longer than {} bytes",
                    MAX_HEAD_SIZE
                )));
            }

            let mut chunk = [0u8; 4096];
            let read = reader.read(&mut chunk)?;
            if read == 0 {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    if buffer.is_empty() {
                        "the connection was closed before a response was received".to_string()
                    } else {
                        "the connection was closed in the middle of the response head".to_string()
                    },
                ));
            }
            buffer.extend_from_slice(&chunk[..read]);
        };

        let rest = buffer.split_off(head_length);

        // 101 switches protocols, which this client never asks for.  Every
        // other 1xx is an interim response, and the final one follows it.
        if (100..200).contains(&status) && status != 101 {
            buffer = rest;
            continue;
        }

        let state = match framing {
            Framing::None => State::Done,
            Framing::Length(0) => State::Done,
            Framing::Length(remaining) => State::Length { remaining },
            Framing::Chunked => State::ChunkSize,
            Framing::Eof => State::Eof,
        };

        return Ok(Response {
            status,
            body: Body {
                source: BufReader::new(Cursor::new(rest).chain(reader)),
                state,
            },
        });
    }
}

/// Parses a response head.  Returns the status, the framing of the body and
/// the length of the head, or None if the head is not complete yet.
fn parse_head(buffer: &[u8], method: &str) -> io::Result<Option<(u16, Framing, usize)>> {
    let mut headers = [httparse::EMPTY_HEADER; MAX_HEADERS];
    let mut response = httparse::Response::new(&mut headers);

    let head_length = match response.parse(buffer) {
        Ok(httparse::Status::Complete(length)) => length,
        Ok(httparse::Status::Partial) => return Ok(None),
        Err(error) => return Err(invalid_data(format!("invalid response head: {}", error))),
    };

    let status = response.code.unwrap_or_default();

    let mut chunked = false;
    let mut transfer_encoding = false;
    let mut length: Option<u64> = None;

    for header in response.headers.iter() {
        if header.name.eq_ignore_ascii_case("transfer-encoding") {
            transfer_encoding = true;
            // The last coding is the one that frames the message.
            chunked = header
                .value
                .rsplit(|&byte| byte == b',')
                .next()
                .map(|coding| coding.trim_ascii().eq_ignore_ascii_case(b"chunked"))
                .unwrap_or(false);
        } else if header.name.eq_ignore_ascii_case("content-length") {
            let value = std::str::from_utf8(header.value)
                .ok()
                .map(str::trim)
                .filter(|text| !text.is_empty() && text.bytes().all(|byte| byte.is_ascii_digit()))
                .and_then(|text| text.parse::<u64>().ok())
                .ok_or_else(|| {
                    invalid_data(format!(
                        "invalid Content-Length: {:?}",
                        String::from_utf8_lossy(header.value)
                    ))
                })?;

            if length.is_some_and(|known| known != value) {
                return Err(invalid_data("two different Content-Length values".to_string()));
            }
            length = Some(value);
        }
    }

    let framing =
        if method.eq_ignore_ascii_case("HEAD") || (100..200).contains(&status) || status == 204 || status == 304 {
            Framing::None
        } else if transfer_encoding {
            // A transfer coding other than chunked last leaves the end of the
            // body to the end of the connection.
            if chunked {
                Framing::Chunked
            } else {
                Framing::Eof
            }
        } else if let Some(length) = length {
            Framing::Length(length)
        } else {
            Framing::Eof
        };

    Ok(Some((status, framing, head_length)))
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum State {
    /// A body with a known length; this many bytes are still to come.
    Length {
        remaining: u64,
    },
    /// Before the size line of the next chunk.
    ChunkSize,
    /// Inside a chunk; this many data bytes are still to come.
    ChunkData {
        remaining: u64,
    },
    /// A body that ends with the connection.
    Eof,
    Done,
}

/// The body of a response.  It reads the bytes of the body with the framing
/// taken out, and it reports a body cut short as an error.
pub struct Body<R: Read> {
    source: BufReader<R>,
    state: State,
}

impl<R: Read> Body<R> {
    /// Reads one line, without its CRLF, of at most MAX_LINE_SIZE bytes.
    fn read_line(&mut self) -> io::Result<Vec<u8>> {
        let mut line = Vec::new();
        let read = (&mut self.source)
            .take(MAX_LINE_SIZE as u64 + 2)
            .read_until(b'\n', &mut line)?;

        if read == 0 || line.last() != Some(&b'\n') {
            if line.len() > MAX_LINE_SIZE {
                return Err(invalid_data(format!(
                    "a line of the chunked body is longer than {} bytes",
                    MAX_LINE_SIZE
                )));
            }
            return Err(cut_short());
        }

        line.pop();
        if line.last() == Some(&b'\r') {
            line.pop();
        }
        Ok(line)
    }

    fn read_chunk_size(&mut self) -> io::Result<u64> {
        let line = self.read_line()?;
        // A chunk extension follows a semicolon, and it is ignored.
        let size = line.split(|&byte| byte == b';').next().unwrap_or_default().trim_ascii();

        if size.is_empty() || size.len() > 16 || !size.iter().all(u8::is_ascii_hexdigit) {
            return Err(invalid_data(format!(
                "invalid chunk size: {:?}",
                String::from_utf8_lossy(&line)
            )));
        }

        // Sixteen hex digits at most, so this cannot overflow.
        Ok(size.iter().fold(0u64, |value, &digit| {
            let digit = char::from(digit).to_digit(16).unwrap_or_default();
            value * 16 + u64::from(digit)
        }))
    }
}

fn cut_short() -> io::Error {
    io::Error::new(
        io::ErrorKind::UnexpectedEof,
        "the connection was closed before the response body was complete",
    )
}

impl<R: Read> Read for Body<R> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }

        loop {
            match self.state {
                State::Done => return Ok(0),
                State::Eof => return self.source.read(buf),
                State::Length { remaining } => {
                    let limit = usize::try_from(remaining).unwrap_or(usize::MAX).min(buf.len());
                    let read = self.source.read(&mut buf[..limit])?;
                    if read == 0 {
                        return Err(cut_short());
                    }
                    let remaining = remaining - read as u64;
                    self.state = if remaining == 0 {
                        State::Done
                    } else {
                        State::Length { remaining }
                    };
                    return Ok(read);
                }
                State::ChunkSize => {
                    let size = self.read_chunk_size()?;
                    if size == 0 {
                        // The trailer section ends with an empty line.
                        while !self.read_line()?.is_empty() {}
                        self.state = State::Done;
                    } else {
                        self.state = State::ChunkData { remaining: size };
                    }
                }
                State::ChunkData { remaining } => {
                    let limit = usize::try_from(remaining).unwrap_or(usize::MAX).min(buf.len());
                    let read = self.source.read(&mut buf[..limit])?;
                    if read == 0 {
                        return Err(cut_short());
                    }
                    let remaining = remaining - read as u64;
                    if remaining == 0 {
                        // The data of a chunk ends with CRLF.
                        if !self.read_line()?.is_empty() {
                            return Err(invalid_data("a chunk is longer than its size".to_string()));
                        }
                        self.state = State::ChunkSize;
                    } else {
                        self.state = State::ChunkData { remaining };
                    }
                    return Ok(read);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn response(bytes: &[u8], method: &str) -> io::Result<(u16, Vec<u8>)> {
        let response = read_response(Cursor::new(bytes.to_vec()), method)?;
        let status = response.status;
        Ok((status, response.into_body_bytes(0)?))
    }

    #[test]
    fn writes_the_request_head_and_body() {
        let mut written = Vec::new();
        write_request(
            &mut written,
            &Request {
                method: "PUT",
                target: "/config/listeners",
                host: "localhost",
                headers: &[("User-Agent", "test"), ("Content-Type", "application/json")],
                body: b"{}",
            },
        )
        .expect("writing to a vector");

        assert_eq!(
            written,
            b"PUT /config/listeners HTTP/1.1\r\nHost: localhost\r\nUser-Agent: test\r\n\
              Content-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"
        );
    }

    #[test]
    fn refuses_a_request_that_would_split_the_head() {
        for (target, value) in [("/a b", "x"), ("/a\r\nX: y", "x"), ("/a", "x\r\nX: y")] {
            let error = write_request(
                &mut Vec::new(),
                &Request {
                    method: "GET",
                    target,
                    host: "localhost",
                    headers: &[("Content-Type", value)],
                    body: b"",
                },
            )
            .expect_err("an unsafe request must be refused");
            assert_eq!(error.kind(), io::ErrorKind::InvalidInput);
        }
    }

    #[test]
    fn reads_a_body_by_content_length() {
        let (status, body) = response(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello, and more", "GET").unwrap();
        assert_eq!(status, 200);
        assert_eq!(body, b"hello");
    }

    #[test]
    fn a_body_shorter_than_its_content_length_is_an_error() {
        let error = response(b"HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nhello", "GET").unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::UnexpectedEof);
    }

    #[test]
    fn reads_a_body_to_the_end_of_the_connection() {
        let (_, body) = response(b"HTTP/1.1 200 OK\r\n\r\nall of it", "GET").unwrap();
        assert_eq!(body, b"all of it");
    }

    #[test]
    fn decodes_a_chunked_body() {
        let (_, body) = response(
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 1\r\n\r\n\
              5;ext=1\r\nhello\r\n7\r\n, world\r\n0\r\nTrailer: x\r\n\r\nnot body",
            "GET",
        )
        .unwrap();
        assert_eq!(body, b"hello, world");
    }

    #[test]
    fn a_chunk_cut_short_is_an_error() {
        let error = response(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", "GET").unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::UnexpectedEof);

        let error = response(
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
            "GET",
        )
        .unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::UnexpectedEof);
    }

    #[test]
    fn a_chunk_longer_than_its_size_is_an_error() {
        let error = response(
            b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nhello\r\n0\r\n\r\n",
            "GET",
        )
        .unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::InvalidData);
    }

    #[test]
    fn refuses_a_bad_chunk_size() {
        for size in ["", "x", "-1", "10000000000000000"] {
            let bytes = format!("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n{}\r\n", size);
            let error = response(bytes.as_bytes(), "GET").unwrap_err();
            assert_eq!(error.kind(), io::ErrorKind::InvalidData, "size {:?}", size);
        }
    }

    #[test]
    fn refuses_a_bad_or_conflicting_content_length() {
        for head in [
            "Content-Length: x\r\n",
            "Content-Length: -1\r\n",
            "Content-Length: 1, 1\r\n",
            "Content-Length: 1\r\nContent-Length: 2\r\n",
        ] {
            let bytes = format!("HTTP/1.1 200 OK\r\n{}\r\nab", head);
            let error = response(bytes.as_bytes(), "GET").unwrap_err();
            assert_eq!(error.kind(), io::ErrorKind::InvalidData, "head {:?}", head);
        }
    }

    #[test]
    fn skips_an_interim_response() {
        let (status, body) = response(
            b"HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 201 Created\r\nContent-Length: 2\r\n\r\nok",
            "PUT",
        )
        .unwrap();
        assert_eq!(status, 201);
        assert_eq!(body, b"ok");
    }

    #[test]
    fn some_responses_have_no_body() {
        let (_, body) = response(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", "HEAD").unwrap();
        assert!(body.is_empty());
        let (_, body) = response(b"HTTP/1.1 204 No Content\r\n\r\nhello", "GET").unwrap();
        assert!(body.is_empty());
    }

    #[test]
    fn a_head_split_across_reads_is_put_together() {
        /// Hands out one byte per read.
        struct Trickle(Cursor<Vec<u8>>);
        impl Read for Trickle {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let end = buf.len().min(1);
                self.0.read(&mut buf[..end])
            }
        }

        let bytes = b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok".to_vec();
        let response = read_response(Trickle(Cursor::new(bytes)), "GET").unwrap();
        assert_eq!(response.status, 200);
        assert_eq!(response.into_body_bytes(0).unwrap(), b"ok");
    }

    #[test]
    fn an_empty_or_cut_head_is_an_error() {
        assert_eq!(response(b"", "GET").unwrap_err().kind(), io::ErrorKind::UnexpectedEof);
        assert_eq!(
            response(b"HTTP/1.1 200 OK\r\nContent-Le", "GET").unwrap_err().kind(),
            io::ErrorKind::UnexpectedEof
        );
        assert_eq!(
            response(b"SSH-2.0-OpenSSH\r\n\r\n", "GET").unwrap_err().kind(),
            io::ErrorKind::InvalidData
        );
    }

    #[test]
    fn refuses_a_head_that_never_ends() {
        let mut bytes = b"HTTP/1.1 200 OK\r\n".to_vec();
        while bytes.len() <= MAX_HEAD_SIZE {
            bytes.extend_from_slice(b"X-Filler: 0123456789\r\n");
        }
        // Fewer fields than MAX_HEADERS would be needed to fill the limit, so
        // httparse may stop first; either way it must be InvalidData.
        let error = response(&bytes, "GET").unwrap_err();
        assert_eq!(error.kind(), io::ErrorKind::InvalidData);
    }
}
