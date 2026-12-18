use wasi::http::outgoing_handler;
use std::collections::BTreeMap;
use wasi::http::types::{
    Fields, FutureIncomingResponse, IncomingBody, IncomingRequest,
    OutgoingBody, OutgoingRequest, OutgoingResponse, RequestOptions,
    ResponseOutparam, Scheme,
};
use wasi::io::streams::StreamError;

wasi::http::proxy::export!(Component);

struct Component;

// Sends a GET to the URL in the "X-Target" request header through
// wasi:http/outgoing-handler.  Answers with the status and the body that
// came back, or with 502 and the name of the error code.
//
// With an "X-Count: N" header it starts N requests at once, each with a
// connect and first-byte timeout of 2 s, and answers 200 with how many
// ended with which error code, as "Name=count" lines.
impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(request: IncomingRequest, response_out: ResponseOutparam) {
        let headers = request.headers();
        let target = headers.get("x-target");
        let count = headers
            .get("x-count")
            .first()
            .and_then(|v| String::from_utf8_lossy(v).parse::<usize>().ok());

        let (status, body) = match (target.first(), count) {
            (Some(url), Some(n)) => flood(&String::from_utf8_lossy(url), n),
            (Some(url), None) => fetch(&String::from_utf8_lossy(url)),
            (None, _) => (400, b"no X-Target header".to_vec()),
        };

        let resp = OutgoingResponse::new(Fields::new());
        resp.set_status_code(status).unwrap();

        let out_body = resp.body().unwrap();
        ResponseOutparam::set(response_out, Ok(resp));

        let out = out_body.write().unwrap();
        for chunk in body.chunks(4096) {
            out.blocking_write_and_flush(chunk).unwrap();
        }
        drop(out);

        OutgoingBody::finish(out_body, None).unwrap();
    }
}

fn new_request(url: &str) -> Option<OutgoingRequest> {
    let (scheme, rest) = if let Some(rest) = url.strip_prefix("http://") {
        (Scheme::Http, rest)
    } else if let Some(rest) = url.strip_prefix("https://") {
        (Scheme::Https, rest)
    } else {
        return None;
    };

    let (authority, path) = match rest.find('/') {
        Some(i) => (&rest[..i], &rest[i..]),
        None => (rest, "/"),
    };

    let req = OutgoingRequest::new(Fields::new());
    req.set_scheme(Some(&scheme)).unwrap();
    req.set_authority(Some(authority)).unwrap();
    req.set_path_with_query(Some(path)).unwrap();

    Some(req)
}

fn error_name(e: &impl std::fmt::Debug) -> String {
    let text = format!("{e:?}");
    let name = text.split('(').next().unwrap_or("");
    name.rsplit("::").next().unwrap_or("").to_string()
}

fn flood(url: &str, n: usize) -> (u16, Vec<u8>) {
    let mut futures: Vec<FutureIncomingResponse> = Vec::new();
    let mut counts: BTreeMap<String, usize> = BTreeMap::new();

    for _ in 0..n {
        let Some(req) = new_request(url) else {
            return (400, b"bad URL".to_vec());
        };

        let options = RequestOptions::new();
        options.set_connect_timeout(Some(2_000_000_000)).unwrap();
        options.set_first_byte_timeout(Some(2_000_000_000)).unwrap();

        match outgoing_handler::handle(req, Some(options)) {
            Ok(future) => futures.push(future),
            Err(e) => *counts.entry(error_name(&e)).or_default() += 1,
        }
    }

    for future in futures {
        future.subscribe().block();

        let name = match future.get() {
            Some(Ok(Ok(_))) => "ok".to_string(),
            Some(Ok(Err(e))) => error_name(&e),
            _ => "none".to_string(),
        };
        *counts.entry(name).or_default() += 1;
    }

    let body: String =
        counts.iter().map(|(k, v)| format!("{k}={v}\n")).collect();

    (200, body.into_bytes())
}

fn fetch(url: &str) -> (u16, Vec<u8>) {
    let Some(req) = new_request(url) else {
        return (400, b"bad URL".to_vec());
    };

    let future = match outgoing_handler::handle(req, None) {
        Ok(future) => future,
        Err(e) => return (502, format!("{e:?}").into_bytes()),
    };

    future.subscribe().block();

    let resp = match future.get() {
        Some(Ok(Ok(resp))) => resp,
        Some(Ok(Err(e))) => return (502, format!("{e:?}").into_bytes()),
        _ => return (500, b"no response".to_vec()),
    };

    let status = resp.status();
    let body = resp.consume().unwrap();
    let stream = body.stream().unwrap();
    let mut data = Vec::new();

    loop {
        match stream.blocking_read(65536) {
            Ok(chunk) => data.extend(chunk),
            Err(StreamError::Closed) => break,
            Err(e) => return (502, format!("body: {e:?}").into_bytes()),
        }
    }

    drop(stream);
    IncomingBody::finish(body);

    (status, data)
}
