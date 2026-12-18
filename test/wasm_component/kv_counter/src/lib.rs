// A wasi-http component that counts its requests in wasi:keyvalue.
//
// Each request gets a new instance, so a counter in guest memory starts
// at zero every time.  The host keeps the keyvalue store in the worker
// process, so these counters go up from one request to the next.
//
// The body is "count=N other=E":
// * "count" is read with bucket.get(), incremented here, and written back
//   with bucket.set().
// * "other" is the result of open("other"): the host has only the
//   "default" bucket, so this must be NoSuchStore.
//
// A keyvalue error is answered with 500 and the error in the body.

use wasi::http::types::{
    Fields, IncomingRequest, OutgoingBody, OutgoingResponse, ResponseOutparam,
};

mod kv {
    wit_bindgen::generate!({
        path: "wit",
        world: "component:kv-counter/kv",
        generate_all,
    });
}

use kv::wasi::keyvalue::store;

wasi::http::proxy::export!(Component);

struct Component;

fn count() -> Result<String, store::Error> {
    let bucket = store::open("default")?;

    let n = match bucket.get("count")? {
        Some(v) => String::from_utf8_lossy(&v).parse::<u64>().unwrap_or(0),
        None => 0,
    } + 1;
    bucket.set("count", n.to_string().as_bytes())?;

    let other = match store::open("other") {
        Ok(_) => "open".to_string(),
        Err(e) => format!("{e:?}"),
    };

    Ok(format!("count={n} other={other}"))
}

impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(_request: IncomingRequest, response_out: ResponseOutparam) {
        let (status, mesg) = match count() {
            Ok(s) => (200, s),
            Err(e) => (500, format!("{e:?}")),
        };

        let hdrs = Fields::new();
        let _ = hdrs.set("Content-Type", &[b"text/plain".to_vec()]);
        let _ = hdrs.set(
            "Content-Length",
            &[mesg.len().to_string().into_bytes()],
        );

        let resp = OutgoingResponse::new(hdrs);
        resp.set_status_code(status).unwrap();

        let body = resp.body().unwrap();
        ResponseOutparam::set(response_out, Ok(resp));

        let out = body.write().unwrap();
        out.blocking_write_and_flush(mesg.as_bytes()).unwrap();
        drop(out);

        OutgoingBody::finish(body, None).unwrap();
    }
}
