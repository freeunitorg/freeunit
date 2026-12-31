use std::collections::HashMap;
use std::error::Error as StdError;
use std::fmt::Debug;
use std::{fmt, io};

use bytes::Bytes;
use custom_error::custom_error;
use http_body_util::{BodyExt, Full};
use hyper::{http, Request};
#[cfg(feature = "tls")]
use hyper_rustls::{HttpsConnector, HttpsConnectorBuilder};
use hyper_util::client::legacy::connect::HttpConnector;
use hyper_util::client::legacy::{Client, ResponseFuture};
use hyper_util::rt::TokioExecutor;
use hyperlocal::UnixConnector;
use serde::{Deserialize, Serialize};

use crate::control_socket_address::ControlSocket;
use crate::json_body::{self, Fidelity};

const USER_AGENT: &str = concat!("Unit CLI/", env!("CARGO_PKG_VERSION"), "/rust");

custom_error! {pub UnitClientError
    JsonError { source: serde_json::Error,
                path: String} = "JSON error [path={path}]: {source}",
    UnparseableBodyError { source: serde_json::Error,
                           path: String,
                           body: String} = "JSON error [path={path}]: {source}\n{body}",
    HyperError { source: hyper_util::client::legacy::Error,
                 control_socket_address: String,
                 path: String} = "Communications error [control_socket_address={control_socket_address}, path={path}]: {source}",
    HyperBodyError { source: hyper::Error,
                     control_socket_address: String,
                     path: String} = "Body read error [control_socket_address={control_socket_address}, path={path}]: {source}",
    HttpRequestError { source: http::Error,
                       path: String} = "HTTP error [path={path}]",
    HttpResponseError { status: http::StatusCode,
                        path: String,
                        body: String} = "HTTP response error [path={path}, status={status}]:\n{body}",
    HttpResponseJsonBodyError { status: http::StatusCode,
                                path: String,
                                error: String,
                                detail: String,
                                location: String,
                                suggestion: String} = "HTTP response error [path={path}, status={status}]:\n  Error: {error}\n  Detail: {detail}{location}{suggestion}",
    IoError { source: io::Error, socket: String } = "IO error [socket={socket}]",
    UnixSocketAddressError {
        source: io::Error,
        control_socket_address: String
    } = "Invalid unix domain socket address [control_socket_address={control_socket_address}]",
    SocketPermissionsError { control_socket_address: String } =
    "Insufficient permissions to connect to control socket [control_socket_address={control_socket_address}]",
    UnixSocketNotFound { control_socket_address: String } = "Unix socket not found [control_socket_address={control_socket_address}]",
    TcpSocketAddressUriError {
        source: http::uri::InvalidUri,
        control_socket_address: String
    } = "Invalid TCP socket address [control_socket_address={control_socket_address}]",
    TcpSocketAddressParseError {
        message: String,
        control_socket_address: String
    } = "Invalid TCP socket address [control_socket_address={control_socket_address}]: {message}",
    TcpSocketAddressNoPortError {
        control_socket_address: String
    } = "TCP socket address does not have a port specified [control_socket_address={control_socket_address}]",
    UnitdProcessParseError {
        message: String,
        pid: u64
    } = "{message} for [pid={pid}]",
    UnitdProcessExecError {
        source: Box<dyn StdError>,
        message: String,
        executable_path: String,
        pid: u64
    } = "{message} for [pid={pid}, executable_path={executable_path}]: {source}",
    UnitdDockerError {
        message: String
    } = "Failed to communicate with docker daemon: {message}",
}

impl UnitClientError {
    fn new(error: hyper_util::client::legacy::Error, control_socket_address: String, path: String) -> Self {
        if error.is_connect() {
            if let Some(source) = error.source() {
                if let Some(io_error) = source.downcast_ref::<io::Error>() {
                    if io_error.kind().eq(&io::ErrorKind::PermissionDenied) {
                        return UnitClientError::SocketPermissionsError { control_socket_address };
                    }
                }
            }
        }

        UnitClientError::HyperError {
            source: error,
            control_socket_address,
            path,
        }
    }
}

/// Connector for a TCP control socket.  Without the "tls" feature there is no
/// HTTPS connector, and an "https://" address is refused while it is parsed.
#[cfg(feature = "tls")]
type TcpConnector = HttpsConnector<HttpConnector>;
#[cfg(not(feature = "tls"))]
type TcpConnector = HttpConnector;

