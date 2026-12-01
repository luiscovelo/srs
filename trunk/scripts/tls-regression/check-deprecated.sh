#!/bin/bash
# Check that the SRS sources which reach OpenSSL build without its deprecated APIs, so a newer OpenSSL,
# which may remove them, is only a build change. Run it from trunk after ./configure:
#
#   ./scripts/tls-regression/check-deprecated.sh
#
# The optional modules (APM, GB28181) are checked too, whatever ./configure chose: the check uses a copy
# of objs/srs_auto_headers.hpp that turns them on.
TRUNK=$(cd "$(dirname "$0")/../.." && pwd)
cd "$TRUNK" || exit 2
[[ -f objs/srs_auto_headers.hpp ]] || { echo "run ./configure first"; exit 2; }

TMP=$(mktemp -d -t srs-check-deprecated-XXXXXX) || exit 2
trap 'rm -rf "$TMP"' EXIT
sed -e 's/^#undef SRS_APM$/#define SRS_APM/' -e 's/^#define SRS_APM_BOOL false$/#define SRS_APM_BOOL true/' \
    -e 's/^#undef SRS_GB28181$/#define SRS_GB28181/' -e 's/^#define SRS_GB28181_BOOL false$/#define SRS_GB28181_BOOL true/' \
    objs/srs_auto_headers.hpp > "$TMP/srs_auto_headers.hpp"

INC="-I$TMP -I./objs -I./src/core -I./src/kernel -I./src/protocol -I./src/app -I./src/main -I./src/utest -I./objs/st"
INC="$INC -I./objs/openssl/include -I./objs/srtp2/include -I./objs/ffmpeg/include -I./objs/opus/include"
INC="$INC -I./objs/srt/include -I./objs/gtest/googletest/include"

FILES=$(grep -rlE "openssl/|srs_protocol_rtmp_handshake.hpp|srs_app_rtc_dtls.hpp|srs_kernel_ts.hpp|srs_protocol_http_client.hpp|srs_app_conn.hpp" \
    src --include='*.cpp' | sort)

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
