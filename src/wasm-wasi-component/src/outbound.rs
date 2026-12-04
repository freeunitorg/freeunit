//! Outbound HTTP for guests: the allow-list of "access": {"outbound"}, the
//! address policy that is applied after name resolution, and the sender.
//!
//! The allow-list names origins.  A name can resolve to any address, so the
//! host resolves it here, checks every address against the policy of the
//! entry that matched, and connects only to an address that passed.  It
//! never hands the name to a resolver again after the check.

use bytes::Bytes;
use std::collections::BTreeSet;
use std::future::{poll_fn, Future};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr};
use std::pin::{pin, Pin};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::task::{ready, Context, Poll};
use std::time::Duration;
use tokio::io::{AsyncRead, AsyncWrite};
use tokio::net::TcpStream;
use tokio::sync::{oneshot, OwnedSemaphorePermit, Semaphore};
use wasmtime_wasi_http::io::TokioIo;
use wasmtime_wasi_http::p2::bindings::http::types::{
    ErrorCode, TlsAlertReceivedPayload,
};
use wasmtime_wasi_http::{Error, RequestOptions, WasiBody, WasiHttpHooks};

/// The name of the option in log lines and errors.
const OPTION: &str = "\"access\": {\"outbound\"}";

/// Host maxima of the request timeouts.  A guest may ask for less; it gets
/// at most these, and these when it asks for nothing.  Wasmtime takes any
/// 64-bit number of nanoseconds from the guest, and the stock sender waits
/// 600 s by default, so without a maximum a guest decides how long it holds
/// a connection slot, a socket and a resolver thread.
///
/// Connect covers the name lookup, the TCP connection and the TLS handshake:
/// 30 s is ten times a slow path and the usual limit of HTTP clients.  The
/// response head and each later read get 60 s, the default read timeout of
/// many reverse proxies, which a backend behind one must already meet.
const MAX_CONNECT_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_FIRST_BYTE_TIMEOUT: Duration = Duration::from_secs(60);
const MAX_BETWEEN_BYTES_TIMEOUT: Duration = Duration::from_secs(60);

/// Outbound requests in flight in one worker process, from the start of the
/// name lookup until the connection ends.  Each holds a socket, and the
/// first 64 also hold the threads of name lookups.  64 stays far below the
/// usual descriptor limit of 1024, so the worker keeps descriptors for its
/// own requests and for the files of its guests.  Above it a request fails
/// at once with connection-limit-reached.
const MAX_IN_FLIGHT: usize = 64;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Scheme {
    Http,
    Https,
}

impl Scheme {
    fn from_prefix(s: &str) -> Option<(Scheme, &str)> {
        if let Some(rest) = s.strip_prefix("http://") {
            return Some((Scheme::Http, rest));
        }
        if let Some(rest) = s.strip_prefix("https://") {
            return Some((Scheme::Https, rest));
        }
        None
    }

    fn default_port(self) -> u16 {
        match self {
            Scheme::Http => 80,
            Scheme::Https => 443,
        }
    }

    fn as_str(self) -> &'static str {
        match self {
            Scheme::Http => "http",
            Scheme::Https => "https",
        }
    }
}

/// Which addresses a matching entry lets a request reach.  The order is the
/// order of preference when several entries match one request: the entry
/// that names the target most exactly wins.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
enum Reach {
    /// A wildcard name or "*": public addresses only.
    Public,
    /// An exact DNS name: public and private addresses.
    Private,
    /// Exactly "localhost": any address except a cloud platform endpoint.
    Any,
    /// An IP address, which the target must equal: that address, whatever
    /// its class.
    Exact,
}

#[derive(PartialEq, Eq, Debug)]
enum HostPattern {
    Ip(IpAddr),
    Name(String),
    /// Every name below a domain.  Holds the domain with a leading dot, so
    /// that a suffix test cannot match "evil-example.org" for "example.org".
    Below(String),
}

#[derive(Debug)]
struct Entry {
    scheme: Scheme,
    host: HostPattern,
    port: u16,
    text: String,
}

/// The parsed value of "access": {"outbound"}.  Empty means that every
/// request is refused.
#[derive(Default, Debug)]
pub struct AllowList {
    /// The entry "*".
    any: bool,
    entries: Vec<Entry>,
}

/// The entry that allows a request, and what it lets the request reach.
#[derive(Debug, PartialEq, Eq)]
struct Match<'a> {
    reach: Reach,
    entry: &'a str,
}

impl AllowList {
    /// Parses the entries again.  The controller has validated them, but
    /// this is the side that enforces them, so it does not rely on that.
    pub fn parse<S: AsRef<str>>(list: &[S]) -> Result<AllowList, String> {
        let mut allow = AllowList::default();

        for text in list {
            let text = text.as_ref();

            if text == "*" {
                allow.any = true;
                continue;
            }

            match parse_entry(text) {
                Some(entry) => allow.entries.push(entry),
                None => {
                    return Err(format!(
                        "the {OPTION} entry \"{text}\" is not valid"
                    ))
                }
            }
        }

        Ok(allow)
    }

    fn check(&self, target: &Target) -> Option<Match<'_>> {
        let mut best = None;

        if self.any {
            best = Some(Match {
                reach: Reach::Public,
                entry: "*",
            });
        }

        for e in &self.entries {
            if e.scheme != target.scheme || e.port != target.port {
                continue;
            }

            let reach = match (&e.host, &target.host) {
                (HostPattern::Ip(a), TargetHost::Ip(b)) if a == b => {
                    Reach::Exact
                }
                (HostPattern::Name(a), TargetHost::Name(b)) if a == b => {
                    if a == "localhost" {
                        Reach::Any
                    } else {
                        Reach::Private
                    }
                }
                (HostPattern::Below(d), TargetHost::Name(b))
                    if b.len() > d.len() && b.ends_with(d.as_str()) =>
                {
                    Reach::Public
                }
                _ => continue,
            };

            if best.as_ref().is_none_or(|m: &Match| m.reach < reach) {
                best = Some(Match {
                    reach,
                    entry: &e.text,
                });
            }
        }

        best
    }
}

fn parse_entry(text: &str) -> Option<Entry> {
    let (scheme, rest) = Scheme::from_prefix(text)?;
    let (host, port) = split_authority(rest)?;

    let port = match port {
        None => scheme.default_port(),
        Some(p) => parse_port(p)?,
    };

    let host = match parse_host(host)? {
        TargetHost::Ip(ip) => HostPattern::Ip(ip),
        TargetHost::Name(name) => HostPattern::Name(name),
        TargetHost::Below(domain) => HostPattern::Below(domain),
    };

    Some(Entry {
        scheme,
        host,
        port,
        text: text.to_string(),
    })
}

/// Splits "host", "host:port", "[v6]" or "[v6]:port".  Refuses anything with
/// a path, a query, a fragment or user information.
fn split_authority(s: &str) -> Option<(&str, Option<&str>)> {
    if s.contains(['/', '?', '#', '@']) {
        return None;
    }

    let (host, after) = if s.starts_with('[') {
        let close = s.find(']')?;
        (s.get(..close + 1)?, s.get(close + 1..)?)
    } else {
        match s.find(':') {
            Some(i) => (s.get(..i)?, s.get(i..)?),
            None => (s, ""),
        }
    };

    if after.is_empty() {
        return Some((host, None));
    }

    Some((host, Some(after.strip_prefix(':')?)))
}

fn parse_port(s: &str) -> Option<u16> {
    if s.is_empty() || s.len() > 5 || !s.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }

    match s.parse::<u16>() {
        Ok(0) | Err(_) => None,
        Ok(port) => Some(port),
    }
}