#[cfg(feature = "tls")]
const TCP_CLIENT_NAME: &str = "Client<HttpsConnector<HttpConnector>, Full<Bytes>>";
#[cfg(not(feature = "tls"))]
const TCP_CLIENT_NAME: &str = "Client<HttpConnector, Full<Bytes>>";

#[derive(Clone)]
pub enum RemoteClient {
    Unix { client: Client<UnixConnector, Full<Bytes>> },
    Tcp { client: Client<TcpConnector, Full<Bytes>> },
}

impl RemoteClient {
    fn client_name(&self) -> &str {
        match self {
            RemoteClient::Unix { .. } => "Client<UnixConnector, Full<Bytes>>",
            RemoteClient::Tcp { .. } => TCP_CLIENT_NAME,
        }
    }

    pub fn request(&self, req: Request<Full<Bytes>>) -> ResponseFuture {
        match self {
            RemoteClient::Unix { client } => client.request(req),
            RemoteClient::Tcp { client } => client.request(req),
        }
    }
}

impl Debug for RemoteClient {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}", self.client_name())
    }
}

#[derive(Debug)]
pub struct UnitClient {
    pub control_socket: ControlSocket,
    /// Client for communicating with the control API over the UNIX domain socket
    client: Box<RemoteClient>,
}

/// Percent-encodes one path segment.  Every byte but the RFC 3986
/// unreserved characters is encoded, so an application name with a space,
/// a slash or a byte that is not ASCII still makes a valid URI, and it stays
/// one segment.  Unit decodes the path before it looks the name up.
fn encode_path_segment(segment: &str) -> String {
    let mut encoded = String::with_capacity(segment.len());

    for byte in segment.bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'.' | b'_' | b'~') {
            encoded.push(char::from(byte));
        } else {
            encoded.push_str(&format!("%{:02X}", byte));
        }
    }

    encoded
}

/// Say out loud when a body had to be decoded with bytes replaced, so that
/// nobody mistakes what is printed for what the server stores.
fn warn_if_replaced(fidelity: &Fidelity, path: &str) {
    if let Some(warning) = fidelity.warning(path) {
        eprintln!("{}", warning);
    }
}

/// Pulls the parts of a control API error body out for display: the message, the
/// detail, where the error is, and the name a typo probably meant.  The last two
/// come back pre-formatted, empty when they do not apply, so a response carrying
/// neither renders exactly as it did before they existed.
fn describe_error_body(body: &serde_json::Value) -> (String, String, String, String) {
    // Whatever answered wrote these strings, and they are printed to a
    // terminal.  A genuine unitd echoes only the requester's own member name
    // here (src/nxt_conf_validation.c), so the writer to guard against is the
    // same intermediary the unparseable-body path already guards against: an
    // escape sequence in a 400 would otherwise reach the screen, and a newline
    // would let it forge a line of unitctl's own output.
    let member =
        |name: &str| json_body::one_line(body.get(name).and_then(serde_json::Value::as_str).unwrap_or_default());

    let mut error = member("error");
    if error.is_empty() {
        error = "Unknown error".to_string();
    }

    // A validation error places itself with an RFC 6901 pointer, where the empty
    // string is the document root; an error found while parsing the request has
    // no pointer and places itself by position instead.
    let place = body.get("location").and_then(|location| {
        let number = |name: &str| location.get(name).and_then(serde_json::Value::as_i64);

        match location.get("path").and_then(serde_json::Value::as_str) {
            Some("") => Some("the document root".to_string()),
            Some(pointer) => Some(json_body::one_line(pointer)),
            None => match (number("line"), number("column"), number("offset")) {
                (Some(line), Some(column), _) => Some(format!("line {}, column {}", line, column)),
                (_, _, Some(offset)) => Some(format!("byte offset {}", offset)),
                _ => None,
            },
        }
    });

    let location = place
        .map(|place| format!("\n  Location: {}", place))
        .unwrap_or_default();

    let suggestion = match member("suggestion").as_str() {
        "" => String::new(),
        name => format!("\n  Did you mean: {}", name),
    };

    (error, member("detail"), location, suggestion)
}

impl UnitClient {
    pub fn new(control_socket: ControlSocket) -> Self {
        if control_socket.is_local_socket() {
            Self::new_unix(control_socket)
        } else {
            Self::new_http(control_socket)
        }
    }

