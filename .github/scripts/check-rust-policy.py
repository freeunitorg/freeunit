#!/usr/bin/env python3
#
# Check that the Rust floors agree with .dependencies.rust in pkg/eol.json:
#
# - the rust-version of each crate in floor_core_crates is floor_core, and
#   of each crate in floor_wasmtime_crates is floor_wasmtime;
# - floor_core is not above floor_wasmtime;
# - neither floor is above the release in rust-toolchain.toml.
#
# check-version.sh checks the files that repeat that release.
#
# Usage: check-rust-policy.py   (from the top of the repository)

import json
import sys
import tomllib


def version(v):
    return tuple(int(x) for x in v.split('.'))


def rust_version(crate):
    with open(f'{crate}/Cargo.toml', 'rb') as f:
        return tomllib.load(f).get('package', {}).get('rust-version')


def main():
    with open('pkg/eol.json') as f:
        rust = json.load(f)['dependencies']['rust']

    errors = []

    def error(path, text):
        errors.append(f'::error file={path}::{text}')

    for tier in ('floor_core', 'floor_wasmtime'):
        for crate in rust[f'{tier}_crates']:
            have = rust_version(crate)
            if have != rust[tier]:
                error(f'{crate}/Cargo.toml',
                      f'rust-version is {have}, pkg/eol.json {tier} is '
                      f'{rust[tier]}')

    if version(rust['floor_core']) > version(rust['floor_wasmtime']):
        error('pkg/eol.json', 'floor_core is above floor_wasmtime')

    with open('rust-toolchain.toml', 'rb') as f:
        channel = tomllib.load(f)['toolchain']['channel']

    for tier in ('floor_core', 'floor_wasmtime'):
        if version(rust[tier]) > version(channel):
            error('rust-toolchain.toml',
                  f'channel {channel} is below {tier} {rust[tier]}')

    for e in errors:
        print(e)

    if not errors:
        print('Rust floors agree with pkg/eol.json')

    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