/// The host of an entry or of a request.  A request has no `Below`; the
/// caller refuses it there.
#[derive(Clone, PartialEq, Eq, Debug)]
enum TargetHost {
    Ip(IpAddr),
    /// Lowercase ASCII.
    Name(String),
    /// "*.domain": the domain with a leading dot, lowercase.
    Below(String),
}

fn parse_host(host: &str) -> Option<TargetHost> {
    if let Some(inner) = host.strip_prefix('[') {
        let inner = inner.strip_suffix(']')?;
        let ip = inner.parse::<Ipv6Addr>().ok()?;
        return Some(TargetHost::Ip(canonical(IpAddr::V6(ip))));
    }

    // Digits and dots are an IPv4 address or nothing.  A resolver would
    // read "127.1" or "2130706433" as 127.0.0.1, so a name of that shape
    // must not reach one as a name.
    if !host.is_empty() && host.bytes().all(|b| b.is_ascii_digit() || b == b'.')
    {
        let ip = host.parse::<Ipv4Addr>().ok()?;
        return Some(TargetHost::Ip(IpAddr::V4(ip)));
    }

    if let Some(domain) = host.strip_prefix("*.") {
        if !valid_dns_name(domain) {
            return None;
        }
        return Some(TargetHost::Below(format!(
            ".{}",
            domain.to_ascii_lowercase()
        )));
    }

    if !valid_dns_name(host) {
        return None;
    }

    Some(TargetHost::Name(host.to_ascii_lowercase()))
}

/// Letters, digits and hyphens in labels of 1 to 63 bytes, at most 253 in
/// all, no hyphen at either end of a label, and a last label that is not a
/// number.  No trailing dot: "example.org." would be a second spelling of
/// one origin.
fn valid_dns_name(name: &str) -> bool {
    if name.is_empty() || name.len() > 253 {
        return false;
    }

    let mut last = "";

    for label in name.split('.') {
        if label.is_empty()
            || label.len() > 63
            || label.starts_with('-')
            || label.ends_with('-')
            || !label
                .bytes()
                .all(|b| b.is_ascii_alphanumeric() || b == b'-')
        {
            return false;
        }
        last = label;
    }

    !inet_number(last)
}

/// Whether a label is a number as inet_aton() reads it: decimal digits, or
/// "0x" and hexadecimal digits.  getaddrinfo() reads a name whose labels are
/// all such numbers ("0x7f000001", "0x7f.0x1") as an IPv4 address, and such
/// a name always ends in one.  Refusing it in the last label keeps every
/// numeric spelling of an address out of the name rules.
fn inet_number(label: &str) -> bool {
    if label.bytes().all(|b| b.is_ascii_digit()) {
        return true;
    }

    match label
        .strip_prefix("0x")
        .or_else(|| label.strip_prefix("0X"))
    {
        Some(hex) => hex.bytes().all(|b| b.is_ascii_hexdigit()),
        None => false,
    }
}

/// An IPv4-mapped IPv6 address is its IPv4 address, for matching, for the
/// address policy and for the connection.
fn canonical(ip: IpAddr) -> IpAddr {
    match ip {
        IpAddr::V6(v6) => match v6.to_ipv4_mapped() {
            Some(v4) => IpAddr::V4(v4),
            None => ip,
        },
        IpAddr::V4(_) => ip,
    }
}

/// The scheme, host and port of an outbound request.
#[derive(Debug)]
struct Target {
    scheme: Scheme,
    host: TargetHost,
    port: u16,
}

impl Target {
    /// Reads the target from the URI that the connection is made to.  The
    /// `Host` header is not consulted: Wasmtime forbids a guest to set it
    /// and derives it from this same authority.
    fn from_uri(uri: &http::Uri) -> Option<Target> {
        let scheme = match uri.scheme_str()? {
            "http" => Scheme::Http,
            "https" => Scheme::Https,
            _ => return None,
        };

        let (host, port) = split_authority(uri.authority()?.as_str())?;

        let port = match port {
            None => scheme.default_port(),
            Some(p) => parse_port(p)?,
        };

        let host = match parse_host(host)? {
            TargetHost::Below(_) => return None,
            host => host,
        };

        Some(Target { scheme, host, port })
    }