    #[cfg(feature = "tls")]
    fn tcp_connector() -> TcpConnector {
        HttpsConnectorBuilder::new()
            .with_native_roots()
            .unwrap_or_else(|_| HttpsConnectorBuilder::new().with_webpki_roots())
            .https_or_http()
            // The control API speaks HTTP/1.1 only.  This also keeps "h2" out
            // of the ALPN list we offer.
            .enable_http1()
            .build()
    }

    #[cfg(not(feature = "tls"))]
    fn tcp_connector() -> TcpConnector {
        HttpConnector::new()
    }

    pub fn new_http(control_socket: ControlSocket) -> Self {
        let remote_client: Client<TcpConnector, Full<Bytes>> =
            Client::builder(TokioExecutor::new()).build(Self::tcp_connector());
        Self {
            control_socket,
            client: Box::from(RemoteClient::Tcp { client: remote_client }),
        }
    }

    pub fn new_unix(control_socket: ControlSocket) -> UnitClient {
        let remote_client: Client<UnixConnector, Full<Bytes>> =
            Client::builder(TokioExecutor::new()).build(UnixConnector);
        Self {
            control_socket,
            client: Box::from(RemoteClient::Unix { client: remote_client }),
        }
    }

    /// Sends a request to Unit and returns the response body as it arrived.
    ///
    /// A caller that will write the document back needs the bytes the server
    /// sent and not a re-encoding of them, because a configuration can hold
    /// bytes no Rust `String` can carry.  Turning a non-success status into an
    /// error happens here so that those callers share it with the
    /// deserializing variant below.
    pub async fn send_request_and_collect_body(
        &self,
        mut request: Request<Full<Bytes>>,
    ) -> Result<Bytes, UnitClientError> {
        let uri = request.uri().clone();
        let path: &str = uri.path();

        request.headers_mut().insert("User-Agent", USER_AGENT.parse().unwrap());

        let response = self
            .client
            .request(request)
            .await
            .map_err(|error| UnitClientError::new(error, self.control_socket.to_string(), path.to_string()))?;

        let status = response.status();
        let body_bytes = response
            .into_body()
            .collect()
            .await
            .map_err(|error| UnitClientError::HyperBodyError {
                source: error,
                control_socket_address: self.control_socket.to_string(),
                path: path.to_string(),
            })?
            .to_bytes();

        if !status.is_success() {
            // The control API answers an error with "error" and, where they
            // apply, "detail", a "location" object placing the error, and a
            // "suggestion" naming the parameter an unknown one was probably a
            // typo of.  "location" is an object, so the body is not a map of
            // strings and must not be deserialized as one: that fails the
            // whole body and hides the message it carries.
            let (body, fidelity) = match json_body::decode::<serde_json::Value>(&body_bytes) {
                Ok(decoded) => decoded,
                // Not JSON at all -- an intermediary's page, or a truncated
                // answer.  A body that will not parse is exactly when its text
                // matters most, so show it instead of a parser complaint, but
                // show it bounded and with the control characters taken out.
                Err(_) => {
                    return Err(UnitClientError::HttpResponseError {
                        status,
                        path: path.to_string(),
                        body: json_body::body_for_display(&body_bytes),
                    })
                }
            };

            warn_if_replaced(&fidelity, path);

            let (error, detail, location, suggestion) = describe_error_body(&body);

            return Err(UnitClientError::HttpResponseJsonBodyError {
                status,
                path: path.to_string(),
                error,
                detail,
                location,
                suggestion,
            });
        }

        Ok(body_bytes)
    }

    /// Sends a request to Unit and deserializes the JSON response body into the value of type `RESPONSE`.
    pub async fn send_request_and_deserialize_response<RESPONSE: for<'de> serde::Deserialize<'de>>(
        &self,
        request: Request<Full<Bytes>>,
    ) -> Result<RESPONSE, UnitClientError> {
        let path = request.uri().path().to_string();
        let body_bytes = self.send_request_and_collect_body(request).await?;

        // A success status is no guarantee that Unit answered: a proxy or a
        // captive portal can return 200 with a page of its own.  Show it, for
        // the reason the non-success arm above shows its body -- a body that
        // will not parse is exactly when its text matters most.
        let (response, fidelity) =
            json_body::decode(&body_bytes).map_err(|error| UnitClientError::UnparseableBodyError {
                source: error,
                path: path.clone(),
                body: json_body::body_for_display(&body_bytes),
            })?;

        warn_if_replaced(&fidelity, &path);

        Ok(response)
    }

