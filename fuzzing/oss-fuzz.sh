#!/bin/sh -eu

# Build unit
./configure --no-regex --no-pcre2 --fuzz="$LIB_FUZZING_ENGINE"
make fuzz -j"$(nproc)"

# cd into fuzzing dir
cd fuzzing/

# Copy every fuzzer and zip its seed corpus. A fuzzer uses
# fuzz_<name>_seed_corpus/ if that directory exists; fuzz_http_* fuzzers
# without one use fuzz_http_seed_corpus/. The names come from build/, because
# $OUT may still hold the dictionaries and archives of an earlier run.
found=
for fuzzer in ../build/fuzz_*; do
    [ -f "$fuzzer" ] && [ -x "$fuzzer" ] || continue
    name=${fuzzer##*/}
    cp "$fuzzer" "$OUT/"
    found=yes

    # zip adds to an existing archive, so start from none.
    rm -f "$OUT/${name}_seed_corpus.zip"

    if [ -d "${name}_seed_corpus" ]; then
        corpus="${name}_seed_corpus"
    else
        case "$name" in
        fuzz_http_*) corpus=fuzz_http_seed_corpus ;;
        *) echo "no seed corpus for $name" >&2; continue ;;
        esac
    fi

    zip -r "$OUT/${name}_seed_corpus.zip" "$corpus/"
done

[ -n "$found" ] || { echo "no fuzzer in build/" >&2; exit 1; }

# Copy dictionaries.
cp fuzz_http.dict $OUT/fuzz_http_controller.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer_response.dict
