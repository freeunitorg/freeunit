#![allow(non_camel_case_types)]

//! OpenTelemetry trace export for FreeUnit.
//!
//! Two OTLP transports, selected at runtime by `settings/telemetry/protocol`:
//! `"http"` (default) uses the blocking reqwest client and needs no async
//! executor; `"grpc"` uses tonic over a small multi-thread tokio runtime that
//! this crate owns (built lazily, dropped on shutdown). Both are driven by the
//! stable dedicated-thread `BatchSpanProcessor`. v1 is plaintext only — no TLS
//! to the collector on either transport.
//!
//! A finished span is handed to C as a raw `*mut BoxedSpan`. Ending the span
//! (on drop in `nxt_otel_rs_send_trace`) enqueues it into the batch processor,
//! which exports it from its own background thread.

use opentelemetry::global;
use opentelemetry::global::{BoxedSpan, BoxedTracer};
use opentelemetry::trace::{
    Span, SpanContext, SpanId, SpanKind, Status, TraceContextExt, TraceFlags,
    TraceId, TraceState, Tracer, TracerProvider,
};
use opentelemetry::{Context, Key, KeyValue, StringValue, Value};
use opentelemetry_otlp::{
    Protocol, RetryPolicy, SpanExporter, WithExportConfig, WithHttpConfig,
    WithTonicConfig,
};
use opentelemetry_sdk::error::OTelSdkResult;
use opentelemetry_sdk::trace::{
    BatchConfigBuilder, BatchSpanProcessor, Sampler, SdkTracerProvider, SpanData,
    SpanExporter as SdkSpanExporter,
};
use opentelemetry_sdk::Resource;
use std::ffi::{c_char, CStr, CString};
use std::net::IpAddr;
use std::str::FromStr;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc;
use std::sync::{Mutex, OnceLock, RwLock};
use std::time::{Duration, SystemTime};
use std::{ptr, slice};

const TRACEPARENT_HEADER_LEN: u8 = 55;
const EXPORT_TIMEOUT: Duration = Duration::from_secs(10);
const MAX_QUEUE_SIZE: usize = 4096;
const SERVICE_NAME: &str = "FreeUnit";
const TRACER_NAME: &str = "FreeUnit";
/// The span name until the request method is known, and the name for a
/// method that is reported as "_OTHER".
const SPAN_NAME: &str = "HTTP";

/// The methods of RFC 9110, PATCH (RFC 5789) and QUERY (RFC 10008), which
/// the semantic conventions name as known.
const KNOWN_METHODS: [&str; 10] = [
    "GET", "HEAD", "POST", "PUT", "DELETE", "CONNECT", "OPTIONS", "TRACE",
    "PATCH", "QUERY",
];

/// Replaces KNOWN_METHODS with a comma-separated list, when it is set.
const KNOWN_METHODS_ENV: &str = "OTEL_INSTRUMENTATION_HTTP_KNOWN_METHODS";

const NXT_LOG_ERR: nxt_uint_t = 1;

/// Return values of `nxt_otel_rs_shutdown_bounded`.
///
/// These are mirrored as `NXT_OTEL_SHUTDOWN_*` in `src/nxt_otel.h`, which is
/// the only consumer; the two lists must be kept in step.
const NXT_OTEL_SHUTDOWN_TIMEOUT: u8 = 0;
const NXT_OTEL_SHUTDOWN_FLUSHED: u8 = 1;
const NXT_OTEL_SHUTDOWN_FAILED: u8 = 2;

/// Span attribute keys, indexed by the `nxt_otel_attr_id_t` id C sends.
///
/// `Key::from_static_str` is a `const fn` over a `&'static str`, so a key
/// costs no allocation and no `strlen` -- where the previous string-key FFI
/// copied all eleven of these compile-time constants onto the heap on every
/// traced request.
///
/// This table and `nxt_otel_attr_id_t` in `src/nxt_otel.h` are one contract:
/// the id indexes this array directly, so the order must match exactly.
/// The `[Key; NXT_OTEL_ATTR_MAX]` annotation makes a mismatched element count
/// a compile error, so a key added here without extending the count cannot
/// ship. It cannot check the C enum itself -- the ids stay a reviewed
/// contract -- but it catches the half of the mistake that lives on this side.
///
/// These follow the stable OpenTelemetry HTTP semantic conventions
/// (<https://opentelemetry.io/docs/specs/semconv/http/http-spans/>);
/// "http.flavor"/"http.user_agent" from older drafts are superseded by
/// "network.protocol.version"/"user_agent.original". "unit.application.*" are
/// FreeUnit-specific: a reverse proxy can't know the served app, but Unit can.
static ATTR_KEYS: [Key; NXT_OTEL_ATTR_MAX] = [
    Key::from_static_str("url.path"),
    Key::from_static_str("url.scheme"),
    Key::from_static_str("network.protocol.version"),
    Key::from_static_str("user_agent.original"),
    Key::from_static_str("server.address"),
    Key::from_static_str("client.address"),
    Key::from_static_str("unit.application.name"),
    Key::from_static_str("unit.application.type"),
    Key::from_static_str("http.response.status_code"),
    Key::from_static_str("http.request.body.size"),
];

/// Must equal `NXT_OTEL_ATTR_MAX` in `src/nxt_otel.h`.
const NXT_OTEL_ATTR_MAX: usize = 10;

/// Attribute values Unit knows at compile time, interned as `&'static str`.
///
/// Building a `Value::String` from an owned `String` is the last allocation in
/// the attribute path: `StringValue` keeps a `&'static str` as it is and
/// allocates only for owned text.  C passes the id of one of these entries in
/// `nxt_otel_attr_t::ival` with `NXT_OTEL_ATTR_TYPE_STATIC`, so the values that
/// do not vary per request -- the scheme, the protocol version and the
/// application type -- cost no allocation at all.  Values that do vary (path,
/// user agent, addresses, application name) keep the owned path.
///
/// The order is the contract with `nxt_otel_value_id_t` in `src/nxt_otel.h`,
/// exactly as ATTR_KEYS is with `nxt_otel_attr_id_t`: add to the end, and add
/// there in the same commit.
static ATTR_VALUE_STRINGS: [&str; NXT_OTEL_VALUE_MAX] = [
    // scheme
    "http",
    "https",
    // network.protocol.version, the "HTTP/" prefix removed
    "1.0",
    "1.1",
    // unit.application.type, from nxt_otel_app_type_value()
    "python",
    "php",
    "perl",
    "ruby",
    "java",
    "wasm",
    "external",
    "unknown",
];

/// Must equal `NXT_OTEL_VALUE_MAX` in `src/nxt_otel.h`.
const NXT_OTEL_VALUE_MAX: usize = 12;

const NXT_OTEL_ATTR_TYPE_STR: u32 = 0;
const NXT_OTEL_ATTR_TYPE_I64: u32 = 1;
const NXT_OTEL_ATTR_TYPE_STATIC: u32 = 2;

/// One span attribute in a batch. Mirrors `nxt_otel_attr_t` in
/// `src/nxt_otel.h`; the layouts must stay identical.
#[repr(C)]
pub struct nxt_otel_attr_t {
    pub key_id: u32,
    pub r#type: u32,
    pub ival: i64,
    pub sval: nxt_str_t,
}

#[repr(C)]
pub struct nxt_str_t {
    pub length: usize,
    pub start: *const u8,
}

#[cfg(target_arch = "x86_64")]
pub type nxt_uint_t = ::std::os::raw::c_uint;

#[cfg(not(target_arch = "x86_64"))]
pub type nxt_uint_t = usize;

type nxt_otel_log_cb = unsafe extern "C" fn(log_level: nxt_uint_t, msg: *const c_char);

/// The live tracer provider. Held so we can flush and shut it down cleanly on
/// reconfigure or teardown. `None` means OTel is not currently configured.
/// `IS_INIT` mirrors it for the request path.
fn provider_slot() -> &'static Mutex<Option<SdkTracerProvider>> {
    static PROVIDER: Mutex<Option<SdkTracerProvider>> = Mutex::new(None);
    &PROVIDER
}

/// The tracer built from the live provider.
///
/// `global::tracer_provider().tracer()` takes the global provider's lock,
/// clones the provider and heap-allocates a fresh tracer on every call, but a
/// tracer is meant to be built once. Caching it leaves the request path with
/// one uncontended read lock instead. `None` means no provider is installed;
/// the request path then falls back to the global one, so behaviour is
/// unchanged either way.
fn tracer_slot() -> &'static RwLock<Option<BoxedTracer>> {
    static TRACER: RwLock<Option<BoxedTracer>> = RwLock::new(None);
    &TRACER
}