    /// Sends a GET with no body and decodes the JSON object it returns.
    ///
    /// The object is returned as the server wrote it: its members, their
    /// order and their values.  A 200 that carries anything but an object is
    /// an error that shows the body.
    async fn get_object(&self, path: &str) -> Result<UnitSerializableMap, Box<UnitClientError>> {
        let request = Request::builder()
            .method("GET")
            .header("Content-Length", 0)
            .uri(self.control_socket.create_uri_with_path(path))
            .body(Full::new(Bytes::new()))
            .map_err(|source| UnitClientError::HttpRequestError {
                source,
                path: path.to_string(),
            })?;

        self.send_request_and_deserialize_response(request)
            .await
            .map_err(Box::new)
    }

    pub async fn listeners(&self) -> Result<UnitSerializableMap, Box<UnitClientError>> {
        self.get_object("/config/listeners").await
    }

    pub async fn status(&self) -> Result<UnitSerializableMap, Box<UnitClientError>> {
        self.get_object("/status").await
    }

    pub async fn restart_application(&self, name: &str) -> Result<UnitSerializableMap, Box<UnitClientError>> {
        self.get_object(&format!("/control/applications/{}/restart", encode_path_segment(name)))
            .await
    }

    pub async fn is_running(&self) -> bool {
        self.status().await.is_ok()
    }
}

/// A JSON object as it travels between unitctl and the control API.
///
/// `serde_json::Map` and not `HashMap`: with the crate's `preserve_order`
/// feature this keeps the server's member order, and a `HashMap` does not.  A
/// `HashMap` here reordered the members of `/config` on every single run, so
/// two `unitctl export`s of one unchanged configuration disagreed, and
/// `unitctl edit` presented a document shuffled differently each time.
pub type UnitSerializableMap = serde_json::Map<String, serde_json::Value>;

#[derive(Clone, Debug, Deserialize, Serialize)]
pub struct UnitStatus {
    pub connections: UnitStatusConnections,
    pub requests: UnitStatusRequests,
    pub applications: HashMap<String, UnitStatusApplication>,
}

#[derive(Clone, Debug, Deserialize, Serialize)]
pub struct UnitStatusConnections {
    #[serde(default)]
    pub closed: usize,
    #[serde(default)]
    pub idle: usize,
    #[serde(default)]
    pub active: usize,
    #[serde(default)]
    pub accepted: usize,
}

#[derive(Clone, Debug, Deserialize, Serialize)]
pub struct UnitStatusRequests {
    #[serde(default)]
    pub active: usize,
    #[serde(default)]
    pub total: usize,
}

#[derive(Clone, Debug, Deserialize, Serialize)]
pub struct UnitStatusApplication {
    #[serde(default)]
    pub processes: HashMap<String, usize>,
    #[serde(default)]
    pub requests: HashMap<String, usize>,
}

#[cfg(test)]
mod tests {
    use crate::unitd_instance::UnitdInstance;

    use super::*;

    /// The four strings a control API error body carries are the server's text,
    /// and they print straight to stderr.  The rendering is asserted rather than
    /// the absence of control characters: an absence is also satisfied by U+FFFD,
    /// which would say these strings hold bytes that could not be decoded.
    #[test]
    fn an_error_body_cannot_carry_control_characters_to_the_terminal() {
        let esc = String::from_utf8(vec![0x1b]).unwrap();
        let bell = String::from_utf8(vec![0x07]).unwrap();

        let (error, detail, location, suggestion) = describe_error_body(&serde_json::json!({
            "error": format!("{}[2Jcleared", esc),
            "detail": format!("{}pwned\nWarning: forged line", bell),
            "location": {"path": format!("/routes/{}[31m", esc)},
            "suggestion": format!("pass{}", esc),
        }));

        assert_eq!(error, "\\u001b[2Jcleared");
        assert_eq!(detail, "\\u0007pwned\\u000aWarning: forged line");
        assert_eq!(location, "\n  Location: /routes/\\u001b[31m");
        assert_eq!(suggestion, "\n  Did you mean: pass\\u001b");

        for part in [&error, &detail, &location, &suggestion] {
            assert!(
                !part.contains('\u{fffd}'),
                "text that is valid UTF-8 must not be shown as a replaced byte: {:?}",
                part
            );
        }

        // Location and suggestion are built with a deliberate leading newline,
        // and it is the only one either may have.
        assert_eq!(location.matches('\n').count(), 1);
        assert_eq!(suggestion.matches('\n').count(), 1);
        assert!(!error.contains('\n'));
        assert!(!detail.contains('\n'), "detail forged a line: {:?}", detail);
    }

