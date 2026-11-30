#!/bin/bash
# Check that the SRS sources which reach OpenSSL build without its deprecated APIs, so a newer OpenSSL,
# which may remove them, is only a build change. Run it from trunk after ./configure:
#
#   ./scripts/tls-regression/check-deprecated.sh
#
# The APM (srs_app_tencentcloud.cpp), GB28181 and the HLS ingester are not in the default build.
TRUNK=$(cd "$(dirname "$0")/../.." && pwd)
cd "$TRUNK" || exit 2

INC="-I./objs -I./src/core -I./src/kernel -I./src/protocol -I./src/app -I./src/main -I./src/utest -I./objs/st"
INC="$INC -I./objs/openssl/include -I./objs/srtp2/include -I./objs/ffmpeg/include -I./objs/opus/include"
INC="$INC -I./objs/srt/include -I./objs/gtest/googletest/include"

FILES=$(grep -rlE "openssl/|srs_protocol_rtmp_handshake.hpp|srs_app_rtc_dtls.hpp|srs_kernel_ts.hpp|srs_protocol_http_client.hpp|srs_app_conn.hpp" \
    src --include='*.cpp' | grep -v -e tencentcloud -e gb28181 -e srs_main_ingest_hls | sort)

n=0; bad=0
for f in $FILES; do
    n=$((n+1))
    out=$(${CXX:-g++} -std=c++11 -fsyntax-only -DOPENSSL_NO_DEPRECATED -DOPENSSL_API_COMPAT=30000 $INC "$f" 2>&1 | grep -E "error|deprecated")
    if [[ -n $out ]]; then
        bad=$((bad+1)); echo "== $f"; echo "$out" | head -5
    fi
done

echo "$(./objs/openssl/bin/openssl version 2>/dev/null): checked $n files, $bad with deprecated APIs"
[[ $bad -eq 0 ]]