/// The tokio runtime owning the gRPC exporter's tonic channel. The blocking
/// batch processor drives export RPCs onto it from its own thread, so it must
/// outlive the provider; it is dropped in `nxt_otel_rs_shutdown_tracer`.
fn runtime_slot() -> &'static Mutex<Option<tokio::runtime::Runtime>> {
    static RT: Mutex<Option<tokio::runtime::Runtime>> = Mutex::new(None);
    &RT
}

/// Set whenever an export returns `Err`, and cleared when a new provider is
/// installed. Sticky because the `BatchSpanProcessor` throws away the result
/// of every batch it exports on its own schedule (it only propagates the one
/// forced by `force_flush`), so without this a batch that failed minutes
/// before exit would leave nothing at all for the shutdown path to report.
static EXPORT_FAILED: AtomicBool = AtomicBool::new(false);

/// Mirrors whether `provider_slot()` holds a provider.
///
/// nxt_http_request_create() reads it on every request, on the worker engine
/// threads, through `nxt_otel_rs_is_init`. That read must not take the
/// provider mutex. The mutex costs two atomic read-modify-write operations
/// per request, on one cache line that all worker threads share. A request
/// also waits for the few instructions during which init or shutdown holds
/// the mutex.
///
/// Only the router thread writes it. It is stored with `Release` after the
/// provider and the tracer are installed, and loaded with `Acquire`. So a
/// request that sees `true` also sees the tracer in `tracer_slot()`. It is
/// cleared before a shutdown takes the tracer, so that new requests stop
/// allocating `r->otel` first. A request that passed the check just before a
/// shutdown still finds `tracer_slot()` empty. It then falls back to the
/// global tracer, as it did when the check took the mutex.
static IS_INIT: AtomicBool = AtomicBool::new(false);

/// Spans in batches the exporter accepted, and spans in batches it rejected,
/// since the live provider was installed.  Read out by
/// `nxt_otel_rs_export_stats` for the `/status` API, which is the only way an
/// operator can see export health without waiting for the process to exit.
///
/// Counted in spans rather than batches because the number an operator needs
/// is "how much telemetry did I lose", and a batch is a variable-size unit
/// that answers that only by accident.  Neither counter includes spans the
/// processor dropped before an export was attempted (a full queue): that
/// happens inside the SDK, which reports it nowhere we can observe.
static SPANS_EXPORTED: AtomicU64 = AtomicU64::new(0);
static SPANS_FAILED: AtomicU64 = AtomicU64::new(0);

/// Wraps the configured OTLP exporter so a failed export is remembered in
/// `EXPORT_FAILED` even when the processor discards the result.
///
/// Everything other than `export` is delegated verbatim to the inner
/// exporter: taking the trait's defaults here would silently turn shutdown,
/// force-flush and resource propagation into no-ops.
#[derive(Debug)]
struct FailureTrackingExporter<E> {
    inner: E,
}

impl<E: SdkSpanExporter> SdkSpanExporter for FailureTrackingExporter<E> {
    async fn export(&self, batch: Vec<SpanData>) -> OTelSdkResult {
        // Count before the batch is moved into the inner exporter.
        let spans = batch.len() as u64;

        let res = self.inner.export(batch).await;

        if res.is_err() {
            // The boolean is kept alongside the counter rather than derived
            // from it: it is the fact the shutdown path asks for ("has any
            // export failed"), and it stays true even for the degenerate
            // empty batch that would add nothing to SPANS_FAILED.
            EXPORT_FAILED.store(true, Ordering::Release);
            SPANS_FAILED.fetch_add(spans, Ordering::Relaxed);
        } else {
            SPANS_EXPORTED.fetch_add(spans, Ordering::Relaxed);
        }

        res
    }

    fn shutdown_with_timeout(&self, timeout: Duration) -> OTelSdkResult {
        self.inner.shutdown_with_timeout(timeout)
    }

    fn shutdown(&self) -> OTelSdkResult {
        self.inner.shutdown()
    }

    fn force_flush(&self) -> OTelSdkResult {
        self.inner.force_flush()
    }

    fn set_resource(&mut self, resource: &Resource) {
        self.inner.set_resource(resource);
    }
}

/// The endpoint the exporter will use. It takes an empty one from the
/// environment, or falls back to the collector on localhost.
fn effective_endpoint(endpoint: &str) -> String {
    if !endpoint.is_empty() {
        return endpoint.to_string();
    }

    ["OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", "OTEL_EXPORTER_OTLP_ENDPOINT"]
        .iter()
        .find_map(|name| std::env::var(name).ok().filter(|v| !v.is_empty()))
        .unwrap_or_else(|| "http://localhost:4318".to_string())
}

/// Whether the endpoint names this host: "localhost" or a loopback address.
fn is_loopback_endpoint(endpoint: &str) -> bool {
    let Ok(url) = reqwest::Url::parse(endpoint) else {
        return false;
    };

    let Some(host) = url.host_str() else {
        return false;
    };

    let ip = host.trim_start_matches('[').trim_end_matches(']');

    host.trim_end_matches('.') == "localhost"
        || ip
            .parse::<IpAddr>()
            .is_ok_and(|addr| addr.to_canonical().is_loopback())
}

/// Which redirects the client of the exporter follows.
///
/// Only 307 and 308 keep the POST and its body. reqwest follows 301, 302 and
/// 303 with a GET, so a 200 there would count lost spans as sent; they are
/// left to fail the export. The client of a loopback collector follows only
/// to a loopback address: it has no proxy and must not reach another host.
fn redirect_policy(loopback: bool) -> reqwest::redirect::Policy {
    reqwest::redirect::Policy::custom(move |attempt| {
        if matches!(attempt.status().as_u16(), 307 | 308)
            && attempt.previous().len() <= 10
            && (!loopback || is_loopback_endpoint(attempt.url().as_str()))
        {
            attempt.follow()
        } else {
            attempt.stop()
        }
    })
}

/// Build the HTTP client of the exporter.
///
/// reqwest takes a proxy from the environment, such as `http_proxy`. A proxy
/// on another host cannot reach a collector on the loopback interface of this
/// one, so such a collector is always reached directly. `no_proxy` still
/// controls the other collectors.
fn build_http_client(endpoint: &str) -> Result<reqwest::blocking::Client, String> {
    let loopback = is_loopback_endpoint(endpoint);

    let mut client = reqwest::blocking::Client::builder()
        .timeout(EXPORT_TIMEOUT)
        .redirect(redirect_policy(loopback));

    if loopback {
        client = client.no_proxy();
    }

    client
        .build()
        .map_err(|e| format!("couldn't build otel http client: {e}"))
}

/// Build the OTLP/HTTP exporter: the blocking reqwest client, no async runtime.
///
/// opentelemetry-otlp 0.33 retries a failed export up to 3 times by default.
/// Both builders disable this. The batch worker blocks on each export, so the
/// retries would hold the queue while the collector fails. A failed batch is
/// counted as failed in /status and dropped.
fn build_http_exporter(endpoint: String) -> Result<SpanExporter, String> {
    let client = build_http_client(&effective_endpoint(&endpoint))?;

    SpanExporter::builder()
        .with_http()
        .with_http_client(client)
        .with_endpoint(endpoint)
        .with_protocol(Protocol::HttpBinary)
        .with_timeout(EXPORT_TIMEOUT)
        .with_retry_policy(RetryPolicy::disabled())
        .build()
        .map_err(|e| format!("couldn't build otel http exporter: {e}"))
}

/// Build the OTLP/gRPC exporter (tonic). A small multi-thread tokio runtime is
/// created and stashed so its reactor stays alive: the tonic channel is built
/// inside the runtime context, and the batch processor's blocking export later
/// dispatches RPCs onto it. v1 is plaintext h2c — no TLS to the collector.
fn build_grpc_exporter(endpoint: String) -> Result<SpanExporter, String> {
    let rt = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(1)
        .enable_all()
        .build()
        .map_err(|e| format!("couldn't build tokio runtime for otel grpc: {e}"))?;

    let exporter = {
        let _guard = rt.enter();
        SpanExporter::builder()
            .with_tonic()
            .with_endpoint(endpoint)
            .with_timeout(EXPORT_TIMEOUT)
            .with_retry_policy(RetryPolicy::disabled())
            .build()
            .map_err(|e| format!("couldn't build otel grpc exporter: {e}"))?
    };

    if let Ok(mut slot) = runtime_slot().lock() {
        *slot = Some(rt);
    }
    Ok(exporter)
}

