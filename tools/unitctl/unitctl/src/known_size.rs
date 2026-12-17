use std::io;
use std::io::{Cursor, Read};

pub enum KnownSize {
    Vec(Vec<u8>),
    Read(Box<dyn Read + Send>, u64),
    String(String),
    Empty,
}

impl KnownSize {
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Returns the declared size. For `KnownSize::Read` this is the caller-supplied estimate and
    /// may differ from the number of bytes actually produced — use [`KnownSize::into_body`] to
    /// get the true byte count after materialization.
    pub fn len(&self) -> u64 {
        match self {
            KnownSize::Vec(v) => v.len() as u64,
            KnownSize::Read(_, size) => *size,
            KnownSize::String(s) => s.len() as u64,
            KnownSize::Empty => 0,
        }
    }

    /// Materialize the body and return its bytes.  Their count is the
    /// Content-Length, not the declared estimate.
    ///
    /// For `KnownSize::Read` this reads the reader to its end and surfaces an
    /// I/O error it reports.
    pub fn into_body(self) -> io::Result<Vec<u8>> {
        match self {
            KnownSize::Empty => Ok(Vec::new()),
            KnownSize::Vec(v) => Ok(v),
            KnownSize::String(s) => Ok(s.into_bytes()),
            KnownSize::Read(mut r, _declared_len) => {
                let mut buf = Vec::new();
                r.read_to_end(&mut buf)?;
                Ok(buf)
            }
        }
    }
}

impl From<KnownSize> for Box<dyn Read + Send> {
    fn from(value: KnownSize) -> Self {
        match value {
            KnownSize::Vec(v) => Box::new(Cursor::new(v)),
            KnownSize::Read(r, _) => r,
            KnownSize::String(s) => Box::new(Cursor::new(s)),
            KnownSize::Empty => Box::new(Cursor::new(Vec::new())),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io;

    struct ErrorReader;

    impl io::Read for ErrorReader {
        fn read(&mut self, _buf: &mut [u8]) -> io::Result<usize> {
            Err(io::Error::new(io::ErrorKind::Other, "simulated read error"))
        }
    }

    #[test]
    fn into_body_read_produces_correct_bytes() {
        let data = b"hello, world!";
        let reader = io::Cursor::new(data.to_vec());
        let known = KnownSize::Read(Box::new(reader), data.len() as u64);
        let body = known.into_body().expect("should succeed");
        // The length alone would pass for any thirteen bytes, and an ordinary
        // JSON configuration file now travels this variant.
        assert_eq!(body.as_slice(), data.as_slice());
    }

    #[test]
    fn into_body_surfaces_read_error() {
        let known = KnownSize::Read(Box::new(ErrorReader), 42);
        let result = known.into_body();
        assert!(result.is_err(), "expected an error from the failing reader");
        assert_eq!(result.unwrap_err().kind(), io::ErrorKind::Other);
    }

    #[test]
    fn into_body_actual_length_for_short_read() {
        // Declared size 100 but reader only has 5 bytes — returned length must reflect reality.
        let data = vec![0u8; 5];
        let reader = io::Cursor::new(data);
        let known = KnownSize::Read(Box::new(reader), 100);
        let len = known.into_body().expect("should succeed").len();
        assert_eq!(
            len, 5,
            "content-length should match actual bytes, not declared estimate"
        );
    }

    #[test]
    fn into_body_string_length_matches() {
        let s = "hello";
        let known = KnownSize::String(s.to_string());
        let body = known.into_body().expect("should succeed");
        assert_eq!(body, s.as_bytes());
    }

    #[test]
    fn into_body_vec_length_matches() {
        let data = vec![1u8, 2, 3, 4, 5];
        let known = KnownSize::Vec(data);
        let body = known.into_body().expect("should succeed");
        assert_eq!(body, [1u8, 2, 3, 4, 5]);
    }

    #[test]
    fn into_body_empty_is_zero() {
        let body = KnownSize::Empty.into_body().expect("should succeed");
        assert!(body.is_empty());
    }
}
