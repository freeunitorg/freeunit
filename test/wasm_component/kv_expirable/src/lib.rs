// A wasi-http component that runs one unit:keyvalue/expirable or
// wasi:keyvalue/store operation per request, taken from the path:
//
//   /BUCKET/get/KEY
//   /BUCKET/set-ttl/KEY/VALUE/MS
//   /BUCKET/add/KEY/VALUE[/MS]     set-if-absent
//   /BUCKET/cas/KEY/OLD/NEW        compare-and-set
//   /BUCKET/cad/KEY/OLD            compare-and-delete
//   /BUCKET/clear                  delete-all
//
// BUCKET "default" is the bucket of that name.  The body is the result.
// A keyvalue error is answered with 500 and the error in the body.

use wasi::http::types::{
    Fields, IncomingRequest, OutgoingBody, OutgoingResponse, ResponseOutparam,
};

mod kv {
    wit_bindgen::generate!({
        path: "wit",
        world: "component:kv-expirable/kv",
        generate_all,
    });
}

use kv::unit::keyvalue::expirable;
use kv::wasi::keyvalue::store;

wasi::http::proxy::export!(Component);

struct Component;

fn run(path: &str) -> Result<String, store::Error> {
    let part: Vec<&str> = path.trim_matches('/').split('/').collect();
    let bucket = store::open(part[0])?;
    let ms = |s: &&str| s.parse::<u64>().unwrap_or(0);

    Ok(match part[1..] {
        ["get", key] => match bucket.get(key)? {
            Some(v) => String::from_utf8_lossy(&v).into_owned(),
            None => "(none)".into(),
        },
        ["set-ttl", key, value, ref t] => {
            expirable::set_with_ttl(&bucket, key, value.as_bytes(), ms(t))?;
            "ok".into()
        }
        ["add", key, value, ref rest @ ..] => expirable::set_if_absent(
            &bucket,
            key,
            value.as_bytes(),
            rest.first().map(ms),
        )?
        .to_string(),
        ["cas", key, old, new] => expirable::compare_and_set(
            &bucket,
            key,
            old.as_bytes(),
            new.as_bytes(),
            None,
        )?
        .to_string(),
        ["cad", key, old] => {
            expirable::compare_and_delete(&bucket, key, old.as_bytes())?
                .to_string()
        }
        ["clear"] => {
            expirable::delete_all(&bucket)?;
            "ok".into()
        }
        _ => return Err(store::Error::Other("unknown operation".into())),
    })
}

impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(request: IncomingRequest, response_out: ResponseOutparam) {
        let path = request.path_with_query().unwrap_or_default();
        let (status, mesg) = match run(&path) {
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
