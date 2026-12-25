use std::alloc::{GlobalAlloc, Layout, System};
use std::sync::atomic::{AtomicU32, Ordering};

use wasi::http::types::{
    Fields, IncomingRequest, OutgoingBody, OutgoingResponse, ResponseOutparam,
};

wasi::http::proxy::export!(Component);

struct Component;

// A guest for the "wasm": {"max_memory", "max_stack"} options.
//
// "X-Alloc: N" asks for N bytes with a fallible allocation and writes to all
// of them.  The body says whether the allocation worked.  The allocator gets
// the memory with memory.grow, so a grow that the host refuses shows up here
// as an error, not as a trap.
//
// "X-Alloc-Plain: N" asks for N bytes with a plain Vec, as most code does.
// When the allocation fails, the Rust runtime aborts the guest with a trap.
//
// "X-Depth: N" recurses N calls deep and answers with a value computed from
// every level, so the calls cannot be folded into a loop.
//
// "X-Realloc-Depth: M" with "X-Depth: N": at the bottom of the N calls the
// guest calls the host, and the host calls the guest's realloc to pass it a
// list.  The allocator below then recurses M calls deep.  Wasmtime gives
// that nested entry a full "max_stack" of its own, on the same fiber stack.
// With M = 0 the host call happens and realloc does not recurse.
impl wasi::exports::http::incoming_handler::Guest for Component {
    fn handle(request: IncomingRequest, response_out: ResponseOutparam) {
        let headers = request.headers();

        let mesg = if let Some(n) = number(&headers, "x-alloc") {
            alloc(n as usize)
        } else if let Some(n) = number(&headers, "x-alloc-plain") {
            let v = vec![0xa5u8; n as usize];
            format!("alloc ok {}", v.iter().filter(|&&b| b == 0xa5).count())
        } else if let Some(n) = number(&headers, "x-depth") {
            match number(&headers, "x-realloc-depth") {
                Some(nested) => {
                    let bottom = || {
                        ARMED.store(nested as u32, Ordering::Relaxed);
                        let entries = headers.entries();
                        ARMED.store(0, Ordering::Relaxed);
                        entries.len() as u32
                    };
                    format!("depth {}", recurse_then(n as u32, &bottom))
                }
                None => format!("depth {}", recurse(n as u32)),
            }
        } else {
            String::from("ready")
        };

        let hdrs = Fields::new();
        let _try = hdrs.set(
            &"Content-Length".to_string(),
            &[mesg.len().to_string().as_bytes().to_vec()],
        );

        let resp = OutgoingResponse::new(hdrs);
        resp.set_status_code(200).unwrap();

        let body = resp.body().unwrap();
        ResponseOutparam::set(response_out, Ok(resp));

        let out = body.write().unwrap();
        out.blocking_write_and_flush(mesg.as_bytes()).unwrap();
        drop(out);

        OutgoingBody::finish(body, None).unwrap();
    }
}

fn number(headers: &Fields, name: &str) -> Option<u64> {
    let values = headers.get(&name.to_string());
    let value = values.first()?;

    std::str::from_utf8(value).ok()?.trim().parse().ok()
}

fn alloc(n: usize) -> String {
    let mut v: Vec<u8> = Vec::new();

    if v.try_reserve_exact(n).is_err() {
        return String::from("alloc failed");
    }

    // Write every byte, so the memory is really used, and count them back.
    v.resize(n, 0xa5);

    format!("alloc ok {}", v.iter().filter(|&&b| b == 0xa5).count())
}

// The depth for the next allocation, 0 for none.  The guest has one thread.
static ARMED: AtomicU32 = AtomicU32::new(0);
static SINK: AtomicU32 = AtomicU32::new(0);

struct DeepAlloc;

unsafe impl GlobalAlloc for DeepAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let n = ARMED.swap(0, Ordering::Relaxed);
        if n != 0 {
            SINK.store(recurse(n), Ordering::Relaxed);
        }
        System.alloc(layout)
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        System.dealloc(ptr, layout)
    }
}

#[global_allocator]
static ALLOC: DeepAlloc = DeepAlloc;

#[inline(never)]
fn recurse_then(n: u32, bottom: &dyn Fn() -> u32) -> u32 {
    if n == 0 {
        return bottom();
    }

    let below = recurse_then(n - 1, bottom);

    below.rotate_left(n & 31) ^ n
}

#[inline(never)]
fn recurse(n: u32) -> u32 {
    if n == 0 {
        return 1;
    }

    let below = recurse(n - 1);

    below.rotate_left(n & 31) ^ n
}