/// Copy a `nxt_str_t` into an owned `String`. The caller guarantees `s.start`
/// points at `s.length` valid bytes for the duration of the call; we copy
/// because batch-exported spans outlive the request memory these reference.
unsafe fn nxt_str_to_string(s: &nxt_str_t) -> String {
    // `slice::from_raw_parts` requires a non-null, aligned pointer even when
    // the length is zero. C may hand us a `nxt_str_t` with a NULL `start` for
    // an empty or uninitialised value, so guard against it to avoid UB.
    if s.start.is_null() || s.length == 0 {
        return String::new();
    }
    // Header values are arbitrary bytes, not guaranteed UTF-8; `from_utf8_lossy`
    // replaces any invalid sequence with U+FFFD instead of constructing an
    // invalid `String` (which `from_utf8_unchecked` would — that is itself UB).
    String::from_utf8_lossy(slice::from_raw_parts(s.start, s.length)).into_owned()
}

/// Log a message through the C callback. `msg` must be a valid C string body.
unsafe fn log_err(cb: nxt_otel_log_cb, msg: String) {
    if let Ok(cmsg) = CString::new(msg) {
        cb(NXT_LOG_ERR, cmsg.as_ptr());
    }
}

/// Whether a provider is installed. Reads `IS_INIT` and takes no lock.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_is_init() -> u8 {
    IS_INIT.load(Ordering::Acquire) as u8
}

/// Report span export health for the `/status` API.
///
/// Writes the number of spans the exporter accepted and the number it
/// rejected since the live provider was installed, and returns 1 when a
/// provider is installed at all.
///
/// The counters are written whether or not a provider is installed, so on a
/// 0 return they hold whatever the previous provider left behind -- they are
/// only zeroed when a new one is installed.  A 0 return therefore means the
/// values are stale, not absent: the caller must ignore them rather than
/// report them.
///
/// The counters are read with two independent `Relaxed` loads, so a report
/// taken while an export is completing can be off by one batch.  That is
/// deliberate: this is a health gauge, not an accounting ledger, and taking a
/// lock on the export path to make the pair atomic would cost more than the
/// skew is worth.
///
/// # Safety
///
/// `exported` and `failed` must each be either null or a valid, aligned,
/// writable `uint64_t`.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_export_stats(
    exported: *mut u64,
    failed: *mut u64,
) -> u8 {
    if !exported.is_null() {
        *exported = SPANS_EXPORTED.load(Ordering::Relaxed);
    }

    if !failed.is_null() {
        *failed = SPANS_FAILED.load(Ordering::Relaxed);
    }

    nxt_otel_rs_is_init()
}

#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_uninit() {
    nxt_otel_rs_shutdown_tracer();
}

/// The resource of the spans.  "service.name" is "FreeUnit" unless
/// OTEL_SERVICE_NAME or OTEL_RESOURCE_ATTRIBUTES sets it.
///
/// The SDK reads both variables, but if both set "service.name" it takes the
/// second one.  The specification gives OTEL_SERVICE_NAME precedence, so that
/// name is set here.
fn resource() -> Resource {
    let builder = Resource::builder();

    if let Some(name) = std::env::var("OTEL_SERVICE_NAME")
        .ok()
        .filter(|v| !v.is_empty())
    {
        return builder.with_service_name(name).build();
    }

    if std::env::var("OTEL_RESOURCE_ATTRIBUTES").is_ok_and(|v| names_service(&v)) {
        return builder.build();
    }

    builder.with_service_name(SERVICE_NAME).build()
}

/// Whether an OTEL_RESOURCE_ATTRIBUTES value sets "service.name".
fn names_service(attributes: &str) -> bool {
    attributes.split(',').any(|pair| {
        pair.split_once('=').is_some_and(|(key, value)| {
            key.trim() == "service.name" && !value.trim().is_empty()
        })
    })
}

/// Initialise the global tracer provider for OTLP export.
///
/// `protocol` selects the transport: `"http"` or `"grpc"`; anything else is
/// rejected via `log_callback`.
/// Re-invoking this flushes and replaces any previously configured provider.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_init(
    log_callback: nxt_otel_log_cb,
    endpoint: *const nxt_str_t,
    protocol: *const nxt_str_t,
    sample_fraction: f64,
    batch_size: f64,
) {
    if endpoint.is_null() || protocol.is_null() {
        return;
    }

    let endpoint = nxt_str_to_string(&*endpoint);
    let proto = nxt_str_to_string(&*protocol).to_lowercase();

    if proto != "http" && proto != "grpc" {
        log_err(
            log_callback,
            format!("unsupported otel protocol {proto:?}: expected \"http\" or \"grpc\""),
        );
        return;
    }

    // Start from a clean slate: flush and drop any prior provider (and, if the
    // prior config used grpc, its tokio runtime).
    nxt_otel_rs_shutdown_tracer();

    let exporter = match if proto == "grpc" {
        build_grpc_exporter(endpoint)
    } else {
        build_http_exporter(endpoint)
    } {
        Ok(e) => e,
        Err(msg) => {
            log_err(log_callback, msg);
            return;
        }
    };

    // A new provider starts with a clean slate, so the shutdown path does not
    // normally report a failure that belonged to the exporter we replaced:
    // nxt_otel_rs_shutdown_tracer() above joins the old worker thread before
    // this runs.  It joins on a 5s budget though, and an export gets 10s, so
    // a worker still blocked on a dead collector can outlive the join and set
    // the flag after this store.  The cost is one spurious FAILED at the next
    // exit, describing a failure that was real but belonged to the old
    // exporter -- not worth a second flag to suppress.
    EXPORT_FAILED.store(false, Ordering::Release);
    SPANS_EXPORTED.store(0, Ordering::Relaxed);
    SPANS_FAILED.store(0, Ordering::Relaxed);

    let processor = BatchSpanProcessor::builder(FailureTrackingExporter { inner: exporter })
        .with_batch_config(
            BatchConfigBuilder::default()
                .with_max_export_batch_size(batch_size as usize)
                .with_max_queue_size(MAX_QUEUE_SIZE)
                .build(),
        )
        .build();

    let provider = SdkTracerProvider::builder()
        .with_span_processor(processor)
        .with_resource(resource())
        // ParentBased honours an upstream sampling decision carried in
        // traceparent; falls back to ratio sampling for new roots.
        .with_sampler(Sampler::ParentBased(Box::new(
            Sampler::TraceIdRatioBased(sample_fraction),
        )))
        .build();

    global::set_tracer_provider(provider.clone());

    if let Ok(mut slot) = tracer_slot().write() {
        *slot = Some(global::tracer_provider().tracer(TRACER_NAME));
    }

    if let Ok(mut slot) = provider_slot().lock() {
        *slot = Some(provider);
        IS_INIT.store(true, Ordering::Release);
    }
}

/// Write the span's own context as a W3C `traceparent` value.
///
/// Returns the number of bytes written, not counting the terminating NUL, and
/// the caller passes a buffer of `TRACEPARENT_HEADER_LEN + 1` bytes.  The value
/// is assembled by hand: `format!` allocated a `String` per request to produce
/// 55 bytes of hex.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_copy_traceparent(
    buf: *mut c_char,
    span: *const BoxedSpan,
) -> usize {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    const LEN: usize = TRACEPARENT_HEADER_LEN as usize;

    if buf.is_null() || span.is_null() {
        return 0;
    }

    let ctx = (*span).span_context();
    let trace_id = ctx.trace_id().to_bytes(); // 16 bytes, 32 hex
    let span_id = ctx.span_id().to_bytes(); // 8 bytes, 16 hex
    let flags = ctx.trace_flags().to_u8(); // 1 byte, 2 hex

    let mut out = [0u8; LEN];
    let mut p = 0;

    let put = |out: &mut [u8; LEN], p: &mut usize, b: u8| {
        out[*p] = HEX[(b >> 4) as usize];
        out[*p + 1] = HEX[(b & 0x0f) as usize];
        *p += 2;
    };

    out[p] = b'0';
    out[p + 1] = b'0';
    out[p + 2] = b'-';
    p += 3;

    for b in trace_id {
        put(&mut out, &mut p, b);
    }

    out[p] = b'-';
    p += 1;

    for b in span_id {
        put(&mut out, &mut p, b);
    }

    out[p] = b'-';
    p += 1;

    put(&mut out, &mut p, flags);

    debug_assert_eq!(p, LEN);

    ptr::copy_nonoverlapping(out.as_ptr() as *const c_char, buf, p);
    // null terminator
    *buf.add(p) = 0;

    p
}

