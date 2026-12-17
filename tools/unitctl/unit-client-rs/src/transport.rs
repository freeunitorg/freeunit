//! The connection a request travels on: a Unix domain socket, a TCP socket,
//! or TLS over a TCP socket for an "https://" control address.

use std::io::{self, Read, Write};
use std::net::TcpStream;
use std::os::unix::net::UnixStream;
use std::path::Path;

#[cfg(feature = "tls")]
use std::sync::Arc;

use crate::control_socket_address::ControlSocket;

/// A connected socket that requests are written to and responses read from.
pub enum Connection {
    Unix(UnixStream),
    Tcp(TcpStream),
    #[cfg(feature = "tls")]
    Tls(Box<rustls::StreamOwned<rustls::ClientConnection, TcpStream>>),
}

impl Read for Connection {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        match self {
            Connection::Unix(stream) => stream.read(buf),
            Connection::Tcp(stream) => stream.read(buf),
            #[cfg(feature = "tls")]
            Connection::Tls(stream) => stream.read(buf),
        }
    }
}

impl Write for Connection {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        match self {
            Connection::Unix(stream) => stream.write(buf),
            Connection::Tcp(stream) => stream.write(buf),
            #[cfg(feature = "tls")]
            Connection::Tls(stream) => stream.write(buf),
        }
    }

    fn flush(&mut self) -> io::Result<()> {
        match self {
            Connection::Unix(stream) => stream.flush(),
            Connection::Tcp(stream) => stream.flush(),
            #[cfg(feature = "tls")]
            Connection::Tls(stream) => stream.flush(),
        }
    }
}

/// Connects to a Unix domain socket at a path in the file system.
pub fn connect_unix(path: &Path) -> io::Result<Connection> {
    UnixStream::connect(path).map(Connection::Unix)
}

/// Connects to a name in the abstract namespace.  "@name" would be a file
/// name in the current directory.
#[cfg(target_os = "linux")]
fn connect_abstract(name: &str) -> io::Result<Connection> {
    use std::os::linux::net::SocketAddrExt;
    use std::os::unix::net::SocketAddr;

    let address = SocketAddr::from_abstract_name(name.as_bytes())?;
    UnixStream::connect_addr(&address).map(Connection::Unix)
}

#[cfg(not(target_os = "linux"))]
fn connect_abstract(_name: &str) -> io::Result<Connection> {
    Err(io::Error::new(
        io::ErrorKind::Unsupported,
        "abstract unix sockets are supported on Linux only",
    ))
}

/// Connects to a control socket.
pub fn connect(control_socket: &ControlSocket) -> io::Result<Connection> {
    match control_socket {
        ControlSocket::UnixLocalAbstractSocket(name) => connect_abstract(name),
        ControlSocket::UnixLocalSocket(path) => connect_unix(path),
        ControlSocket::TcpSocket(uri) => {
            let host = uri.host().unwrap_or_default();
            let port = uri.port_u16().unwrap_or(80);
            // http::Uri keeps the brackets of an IPv6 literal, and neither
            // the resolver nor a TLS server name takes them.
            let bare_host = host.trim_start_matches('[').trim_end_matches(']');
            let stream = TcpStream::connect((bare_host, port))?;

            match uri.scheme_str() {
                #[cfg(feature = "tls")]
                Some("https") => tls(bare_host, stream),
                _ => Ok(Connection::Tcp(stream)),
            }
        }
    }
}

/// Wraps a TCP stream in TLS.  The roots are the system's, as
/// rustls-native-certs finds them, or the webpki roots if it finds none: the
/// choice hyper-rustls made for unitctl before.
#[cfg(feature = "tls")]
fn tls(host: &str, stream: TcpStream) -> io::Result<Connection> {
    let mut roots = rustls::RootCertStore::empty();
    roots.add_parsable_certificates(rustls_native_certs::load_native_certs().certs);
    if roots.is_empty() {
        roots.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());
    }

    let mut config = rustls::ClientConfig::builder()
        .with_root_certificates(roots)
        .with_no_client_auth();
    // The control API speaks HTTP/1.1 only.
    config.alpn_protocols = vec![b"http/1.1".to_vec()];

    let server_name = rustls::pki_types::ServerName::try_from(host.to_string())
        .map_err(|error| io::Error::new(io::ErrorKind::InvalidInput, error))?;
    let connection = rustls::ClientConnection::new(Arc::new(config), server_name).map_err(io::Error::other)?;

    Ok(Connection::Tls(Box::new(rustls::StreamOwned::new(connection, stream))))
}