    fn origin(&self) -> String {
        let scheme = self.scheme.as_str();
        let port = self.port;

        match &self.host {
            TargetHost::Ip(IpAddr::V6(ip)) => {
                format!("{scheme}://[{ip}]:{port}")
            }
            TargetHost::Ip(IpAddr::V4(ip)) => format!("{scheme}://{ip}:{port}"),
            TargetHost::Name(n) | TargetHost::Below(n) => {
                format!("{scheme}://{n}:{port}")
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum AddrClass {
    Public,
    Private,
    /// Loopback, link-local, unspecified, multicast, broadcast or reserved.
    Local(&'static str),
    /// A cloud platform endpoint: instance metadata, credentials, the agent
    /// channel of the host.  Only an entry that names the address reaches it.
    Metadata,
}

impl AddrClass {
    fn strictness(self) -> u8 {
        match self {
            AddrClass::Public => 0,
            AddrClass::Private => 1,
            AddrClass::Local(_) => 2,
            AddrClass::Metadata => 3,
        }
    }

    /// The class of the two that fewer entries may reach.
    fn stricter(self, other: AddrClass) -> AddrClass {
        if other.strictness() > self.strictness() {
            other
        } else {
            self
        }
    }
}

/// Cloud platform endpoints whose ranges the rules would otherwise allow,
/// or which have an address of their own: AWS, GCP and others at
/// 169.254.169.254 (link-local anyway), AWS over IPv6 at fd00:ec2::254 (in
/// the unique local range), Alibaba Cloud at 100.100.100.200 (in the shared
/// address space) and the Azure WireServer at 168.63.129.16 (a public
/// address).  The list is the one of wasmCloud, which closed the same gaps:
/// https://github.com/wasmCloud/wasmCloud/blob/015459c847daa8914c94f90e02259e2654eb4748/crates/wash-runtime/src/host/egress_policy.rs
const METADATA_V4: [Ipv4Addr; 3] = [
    Ipv4Addr::new(169, 254, 169, 254),
    Ipv4Addr::new(100, 100, 100, 200),
    Ipv4Addr::new(168, 63, 129, 16),
];
const METADATA_V6: [Ipv6Addr; 1] =
    [Ipv6Addr::new(0xfd00, 0xec2, 0, 0, 0, 0, 0, 0x254)];

fn classify(ip: IpAddr) -> AddrClass {
    match canonical(ip) {
        IpAddr::V4(v4) => classify_v4(v4),
        IpAddr::V6(v6) => classify_v6(v6),
    }
}

fn classify_v4(ip: Ipv4Addr) -> AddrClass {
    if METADATA_V4.contains(&ip) {
        return AddrClass::Metadata;
    }

    let [a, b, c, _] = ip.octets();

    match (a, b, c) {
        (0, _, _) => AddrClass::Local("unspecified"),
        (127, _, _) => AddrClass::Local("loopback"),
        (169, 254, _) => AddrClass::Local("link-local"),
        (224..=239, _, _) => AddrClass::Local("multicast"),
        // 240.0.0.0/4 and the broadcast address.
        (240..=255, _, _) => AddrClass::Local("reserved"),
        (10, _, _) => AddrClass::Private,
        (172, 16..=31, _) => AddrClass::Private,
        (192, 168, _) => AddrClass::Private,
        (100, 64..=127, _) => AddrClass::Private,
        // Special-purpose ranges that the table of the design does not
        // name: protocol assignments, the benchmark network and the three
        // documentation networks.  None of them is a public service, so
        // they get the private rule.
        (192, 0, 0) | (192, 0, 2) | (198, 51, 100) | (203, 0, 113) => {
            AddrClass::Private
        }
        (198, 18..=19, _) => AddrClass::Private,
        _ => AddrClass::Public,
    }
}

fn classify_v6(ip: Ipv6Addr) -> AddrClass {
    let s = ip.segments();

    if ip.is_unspecified() {
        return AddrClass::Local("unspecified");
    }
    if ip.is_loopback() {
        return AddrClass::Local("loopback");
    }
    if s[0] & 0xffc0 == 0xfe80 {
        return AddrClass::Local("link-local");
    }
    if s[0] & 0xff00 == 0xff00 {
        return AddrClass::Local("multicast");
    }
    if METADATA_V6.contains(&ip) {
        return AddrClass::Metadata;
    }

    let o = ip.octets();
    let last32 = Ipv4Addr::new(o[12], o[13], o[14], o[15]);

    // Forms that carry an IPv4 address in the last 32 bits: the deprecated
    // IPv4-compatible ::a.b.c.d and the NAT64 prefix 64:ff9b::/96.  The
    // packet goes to that IPv4 address, so it decides the class.
    if s[..6] == [0, 0, 0, 0, 0, 0] || s[..6] == [0x64, 0xff9b, 0, 0, 0, 0] {
        return classify_v4(last32);
    }

    // 6to4 carries an IPv4 address in bits 16 to 47.  A relay sends the
    // packet there, so that address and the private rule both apply.
    if s[0] == 0x2002 {
        let v4 = Ipv4Addr::new(o[2], o[3], o[4], o[5]);
        return AddrClass::Private.stricter(classify_v4(v4));
    }

    // The local-use NAT64 prefix 64:ff9b:1::/48.  Its translator may use a
    // /96 inside it (the IPv4 address in the last 32 bits) or the whole /48
    // (the IPv4 address in bits 48 to 63 and 72 to 87, RFC 6052).  Both
    // readings apply, the second unless bits 48 to 95 are zero, which is
    // the /96 form.
    if s[0] == 0x0064 && s[1] == 0xff9b && s[2] == 1 {
        let mut class = AddrClass::Private.stricter(classify_v4(last32));

        if o[6..12] != [0, 0, 0, 0, 0, 0] {
            let v4_48 = Ipv4Addr::new(o[6], o[7], o[9], o[10]);
            class = class.stricter(classify_v4(v4_48));
        }

        return class;
    }

    // The rest of ::/8, which also holds the NAT64 prefixes above, is
    // reserved.  Among it is the IPv4-translated form ::ffff:0:a.b.c.d,
    // which a translator may forward to that address.
    if s[0] & 0xff00 == 0 {
        return AddrClass::Local("reserved");
    }

    // fc00::/7 unique local, fec0::/10 deprecated site-local, and prefixes
    // that are no public service or hide another network: Teredo
    // 2001::/32, benchmarking 2001:2::/48, documentation 2001:db8::/32 and
    // 3fff::/20, SRv6 5f00::/16 and discard 100::/64.
    if s[0] & 0xfe00 == 0xfc00
        || s[0] & 0xffc0 == 0xfec0
        || (s[0] == 0x2001 && s[1] == 0)
        || (s[0] == 0x2001 && s[1] == 2 && s[2] == 0)
        || (s[0] == 0x2001 && s[1] == 0x0db8)
        || (s[0] == 0x3fff && s[1] & 0xf000 == 0)
        || s[0] == 0x5f00
        || s[..4] == [0x0100, 0, 0, 0]
    {
        return AddrClass::Private;
    }

    AddrClass::Public
}

/// Applies the address policy.  On refusal returns why, for the log.
fn permit(reach: Reach, ip: IpAddr) -> Result<(), String> {
    let class = classify(ip);

    let allowed = match (reach, class) {
        (Reach::Exact, _) => true,
        (_, AddrClass::Metadata) => false,
        (Reach::Any, _) => true,
        (Reach::Private, AddrClass::Local(_)) => false,
        (Reach::Private, _) => true,
        (Reach::Public, AddrClass::Public) => true,
        (Reach::Public, _) => false,
    };

    if allowed {
        return Ok(());
    }

    let what = match class {
        AddrClass::Local(kind) => kind,
        AddrClass::Private => "private",
        AddrClass::Public => "public",
        AddrClass::Metadata => "cloud platform endpoint",
    };

    let rule = match (reach, class) {
        (_, AddrClass::Metadata) => {
            "allows it only through an entry that names its IP address"
        }
        (Reach::Public, _) => "allows only public addresses",
        _ => {
            "does not allow loopback, link-local, unspecified, \
              multicast or reserved addresses"
        }
    };

    Err(format!("{ip} is a {what} address, and the entry {rule}"))
}

/// What the module needs to send outbound requests: the allow-list and the
/// TLS client configuration.
pub struct Outbound {
    allow: &'static AllowList,
    /// Built on the first `https` request of the process, so that a worker
    /// that never sends one never reads the trust store.  `None` when that
    /// failed, which is logged once.
    tls: OnceLock<Option<Arc<rustls::ClientConfig>>>,
    /// One permit for each request in flight; see `MAX_IN_FLIGHT`.
    in_flight: Arc<Semaphore>,
}

impl Outbound {
    pub fn new(allow: &'static AllowList) -> Outbound {
        Outbound::with_limit(allow, MAX_IN_FLIGHT)
    }

    fn with_limit(allow: &'static AllowList, limit: usize) -> Outbound {
        Outbound {
            allow,
            tls: OnceLock::new(),
            in_flight: Arc::new(Semaphore::new(limit)),
        }
    }

    /// Reading the trust store blocks this runtime thread for the time it
    /// takes to read a few hundred kilobytes, once per process.  Concurrent
    /// first requests wait for that one read.
    fn tls(&self) -> Option<Arc<rustls::ClientConfig>> {
        self.tls
            .get_or_init(|| match tls_config() {
                Ok(config) => Some(Arc::new(config)),
                Err(e) => {
                    warn(&format!("outbound HTTPS: no TLS configuration: {e}"));
                    None
                }
            })
            .clone()
    }

    pub fn hooks(&'static self) -> OutboundHttp {
        OutboundHttp { outbound: self }
    }
}

/// The TLS client configuration: rustls with the ring provider, the trust
/// store of the system (or the files that `SSL_CERT_FILE` and `SSL_CERT_DIR`
/// name), HTTP/1.1 only.
fn tls_config() -> Result<rustls::ClientConfig, rustls::Error> {
    let loaded = rustls_native_certs::load_native_certs();

    for err in &loaded.errors {
        warn(&format!(
            "outbound HTTPS: failed to read a trusted certificate: {err}"
        ));
    }

    let mut roots = rustls::RootCertStore::empty();
    let (_, ignored) = roots.add_parsable_certificates(loaded.certs);

    if ignored != 0 {
        warn(&format!(
            "outbound HTTPS: {ignored} trusted certificates could not be parsed"
        ));
    }

    if roots.is_empty() {
        warn(
            "outbound HTTPS: no trusted certificates; \
             every HTTPS request will fail the certificate check",
        );
    }

    // rustls 0.23.48 deprecates the ring provider because it has no
    // post-quantum key exchange.  The provider that has one, aws-lc-rs,
    // needs cmake and a C toolchain for its own build, which the packages
    // of this module do not have.  Classical key exchange is what the
    // stock sender of Wasmtime 48 offers too.
    #[allow(deprecated)]
    let provider = Arc::new(rustls::crypto::ring::default_provider());

    let mut config = rustls::ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .with_root_certificates(roots)
        .with_no_client_auth();

    config.alpn_protocols = vec![b"http/1.1".to_vec()];

    Ok(config)
}

/// The log of the process.  The unit tests run without libunit, so they
/// print instead; that also keeps libunit out of the test binary.
#[cfg(not(test))]
fn warn(msg: &str) {
    crate::log_warn(msg);
}

#[cfg(test)]
fn warn(msg: &str) {
    eprintln!("{msg}");
}

/// Logs a refused request, once for each origin in this process.
fn log_refusal(target: &Target, why: &str) {
    log_once(
        target,
        &format!(
            "outbound HTTP request to {} refused by {OPTION}: {why}",
            target.origin()
        ),
    );
}

/// Logs one line about an origin, once for each origin in this process.  A
/// guest decides how many distinct origins it tries, so the set of logged
/// ones is bounded and logging stops when it is full.
fn log_once(target: &Target, line: &str) {
    const MAX_LOGGED: usize = 256;

    struct Logged {
        origins: BTreeSet<String>,
        full: bool,
    }

    static LOGGED: Mutex<Logged> = Mutex::new(Logged {
        origins: BTreeSet::new(),
        full: false,
    });

    let origin = target.origin();

    // `panic = 'abort'` means a lock is never poisoned; take the value
    // rather than unwrap anyway.
    let mut logged = match LOGGED.lock() {
        Ok(logged) => logged,
        Err(e) => e.into_inner(),
    };

    if logged.origins.contains(&origin) {
        return;
    }

    if logged.origins.len() >= MAX_LOGGED {
        if !logged.full {
            logged.full = true;
            warn(&format!(
                "outbound HTTP: {MAX_LOGGED} origins logged, \
                 further refusals and failures are not logged"
            ));
        }
        return;
    }

    warn(line);

    logged.origins.insert(origin);
}

/// The `wasi:http` hooks of a store.  Every outbound request of a guest
/// reaches `send_request` here; Wasmtime has no other path to the network
/// for a component in the `wasi:http/proxy` world.
pub struct OutboundHttp {
    outbound: &'static Outbound,
}

type IoFuture = Box<dyn Future<Output = Result<(), Error>> + Send>;

impl WasiHttpHooks for OutboundHttp {
    fn send_request(
        &mut self,
        request: http::Request<WasiBody>,
        options: Option<RequestOptions>,
        _fut: Box<dyn Future<Output = Result<(), Error>> + Send>,
    ) -> Box<
        dyn Future<Output = Result<(http::Response<WasiBody>, IoFuture), Error>>
            + Send,
    > {
        let outbound = self.outbound;

        Box::new(async move { outbound.send(request, options).await })
    }

    /// Tells a certificate the client does not trust apart from other TLS
    /// failures, so that the guest can report it.
    fn p2_error_from_tls(&mut self, err: &std::io::Error) -> ErrorCode {
        let rustls_err = err
            .get_ref()
            .and_then(|e| e.downcast_ref::<rustls::Error>());

        match rustls_err {
            Some(rustls::Error::InvalidCertificate(_)) => {
                ErrorCode::TlsCertificateError
            }
            Some(rustls::Error::AlertReceived(alert)) => {
                ErrorCode::TlsAlertReceived(TlsAlertReceivedPayload {
                    alert_id: Some(u8::from(*alert)),
                    alert_message: Some(format!("{alert:?}")),
                })
            }
            _ => ErrorCode::TlsProtocolError,
        }
    }
}

trait Stream: AsyncRead + AsyncWrite + Send + Unpin + 'static {}

impl<T> Stream for T where T: AsyncRead + AsyncWrite + Send + Unpin + 'static {}

impl Outbound {
    /// Sends one request on a new connection.
    ///
    /// Adapted from `default_send_request()` in
    /// `crates/wasi-http/src/default_send_request.rs` of Wasmtime 48
    /// (Apache-2.0 WITH LLVM-exception).  The changes: the allow-list and
    /// the address check before the connection, a connection to a checked
    /// address rather than to the name, the trust store of the system, ALPN
    /// for HTTP/1.1 only, a TLS handshake inside the connect timeout, and no
    /// `expect()`.
    async fn send(
        &self,
        mut req: http::Request<WasiBody>,
        options: Option<RequestOptions>,
    ) -> Result<(http::Response<WasiBody>, IoFuture), Error> {
        // The connection target comes from the URI and nothing else.
        let Some(target) = Target::from_uri(req.uri()) else {
            return Err(Error::HttpRequestUriInvalid);
        };

        let Some(found) = self.allow.check(&target) else {
            log_refusal(&target, "no entry matches it");
            return Err(Error::HttpRequestDenied);
        };

        // Held until the connection ends: by this function, then by the
        // connection future that it returns.
        let Ok(permit) = self.in_flight.clone().try_acquire_owned() else {
            static LOGGED: AtomicBool = AtomicBool::new(false);

            if !LOGGED.swap(true, Ordering::Relaxed) {
                warn(&format!(
                    "outbound HTTP: {MAX_IN_FLIGHT} requests in flight in \
                     this process, further ones get connection-limit-reached"
                ));
            }

            return Err(Error::ConnectionLimitReached);
        };

        let (connect_timeout, first_byte_timeout, between_bytes_timeout) =
            timeouts(options);

        let stream = match tokio::time::timeout(
            connect_timeout,
            self.connect(&target, &found),
        )
        .await
        {
            Ok(stream) => stream?,
            Err(_) => return Err(Error::ConnectionTimeout),
        };

        let (mut sender, conn) = match tokio::time::timeout(
            connect_timeout,
            hyper::client::conn::http1::Builder::new()
                .handshake::<_, WasiBody>(TokioIo::new(stream)),
        )
        .await
        {
            Ok(handshake) => handshake?,
            Err(_) => return Err(Error::ConnectionTimeout),
        };

        // The request still holds the scheme and the authority.  On the
        // wire they belong only in a request to a proxy, and hyper does not
        // remove them, so send the origin form.  Wasmtime 48.0.6 and later
        // refuse a path that does not start with "/" (GHSA-5qpp-g3j2-8frx);
        // check it again here, because this is where an absolute form would
        // reach another host.
        let path = origin_form(req.uri().path_and_query().map(|p| p.as_str()))
            .ok_or(Error::HttpRequestUriInvalid)?;

        *req.uri_mut() = http::Uri::builder()
            .path_and_query(path)
            .build()
            .map_err(|_| Error::HttpRequestUriInvalid)?;

        // The body holds the sender.  When the guest drops the response or
        // its body, or the store that holds them ends, the receiver below
        // wakes and the connection future ends with it.  The stock sender
        // of Wasmtime 48 lets the connection run on in that case, which
        // Wasmtime 51 fixed (bytecodealliance/wasmtime pull request 14743).
        let (dropped_tx, dropped_rx) = oneshot::channel::<()>();

        let send = async move {
            let res = tokio::time::timeout(
                first_byte_timeout,
                sender.send_request(req),
            )
            .await
            .map_err(|_| Error::ConnectionReadTimeout)?
            .map_err(Error::from)?;

            // Tokio panics on an interval of zero, so clamp it to 1 ns.
            let between_bytes_timeout =
                if between_bytes_timeout == Duration::ZERO {
                    Duration::new(0, 1)
                } else {
                    between_bytes_timeout
                };

            let mut timeout = tokio::time::interval(between_bytes_timeout);
            timeout.reset();

            Ok::<_, Error>(res.map(|incoming| IncomingResponseBody {
                incoming,
                timeout,
                _dropped: dropped_tx,
            }))
        };

        let mut send = pin!(send);
        let mut conn = Some(conn);

        // Wait for the response head while driving the connection.
        let res = poll_fn(|cx| match send.as_mut().poll(cx) {
            Poll::Ready(res) => Poll::Ready(res),
            Poll::Pending => {
                let Some(fut) = conn.as_mut() else {
                    return Poll::Pending;
                };
                let res = ready!(Pin::new(fut).poll(cx));
                conn = None;
                match res {
                    Ok(()) => send.as_mut().poll(cx),
                    Err(err) => Poll::Ready(Err(Error::from(err))),
                }
            }
        })
        .await?;

        let io: IoFuture = Box::new(async move {
            let _permit: OwnedSemaphorePermit = permit;

            let Some(conn) = conn.take() else {
                return Ok(());
            };

            let conn = pin!(conn);

            match futures::future::select(conn, dropped_rx).await {
                futures::future::Either::Left((Ok(()), _)) => Ok(()),
                futures::future::Either::Left((Err(err), _)) => {
                    if err.is_timeout() {
                        return Err(Error::HttpResponseTimeout);
                    }
                    Err(err.into())
                }
                // The body is gone, so nobody reads the rest.
                futures::future::Either::Right(_) => Ok(()),
            }
        });

        Ok((res.map(http_body_util::BodyExt::boxed_unsync), io))
    }

    /// Resolves the target, checks every address and connects to the first
    /// one that passes and answers.  TLS for `https`.
    async fn connect(
        &self,
        target: &Target,
        found: &Match<'_>,
    ) -> Result<Box<dyn Stream>, Error> {
        let addrs: Vec<SocketAddr> = match &target.host {
            TargetHost::Ip(ip) => vec![SocketAddr::new(*ip, target.port)],
            TargetHost::Name(name) => {
                match tokio::net::lookup_host((name.as_str(), target.port))
                    .await
                {
                    Ok(addrs) => addrs.collect(),
                    Err(e) => {
                        log_once(
                            target,
                            &format!(
                                "outbound HTTP request to {} failed: \
                                 name lookup: {e}",
                                target.origin()
                            ),
                        );
                        return Err(dns_error());
                    }
                }
            }
            TargetHost::Below(_) => return Err(Error::HttpRequestUriInvalid),
        };

        let mut allowed = Vec::new();
        let mut refusal = None;

        for addr in addrs {
            let ip = canonical(addr.ip());

            match permit(found.reach, ip) {
                Ok(()) => allowed.push(SocketAddr::new(ip, addr.port())),
                Err(why) => {
                    refusal.get_or_insert(why);
                }
            }
        }

        if allowed.is_empty() {
            let Some(why) = refusal else {
                return Err(dns_error());
            };

            log_refusal(target, &format!("entry \"{}\": {why}", found.entry));
            return Err(Error::DestinationIpProhibited);
        }

        let mut last_err = None;
        let mut tcp = None;

        for addr in allowed {
            match TcpStream::connect(addr).await {
                Ok(stream) => {
                    tcp = Some(stream);
                    break;
                }
                Err(e) => last_err = Some(e),
            }
        }

        let Some(tcp) = tcp else {
            return Err(match last_err {
                Some(e) => Error::Connect(e),
                None => Error::ConnectionRefused,
            });
        };

        if target.scheme == Scheme::Http {
            return Ok(Box::new(tcp));
        }

        // `None` only when building the configuration failed, which is
        // logged there.
        let Some(config) = self.tls() else {
            return Err(Error::TlsProtocolError);
        };

        // The name for SNI and for the certificate check is the host of the
        // request, not the address that it resolved to.
        let server_name = match &target.host {
            TargetHost::Ip(ip) => rustls::pki_types::ServerName::from(*ip),
            TargetHost::Name(name) | TargetHost::Below(name) => {
                rustls::pki_types::ServerName::try_from(name.as_str())
                    .map_err(|_| Error::HttpRequestUriInvalid)?
                    .to_owned()
            }
        };

        let tls = tokio_rustls::TlsConnector::from(config)
            .connect(server_name, tcp)
            .await
            .map_err(Error::Tls)?;

        Ok(Box::new(tls))
    }
}

/// The request timeouts: what the guest asked for, at most the host
/// maxima, and the maxima when it asked for nothing.
fn timeouts(options: Option<RequestOptions>) -> (Duration, Duration, Duration) {
    let pick = |asked: Option<Duration>, max: Duration| match asked {
        Some(asked) => asked.min(max),
        None => max,
    };

    (
        pick(options.and_then(|o| o.connect_timeout), MAX_CONNECT_TIMEOUT),
        pick(
            options.and_then(|o| o.first_byte_timeout),
            MAX_FIRST_BYTE_TIMEOUT,
        ),
        pick(
            options.and_then(|o| o.between_bytes_timeout),
            MAX_BETWEEN_BYTES_TIMEOUT,
        ),
    )
}

/// The request target in origin form.  Wasmtime 48.0.6 and later refuse a
/// path that does not start with "/" or "?" (GHSA-5qpp-g3j2-8frx); check it
/// again here, because this is where an absolute form would reach another
/// host.  An empty path is "/" (RFC 9112, section 3.2.1), also before a
/// query: "?x" is sent as "/?x".
fn origin_form(path: Option<&str>) -> Option<String> {
    match path {
        None | Some("") => Some("/".to_string()),
        Some(p) if p.starts_with('/') => Some(p.to_string()),
        Some(p) if p.starts_with('?') => Some(format!("/{p}")),
        Some(_) => None,
    }
}

/// The error of a failed name lookup.  The text of the resolver is logged,
/// not given to the guest: it would tell a guest under "*" more about the
/// DNS of the host than whether the name has a usable address.
fn dns_error() -> Error {
    Error::DnsError {
        rcode: Some("address not available".to_string()),
        info_code: None,
    }
}

/// The response body with the between-bytes timeout of the request.  It
/// passes each frame on as hyper reads it; nothing is collected.
///
/// From `default_send_request()` of Wasmtime 48 (Apache-2.0 WITH
/// LLVM-exception).  Added: the sender that ends the connection future
/// when the body is dropped.
struct IncomingResponseBody {
    incoming: hyper::body::Incoming,
    timeout: tokio::time::Interval,
    _dropped: oneshot::Sender<()>,
}

impl http_body::Body for IncomingResponseBody {
    type Data = Bytes;
    type Error = Error;

    fn poll_frame(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Option<Result<http_body::Frame<Bytes>, Error>>> {
        match Pin::new(&mut self.as_mut().incoming).poll_frame(cx) {
            Poll::Ready(None) => Poll::Ready(None),
            Poll::Ready(Some(Err(err))) => {
                let err = if err.is_timeout() {
                    Error::HttpResponseTimeout
                } else {
                    Error::from(err)
                };
                Poll::Ready(Some(Err(err)))
            }
            Poll::Ready(Some(Ok(frame))) => {
                self.timeout.reset();
                Poll::Ready(Some(Ok(frame)))
            }
            Poll::Pending => {
                ready!(self.timeout.poll_tick(cx));
                Poll::Ready(Some(Err(Error::ConnectionReadTimeout)))
            }
        }
    }

    fn is_end_stream(&self) -> bool {
        self.incoming.is_end_stream()
    }

    fn size_hint(&self) -> http_body::SizeHint {
        self.incoming.size_hint()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn allow(list: &[&str]) -> AllowList {
        match AllowList::parse(list) {
            Ok(a) => a,
            Err(e) => panic!("{e}"),
        }
    }

    fn target(url: &str) -> Target {
        let uri: http::Uri = match url.parse() {
            Ok(u) => u,
            Err(e) => panic!("{url}: {e}"),
        };
        match Target::from_uri(&uri) {
            Some(t) => t,
            None => panic!("{url}: no target"),
        }
    }

    fn reach(list: &[&str], url: &str) -> Option<Reach> {
        allow(list).check(&target(url)).map(|m| m.reach)
    }

    #[test]
    fn parse_refuses_malformed() {
        for bad in [
            "",
            "example.org",
            "ftp://example.org",
            "HTTP://example.org",
            "http://",
            "http://example.org/",
            "http://example.org/path",
            "http://example.org?q",
            "http://example.org#f",
            "http://user@example.org",
            "http://example.org:",
            "http://example.org:0",
            "http://example.org:65536",
            "http://example.org:+80",
            "http://example.org:80:80",
            "http://exa_mple.org",
            "http://-example.org",
            "http://example.org.",
            "http://example..org",
            "http://*",
            "http://*.",
            "http://a.*.example.org",
            "http://**.example.org",
            "http://*example.org",
            "http://127.1",
            "http://256.0.0.1",
            "http://01.2.3.4",
            "http://example.123",
            "http://[::1",
            "http://[::1]x",
            "http://[example.org]",
            "http://::1",
            "*.example.org",
            "**",
            "http://0x7f000001",
            "http://0x7f.0x1",
            "http://0X1",
            "http://a.0x",
        ] {
            assert!(AllowList::parse(&[bad]).is_err(), "{bad}");
        }
    }

    #[test]
    fn parse_accepts_valid() {
        allow(&[
            "*",
            "http://example.org",
            "https://Example.ORG:8443",
            "https://*.example.org",
            "http://127.0.0.1:8081",
            "http://[::1]:8081",
            "http://[::ffff:10.0.0.1]",
            "http://localhost",
            "http://xn--bcher-kva.example",
            "http://0xg1",
            "http://0x1.example",
        ]);
    }

    #[test]
    fn scheme_host_port_must_match() {
        let list = ["http://127.0.0.1:8081"];

        assert_eq!(reach(&list, "http://127.0.0.1:8081/x"), Some(Reach::Exact));
        assert_eq!(reach(&list, "http://127.0.0.1:8082/"), None);
        assert_eq!(reach(&list, "https://127.0.0.1:8081/"), None);
        assert_eq!(reach(&list, "http://127.0.0.2:8081/"), None);
        assert_eq!(reach(&list, "http://localhost:8081/"), None);
    }

    #[test]
    fn default_port() {
        assert_eq!(
            reach(&["https://example.org"], "https://example.org/"),
            Some(Reach::Private)
        );
        assert_eq!(
            reach(&["https://example.org"], "https://example.org:443/"),
            Some(Reach::Private)
        );
        assert_eq!(
            reach(&["https://example.org"], "https://example.org:8443/"),
            None
        );
        assert_eq!(
            reach(&["https://example.org"], "http://example.org/"),
            None
        );
        assert_eq!(
            reach(&["http://example.org"], "http://example.org:80/"),
            Some(Reach::Private)
        );
    }

    #[test]
    fn names_compare_without_case() {
        assert_eq!(
            reach(&["https://Example.ORG"], "https://eXample.org/"),
            Some(Reach::Private)
        );
    }

    #[test]
    fn wildcard() {
        let list = ["https://*.example.org"];

        assert_eq!(reach(&list, "https://a.example.org/"), Some(Reach::Public));
        assert_eq!(
            reach(&list, "https://a.b.example.org/"),
            Some(Reach::Public)
        );
        assert_eq!(reach(&list, "https://example.org/"), None);
        assert_eq!(reach(&list, "https://evil-example.org/"), None);
        assert_eq!(reach(&list, "https://a.example.org.evil/"), None);
        assert_eq!(reach(&list, "http://a.example.org/"), None);
    }

    #[test]
    fn star() {
        assert_eq!(reach(&["*"], "http://example.org/"), Some(Reach::Public));
        assert_eq!(
            reach(&["*"], "https://example.org:1/"),
            Some(Reach::Public)
        );
        assert_eq!(
            reach(&["*"], "http://127.0.0.1:8081/"),
            Some(Reach::Public)
        );
    }

    #[test]
    fn most_exact_entry_wins() {
        let list = ["*", "https://*.example.org", "https://a.example.org"];
        assert_eq!(
            reach(&list, "https://a.example.org/"),
            Some(Reach::Private)
        );

        let list = ["*", "http://10.0.0.1"];
        assert_eq!(reach(&list, "http://10.0.0.1/"), Some(Reach::Exact));
    }

    #[test]
    fn localhost_reaches_loopback() {
        assert_eq!(
            reach(&["http://localhost:8081"], "http://LOCALHOST:8081/"),
            Some(Reach::Any)
        );
    }

    #[test]
    fn ip_targets_need_ip_entries() {
        assert_eq!(reach(&["http://localhost"], "http://127.0.0.1/"), None);
        assert_eq!(
            reach(&["http://[::ffff:10.0.0.1]"], "http://10.0.0.1/"),
            Some(Reach::Exact)
        );
        assert_eq!(
            reach(&["http://10.0.0.1"], "http://[::ffff:10.0.0.1]/"),
            Some(Reach::Exact)
        );
    }

    #[test]
    fn odd_targets_are_refused() {
        for url in [
            "http://user@example.org/",
            "http://127.1/",
            "http://example.org.:80/",
            "http://example.org:99999/",
            "http://example.org:/",
            "http://0x7f000001/",
            "http://0x7f.0x1/",
            "http://0X7F.0.0.0x1/",
        ] {
            let uri: http::Uri = match url.parse() {
                Ok(u) => u,
                Err(_) => continue,
            };
            assert!(Target::from_uri(&uri).is_none(), "{url}");
        }
    }

    fn ip(s: &str) -> IpAddr {
        match s.parse() {
            Ok(ip) => ip,
            Err(e) => panic!("{s}: {e}"),
        }
    }

    #[test]
    fn address_classes() {
        for (addr, class) in [
            ("8.8.8.8", AddrClass::Public),
            ("10.1.2.3", AddrClass::Private),
            ("172.16.0.1", AddrClass::Private),
            ("172.31.255.255", AddrClass::Private),
            ("172.32.0.1", AddrClass::Public),
            ("192.168.1.1", AddrClass::Private),
            ("100.64.0.1", AddrClass::Private),
            ("100.128.0.1", AddrClass::Public),
            ("127.0.0.1", AddrClass::Local("loopback")),
            ("169.254.1.1", AddrClass::Local("link-local")),
            ("0.0.0.0", AddrClass::Local("unspecified")),
            ("224.0.0.1", AddrClass::Local("multicast")),
            ("255.255.255.255", AddrClass::Local("reserved")),
            ("::1", AddrClass::Local("loopback")),
            ("::", AddrClass::Local("unspecified")),
            ("fe80::1", AddrClass::Local("link-local")),
            ("ff02::1", AddrClass::Local("multicast")),
            ("fd00::1", AddrClass::Private),
            ("::ffff:127.0.0.1", AddrClass::Local("loopback")),
            ("::ffff:10.0.0.1", AddrClass::Private),
            ("::ffff:8.8.8.8", AddrClass::Public),
            ("::127.0.0.1", AddrClass::Local("loopback")),
            ("64:ff9b::a9fe:101", AddrClass::Local("link-local")),
            ("2002:808:808::1", AddrClass::Private),
            ("2002:7f00:1::1", AddrClass::Local("loopback")),
            ("2002:a00:1::1", AddrClass::Private),
            ("64:ff9b:1::808:808", AddrClass::Private),
            ("64:ff9b:1::7f00:1", AddrClass::Local("loopback")),
            ("64:ff9b:1:7f00:1::808:808", AddrClass::Local("loopback")),
            ("64:ff9b:1:a00:1::808:808", AddrClass::Private),
            ("::ffff:0:7f00:1", AddrClass::Local("reserved")),
            ("::ffff:0:a00:5", AddrClass::Local("reserved")),
            ("::1:7f00:1", AddrClass::Local("reserved")),
            ("3fff::1", AddrClass::Private),
            ("3fff:fff::1", AddrClass::Private),
            ("3fff:1000::1", AddrClass::Public),
            ("5f00::1", AddrClass::Private),
            ("2001:2::1", AddrClass::Private),
            ("2001:3::1", AddrClass::Public),
            ("2001:4860:4860::8888", AddrClass::Public),
        ] {
            assert_eq!(classify(ip(addr)), class, "{addr}");
        }
    }

    #[test]
    fn address_policy() {
        assert!(permit(Reach::Any, ip("127.0.0.1")).is_ok());
        assert!(permit(Reach::Any, ip("10.0.0.1")).is_ok());
        assert!(permit(Reach::Private, ip("10.0.0.1")).is_ok());
        assert!(permit(Reach::Private, ip("8.8.8.8")).is_ok());
        assert!(permit(Reach::Private, ip("127.0.0.1")).is_err());
        assert!(permit(Reach::Private, ip("169.254.1.1")).is_err());
        assert!(permit(Reach::Exact, ip("127.0.0.1")).is_ok());
        assert!(permit(Reach::Private, ip("::ffff:127.0.0.1")).is_err());
        assert!(permit(Reach::Public, ip("8.8.8.8")).is_ok());
        assert!(permit(Reach::Public, ip("10.0.0.1")).is_err());
        assert!(permit(Reach::Public, ip("fd00::1")).is_err());
        assert!(permit(Reach::Public, ip("127.0.0.1")).is_err());
    }

    #[test]
    fn cloud_platform_endpoints() {
        for addr in [
            "169.254.169.254",
            "100.100.100.200",
            "168.63.129.16",
            "fd00:ec2::254",
            "::ffff:168.63.129.16",
            "::ffff:100.100.100.200",
            "64:ff9b::a9fe:a9fe",
            "2002:a9fe:a9fe::1",
        ] {
            assert_eq!(classify(ip(addr)), AddrClass::Metadata, "{addr}");

            for reach in [Reach::Public, Reach::Private, Reach::Any] {
                assert!(permit(reach, ip(addr)).is_err(), "{addr} {reach:?}");
            }

            assert!(permit(Reach::Exact, ip(addr)).is_ok(), "{addr}");
        }

        // Neighbours keep their range's class.
        assert_eq!(classify(ip("168.63.129.15")), AddrClass::Public);
        assert_eq!(classify(ip("100.100.100.201")), AddrClass::Private);
        assert_eq!(classify(ip("fd00:ec2::253")), AddrClass::Private);

        // From the entry to the policy: only an entry that names the
        // address reaches it.
        for (list, url, reach) in [
            (vec!["*"], "http://168.63.129.16/", Reach::Public),
            (vec!["*"], "http://[fd00:ec2::254]/", Reach::Public),
            (
                vec!["*", "http://168.63.129.16"],
                "http://168.63.129.16/",
                Reach::Exact,
            ),
            (
                vec!["http://[fd00:ec2::254]"],
                "http://[fd00:ec2::254]/",
                Reach::Exact,
            ),
        ] {
            let a = allow(&list);
            let t = target(url);
            let found = a.check(&t).map(|m| m.reach);
            assert_eq!(found, Some(reach), "{url}");
            if let TargetHost::Ip(addr) = t.host {
                assert_eq!(
                    permit(reach, addr).is_ok(),
                    reach == Reach::Exact,
                    "{url}"
                );
            }
        }
    }

    #[test]
    fn timeouts_are_bounded() {
        assert_eq!(
            timeouts(None),
            (
                MAX_CONNECT_TIMEOUT,
                MAX_FIRST_BYTE_TIMEOUT,
                MAX_BETWEEN_BYTES_TIMEOUT
            )
        );

        let huge = Some(Duration::from_nanos(u64::MAX));
        assert_eq!(
            timeouts(Some(RequestOptions {
                connect_timeout: huge,
                first_byte_timeout: huge,
                between_bytes_timeout: huge,
            })),
            (
                MAX_CONNECT_TIMEOUT,
                MAX_FIRST_BYTE_TIMEOUT,
                MAX_BETWEEN_BYTES_TIMEOUT
            )
        );

        let short = Duration::from_millis(5);
        assert_eq!(
            timeouts(Some(RequestOptions {
                connect_timeout: Some(short),
                first_byte_timeout: Some(short),
                between_bytes_timeout: None,
            })),
            (short, short, MAX_BETWEEN_BYTES_TIMEOUT)
        );
    }

    #[test]
    fn origin_form_of_the_target() {
        assert_eq!(origin_form(None).as_deref(), Some("/"));
        assert_eq!(origin_form(Some("")).as_deref(), Some("/"));
        assert_eq!(origin_form(Some("/a?b")).as_deref(), Some("/a?b"));
        assert_eq!(origin_form(Some("?x")).as_deref(), Some("/?x"));
        assert_eq!(origin_form(Some("http://other/")), None);
        assert_eq!(origin_form(Some("*")), None);
    }

    #[test]
    fn dns_errors_say_nothing_more() {
        let text = format!("{}", dns_error());
        assert_eq!(text, "DNS error: rcode address not available");
    }

    fn runtime() -> tokio::runtime::Runtime {
        match tokio::runtime::Builder::new_multi_thread()
            .enable_all()
            .build()
        {
            Ok(rt) => rt,
            Err(e) => panic!("{e}"),
        }
    }

    fn request(url: &str) -> http::Request<WasiBody> {
        use http_body_util::BodyExt;

        let body = http_body_util::Empty::<Bytes>::new()
            .map_err(|e: std::convert::Infallible| -> Error { match e {} })
            .boxed_unsync();

        match http::Request::builder().uri(url).body(body) {
            Ok(r) => r,
            Err(e) => panic!("{e}"),
        }
    }

    fn leak<T>(t: T) -> &'static T {
        Box::leak(Box::new(t))
    }

    /// A backend that answers each connection with a response head and the
    /// first 10 of 100 body bytes, then reads whatever the client sends.  It
    /// reports for each connection the request line, and then "eof" when the
    /// client closes the connection, or "open" when it is still open after
    /// 8 s.
    fn stalling_backend(
        answer: bool,
    ) -> (u16, std::sync::mpsc::Receiver<String>) {
        use std::io::{Read, Write};

        let listener = match std::net::TcpListener::bind("127.0.0.1:0") {
            Ok(l) => l,
            Err(e) => panic!("{e}"),
        };
        let port = match listener.local_addr() {
            Ok(a) => a.port(),
            Err(e) => panic!("{e}"),
        };
        let (tx, rx) = std::sync::mpsc::channel();

        std::thread::spawn(move || {
            for conn in listener.incoming() {
                let Ok(mut conn) = conn else { return };
                let tx = tx.clone();

                std::thread::spawn(move || {
                    let mut head = Vec::new();
                    let mut buf = [0u8; 1024];

                    while !head.windows(4).any(|w| w == b"\r\n\r\n") {
                        match conn.read(&mut buf) {
                            Ok(0) | Err(_) => return,
                            Ok(n) => head.extend_from_slice(&buf[..n]),
                        }
                    }

                    let line = String::from_utf8_lossy(&head)
                        .lines()
                        .next()
                        .unwrap_or("")
                        .to_string();
                    let _ = tx.send(line);

                    if !answer {
                        std::thread::sleep(Duration::from_secs(10));
                        return;
                    }

                    let _ = conn.write_all(
                        b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n\
                          0123456789",
                    );
                    let _ = conn.set_read_timeout(Some(Duration::from_secs(1)));
                    let start = std::time::Instant::now();

                    let state = loop {
                        match conn.read(&mut buf) {
                            Ok(0) => break "eof",
                            Err(e)
                                if e.kind()
                                    != std::io::ErrorKind::WouldBlock
                                    && e.kind()
                                        != std::io::ErrorKind::TimedOut =>
                            {
                                break "eof"
                            }
                            _ => {}
                        }
                        if start.elapsed() > Duration::from_secs(8) {
                            break "open";
                        }
                    };
                    let _ = tx.send(state.to_string());
                });
            }
        });

        (port, rx)
    }

    /// A request body that never ends, as a guest stream fed from another
    /// endless response would be.
    fn endless_request(url: &str) -> http::Request<WasiBody> {
        use http_body_util::BodyExt;

        let chunks = futures::stream::repeat_with(|| {
            Ok::<_, Error>(http_body::Frame::data(Bytes::from_static(
                &[b'x'; 1024],
            )))
        });
        let body = http_body_util::StreamBody::new(chunks).boxed_unsync();

        match http::Request::builder().method("POST").uri(url).body(body) {
            Ok(r) => r,
            Err(e) => panic!("{e}"),
        }
    }

    /// The case of bytecodealliance/wasmtime pull request 14743: the backend
    /// answers while the request body still streams, and the guest drops
    /// the response.  hyper would go on sending the endless request body,
    /// so the connection ends only because the dropped body ends it.
    #[test]
    fn connection_ends_with_the_body() {
        let (port, rx) = stalling_backend(true);
        let url = format!("http://127.0.0.1:{port}/?x");
        let entry = format!("http://127.0.0.1:{port}");
        let outbound = leak(Outbound::with_limit(leak(allow(&[&entry])), 1));

        runtime().block_on(async {
            let req = endless_request(&url);
            let (resp, io) = match outbound.send(req, None).await {
                Ok(r) => r,
                Err(e) => panic!("{e}"),
            };

            // Detached, as the 0.3 host of Wasmtime 48 runs it: only the
            // body can end it.
            let io = tokio::spawn(Pin::from(io));

            drop(resp);

            let ended = tokio::time::timeout(Duration::from_secs(3), io).await;
            assert!(ended.is_ok(), "the connection outlived the body");
            assert_eq!(outbound.in_flight.available_permits(), 1);
        });

        // "?x" went out in origin form.
        assert_eq!(
            rx.recv_timeout(Duration::from_secs(5)).ok().as_deref(),
            Some("POST /?x HTTP/1.1")
        );
        assert_eq!(
            rx.recv_timeout(Duration::from_secs(15)).ok().as_deref(),
            Some("eof")
        );
    }

    #[test]
    fn requests_in_flight_are_limited() {
        let (port, rx) = stalling_backend(false);
        let url = format!("http://127.0.0.1:{port}/");
        let entry = format!("http://127.0.0.1:{port}");
        let outbound = leak(Outbound::with_limit(leak(allow(&[&entry])), 1));

        runtime().block_on(async {
            let first = tokio::spawn(outbound.send(request(&url), None));

            // The first request reached the backend and waits for it.
            let rx = tokio::task::spawn_blocking(move || {
                rx.recv_timeout(Duration::from_secs(5)).ok()
            });
            assert!(matches!(rx.await, Ok(Some(_))));

            let second = tokio::time::timeout(
                Duration::from_secs(1),
                outbound.send(request(&url), None),
            )
            .await;
            assert!(
                matches!(second, Ok(Err(Error::ConnectionLimitReached))),
                "the second request was not refused at once"
            );

            // Ending the first request frees its slot.
            first.abort();
            let _ = first.await;
            assert_eq!(outbound.in_flight.available_permits(), 1);
        });
    }

    /// The same entries and verdicts as test_wasm_component_outbound_agree
    /// in test/test_wasm-wasi-component.py, which puts them through the
    /// validation of the controller.  Both must give these verdicts, so an
    /// entry that the controller accepts never stops the module.
    const AGREEMENT: &[(&str, bool)] = &[
        ("*", true),
        ("http://example.org", true),
        ("https://Example.ORG:8443", true),
        ("https://*.example.org", true),
        ("http://127.0.0.1:8000", true),
        ("http://[::1]:8000", true),
        ("http://localhost", true),
        ("", false),
        ("h", false),
        ("http://", false),
        ("http://[", false),
        ("http://example.org:", false),
        ("http://[]", false),
        ("http://[:]", false),
        ("http://[::]", true),
        ("http://[:1:2:3:4:5:6:7:8]", false),
        ("http://[:1::]", false),
        ("http://[::1:]", false),
        ("http://[1::2:]", false),
        ("http://[::ffff:01.2.3.4]", false),
        ("http://[::ffff:0001.2.3.4]", false),
        ("http://[::ffff:1..2.3]", false),
        ("http://[1:2:3:4:5:6:7::]", true),
        ("http://[::2:3:4:5:6:7:8]", true),
        ("http://[::ffff:127.0.0.1]", true),
        ("http://[::1.2.3.4]", true),
        ("http://[1.2.3.4]", false),
        ("http://[fe80::1%25eth0]", false),
        ("http://[FE80::1]", true),
        ("http://[1:2:3:4:5:6:7:8]", true),
        ("http://[1:2:3:4:5:6:7:8:9]", false),
        ("http://[00001::]", false),
        ("http://[1::2::3]", false),
        ("http://[::ffff:256.1.1.1]", false),
        ("http://[::ffff:1.2.3]", false),
        ("http://[a]", false),
        ("http://[::1]]", false),
        ("http://[::1]x", false),
        ("http://[::1]:", false),
        ("http://[::1]:0", false),
        ("http://[::1]:65535", true),
        ("http://::1", false),
        ("http://example.org:00080", true),
        ("http://example.org:080", true),
        ("http://example.org:123456", false),
        ("http://example.org:99999999999999999999", false),
        ("http://example.org:+80", false),
        ("http://exa\u{0}mple.org", false),
        ("http://ex\u{e9}mple.org", false),
        ("http://xn--exmple-cua.org", true),
        ("http://a", true),
        ("http://1a", true),
        ("http://a.1", false),
        ("http://0x7f.1", false),
        ("http://0x7f000001", false),
        ("http://0x7f.0x1", false),
        ("http://0X1", false),
        ("http://a.0x", false),
        ("http://0xg1", true),
        ("http://2130706433", false),
        ("http://127.1", false),
        ("http://1.2.3.04", false),
        ("http://0.0.0.0", true),
        ("http://255.255.255.255", true),
        ("http://1.2.3.4.5", false),
        ("http://.", false),
        ("http://*.localhost", true),
        ("http://*.", false),
        ("http://*", false),
        ("https://*.*.example.org", false),
        ("*.example.org", false),
        ("http://example.org/", false),
        ("http://user@example.org", false),
        ("http://exa_mple.org", false),
        ("http://-a.org", false),
        ("http://a-.org", false),
        ("http://example.org.", false),
        ("HTTP://example.org", false),
        (" http://example.org", false),
        ("http://example.org ", false),
        ("http://%s%n%V%%", false),
        ("http://[::ffff:0:7f00:1]", true),
        ("http://[fd00:ec2::254]", true),
        ("http://168.63.129.16", true),
        ("http://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.org", true),
        ("http://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.org", false),
    ];

    #[test]
    fn parsers_agree() {
        for (entry, valid) in AGREEMENT {
            assert_eq!(AllowList::parse(&[entry]).is_ok(), *valid, "{entry:?}");
        }

        let n253 = [
            "a".repeat(63),
            "b".repeat(63),
            "c".repeat(63),
            "d".repeat(61),
        ]
        .join(".");
        let n254 = format!("{n253}d");

        for (entry, valid) in [
            (format!("http://{n253}"), true),
            (format!("http://{n254}"), false),
            (format!("http://*.{n253}"), true),
            (format!("http://{}", "a".repeat(5000)), false),
        ] {
            assert_eq!(AllowList::parse(&[&entry]).is_ok(), valid, "{entry}");
        }
    }
}
