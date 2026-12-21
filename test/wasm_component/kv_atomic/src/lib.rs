// A wasi-http component that counts its requests with
// wasi:keyvalue/atomics.increment().
//
// With "keyvalue": {"scope": "host"}, every worker process of the
// application uses one store under one lock, so the counter counts every
// request, whichever worker serves it.
//
// The body is "hits=N".  A keyvalue error is answered with 500 and the
// error in the body.

use wasi::http::types::{
    Fields, IncomingRequest, OutgoingBody, OutgoingResponse, ResponseOutparam,
};

mod kv {
    wit_bindgen::generate!({
        path: "wit",
        world: "component:kv-atomic/kv",
        generate_all,
    });
}

use kv::wasi::keyvalue::{atomics, store};

wasi::http::proxy::export!(Component);

struct Component;

fn hits() -> Result<String, store::Error> {
    let bucket = store::open("default")?;
    let n = atomics::increment(&bucket, "hits", 1)?;
    Ok(format!("hits={n}"))
}

impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(_request: IncomingRequest, response_out: ResponseOutparam) {
        let (status, mesg) = match hits() {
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