    /// The shapes nxt_controller_response() can send, and how each renders.
    #[test]
    fn describes_every_error_body_shape() {
        let case = |body: serde_json::Value| {
            let (error, detail, location, suggestion) = describe_error_body(&body);
            format!("{}|{}|{}|{}", error, detail, location, suggestion)
        };

        // A plain error, as before location and suggestion existed: both parts
        // must be empty so the rendered message is unchanged.
        assert_eq!(
            case(serde_json::json!({"error": "Value doesn't exist."})),
            "Value doesn't exist.|||"
        );

        // A validation error: an RFC 6901 pointer at the member at fault.
        assert_eq!(
            case(serde_json::json!({
                "error": "Invalid configuration.",
                "detail": "Unknown parameter \"pas\".",
                "location": {"path": "/routes/0/action"},
                "suggestion": "pass"
            })),
            "Invalid configuration.|Unknown parameter \"pas\".|\n  Location: /routes/0/action|\n  Did you mean: pass"
        );

        // The empty pointer is the document root, not a missing value.
        assert_eq!(
            case(serde_json::json!({"error": "Invalid configuration.",
                                    "location": {"path": ""}})),
            "Invalid configuration.||\n  Location: the document root|"
        );

        // An error found while parsing places itself by position: no pointer.
        assert_eq!(
            case(serde_json::json!({"error": "Invalid JSON.",
                                    "location": {"offset": 12, "line": 2, "column": 5}})),
            "Invalid JSON.||\n  Location: line 2, column 5|"
        );

        // Offset without line/column, which the controller sends when the
        // position is known but not the line.
        assert_eq!(
            case(serde_json::json!({"error": "Invalid JSON.", "location": {"offset": 12}})),
            "Invalid JSON.||\n  Location: byte offset 12|"
        );

        // Nothing usable in location, and a body that is not an object at all:
        // neither may panic or invent a location.
        assert_eq!(
            case(serde_json::json!({"error": "Invalid JSON.", "location": {}})),
            "Invalid JSON.|||"
        );
        assert_eq!(case(serde_json::json!("not an object")), "Unknown error|||");
    }

    /// A 200 is no guarantee that Unit answered: a proxy or a captive portal can
    /// return one with a page of its own.  The parser's complaint about that page
    /// says nothing about it, so the page is shown as well -- bounded and with
    /// its control characters written out, since it is a stranger's text.
    #[test]
    fn an_unparseable_success_body_is_shown_not_just_complained_about() {
        let page = b"<html><body>captive portal: sign in at http://portal.example/\x1b[2J</body></html>";
        let source = serde_json::from_slice::<serde_json::Value>(page).expect_err("not JSON");

        let error = UnitClientError::UnparseableBodyError {
            path: "/config".to_string(),
            source,
            body: json_body::body_for_display(page),
        };
        let rendered = error.to_string();

        assert!(rendered.contains("/config"), "{}", rendered);
        assert!(
            rendered.contains("captive portal: sign in"),
            "the page must be shown: {}",
            rendered
        );
        assert!(
            rendered.contains("expected value"),
            "the parser's reason stays: {}",
            rendered
        );
        assert!(
            !rendered.contains('\u{1b}'),
            "an escape reached the message: {:?}",
            rendered
        );
        assert!(
            rendered.contains("\\u001b[2J"),
            "the escape is written out: {}",
            rendered
        );
    }

    /// The error that carries such a body must carry it as shown: the body is
    /// embedded in the message the user reads.
    #[test]
    fn the_http_response_error_shows_the_body_it_was_given() {
        let error = UnitClientError::HttpResponseError {
            status: http::StatusCode::BAD_GATEWAY,
            path: "/config".to_string(),
            body: json_body::body_for_display(&[0x1b, b'[', b'2', b'J']),
        };
        let rendered = error.to_string();
        assert!(rendered.contains("/config"));
        assert!(rendered.contains("502"));
        assert!(
            !rendered.contains('\u{1b}'),
            "an escape reached the message: {}",
            rendered
        );
    }

