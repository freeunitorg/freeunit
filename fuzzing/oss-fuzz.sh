#!/bin/sh -eu

# Build unit
./configure --no-regex --no-pcre2 --fuzz="$LIB_FUZZING_ENGINE"
make fuzz -j"$(nproc)"

# Copy all fuzzers.
cp build/fuzz_* $OUT/

# cd into fuzzing dir
cd fuzzing/
cp fuzz_http.dict $OUT/fuzz_http_controller.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer.dict
cp fuzz_http.dict $OUT/fuzz_http_h1p_peer_response.dict
cp fuzz_http.dict $OUT/fuzz_http_parse.dict

# Create temporary directories.
cp -r fuzz_http_seed_corpus/ fuzz_http_controller_seed_corpus/
cp -r fuzz_http_seed_corpus/ fuzz_http_h1p_seed_corpus/
cp -r fuzz_http_seed_corpus/ fuzz_http_h1p_peer_seed_corpus/

zip -r $OUT/fuzz_basic_seed_corpus.zip fuzz_basic_seed_corpus/
zip -r $OUT/fuzz_http_controller_seed_corpus.zip  fuzz_http_controller_seed_corpus/
zip -r $OUT/fuzz_http_h1p_seed_corpus.zip  fuzz_http_h1p_seed_corpus/
zip -r $OUT/fuzz_http_h1p_peer_seed_corpus.zip  fuzz_http_h1p_peer_seed_corpus/
zip -r $OUT/fuzz_json_seed_corpus.zip fuzz_json_seed_corpus/
zip -r $OUT/fuzz_http_chunk_seed_corpus.zip fuzz_http_chunk_seed_corpus/
zip -r $OUT/fuzz_http_h1p_peer_response_seed_corpus.zip fuzz_http_h1p_peer_response_seed_corpus/
zip -r $OUT/fuzz_http_parse_seed_corpus.zip fuzz_http_parse_seed_corpus/
zip -r $OUT/fuzz_http_ws_utf8_seed_corpus.zip fuzz_http_ws_utf8_seed_corpus/
zip -r $OUT/fuzz_router_app_response_seed_corpus.zip fuzz_router_app_response_seed_corpus/
zip -r $OUT/fuzz_unit_msg_seed_corpus.zip fuzz_unit_msg_seed_corpus/

# Delete temporary directories.
rm -r fuzz_http_controller_seed_corpus/ fuzz_http_h1p_seed_corpus/ fuzz_http_h1p_peer_seed_corpus/