/// Set a stage's semantic-convention span attributes in one call.
///
/// C accumulates a stage's attributes on its stack and crosses once, rather
/// than once per attribute: a traced request used to make eight or nine FFI
/// crossings here and allocate two `String`s at each of them. Only the values
/// still allocate, and only those that are strings.
///
/// Note this deliberately does NOT use `SpanBuilder::with_attributes`, which
/// issue #221 suggests. That would assemble the attributes while the span is
/// being built -- before C can observe the sampling decision -- which would
/// undo the `is_recording` gate that is the measured win. Attributes are set
/// after the gate, on a span already known to be recording.
///
/// Returns the number of attributes set.  C does not need it; the tests use
/// it to see that an attribute was recorded and not dropped.
///
/// # Safety
///
/// `attrs` must point at `n` initialised `nxt_otel_attr_t`, and each entry's
/// `sval` must reference bytes that stay valid for the duration of the call.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_add_attrs(
    trace: *mut BoxedSpan,
    attrs: *const nxt_otel_attr_t,
    n: usize,
) -> usize {
    if trace.is_null() || attrs.is_null() || n == 0 {
        return 0;
    }

    let attrs = slice::from_raw_parts(attrs, n);

    // Set each attribute directly rather than collecting into a Vec first.
    // `Span::set_attributes` is a default trait method that just loops over
    // `set_attribute`, and `BoxedSpan` does not override it, so a Vec here
    // would be an allocation that buys nothing. The saving this function
    // exists for is the single FFI crossing and the static keys, not batching
    // inside the SDK.
    let mut set = 0;

    for attr in attrs {
        let Some((key, value)) = attr_key_value(attr) else {
            continue;
        };

        // Cloning a Key built by `from_static_str` copies a &'static str --
        // no allocation, which is the point of the ATTR_KEYS table.
        (*trace).set_attribute(KeyValue::new(key.clone(), value));
        set += 1;
    }

    set
}

/// The key and the value of one attribute from C, or None when C and Rust
/// disagree about its key id, its type or its value id.  Such an attribute is
/// dropped: an index out of bounds must not panic across the FFI boundary.
///
/// # Safety
///
/// For `NXT_OTEL_ATTR_TYPE_STR`, `attr.sval` must reference valid bytes.
unsafe fn attr_key_value(
    attr: &nxt_otel_attr_t,
) -> Option<(&'static Key, Value)> {
    let key = ATTR_KEYS.get(attr.key_id as usize)?;

    let value = match attr.r#type {
        NXT_OTEL_ATTR_TYPE_I64 => Value::I64(attr.ival),
        NXT_OTEL_ATTR_TYPE_STR => {
            Value::String(nxt_str_to_string(&attr.sval).into())
        }
        NXT_OTEL_ATTR_TYPE_STATIC => {
            let s = ATTR_VALUE_STRINGS.get(usize::try_from(attr.ival).ok()?)?;
            Value::String(StringValue::from(*s))
        }
        _ => return None,
    };

    Some((key, value))
}

/// The known methods, when the environment replaces the default list.
fn known_methods_override() -> Option<&'static [String]> {
    static LIST: OnceLock<Option<Vec<String>>> = OnceLock::new();

    LIST.get_or_init(|| {
        std::env::var(KNOWN_METHODS_ENV)
            .ok()
            .filter(|v| !v.is_empty())
            .map(|v| {
                v.split(',')
                    .map(|m| m.trim().to_string())
                    .filter(|m| !m.is_empty())
                    .collect()
            })
    })
    .as_deref()
}

/// The method as a known one, or None.  Methods are case-sensitive.  The
/// result is static, so it costs no allocation.
fn known_method(
    method: &str,
    list: Option<&'static [String]>,
) -> Option<&'static str> {
    match list {
        None => KNOWN_METHODS.iter().copied().find(|m| *m == method),
        Some(list) => list.iter().map(String::as_str).find(|m| *m == method),
    }
}

/// The query with every value replaced by "REDACTED".
///
/// A query often carries a secret: a signature, a token, a password, a
/// one-time code.  No list of key names covers what applications call them,
/// so only the keys are kept.  The text before "=" is kept only when it is
/// surely a key:
///
/// - A parameter with nothing after "=", or with only more "=", can be a bare
///   base64 secret with its padding.  All of it is replaced, as it is for a
///   parameter without "=".
/// - A key with a separator in it, raw or encoded, is not one key: it can hold
///   the value of another parameter.
fn redact_query(query: &str) -> String {
    const REDACTED: &str = "REDACTED";
    const SEPARATORS: [&str; 10] = [
        ";", "?", "%26", "%3B", "%3b", "%3D", "%3d", "%3F", "%3f", "%23",
    ];

    let mut out = String::with_capacity(query.len());

    for (i, param) in query.split('&').enumerate() {
        if i != 0 {
            out.push('&');
        }

        if param.is_empty() {
            continue;
        }

        if let Some((key, value)) = param.split_once('=') {
            if value.bytes().any(|b| b != b'=')
                && !SEPARATORS.iter().any(|s| key.contains(s))
            {
                out.push_str(key);
                out.push('=');
            }
        }

        out.push_str(REDACTED);
    }

    out
}

/// The port that a Host header value names, `default` when it names none, or
/// None when it is not a port number.
fn host_port(host: &str, default: u16) -> Option<u16> {
    // The colons of an IPv6 literal are inside the brackets.  Otherwise the
    // host ends at the first colon, as in nxt_http_validate_host().
    let rest = match host.rfind(']') {
        Some(end) => &host[end + 1..],
        None => host,
    };

    match rest.split_once(':') {
        None | Some((_, "")) => Some(default),
        // u16::from_str() accepts a leading "+".
        Some((_, port)) if port.starts_with('+') => None,
        Some((_, port)) => port.parse().ok(),
    }
}

/// Set the attributes that come from the request line and the Host header,
/// and name the span after the method.
///
/// `host` is the value of the Host header, or NULL when the request has no
/// server address; then "server.port" is left out too.  It is also left out
/// when the header has a port that is not a number.
///
/// # Safety
///
/// Each `nxt_str_t` pointer is NULL or points at a valid string.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_set_request(
    trace: *mut BoxedSpan,
    method: *const nxt_str_t,
    query: *const nxt_str_t,
    host: *const nxt_str_t,
    tls: u8,
) {
    if trace.is_null() {
        return;
    }

    let span = &mut *trace;

    let text = |s: *const nxt_str_t| {
        if s.is_null() {
            String::new()
        } else {
            nxt_str_to_string(&*s)
        }
    };

    let method = text(method);

    match known_method(&method, known_methods_override()) {
        Some(known) => {
            span.update_name(known);
            span.set_attribute(KeyValue::new("http.request.method", known));
        }
        None => {
            span.set_attribute(KeyValue::new("http.request.method", "_OTHER"));

            // Empty when the request ended before a method was parsed.
            if !method.is_empty() {
                span.set_attribute(KeyValue::new(
                    "http.request.method_original",
                    method,
                ));
            }
        }
    }

    let query = text(query);

    if !query.is_empty() {
        span.set_attribute(KeyValue::new("url.query", redact_query(&query)));
    }

    if !host.is_null() {
        let default = if tls != 0 { 443 } else { 80 };

        if let Some(port) = host_port(&text(host), default) {
            span.set_attribute(KeyValue::new("server.port", i64::from(port)));
        }
    }
}

/// Whether the sampler kept this span.
///
/// C asks once, right after the span is built, and skips the attribute work
/// for a span that is not recording. `set_attribute` on such a span is
/// already a no-op, but its arguments are built before the call that throws
/// them away -- so without this gate, lowering `sampling_ratio` buys back the
/// exporter and nothing on the request path.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_is_recording(trace: *mut BoxedSpan) -> u8 {
    if trace.is_null() {
        return 0;
    }

    (*trace).is_recording() as u8
}

/// Mark the span as errored: a 5xx response, or with `status` 0 a request
/// that ended before a response.  "error.type" is the status code, or
/// "aborted".
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_set_error(trace: *mut BoxedSpan, status: u16) {
    if trace.is_null() {
        return;
    }

    let kind = if status == 0 {
        Value::from("aborted")
    } else {
        Value::from(status.to_string())
    };

    (*trace).set_attribute(KeyValue::new("error.type", kind));
    (*trace).set_status(Status::error(""));
}

