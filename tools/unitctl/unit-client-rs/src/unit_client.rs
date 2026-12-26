use std::collections::HashMap;
use std::error::Error as StdError;
use std::fmt::Debug;
use std::rc::Rc;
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
use unit_openapi::apis::configuration::Configuration;
use unit_openapi::apis::{
    ApplicationsApi, ApplicationsApiClient, AppsApi, AppsApiClient, Error as OpenAPIError, ListenersApi,
    ListenersApiClient, StatusApi, StatusApiClient,
};
use unit_openapi::models::{ConfigApplication, ConfigListener, Status};

const USER_AGENT: &str = concat!("Unit CLI/", env!("CARGO_PKG_VERSION"), "/rust");

custom_error! {pub UnitClientError
    OpenAPIError { source: OpenAPIError } = "OpenAPI error",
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

macro_rules! new_openapi_client_from_hyper_client {
    ($unit_client:expr, $hyper_client: ident, $api_client:ident, $api_trait:ident) => {{
        let config = Configuration {
            base_path: $unit_client.control_socket.create_uri_with_path("/").to_string(),
            user_agent: Some(format!("{}/OpenAPI-Generator", USER_AGENT).to_owned()),
            client: $hyper_client.clone(),
            basic_auth: None,
            oauth_access_token: None,
            api_key: None,
        };
        let rc_config = Rc::new(config);
        Box::new($api_client::new(rc_config)) as Box<dyn $api_trait>
    }};
}

macro_rules! new_openapi_client {
    ($unit_client:expr, $api_client:ident, $api_trait:ident) => {
        match &*$unit_client.client {
            RemoteClient::Tcp { client } => {
                new_openapi_client_from_hyper_client!($unit_client, client, $api_client, $api_trait)
            }
            RemoteClient::Unix { client } => {
                new_openapi_client_from_hyper_client!($unit_client, client, $api_client, $api_trait)
            }
        }
    };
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

    pub fn listeners_api(&self) -> Box<dyn ListenersApi + 'static> {
        new_openapi_client!(self, ListenersApiClient, ListenersApi)
    }

    pub async fn listeners(&self) -> Result<HashMap<String, ConfigListener>, Box<UnitClientError>> {
        self.listeners_api().get_listeners().await.or_else(|err| {
            if let OpenAPIError::LegacyClient(client_error) = err {
                Err(Box::new(UnitClientError::new(
                    client_error,
                    self.control_socket.to_string(),
                    "/listeners".to_string(),
                )))
            } else {
                Err(Box::new(UnitClientError::OpenAPIError { source: err }))
            }
        })
    }

    pub fn status_api(&self) -> Box<dyn StatusApi + 'static> {
        new_openapi_client!(self, StatusApiClient, StatusApi)
    }

    pub async fn status(&self) -> Result<Status, Box<UnitClientError>> {
        self.status_api().get_status().await.or_else(|err| {
            if let OpenAPIError::LegacyClient(client_error) = err {
                Err(Box::new(UnitClientError::new(
                    client_error,
                    self.control_socket.to_string(),
                    "/status".to_string(),
                )))
            } else {
                Err(Box::new(UnitClientError::OpenAPIError { source: err }))
            }
        })
    }

    pub fn applications_api(&self) -> Box<dyn ApplicationsApi + 'static> {
        new_openapi_client!(self, ApplicationsApiClient, ApplicationsApi)
    }

    pub async fn applications(&self) -> Result<HashMap<String, ConfigApplication>, Box<UnitClientError>> {
        self.applications_api().get_applications().await.or_else(|err| {
            if let OpenAPIError::LegacyClient(client_error) = err {
                Err(Box::new(UnitClientError::new(
                    client_error,
                    self.control_socket.to_string(),
                    "/applications".to_string(),
                )))
            } else {
                Err(Box::new(UnitClientError::OpenAPIError { source: err }))
            }
        })
    }

    pub async fn per_application_api(&self) -> Box<dyn AppsApi + 'static> {
        new_openapi_client!(self, AppsApiClient, AppsApi)
    }

    pub async fn restart_application(&self, name: &String) -> Result<HashMap<String, String>, Box<UnitClientError>> {
        self.per_application_api()
            .await
            .get_app_restart(name.as_str())
            .await
            .or_else(|err| {
                if let OpenAPIError::LegacyClient(client_error) = err {
                    Err(Box::new(UnitClientError::new(
                        client_error,
                        self.control_socket.to_string(),
                        format!("/control/applications/{}/restart", name),
                    )))
                } else {
                    Err(Box::new(UnitClientError::OpenAPIError { source: err }))
                }
            })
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

    // Integration tests

    /// The live tests below talk to a running unitd only through the control
    /// socket named in UNITCTL_TEST_CONTROL_SOCKET, for example
    /// "unix:@unit-test", "unix:/run/unit/control.sock" or
    /// "http://127.0.0.1:8081".  They never search the host for unitd
    /// processes: a host can run several, and the first one found can belong
    /// to someone else.  When the variable is unset or empty, the live tests
    /// skip.  When it is set, they fail if the address does not parse or no
    /// unitd answers on it.
    const TEST_CONTROL_SOCKET_VAR: &str = "UNITCTL_TEST_CONTROL_SOCKET";

    #[derive(Debug)]
    enum TestControlSocket {
        Skip,
        Use(ControlSocket),
    }

    /// Decides from the value of UNITCTL_TEST_CONTROL_SOCKET what a live test
    /// does.  It reads no environment and opens no connection.
    fn test_control_socket_from(value: Option<String>) -> Result<TestControlSocket, UnitClientError> {
        match value {
            None => Ok(TestControlSocket::Skip),
            Some(value) if value.is_empty() => Ok(TestControlSocket::Skip),
            Some(value) => ControlSocket::try_from(value).map(TestControlSocket::Use),
        }
    }

    /// Returns the control socket a live test must use, or None when the
    /// test is to skip.  Panics when the variable holds an address that does
    /// not parse or that is not valid Unicode.
    fn live_test_control_socket(test_name: &str) -> Option<ControlSocket> {
        let value = match std::env::var(TEST_CONTROL_SOCKET_VAR) {
            Ok(value) => Some(value),
            Err(std::env::VarError::NotPresent) => None,
            Err(std::env::VarError::NotUnicode(value)) => {
                panic!("{} is not valid Unicode: {:?}", TEST_CONTROL_SOCKET_VAR, value)
            }
        };
        match test_control_socket_from(value) {
            Ok(TestControlSocket::Skip) => {
                eprintln!(
                    "{}: skipped, {} is not set (example: {}=unix:@unit-test)",
                    test_name, TEST_CONTROL_SOCKET_VAR, TEST_CONTROL_SOCKET_VAR
                );
                None
            }
            Ok(TestControlSocket::Use(control_socket)) => {
                eprintln!("{}: using control socket {}", test_name, control_socket);
                Some(control_socket)
            }
            Err(error) => panic!(
                "{} does not hold a control socket address: {}",
                TEST_CONTROL_SOCKET_VAR, error
            ),
        }
    }

    #[test]
    fn an_unset_test_control_socket_skips() {
        assert!(matches!(test_control_socket_from(None), Ok(TestControlSocket::Skip)));
    }

    #[test]
    fn an_empty_test_control_socket_skips() {
        assert!(matches!(
            test_control_socket_from(Some(String::new())),
            Ok(TestControlSocket::Skip)
        ));
    }

    #[test]
    fn a_test_control_socket_is_used_as_given() {
        for (value, expected) in [
            ("unix:@unit-test", "unix:@unit-test"),
            ("unix:/run/unit/control.sock", "unix:/run/unit/control.sock"),
            ("http://127.0.0.1:8081", "http://127.0.0.1:8081/"),
        ] {
            match test_control_socket_from(Some(value.to_string())) {
                Ok(TestControlSocket::Use(control_socket)) => assert_eq!(control_socket.to_string(), expected),
                other => panic!("{} gave {:?}", value, other),
            }
        }
    }

    #[test]
    fn an_invalid_test_control_socket_is_an_error() {
        match test_control_socket_from(Some("http://not a host".to_string())) {
            Err(error) => assert!(
                error.to_string().contains("http://not a host"),
                "the error does not name the address: {}",
                error
            ),
            other => panic!("an invalid address gave {:?}", other),
        }
    }

    #[tokio::test]
    async fn can_connect_to_unit_api() {
        let Some(control_socket) = live_test_control_socket("can_connect_to_unit_api") else {
            return;
        };
        let unit_client = UnitClient::new(control_socket.clone());
        assert!(
            unit_client.is_running().await,
            "no unitd answered on {}",
            control_socket
        );
    }

    #[tokio::test]
    async fn can_get_unit_status() {
        let Some(control_socket) = live_test_control_socket("can_get_unit_status") else {
            return;
        };
        let unit_client = UnitClient::new(control_socket);
        let status = unit_client.status().await.expect("Unable to get unit status");
        println!("Unit status: {:?}", status);
    }

    #[tokio::test]
    async fn can_get_unit_listeners() {
        let Some(control_socket) = live_test_control_socket("can_get_unit_listeners") else {
            return;
        };
        let unit_client = UnitClient::new(control_socket);
        let listeners = unit_client.listeners().await.expect("Unable to get Unit listeners");
        println!("Unit listeners: {:?}", listeners.keys().collect::<Vec<_>>());
    }
}
