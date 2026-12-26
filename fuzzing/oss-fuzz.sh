#!/bin/sh -eu

# Build unit
./configure --no-regex --no-pcre2 --fuzz="$LIB_FUZZING_ENGINE"
make fuzz -j"$(nproc)"

# Copy all fuzzers.
cp build/fuzz_* $OUT/

# cd into fuzzing dir
cd fuzzing/

# Zip the seed corpus of every fuzzer. A fuzzer uses fuzz_<name>_seed_corpus/
# if that directory exists; fuzz_http_* fuzzers without one use
# fuzz_http_seed_corpus/. $OUT holds only the fuzzers at this point.
for fuzzer in $OUT/fuzz_*; do
    name=$(basename "$fuzzer")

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

# Copy dictionaries.
cp fuzz_http.dict $OUT/fuzz_http_controller.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer_response.dict