/// Build a parent context from an inherited traceparent, if all parts parse.
///
/// In OTel 0.32 the trace id can no longer be forced onto a `SpanBuilder`; a
/// continued trace must be expressed as a remote parent `SpanContext`. The new
/// span then inherits the trace id and links to `parent_id`, and `ParentBased`
/// sampling honours the inherited `trace_flags`.
unsafe fn nxt_otel_parent_context(
    trace_id: *const c_char,
    parent_id: *const c_char,
    trace_flags: *const c_char,
    trace_state: *const nxt_str_t,
) -> Option<Context> {
    if trace_id.is_null() || parent_id.is_null() {
        return None;
    }

    let tid = TraceId::from_hex(&CStr::from_ptr(trace_id).to_string_lossy()).ok()?;
    let sid = SpanId::from_hex(&CStr::from_ptr(parent_id).to_string_lossy()).ok()?;

    let flags = if trace_flags.is_null() {
        TraceFlags::SAMPLED
    } else {
        u8::from_str_radix(CStr::from_ptr(trace_flags).to_string_lossy().trim(), 16)
            .map(TraceFlags::new)
            .unwrap_or(TraceFlags::SAMPLED)
    };

    // Forward the inherited W3C `tracestate` so vendor context is preserved on
    // the continued trace; an unparseable or absent value falls back to empty.
    let state = if trace_state.is_null() {
        TraceState::default()
    } else {
        TraceState::from_str(&nxt_str_to_string(&*trace_state)).unwrap_or_default()
    };

    let sc = SpanContext::new(tid, sid, flags, true, state);
    Some(Context::new().with_remote_span_context(sc))
}

fn nxt_otel_build_span(
    tracer: &BoxedTracer,
    parent: &Context,
    start: SystemTime,
) -> BoxedSpan {
    let builder = tracer
        .span_builder(SPAN_NAME)
        .with_kind(SpanKind::Server)
        .with_start_time(start);

    tracer.build_with_context(builder, parent)
}

/// Create the span of a request.
///
/// `elapsed_ns` is the time since the request arrived, from the router's
/// monotonic clock. The span is created only after the request header is
/// parsed, or on an error before that, so without an explicit start the SDK
/// would stamp the span with the creation time. A slow client's header read
/// would then be missing from the span, and a 408 would last zero nanoseconds.
/// The start is the wall clock now minus the elapsed time, which is the same
/// interval `$request_time` reports. Two tests in test/test_otel.py assert a
/// span duration and guard this argument: the split-header test and the 408
/// test. Dropping the argument fails only those two.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_get_or_create_trace(
    trace_id: *const c_char,
    parent_id: *const c_char,
    trace_flags: *const c_char,
    trace_state: *const nxt_str_t,
    elapsed_ns: u64,
) -> *mut BoxedSpan {
    let parent = nxt_otel_parent_context(trace_id, parent_id, trace_flags, trace_state)
        .unwrap_or_else(Context::new);

    let now = SystemTime::now();
    let start = now
        .checked_sub(Duration::from_nanos(elapsed_ns))
        .unwrap_or(now);

    // The read guard is held across the build so the cached tracer cannot be
    // dropped by a concurrent reconfigure while a span is being made from it.
    let cached = tracer_slot().read().ok();

    let span = match cached.as_ref().and_then(|slot| slot.as_ref()) {
        Some(tracer) => nxt_otel_build_span(tracer, &parent, start),
        None => {
            // No provider installed, or the lock is poisoned: fall back to the
            // global provider, which hands out a no-op tracer in that case.
            let tracer = global::tracer_provider().tracer(TRACER_NAME);

            nxt_otel_build_span(&tracer, &parent, start)
        }
    };

    Box::into_raw(Box::new(span))
}

#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_send_trace(trace: *mut BoxedSpan) {
    if trace.is_null() {
        return;
    }

    // Reclaim ownership of the span allocated in nxt_otel_rs_get_or_create_trace
    // and end it. Ending enqueues the span into the batch processor, which
    // exports it from its own background thread; the Box is then dropped here.
    let mut span = Box::from_raw(trace);
    span.end();
}

/// Flush and tear down the live tracer provider with a caller-supplied bound,
/// for use on the process exit path.
///
/// `nxt_otel_rs_shutdown_tracer` can block for as long as the exporter's own
/// `EXPORT_TIMEOUT` (10s) when the collector is unreachable, which is far too
/// long to sit in front of `exit()`. The provider and runtime are taken out of
/// their slots here and *moved* into a helper thread, so the statics are left
/// empty and unlocked whatever happens; we then wait up to `timeout_ms` for
/// that thread to finish flushing. On timeout we give up and return: the
/// helper thread is left running and dies with the process. Best effort by
/// construction — spans that could not be flushed in the budget are lost,
/// exactly as they are today, but a dead collector can no longer delay exit.
///
/// Returns one of three statuses, mirrored in `src/nxt_otel.h`:
///
/// * `NXT_OTEL_SHUTDOWN_FLUSHED` (1) — the flush completed within the budget
///   and no export has failed since this provider was installed.
/// * `NXT_OTEL_SHUTDOWN_FAILED` (2) — an export failed. Either the flush this
///   call forced failed, or `EXPORT_FAILED` records an earlier batch that did:
///   the processor exports on its own schedule and discards the result, so the
///   only way that failure is visible at all is the sticky flag. The helper
///   thread failing to spawn reports here too; it is a failure, not a timeout.
/// * `NXT_OTEL_SHUTDOWN_TIMEOUT` (0) — the helper thread did not answer inside
///   `timeout_ms`. Kept distinct from the above because a rejected export
///   fails in milliseconds, and calling that a timeout sends an operator
///   looking for latency that is not there.
///
/// One loss remains unreportable from here: the router's worker engines are
/// still live when `nxt_runtime_exit` calls this, so a span they end after the
/// flush reaches a provider that is already shut down and is dropped without a
/// word. Nothing at this layer can see it — the engine threads are never
/// joined (`nxt_thread_join` has no call sites), so producers cannot be
/// quiesced first. That needs the P5 graceful-shutdown work and is tracked in
/// issue #219. A `FLUSHED` return therefore means "this flush succeeded and no
/// export has failed", not "no spans were lost".
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_shutdown_bounded(timeout_ms: u64) -> u8 {
    // Cleared first, so that a new request stops allocating r->otel before
    // the tracer is dropped. One that read the flag just before falls back
    // to the global tracer.
    IS_INIT.store(false, Ordering::Release);

    // This path takes the provider without going through
    // nxt_otel_rs_shutdown_tracer(), so the cached tracer has to be dropped
    // here too: leaving it would hand out a tracer whose provider has
    // already been shut down.
    if let Ok(mut slot) = tracer_slot().write() {
        *slot = None;
    }

    let provider = provider_slot().lock().ok().and_then(|mut g| g.take());
    let rt = runtime_slot().lock().ok().and_then(|mut g| g.take());

    if provider.is_none() && rt.is_none() {
        return if EXPORT_FAILED.load(Ordering::Acquire) {
            NXT_OTEL_SHUTDOWN_FAILED
        } else {
            NXT_OTEL_SHUTDOWN_FLUSHED
        };
    }

    let (tx, rx) = mpsc::channel::<bool>();

    let spawned = std::thread::Builder::new()
        .name("otel-shutdown".to_string())
        .spawn(move || {
            let mut flushed = true;

            if let Some(provider) = provider {
                // Needs the runtime alive on a grpc build, hence the ordering.
                //
                // force_flush() first, because it is the only one of the two
                // that reports whether the spans actually left: the batch
                // processor hands shutdown() the export result and shutdown()
                // throws it away, reporting only that the worker answered.  A
                // collector that refuses the connection fails in milliseconds,
                // so shutdown() alone would call that a clean flush and exit
                // without a word.  Both run whatever the first one says.
                let exported = provider.force_flush().is_ok();
                let stopped = provider.shutdown().is_ok();

                flushed = exported && stopped;
            }
            if let Some(rt) = rt {
                rt.shutdown_background();
            }
            // Read the sticky flag only after the flush above, so a batch the
            // flush itself pushed out and failed on is counted here too.
            let _ = tx.send(flushed && !EXPORT_FAILED.load(Ordering::Acquire));
        });

    // The caller logs these, so they must not be conflated: a collector that
    // rejects the export fails in milliseconds, and reporting that as a
    // timeout sends an operator looking for latency that is not there.
    match spawned {
        Ok(_) => match rx.recv_timeout(Duration::from_millis(timeout_ms)) {
            Ok(true) => NXT_OTEL_SHUTDOWN_FLUSHED,
            Ok(false) => NXT_OTEL_SHUTDOWN_FAILED,
            Err(_) => NXT_OTEL_SHUTDOWN_TIMEOUT,
        },
        // Nothing flushed at all, and no time was spent trying.
        Err(_) => NXT_OTEL_SHUTDOWN_FAILED,
    }
}

