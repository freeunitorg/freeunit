use wasi::http::types::{
    Fields, IncomingRequest, OutgoingBody, OutgoingResponse, ResponseOutparam,
};

wasi::http::proxy::export!(Component);

struct Component;

impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(request: IncomingRequest, response_out: ResponseOutparam) {
        // The query string is the number of bytes to answer with and,
        // after "&", the length of an "x-long" header.
        let path = request.path_with_query().unwrap_or_default();
        let mut args = path
            .split_once('?')
            .map_or("", |(_, q)| q)
            .split('&')
            .map(|a| a.parse().unwrap_or(0));
        let mut left: usize = args.next().unwrap_or(0);
        let long: usize = args.next().unwrap_or(0);

        // With a length the body is not chunked, which the test client would
        // take minutes to decode.
        let headers = Fields::new();
        headers
            .set(
                &"Content-Length".to_string(),
                &[left.to_string().into_bytes()],
            )
            .unwrap();

        if long > 0 {
            headers
                .set(&"x-long".to_string(), &[vec![b'h'; long]])
                .unwrap();
        }

        let resp = OutgoingResponse::new(headers);
        let body = resp.body().unwrap();
        ResponseOutparam::set(response_out, Ok(resp));

        let out = body.write().unwrap();
        let chunk = [b'x'; 4096];

        while left > 0 {
            let n = left.min(chunk.len());
            out.blocking_write_and_flush(&chunk[..n]).unwrap();
            left -= n;
        }
        drop(out);

        OutgoingBody::finish(body, None).unwrap();
    }
}
