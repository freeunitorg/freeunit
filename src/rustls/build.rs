/*
 * Copyright (C) FreeUnit Community
 */

/* Gives rustls.h of rustls-ffi to the C compiler. */

use std::{env, fs, path::Path};

fn main() {
    println!("cargo:rerun-if-env-changed=NXT_RUSTLS_INCLUDE");

    let Some(dir) = env::var_os("NXT_RUSTLS_INCLUDE") else {
        return;
    };

    let from =
        env::var_os("DEP_RUSTLS_FFI_INCLUDE").expect("rustls-ffi header");

    fs::create_dir_all(&dir).expect("header directory");
    fs::copy(
        Path::new(&from).join("rustls.h"),
        Path::new(&dir).join("rustls.h"),
    )
    .expect("copy rustls.h");
}