/// Flush and tear down the live tracer provider, if any.
#[no_mangle]
pub unsafe extern "C" fn nxt_otel_rs_shutdown_tracer() {
    // Cleared first, so that a new request stops allocating r->otel before
    // the tracer is dropped. One that read the flag just before falls back
    // to the global tracer.
    IS_INIT.store(false, Ordering::Release);

    // Dropped first: a tracer handed out after this point would belong to a
    // provider that is already being torn down.
    if let Ok(mut slot) = tracer_slot().write() {
        *slot = None;
    }

    let provider = provider_slot().lock().ok().and_then(|mut g| g.take());
    if let Some(provider) = provider {
        // Flushes pending spans; on a grpc build this still needs the runtime,
        // so the provider is shut down before the runtime is dropped below.
        let _ = provider.shutdown();
    }

    // Drop the gRPC runtime (if the live config used grpc) after the provider
    // shutdown above has flushed through it.
    let rt = runtime_slot().lock().ok().and_then(|mut g| g.take());
    if let Some(rt) = rt {
        rt.shutdown_background();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::alloc::{GlobalAlloc, Layout, System};
    use std::cell::Cell;
    use std::io::{BufRead, BufReader, Read, Write};
    use std::net::{TcpListener, TcpStream};
    use std::sync::{Arc, MutexGuard};
    use std::time::Instant;

    #[test]
    fn loopback_endpoints() {
        for url in [
            "http://127.0.0.1:4318/v1/traces",
            "http://127.1.2.3/v1/traces",
            "http://localhost:4318/v1/traces",
            "http://LOCALHOST:4318/v1/traces",
            "http://localhost.:4318/v1/traces",
            "http://[::ffff:127.0.0.1]:4318/v1/traces",
            "http://[::1]:4318/v1/traces",
        ] {
            assert!(is_loopback_endpoint(url), "{url}");
        }

        for url in [
            "http://collector:4318/v1/traces",
            "http://localhost.example/v1/traces",
            "http://10.0.0.1:4318/v1/traces",
            "http://[::ffff:10.0.0.1]:4318/v1/traces",
            "http://[2001:db8::1]:4318/v1/traces",
            "not a url",
        ] {
            assert!(!is_loopback_endpoint(url), "{url}");
        }
    }

    /*
     * Count the allocations of one request-path call.
     *
     * The counter is thread local: cargo test runs the tests of a binary in
     * parallel threads, and a neighbouring test allocating would be counted by
     * a process-wide counter and make these assertions flaky.  The `const`
     * initialiser matters too: a global allocator must not allocate on the
     * first access of its own counter.  `try_with` rather than `with`, because
     * a thread's local storage is gone before its exit finishes, and a panic
     * inside the allocator would abort the test binary instead of failing a
     * test.
     */
    thread_local! {
        static ALLOCATIONS: Cell<usize> = const { Cell::new(0) };
    }

    struct CountingAllocator;

    unsafe impl GlobalAlloc for CountingAllocator {
        unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
            let _ = ALLOCATIONS.try_with(|n| n.set(n.get() + 1));
            System.alloc(layout)
        }

        unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
            System.dealloc(ptr, layout)
        }

        unsafe fn realloc(
            &self,
            ptr: *mut u8,
            layout: Layout,
            new_size: usize,
        ) -> *mut u8 {
            let _ = ALLOCATIONS.try_with(|n| n.set(n.get() + 1));
            System.realloc(ptr, layout, new_size)
        }
    }

    #[global_allocator]
    static ALLOCATOR: CountingAllocator = CountingAllocator;

    fn allocations<F: FnOnce()>(f: F) -> usize {
        let before = ALLOCATIONS.with(|n| n.get());
        f();
        ALLOCATIONS.with(|n| n.get()) - before
    }

    /// A span from a no-op tracer that this test owns.
    ///
    /// The span is built the way the request path builds it, but not from the
    /// global provider.  Other tests in this binary install and shut down a
    /// global provider, and a shut-down provider hands out spans with an empty
    /// context.  A no-op tracer exports nothing, and its span keeps the parent
    /// context it was built with.  The counts below are unaffected by that,
    /// because a value is built before the no-op span drops it.  This is why
    /// the request path checks the sampler before it builds anything.
    fn test_span() -> *mut BoxedSpan {
        let trace_id = CString::new("0af7651916cd43dd8448eb211c80319c").unwrap();
        let parent_id = CString::new("b7ad6b7169203331").unwrap();
        let flags = CString::new("01").unwrap();

        let parent = unsafe {
            nxt_otel_parent_context(
                trace_id.as_ptr(),
                parent_id.as_ptr(),
                flags.as_ptr(),
                ptr::null(),
            )
        }
        .expect("a valid parent context");

        let tracer = BoxedTracer::new(Box::new(
            opentelemetry::trace::noop::NoopTracer::new(),
        ));
        let span = nxt_otel_build_span(&tracer, &parent, SystemTime::now());

        Box::into_raw(Box::new(span))
    }

    fn release_span(span: *mut BoxedSpan) {
        unsafe { drop(Box::from_raw(span)) };
    }

    /// The value is an id into ATTR_VALUE_STRINGS, not a pointer.
    fn static_attr(key_id: u32, value_id: i64) -> nxt_otel_attr_t {
        nxt_otel_attr_t {
            key_id,
            r#type: NXT_OTEL_ATTR_TYPE_STATIC,
            ival: value_id,
            sval: nxt_str_t {
                length: 0,
                start: ptr::null(),
            },
        }
    }

    fn is_lower_hex(s: &str) -> bool {
        !s.is_empty()
            && s.bytes()
                .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    }

    #[test]
    fn traceparent_costs_no_allocation() {
        let span = test_span();
        let mut buf = [0 as c_char; TRACEPARENT_HEADER_LEN as usize + 1];
        let mut written = 0;

        let n = allocations(|| {
            written =
                unsafe { nxt_otel_rs_copy_traceparent(buf.as_mut_ptr(), span) };
        });

        let s = unsafe { CStr::from_ptr(buf.as_ptr()) }.to_str().unwrap();

        // A no-op span carries the context it was built with, so the ids below
        // are the ones this test passed in.  That still pins the whole format:
        // the version, both dashes, the widths, and lowercase hex.  The span-id
        // segment is asserted by shape only, because a real provider generates
        // it; test/test_otel.py checks the live ids.
        assert_eq!(written, TRACEPARENT_HEADER_LEN as usize);
        assert_eq!(s.len(), TRACEPARENT_HEADER_LEN as usize);
        assert_eq!(&s[0..3], "00-");
        assert_eq!(&s[3..35], "0af7651916cd43dd8448eb211c80319c");
        assert_eq!(s.as_bytes()[35], b'-');
        assert!(is_lower_hex(&s[36..52]), "span id: {}", &s[36..52]);
        assert_eq!(s.as_bytes()[52], b'-');
        assert_eq!(&s[53..55], "01");

        assert_eq!(n, 0, "writing the traceparent allocated {n} times");

        release_span(span);
    }

    // Ids of nxt_otel_attr_id_t and nxt_otel_value_id_t in src/nxt_otel.h.
    // c_enum_ids_match() checks each one against the C header.
    const ATTR_SCHEME: u32 = 1;
    const ATTR_FLAVOR: u32 = 2;
    const ATTR_APP_TYPE: u32 = 7;
    const VAL_SCHEME_HTTP: i64 = 0;
    const VAL_VERSION_1_1: i64 = 3;
    const VAL_APP_PHP: i64 = 5;

    /// The members of a C enum in `src/nxt_otel.h`, in order.
    fn c_enum_members(name: &str) -> Vec<String> {
        let header = include_str!("../../nxt_otel.h");
        let end = header
            .find(&format!("}} {name};"))
            .unwrap_or_else(|| panic!("{name} not found in nxt_otel.h"));
        let start = header[..end].rfind("typedef enum {").unwrap()
            + "typedef enum {".len();

        header[start..end]
            .split(',')
            .map(|m| m.split('=').next().unwrap().trim().to_string())
            .filter(|m| !m.is_empty())
            .collect()
    }

    fn c_enum_id(name: &str, member: &str) -> usize {
        c_enum_members(name)
            .iter()
            .position(|m| m == member)
            .unwrap_or_else(|| panic!("{member} not found in {name}"))
    }

    #[test]
    fn c_enum_ids_match() {
        let vals = c_enum_members("nxt_otel_value_id_t");
        let keys = c_enum_members("nxt_otel_attr_id_t");

        // The last member is the count.
        assert_eq!(vals.last().unwrap(), "NXT_OTEL_VAL_MAX");
        assert_eq!(vals.len() - 1, NXT_OTEL_VALUE_MAX);
        assert_eq!(keys.last().unwrap(), "NXT_OTEL_ATTR_MAX");
        assert_eq!(keys.len() - 1, NXT_OTEL_ATTR_MAX);

        let attr = |m| c_enum_id("nxt_otel_attr_id_t", m) as u32;
        let val = |m| c_enum_id("nxt_otel_value_id_t", m) as i64;

        assert_eq!(attr("NXT_OTEL_ATTR_SCHEME"), ATTR_SCHEME);
        assert_eq!(attr("NXT_OTEL_ATTR_FLAVOR"), ATTR_FLAVOR);
        assert_eq!(attr("NXT_OTEL_ATTR_APP_TYPE"), ATTR_APP_TYPE);
        assert_eq!(val("NXT_OTEL_VAL_SCHEME_HTTP"), VAL_SCHEME_HTTP);
        assert_eq!(val("NXT_OTEL_VAL_VERSION_1_1"), VAL_VERSION_1_1);
        assert_eq!(val("NXT_OTEL_VAL_APP_PHP"), VAL_APP_PHP);
    }

    fn static_attrs() -> [nxt_otel_attr_t; 3] {
        [
            static_attr(ATTR_SCHEME, VAL_SCHEME_HTTP),
            static_attr(ATTR_FLAVOR, VAL_VERSION_1_1),
            static_attr(ATTR_APP_TYPE, VAL_APP_PHP),
        ]
    }

    #[test]
    fn static_attribute_values_cost_no_allocation() {
        let span = test_span();
        let attrs = static_attrs();
        let mut set = 0;

        let n = allocations(|| unsafe {
            set = nxt_otel_rs_add_attrs(span, attrs.as_ptr(), attrs.len());
        });

        assert_eq!(set, attrs.len(), "set {set} of {} attributes", attrs.len());
        assert_eq!(n, 0, "interned attribute values allocated {n} times");

        release_span(span);
    }

    #[test]
    fn static_attribute_values_map_to_their_text() {
        let got: Vec<(String, String)> = static_attrs()
            .iter()
            .map(|a| {
                let (k, v) =
                    unsafe { attr_key_value(a) }.expect("attribute dropped");
                (k.as_str().to_string(), v.as_str().into_owned())
            })
            .collect();

        assert_eq!(
            got,
            [
                ("url.scheme", "http"),
                ("network.protocol.version", "1.1"),
                ("unit.application.type", "php"),
            ]
            .map(|(k, v)| (k.to_string(), v.to_string()))
        );
    }

    #[test]
    fn unknown_static_value_id_is_dropped() {
        for id in [-1, NXT_OTEL_VALUE_MAX as i64] {
            let a = static_attr(ATTR_APP_TYPE, id);
            assert!(
                unsafe { attr_key_value(&a) }.is_none(),
                "id {id} was kept"
            );
        }
    }

    #[test]
    fn query_values_are_redacted() {
        for (query, want) in [
            ("a=1", "a=REDACTED"),
            ("token=abc&page=2", "token=REDACTED&page=REDACTED"),
            ("a=b=c;d=e", "a=REDACTED"),
            ("a=&b", "REDACTED&REDACTED"),
            // A bare base64 secret with its padding.
            ("czNjcjN0cw==", "REDACTED"),
            ("czNjcjN0MTI=&b=1", "REDACTED&b=REDACTED"),
            // The value of another parameter inside the key.
            ("s3cr3t;a=1", "REDACTED"),
            ("s3cr3t?a=1", "REDACTED"),
            ("a%3Ds3cr3t%26b=1", "REDACTED"),
            ("a%3ds3cr3t=1", "REDACTED"),
            ("a[0]=1&b%5B%5D=2", "a[0]=REDACTED&b%5B%5D=REDACTED"),
            ("s3cr3t", "REDACTED"),
            ("key%3Dvalue", "REDACTED"),
            ("&&a=1&", "&&a=REDACTED&"),
        ] {
            assert_eq!(redact_query(query), want, "query {query:?}");
        }
    }

    #[test]
    fn known_methods_are_case_sensitive() {
        assert_eq!(known_method("GET", None), Some("GET"));
        assert_eq!(known_method("QUERY", None), Some("QUERY"));
        assert_eq!(known_method("get", None), None);
        assert_eq!(known_method("PROPFIND", None), None);
        assert_eq!(known_method("", None), None);

        // The list of the environment replaces the default one.
        let list: &[String] = vec!["PROPFIND".to_string()].leak();
        assert_eq!(known_method("PROPFIND", Some(list)), Some("PROPFIND"));
        assert_eq!(known_method("GET", Some(list)), None);
    }

    #[test]
    fn host_header_port() {
        for (host, want) in [
            ("example.com", Some(80)),
            ("example.com:8080", Some(8080)),
            ("example.com:", Some(80)),
            ("127.0.0.1:81", Some(81)),
            ("[::1]", Some(80)),
            ("[::1]:8443", Some(8443)),
            ("example.com:99999", None),
            ("example.com:+81", None),
            ("example.com:1:81", None),
        ] {
            assert_eq!(host_port(host, 80), want, "host {host:?}");
        }
    }

    #[test]
    fn resource_attributes_that_name_the_service() {
        assert!(names_service("service.name=shop"));
        assert!(names_service("a=b, service.name = shop"));
        assert!(!names_service("a=b"));
        assert!(!names_service("service.name="));
        assert!(!names_service("service.namespace=x"));
    }

    #[test]
    fn owned_attribute_values_still_allocate() {
        // The positive control for the two tests above: a value that has to be
        // copied allocates, so a counter that quietly stopped working fails
        // here rather than passing there.
        let span = test_span();
        let attrs = [nxt_otel_attr_t {
            key_id: 0, // url.path
            r#type: NXT_OTEL_ATTR_TYPE_STR,
            ival: 0,
            sval: nxt_str_t {
                length: 3,
                start: b"GET".as_ptr(),
            },
        }];

        let n = allocations(|| unsafe {
            nxt_otel_rs_add_attrs(span, attrs.as_ptr(), attrs.len());
        });

        assert!(n >= 1, "an owned attribute value did not allocate");

        release_span(span);
    }

    /// How long a helper thread holds the provider lock.
    const HOLD: Duration = Duration::from_secs(1);

    /// The longest time `nxt_otel_rs_is_init` may take while the lock is held.
    /// Half of `HOLD`: the old code takes all of `HOLD`, and a loaded CI box
    /// can delay the call by much less than this.
    const LIMIT: Duration = Duration::from_millis(500);

    /// Nothing listens on these ports, and no test ends a span, so nothing is
    /// exported.
    const ENDPOINT_A: &str = "http://127.0.0.1:1/v1/traces";
    const ENDPOINT_B: &str = "http://127.0.0.1:2/v1/traces";

    /// The slots are process globals, and cargo runs tests on parallel threads
    /// in one process. So every test holds this lock.
    static SERIAL: Mutex<()> = Mutex::new(());

    /// Set by `test_log` when init reports an error.
    static LOGGED: AtomicBool = AtomicBool::new(false);

    unsafe extern "C" fn test_log(_log_level: nxt_uint_t, _msg: *const c_char) {
        LOGGED.store(true, Ordering::Relaxed);
    }

    /// Take the test lock and start with no provider installed.
    ///
    /// A failed test can leave a provider behind, so the state is reset here.
    fn serial() -> MutexGuard<'static, ()> {
        let guard = SERIAL.lock().unwrap_or_else(|e| e.into_inner());

        unsafe { nxt_otel_rs_shutdown_tracer() };
        // The shutdown leaves the shut-down provider installed globally, and
        // its tracer builds spans with an empty context.  Install a no-op one.
        global::set_tracer_provider(
            opentelemetry::trace::noop::NoopTracerProvider::new(),
        );
        LOGGED.store(false, Ordering::Relaxed);

        guard
    }

    fn nxt_str(s: &'static str) -> nxt_str_t {
        nxt_str_t {
            length: s.len(),
            start: s.as_ptr(),
        }
    }

    unsafe fn init(endpoint: &'static str, protocol: &'static str) {
        let endpoint = nxt_str(endpoint);
        let protocol = nxt_str(protocol);

        nxt_otel_rs_init(test_log, &endpoint, &protocol, 1.0, 512.0);
    }

    fn provider_installed() -> bool {
        provider_slot()
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .is_some()
    }

    fn tracer_installed() -> bool {
        tracer_slot()
            .read()
            .unwrap_or_else(|e| e.into_inner())
            .is_some()
    }

    /// Call `nxt_otel_rs_is_init` while another thread holds the provider lock
    /// for `HOLD`. Return the result and the time the call took.
    fn is_init_while_provider_locked() -> (u8, Duration) {
        let (tx, rx) = mpsc::channel();

        let holder = std::thread::spawn(move || {
            let _guard =
                provider_slot().lock().unwrap_or_else(|e| e.into_inner());

            tx.send(()).unwrap();
            std::thread::sleep(HOLD);
        });

        // Measure only once the lock is held.
        rx.recv().unwrap();

        let start = Instant::now();
        let v = unsafe { nxt_otel_rs_is_init() };
        let elapsed = start.elapsed();

        // Joined before any assertion, so the next test finds the lock free.
        holder.join().unwrap();

        (v, elapsed)
    }

    #[test]
    fn is_init_does_not_wait_for_the_provider_lock() {
        let _serial = serial();

        let (v, elapsed) = is_init_while_provider_locked();

        assert!(
            elapsed < LIMIT,
            "is_init() took {elapsed:?} while the provider lock was held"
        );
        assert_eq!(v, 0);
    }

    /// The method of each request and the length of the body it brought.
    type Requests = Arc<Mutex<Vec<(String, usize)>>>;

    /// Read a whole request, so that the answer does not reset the connection.
    fn read_request(stream: &mut TcpStream) -> (String, usize) {
        let mut reader = BufReader::new(stream);
        let mut line = String::new();
        let mut method = String::new();
        let mut length = 0;

        while reader.read_line(&mut line).is_ok_and(|n| n > 2) {
            if method.is_empty() {
                method = line.split(' ').next().unwrap_or("").to_string();
            } else if let Some((name, value)) = line.split_once(':') {
                if name.eq_ignore_ascii_case("content-length") {
                    length = value.trim().parse().unwrap();
                }
            }

            line.clear();
        }

        let mut body = vec![0; length];
        if reader.read_exact(&mut body).is_err() {
            length = 0;
        }

        (method, length)
    }

    /// Answer each connection with `response` and record the requests.
    fn serve(response: String) -> (u16, Requests) {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let requests = Requests::default();
        let log = requests.clone();

        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let mut stream = stream.unwrap();
                let request = read_request(&mut stream);

                log.lock().unwrap().push(request);

                let _ = stream.write_all(response.as_bytes());
            }
        });

        (port, requests)
    }

    fn response(status: &str, headers: &str) -> String {
        format!(
            "HTTP/1.1 {status}\r\n{headers}Content-Length: 0\r\n\
             Connection: close\r\n\r\n"
        )
    }

    /// The number of requests, each of which must be a POST with a body.
    fn posts(requests: &Requests) -> usize {
        let requests = requests.lock().unwrap();

        for (method, length) in requests.iter() {
            assert_eq!(method, "POST");
            assert!(*length > 0, "a POST without a body");
        }

        requests.len()
    }

    /// Send one span through the exporter.
    fn export_one(exporter: SpanExporter) {
        let provider = SdkTracerProvider::builder()
            .with_simple_exporter(exporter)
            .with_sampler(Sampler::AlwaysOn)
            .build();

        provider.tracer(TRACER_NAME).start(SPAN_NAME).end();

        let _ = provider.shutdown();
    }

    #[test]
    fn loopback_collector_is_reached_without_the_proxy() {
        // REQUEST_METHOD makes reqwest ignore HTTP_PROXY, as under CGI.
        const VARS: [&str; 7] = [
            "http_proxy",
            "HTTP_PROXY",
            "no_proxy",
            "NO_PROXY",
            "REQUEST_METHOD",
            "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT",
            "OTEL_EXPORTER_OTLP_ENDPOINT",
        ];

        // The other tests that build a client hold this lock too.
        let _serial = serial();

        let remote = "http://collector.invalid/v1/traces";
        let excluded = "http://excluded.invalid/v1/traces";
        let (collector_port, collector) = serve(response("200 OK", ""));
        let (traces_port, traces) = serve(response("200 OK", ""));
        let (proxy_port, proxy) = serve(response("200 OK", ""));

        // 0.0.0.0 reaches the collector, but is not a loopback address.
        let redirect = |status: &str, host: &str| {
            let location =
                format!("Location: http://{host}:{collector_port}/moved\r\n");

            serve(response(status, &location))
        };
        let (moved_port, moved) = redirect("307 Temporary Redirect", "127.0.0.1");
        let (away_port, away) = redirect("307 Temporary Redirect", "0.0.0.0");
        let (found_port, found) = redirect("302 Found", "127.0.0.1");

        let saved = VARS.map(std::env::var_os);
        for var in VARS {
            std::env::remove_var(var);
        }
        std::env::set_var("http_proxy", format!("http://127.0.0.1:{proxy_port}"));
        std::env::set_var("no_proxy", "excluded.invalid");

        let local = format!("http://127.0.0.1:{collector_port}");
        let direct = build_http_exporter(format!("{local}/v1/traces"));
        let proxied = build_http_exporter(remote.to_string());
        let no_proxy = build_http_exporter(excluded.to_string());
        let [to_local, to_other, to_found] = [moved_port, away_port, found_port]
            .map(|port| build_http_exporter(format!("http://127.0.0.1:{port}/")));

        // An empty endpoint: the exporter takes it from the environment.
        std::env::set_var("OTEL_EXPORTER_OTLP_ENDPOINT", &local);
        let from_env = build_http_exporter(String::new());

        // The variable for traces wins over the general one.
        std::env::set_var("OTEL_EXPORTER_OTLP_ENDPOINT", remote);
        std::env::set_var(
            "OTEL_EXPORTER_OTLP_TRACES_ENDPOINT",
            format!("http://127.0.0.1:{traces_port}/v1/traces"),
        );
        let from_traces_env = build_http_exporter(String::new());

        for (var, value) in VARS.iter().zip(saved) {
            match value {
                Some(value) => std::env::set_var(var, value),
                None => std::env::remove_var(var),
            }
        }

        let sent = || {
            [&collector, &traces, &proxy, &moved, &away, &found].map(posts)
        };

        export_one(direct.unwrap());
        assert_eq!(sent(), [1, 0, 0, 0, 0, 0]);

        export_one(from_env.unwrap());
        assert_eq!(sent(), [2, 0, 0, 0, 0, 0]);

        export_one(from_traces_env.unwrap());
        assert_eq!(sent(), [2, 1, 0, 0, 0, 0]);

        // The variable was in effect: another collector goes to the proxy.
        export_one(proxied.unwrap());
        assert_eq!(sent(), [2, 1, 1, 0, 0, 0]);

        // no_proxy still excludes a collector from the proxy.
        export_one(no_proxy.unwrap());
        assert_eq!(sent(), [2, 1, 1, 0, 0, 0]);

        export_one(to_local.unwrap());
        assert_eq!(sent(), [3, 1, 1, 1, 0, 0]);

        // Not followed: the collector gets nothing more.
        export_one(to_other.unwrap());
        assert_eq!(sent(), [3, 1, 1, 1, 1, 0]);

        // A 302 would turn the POST into a GET without the spans.
        export_one(to_found.unwrap());
        assert_eq!(sent(), [3, 1, 1, 1, 1, 1]);
    }

    #[test]
    fn init_and_shutdown_flip_is_init() {
        let _serial = serial();

        unsafe {
            assert_eq!(nxt_otel_rs_is_init(), 0);

            init(ENDPOINT_A, "http");
            assert_eq!(nxt_otel_rs_is_init(), 1);
            assert!(provider_installed());
            assert!(tracer_installed());

            let (v, elapsed) = is_init_while_provider_locked();

            assert!(
                elapsed < LIMIT,
                "is_init() took {elapsed:?} while the provider lock was held"
            );
            assert_eq!(v, 1);

            nxt_otel_rs_shutdown_tracer();
            assert_eq!(nxt_otel_rs_is_init(), 0);
            assert!(!provider_installed());
            assert!(!tracer_installed());
        }
    }

    #[test]
    fn reconfigure_keeps_is_init_set() {
        let _serial = serial();

        unsafe {
            init(ENDPOINT_A, "http");
            assert_eq!(nxt_otel_rs_is_init(), 1);

            // The second init shuts the first provider down, then installs a
            // new one.
            init(ENDPOINT_B, "http");
            assert_eq!(nxt_otel_rs_is_init(), 1);
            assert!(provider_installed());

            // The status is not checked. This test is about the flag.
            nxt_otel_rs_shutdown_bounded(2000);
            assert_eq!(nxt_otel_rs_is_init(), 0);
            assert!(!provider_installed());
        }
    }

    #[test]
    fn bad_protocol_keeps_the_live_provider() {
        let _serial = serial();

        unsafe {
            init(ENDPOINT_A, "http");
            assert_eq!(nxt_otel_rs_is_init(), 1);

            // init rejects the protocol before it shuts anything down.
            init(ENDPOINT_B, "bogus");
            assert!(LOGGED.load(Ordering::Relaxed));
            assert_eq!(nxt_otel_rs_is_init(), 1);
            assert!(provider_installed());

            nxt_otel_rs_shutdown_tracer();
            assert_eq!(nxt_otel_rs_is_init(), 0);
        }
    }
}