    /// unitd binds an abstract name when started with --control unix:@name.
    /// The client must connect to that name and not to a file called "@name".
    #[cfg(target_os = "linux")]
    #[tokio::test]
    async fn can_send_a_request_to_an_abstract_socket() {
        use rand::distr::{Alphanumeric, SampleString};
        use std::io::{Read, Write};
        use std::os::linux::net::SocketAddrExt;
        use std::os::unix::net::{SocketAddr, UnixListener};

        let name = format!("unit-client-test-{}", Alphanumeric.sample_string(&mut rand::rng(), 10));
        let address = SocketAddr::from_abstract_name(name.as_bytes()).expect("abstract address");
        let listener = UnixListener::bind_addr(&address).expect("bind abstract socket");

        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept");
            let mut request = Vec::new();
            let mut buf = [0u8; 1024];
            while !request.windows(4).any(|w| w == b"\r\n\r\n") {
                let n = stream.read(&mut buf).expect("read request");
                if n == 0 {
                    break;
                }
                request.extend_from_slice(&buf[..n]);
            }
            stream
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}")
                .expect("write response");
            String::from_utf8_lossy(&request).into_owned()
        });

        let control_socket = ControlSocket::try_from(format!("unix:@{}", name)).expect("parse unix:@name");
        let unit_client = UnitClient::new(control_socket);
        let request = Request::builder()
            .method("GET")
            .uri(unit_client.control_socket.create_uri_with_path("/status"))
            .body(Full::new(Bytes::new()))
            .expect("build request");

        let body = unit_client.send_request_and_collect_body(request).await;
        let body = body.unwrap_or_else(|error| panic!("request to unix:@{} failed: {:?}", name, error));
        assert_eq!(body.as_ref(), b"{}");

        let request = server.join().expect("server thread");
        assert!(request.starts_with("GET /status "), "unexpected request: {:?}", request);
    }

    #[test]
    fn an_application_name_is_one_encoded_path_segment() {
        assert_eq!(encode_path_segment("wp_emea-dev.1~"), "wp_emea-dev.1~");
        assert_eq!(encode_path_segment("a b/c%d"), "a%20b%2Fc%25d");
        assert_eq!(encode_path_segment("\u{e9}"), "%C3%A9");

        // The result must make a URI for both kinds of control socket.
        for address in ["unix:/tmp/control.unit.sock", "http://127.0.0.1:8080"] {
            let socket = ControlSocket::try_from(address).expect("a valid address");
            let path = format!("/control/applications/{}/restart", encode_path_segment("a b/\u{e9}"));
            let uri = socket.create_uri_with_path(&path);
            assert_eq!(uri.path(), "/control/applications/a%20b%2F%C3%A9/restart");
        }
    }

    // Integration tests

    #[tokio::test]
    async fn can_connect_to_unit_api() {
        match UnitdInstance::running_unitd_instances().await.first() {
            Some(unit_instance) => {
                let control_api_socket_address = unit_instance
                    .control_api_socket_address()
                    .expect("No control API socket path found");
                let control_socket = ControlSocket::try_from(control_api_socket_address)
                    .expect("Unable to parse control socket address");
                let unit_client = UnitClient::new(control_socket);
                assert!(unit_client.is_running().await);
            }
            None => {
                eprintln!("No running unitd instances found - skipping test");
            }
        }
    }

    #[tokio::test]
    async fn can_get_unit_status() {
        match UnitdInstance::running_unitd_instances().await.first() {
            Some(unit_instance) => {
                let control_api_socket_address = unit_instance
                    .control_api_socket_address()
                    .expect("No control API socket path found");
                let control_socket = ControlSocket::try_from(control_api_socket_address)
                    .expect("Unable to parse control socket address");
                let unit_client = UnitClient::new(control_socket);
                let status = unit_client.status().await.expect("Unable to get unit status");
                println!("Unit status: {:?}", status);
            }
            None => {
                eprintln!("No running unitd instances found - skipping test");
            }
        }
    }

    #[tokio::test]
    async fn can_get_unit_listeners() {
        match UnitdInstance::running_unitd_instances().await.first() {
            Some(unit_instance) => {
                let control_api_socket_address = unit_instance
                    .control_api_socket_address()
                    .expect("No control API socket path found");
                let control_socket = ControlSocket::try_from(control_api_socket_address)
                    .expect("Unable to parse control socket address");
                let unit_client = UnitClient::new(control_socket);
                unit_client.listeners().await.expect("Unable to get Unit listeners");
            }
            None => {
                eprintln!("No running unitd instances found - skipping test");
            }
        }
    }
}
