#!/usr/bin/env bash
# End-to-end regression of every SRS feature that goes through OpenSSL, for OpenSSL upgrades.
#
# It starts an origin and an edge SRS on private ports, publishes and plays by each protocol, and
# checks the results on the wire and on disk:
#
#   RTMP     publish and play, complex handshake (HMAC-SHA256 + DH 1024) as server and, by the edge,
#            as client
#   RTMPS    publish and play, and the TLS profile (TLS 1.2 only, ECDHE + AEAD, no weak suites)
#   HTTPS    API, HTTP-FLV and HLS over the HTTPS server
#   HLS      AES-128 encryption: the key is fetched over HTTPS and a segment is decrypted by the
#            openssl CLI, independently of SRS
#   Hooks    on_publish, on_unpublish, on_play, on_stop, on_hls and on_dvr to an HTTPS receiver,
#            with SNI, and to a TLS 1.3-only receiver (informative)
#   DVR      the MP4 on disk, and the on_dvr hook that points to it
#   WebRTC   WHIP publish, WHEP play, RTMP to RTC, RTC to RTMP (DTLS-SRTP, STUN HMAC-SHA1), and
#            optionally the DTLS suite of srs-bench (ARQ, roles, large certificates)
#   SRT      publish and play with a passphrase (AES by libsrt), and a wrong passphrase
#
# Usage, from trunk:
#   ./scripts/tls-regression/run.sh [--srs ./objs/srs] [--workdir DIR] [--dtls-suite] [--keep]
#
# The outputs go to a new directory, made by mktemp under DIR (default: the system temp directory).
# Only that new directory is removed, and only when every check passes and --keep is not given.
#
# Needs ffmpeg/ffprobe with rtmps and https, curl, jq, python3, openssl; Go for WebRTC (srs-bench).
# Exits 0 only when every required check passes. INFO lines do not count as failures.

set -u

TRUNK=$(cd "$(dirname "$0")/../.." && pwd)
HERE="$TRUNK/scripts/tls-regression"
BENCH="$TRUNK/3rdparty/srs-bench"

SRS_BIN="$TRUNK/objs/srs"
WORK=""
KEEP=NO
DTLS_SUITE=NO
PUB_SECS=${PUB_SECS:-90}
FFMPEG=${FFMPEG:-ffmpeg}
FFPROBE=${FFPROBE:-ffprobe}
GO=${GO:-}
if [[ -z $GO ]]; then
    if [[ -n ${GOROOT:-} && -x $GOROOT/bin/go ]]; then GO=$GOROOT/bin/go; else GO=go; fi
fi

# srs-bench links libsrt by cgo, so it builds with the libsrt and libcrypto that SRS built.
export CGO_CFLAGS="-I$TRUNK/objs/srt/include"
export CGO_LDFLAGS="-L$TRUNK/objs/srt/lib -L$TRUNK/objs/openssl/lib -lsrt -lcrypto -lstdc++ -lm -ldl -lpthread"

while [[ $# -gt 0 ]]; do
    case $1 in
        --srs) SRS_BIN=$(realpath "$2"); shift 2 ;;
        --workdir) WORK=$2; shift 2 ;;
        --keep) KEEP=YES; shift ;;
        --dtls-suite) DTLS_SUITE=YES; shift ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "unknown option $1"; exit 2 ;;
    esac
done

# Ports, away from the defaults, so a local SRS on 1935/1443/1985/8080 does not interfere.
P_RTMP=21935; P_RTMPS=21443; P_API=21985; P_HTTPS_API=21990; P_HTTP=28081; P_HTTPS=28443
P_RTC=28000; P_SRT=20080; P_HOOK=28600; P_HOOK13=28601
E_RTMP=22935; E_API=22985; E_HTTP=28082
SRT_PASS="srs-regression-pass"
HOST=127.0.0.1
# The WebRTC candidate must not be loopback, because pion (srs-bench) never gathers on loopback.
CANDIDATE=${CANDIDATE:-$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')}
CANDIDATE=${CANDIDATE:-$HOST}

# Never remove what the caller owns: the work directory is always a new one, inside --workdir if given.
if [[ -n $WORK ]]; then
    mkdir -p "$WORK" && WORK=$(mktemp -d "$WORK/srs-tls-regression-XXXXXX") || { echo "cannot create a directory in $WORK"; exit 2; }
else
    WORK=$(mktemp -d -t srs-tls-regression-XXXXXX) || { echo "cannot create a temp directory"; exit 2; }
fi
mkdir -p "$WORK"/{html,dvr,out,edge}
WORK=$(cd "$WORK" && pwd)
LOG="$WORK/srs.log"; ELOG="$WORK/edge.log"; HOOKS="$WORK/hooks.jsonl"; HOOKS13="$WORK/hooks13.jsonl"
RESULTS="$WORK/results.tsv"; : > "$RESULTS"
FAILS=0; PIDS=()

ts() { date +%H:%M:%S; }
pass() { printf '%s \033[32mPASS\033[0m %-28s %s\n' "$(ts)" "$1" "$2"; printf 'PASS\t%s\t%s\n' "$1" "$2" >> "$RESULTS"; }
fail() { printf '%s \033[31mFAIL\033[0m %-28s %s\n' "$(ts)" "$1" "$2"; printf 'FAIL\t%s\t%s\n' "$1" "$2" >> "$RESULTS"; FAILS=$((FAILS+1)); }
info() { printf '%s \033[33mINFO\033[0m %-28s %s\n' "$(ts)" "$1" "$2"; printf 'INFO\t%s\t%s\n' "$1" "$2" >> "$RESULTS"; }
skip() { printf '%s SKIP %-28s %s\n' "$(ts)" "$1" "$2"; printf 'SKIP\t%s\t%s\n' "$1" "$2" >> "$RESULTS"; }
check() { local name=$1 detail=$2; shift 2; if "$@"; then pass "$name" "$detail"; else fail "$name" "$detail"; fi; }

cleanup() {
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null; done
    sleep 0.5
    for p in "${PIDS[@]}"; do kill -9 "$p" 2>/dev/null; done
    if [[ $KEEP == NO && $FAILS -eq 0 ]]; then rm -rf "$WORK"; else echo "Logs and outputs kept in $WORK"; fi
}
trap cleanup EXIT

need() { command -v "$1" >/dev/null 2>&1 || { echo "missing tool: $1"; exit 2; }; }
for t in "$FFMPEG" "$FFPROBE" curl jq python3 openssl gcc; do need "$t"; done
[[ -x $SRS_BIN ]] || { echo "no SRS binary at $SRS_BIN"; exit 2; }

# Count the packets of one kind (video or audio) in a media file.
packets() { "$FFPROBE" -v error -select_streams "${2:0:1}:0" -count_packets -show_entries stream=nb_read_packets -of csv=p=0 "$1" 2>/dev/null | head -1; }
# Wait until a stream is published, by the HTTP API of the origin.
wait_stream() {
    local name=$1 i
    for i in $(seq 1 ${2:-30}); do
        curl -s "http://$HOST:$P_API/api/v1/streams/?count=100" | jq -e --arg n "$name" '.streams[] | select(.name==$n and .publish.active==true)' >/dev/null 2>&1 && return 0
        sleep 1
    done
    return 1
}
# Read a live URL for some seconds into a TS file, and require video packets.
play_check() {
    local name=$1 url=$2 out="$WORK/out/$1.ts"; shift 2
    timeout 20 "$FFMPEG" -hide_banner -loglevel error -y "$@" -i "$url" -t 4 -c copy -f mpegts "$out" 2>"$WORK/out/$name.err"
    local v; v=$(packets "$out" video)
    if [[ ${v:-0} -ge 25 ]]; then pass "$name" "video_packets=$v"; else fail "$name" "video_packets=${v:-0} $(head -c 200 "$WORK/out/$name.err")"; fi
}
log_count() { grep -c -- "$2" "$1" 2>/dev/null || true; }

echo "== SRS TLS regression, workdir $WORK"

#####################################################################################
# Certificates, hook receivers and SRS
#####################################################################################
openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=localhost" \
    -addext "subjectAltName=IP:127.0.0.1,DNS:localhost" \
    -keyout "$WORK/server.key" -out "$WORK/server.crt" >/dev/null 2>&1 || { echo "cert generation failed"; exit 2; }

python3 "$HERE/hook_server.py" --port $P_HOOK --cert "$WORK/server.crt" --key "$WORK/server.key" --log "$HOOKS" 2>"$WORK/hook.err" & PIDS+=($!)
python3 "$HERE/hook_server.py" --port $P_HOOK13 --min-tls 1.3 --cert "$WORK/server.crt" --key "$WORK/server.key" --log "$HOOKS13" 2>"$WORK/hook13.err" & PIDS+=($!)

HOOK_URL="https://$HOST:$P_HOOK"
cat > "$WORK/srs.conf" <<EOF
listen $P_RTMP;
max_connections 1000;
daemon off;
srs_log_tank file;
srs_log_file $LOG;
pid $WORK/srs.pid;
rtmps { enabled on; listen $P_RTMPS; key $WORK/server.key; cert $WORK/server.crt; }
http_api { enabled on; listen $P_API; https { enabled on; listen $P_HTTPS_API; key $WORK/server.key; cert $WORK/server.crt; } }
http_server { enabled on; listen $P_HTTP; dir $WORK/html; https { enabled on; listen $P_HTTPS; key $WORK/server.key; cert $WORK/server.crt; } }
rtc_server { enabled on; listen $P_RTC; candidate $CANDIDATE; }
srt_server { enabled on; listen $P_SRT; passphrase $SRT_PASS; pbkeylen 16; }
stats { network 0; }
vhost __defaultVhost__ {
    hls {
        enabled on; hls_path $WORK/html; hls_fragment 2; hls_window 20;
        hls_keys on; hls_fragments_per_key 2; hls_key_file [app]/[stream]-[seq].key;
        hls_key_file_path $WORK/html; hls_key_url https://$HOST:$P_HTTPS/;
    }
    http_remux { enabled on; mount [vhost]/[app]/[stream].flv; }
    dvr { enabled on; dvr_apply all; dvr_plan session; dvr_path $WORK/dvr/[app]/[stream].[timestamp].mp4; }
    http_hooks {
        enabled on;
        on_publish $HOOK_URL/api/v1/streams; on_unpublish $HOOK_URL/api/v1/streams;
        on_play $HOOK_URL/api/v1/sessions; on_stop $HOOK_URL/api/v1/sessions;
        on_hls $HOOK_URL/api/v1/hls;
        on_dvr https://localhost:$P_HOOK/api/v1/dvrs;
    }
    rtc { enabled on; rtmp_to_rtc on; rtc_to_rtmp on; }
    srt { enabled on; srt_to_rtmp on; }
}
vhost tls13.hook {
    http_hooks { enabled on; on_publish https://$HOST:$P_HOOK13/api/v1/streams; }
}
EOF

cat > "$WORK/edge.conf" <<EOF
listen $E_RTMP;
daemon off;
srs_log_tank file;
srs_log_file $ELOG;
pid $WORK/edge.pid;
http_api { enabled on; listen $E_API; }
http_server { enabled on; listen $E_HTTP; dir $WORK/edge; }
vhost __defaultVhost__ { cluster { mode remote; origin $HOST:$P_RTMP; } }
EOF

# For an ASAN build: the ST coroutines switch stacks, which ASAN reports as stack-use-after-return,
# a false positive, see https://github.com/google/sanitizers/issues/189. Other checks stay on, and the
# options the caller set are kept; ASAN reads them in order, so the last one wins.
if [[ ${ASAN_OPTIONS:-} != *detect_stack_use_after_return=0* ]]; then
    export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}detect_stack_use_after_return=0"
fi
(cd "$TRUNK" && exec "$SRS_BIN" -c "$WORK/srs.conf" >"$WORK/srs.stdout" 2>&1) & SRS_PID=$!; PIDS+=($SRS_PID)
(cd "$TRUNK" && exec "$SRS_BIN" -c "$WORK/edge.conf" >"$WORK/edge.stdout" 2>&1) & EDGE_PID=$!; PIDS+=($EDGE_PID)

for i in $(seq 1 30); do curl -sf "http://$HOST:$P_API/api/v1/versions" >/dev/null && break; sleep 0.5; done
if ! curl -sf "http://$HOST:$P_API/api/v1/versions" >/dev/null; then
    fail srs_start "origin did not start, see $WORK/srs.stdout"; tail -20 "$WORK/srs.stdout"; exit 1
fi
OPENSSL_RUNTIME=$(grep -o 'openssl=OpenSSL [^,]*' "$LOG" | head -1)
pass srs_start "$("$SRS_BIN" -v 2>&1), ${OPENSSL_RUNTIME:-openssl=unknown}"

#####################################################################################
# Publishers, all at once: RTMP, RTMPS, WHIP and SRT
#####################################################################################
HS_BEFORE=$(log_count "$LOG" "complex handshake success")
"$FFMPEG" -hide_banner -loglevel error -re -stream_loop -1 -i "$BENCH/avatar.flv" -c copy -t $PUB_SECS \
    -f flv "rtmp://$HOST:$P_RTMP/live/s_rtmp" 2>"$WORK/out/pub_rtmp.err" & PUB_RTMP=$!; PIDS+=($PUB_RTMP)
"$FFMPEG" -hide_banner -loglevel error -re -stream_loop -1 -i "$BENCH/avatar.flv" -c copy -t $PUB_SECS \
    -f flv "rtmps://$HOST:$P_RTMPS/live/s_rtmps" 2>"$WORK/out/pub_rtmps.err" & PUB_RTMPS=$!; PIDS+=($PUB_RTMPS)

SRS_BENCH="$BENCH/objs/srs_bench"
if [[ ! -x $SRS_BENCH ]] && command -v "$GO" >/dev/null 2>&1; then
    echo "Building srs-bench with $GO"
    (cd "$BENCH" && "$GO" build -mod=vendor -o objs/srs_bench . >"$WORK/srs_bench.build.log" 2>&1)
fi
if [[ -x $SRS_BENCH ]]; then
    (cd "$BENCH" && exec timeout $PUB_SECS "$SRS_BENCH" -pr "webrtc://$HOST:$P_API/live/s_rtc" \
        -sa avatar.ogg -sv avatar.h264 -fps 25) >"$WORK/out/pub_whip.log" 2>&1 & PUB_RTC=$!; PIDS+=($PUB_RTC)
fi

SRT_CLIENT="$WORK/srt_client"
if [[ -f $TRUNK/objs/srt/lib/libsrt.a ]]; then
    gcc -O1 -o "$SRT_CLIENT" "$HERE/srt_client.c" -I"$TRUNK/objs/srt/include" -I"$TRUNK/objs/openssl/include" \
        "$TRUNK/objs/srt/lib/libsrt.a" "$TRUNK/objs/openssl/lib/libcrypto.a" -lstdc++ -lpthread -lm -ldl 2>"$WORK/srt_client.build.log" || rm -f "$SRT_CLIENT"
fi
if [[ -x $SRT_CLIENT ]]; then
    ( "$FFMPEG" -hide_banner -loglevel error -re -stream_loop -1 -i "$BENCH/avatar.flv" -c copy -t $PUB_SECS -f mpegts - \
        | "$SRT_CLIENT" publish $HOST $P_SRT "#!::r=live/s_srt,m=publish" "$SRT_PASS" ) 2>"$WORK/out/pub_srt.err" & PUB_SRT=$!; PIDS+=($PUB_SRT)
fi

#####################################################################################
# RTMP and RTMPS
#####################################################################################
check rtmp_publish "RTMP publish accepted" wait_stream s_rtmp
check rtmps_publish "RTMPS publish accepted" wait_stream s_rtmps
HS_AFTER=$(log_count "$LOG" "complex handshake success")
check rtmp_complex_handshake "server complex handshakes=$((HS_AFTER-HS_BEFORE))" test $((HS_AFTER-HS_BEFORE)) -ge 2

play_check rtmp_play "rtmp://$HOST:$P_RTMP/live/s_rtmp"
play_check rtmps_play "rtmps://$HOST:$P_RTMPS/live/s_rtmps"

RTMPS_LINE=$(grep -m1 "transport=ssl, tls=" "$LOG" | grep -o 'tls=[^,]*, client_tls=[^,]*, cipher=[^,]*' | head -1)
check rtmps_negotiated "${RTMPS_LINE:-no tls line in log}" grep -q "tls=TLSv1.2" <<<"$RTMPS_LINE"

# Edge pulls from the origin by RTMP: the SRS RTMP client does the complex handshake, as client.
EHS_BEFORE=$(log_count "$ELOG" "complex handshake success.")
play_check edge_rtmp_play "rtmp://$HOST:$E_RTMP/live/s_rtmp"
EHS_AFTER=$(log_count "$ELOG" "complex handshake success.")
check rtmp_client_handshake "edge client complex handshakes=$((EHS_AFTER-EHS_BEFORE))" test $((EHS_AFTER-EHS_BEFORE)) -ge 1

#####################################################################################
# TLS profile of the RTMPS and HTTPS servers, by the openssl CLI
#####################################################################################
tls_try() { # port, args... -> prints "Protocol:Cipher" or "FAIL"
    local port=$1; shift
    local out; out=$(timeout 8 openssl s_client -connect $HOST:$port -servername localhost "$@" </dev/null 2>&1)
    local proto cipher
    proto=$(sed -n 's/^ *Protocol *: *//p' <<<"$out" | head -1)
    cipher=$(sed -n 's/^ *Cipher *: *//p; s/^New, [^,]*, Cipher is //p' <<<"$out" | head -1)
    if [[ -n $cipher && $cipher != "0000" && $cipher != "(NONE)" ]]; then echo "${proto:-?}:$cipher"; else echo FAIL; fi
}
for port_name in "rtmps:$P_RTMPS" "https_api:$P_HTTPS_API" "https_server:$P_HTTPS"; do
    n=${port_name%%:*}; port=${port_name#*:}
    r=$(tls_try $port -tls1_2)
    check ${n}_tls12 "$r" grep -qE "^TLSv1.2:ECDHE-RSA-(CHACHA20-POLY1305|AES256-GCM-SHA384|AES128-GCM-SHA256)$" <<<"$r"
    r=$(tls_try $port -tls1_3)
    check ${n}_rejects_tls13 "$r" test "$r" = FAIL
    r=$(tls_try $port -tls1_2 -cipher AES128-SHA)
    check ${n}_rejects_static_rsa "$r" test "$r" = FAIL
    r=$(tls_try $port -tls1_2 -cipher ECDHE-RSA-AES128-SHA)
    check ${n}_rejects_cbc "$r" test "$r" = FAIL
    r=$(tls_try $port -tls1_1 -cipher 'DEFAULT:@SECLEVEL=0')
    check ${n}_rejects_tls11 "$r" test "$r" = FAIL
done
REASONS=$(grep -o 'reason=[^,]*' "$LOG" | sort | uniq -c | sort -rn | head -5 | awk '{$1=$1};1' | paste -sd ';' -)
info tls_failure_reasons "${REASONS:-none logged}"

#####################################################################################
# HTTPS: API, HTTP-FLV and HLS with AES-128
#####################################################################################
v=$(curl -sk "https://$HOST:$P_HTTPS_API/api/v1/versions" | jq -r '.code' 2>/dev/null)
check https_api_versions "code=$v" test "$v" = 0
n=$(curl -sk "https://$HOST:$P_HTTPS_API/api/v1/streams/?count=100" | jq '[.streams[] | select(.publish.active)] | length' 2>/dev/null)
check https_api_streams "active_streams=$n" test "${n:-0}" -ge 2

curl -sk --max-time 5 -o "$WORK/out/https_flv.flv" "https://$HOST:$P_HTTPS/live/s_rtmp.flv"
v=$(packets "$WORK/out/https_flv.flv" video)
check https_flv_play "video_packets=${v:-0}" test "${v:-0}" -ge 25

for i in $(seq 1 15); do [[ -f $WORK/html/live/s_rtmp.m3u8 ]] && grep -q '\.ts' "$WORK/html/live/s_rtmp.m3u8" && break; sleep 1; done
# SRS answers with a master playlist that carries the hls_ctx of the session, so follow it.
M3U8=$(curl -sk "https://$HOST:$P_HTTPS/live/s_rtmp.m3u8")
VARIANT=$(grep -m1 -v '^#' <<<"$M3U8")
[[ -n $VARIANT ]] && M3U8=$(curl -sk "https://$HOST:$P_HTTPS$VARIANT")
printf '%s\n' "$M3U8" > "$WORK/out/s_rtmp.m3u8"
KEYLINE=$(grep -m1 '#EXT-X-KEY' <<<"$M3U8")
check hls_key_tag "${KEYLINE:-no EXT-X-KEY}" grep -q 'METHOD=AES-128,URI="https://' <<<"$KEYLINE"
play_check https_hls_play "https://$HOST:$P_HTTPS/live/s_rtmp.m3u8"

# Decrypt the first segment with the openssl CLI: the key by HTTPS, the IV from the playlist.
# The first segment after the first key tag, because the segments before it, at the start of the
# sliding window, use a key whose tag already left the playlist.
SEG=$(awk '/#EXT-X-KEY/{k=1; next} k && /\.ts/{print; exit}' <<<"$M3U8")
KEYURL=$(sed -n 's/.*URI="\([^"]*\)".*/\1/p' <<<"$KEYLINE")
IV=$(sed -n 's/.*IV=0x\([0-9a-fA-F]*\).*/\1/p' <<<"$KEYLINE")
if [[ -n $SEG && -n $KEYURL ]]; then
    curl -sk -o "$WORK/out/seg.enc" "https://$HOST:$P_HTTPS/live/${SEG##*/}"
    KEYHEX=$(curl -sk "$KEYURL" | od -An -tx1 | tr -d ' \n')
    openssl enc -d -aes-128-cbc -K "$KEYHEX" -iv "${IV:-00000000000000000000000000000000}" \
        -in "$WORK/out/seg.enc" -out "$WORK/out/seg.ts" 2>"$WORK/out/seg.err"
    SYNC=$(python3 -c 'import sys; d=open(sys.argv[1],"rb").read(); print(sum(1 for i in range(0,len(d)-187,188) if d[i]==0x47), len(d)//188)' "$WORK/out/seg.ts" 2>/dev/null)
    check hls_aes_decrypt "key=${#KEYHEX}hex, sync_bytes/ts_packets=${SYNC:-none}" \
        bash -c '[[ -n "$1" ]] && read a b <<<"$1" && [[ $a -gt 0 && $a -eq $b ]]' _ "$SYNC"
else
    fail hls_aes_decrypt "no segment or key in playlist"
fi

#####################################################################################
# WebRTC
#####################################################################################
if [[ -x $SRS_BENCH ]]; then
    check whip_publish "WHIP publish (DTLS + SRTP)" wait_stream s_rtc
    rtc_play() { # name, stream
        (cd "$BENCH" && timeout 8 "$SRS_BENCH" -sr "webrtc://$HOST:$P_API/live/$2" -da "$WORK/out/$1.ogg" -dv "$WORK/out/$1.h264") >"$WORK/out/$1.log" 2>&1
        local sz; sz=$(stat -c %s "$WORK/out/$1.h264" 2>/dev/null || echo 0)
        check "$1" "h264_bytes=$sz" test "$sz" -ge 20000
    }
    rtc_play whep_play s_rtc
    rtc_play rtmp_to_rtc_play s_rtmp
    # RTC to RTMP: the Opus from WHIP, decrypted by SRTP and transcoded to AAC. The video of the
    # srs-bench publisher never passes the bridge, which keeps asking for a key frame, also with
    # OpenSSL 1.1.1w, so it is only informative.
    timeout 20 "$FFMPEG" -hide_banner -loglevel error -y -i "rtmp://$HOST:$P_RTMP/live/s_rtc" -t 4 -c copy \
        -f mpegts "$WORK/out/rtc_to_rtmp_play.ts" 2>"$WORK/out/rtc_to_rtmp_play.err"
    a=$(packets "$WORK/out/rtc_to_rtmp_play.ts" audio); v=$(packets "$WORK/out/rtc_to_rtmp_play.ts" video)
    check rtc_to_rtmp_play "audio_packets=${a:-0}" test "${a:-0}" -ge 25
    info rtc_to_rtmp_video "video_packets=${v:-0}"
    n=$(log_count "$LOG" "DTLS: State Passive RECV, done=1")
    m=$(log_count "$LOG" "DTLS: State Passive SEND, done=1")
    info dtls_done "passive_done_logs=$((n+m))"
else
    skip webrtc "srs-bench not built (needs Go: GO=$GO)"
fi

#####################################################################################
# SRT with passphrase
#####################################################################################
if [[ -x $SRT_CLIENT ]]; then
    check srt_publish "SRT publish with passphrase" wait_stream s_srt
    "$SRT_CLIENT" play $HOST $P_SRT "#!::r=live/s_srt,m=request" "$SRT_PASS" 5 >"$WORK/out/srt_play.ts" 2>"$WORK/out/srt_play.err"
    v=$(packets "$WORK/out/srt_play.ts" video)
    check srt_play "video_packets=${v:-0} $(grep -o 'kmstate=[0-9]*' "$WORK/out/srt_play.err")" test "${v:-0}" -ge 25
    check srt_secured "$(grep -o 'kmstate=[0-9]*' "$WORK/out/srt_play.err")" grep -q "kmstate=2" "$WORK/out/srt_play.err"
    timeout 8 "$SRT_CLIENT" play $HOST $P_SRT "#!::r=live/s_srt,m=request" "wrong-passphrase" 2 >/dev/null 2>"$WORK/out/srt_bad.err"
    check srt_wrong_passphrase "$(tail -1 "$WORK/out/srt_bad.err")" grep -q "srt_client: connect:" "$WORK/out/srt_bad.err"
    play_check srt_to_rtmp_play "rtmp://$HOST:$P_RTMP/live/s_srt"
else
    skip srt "no objs/srt/lib/libsrt.a or srt_client build failed, see $WORK/srt_client.build.log"
fi

#####################################################################################
# Hooks to a TLS 1.3-only receiver: informative, shows whether the hook client speaks TLS 1.3
#####################################################################################
timeout 8 "$FFMPEG" -hide_banner -loglevel error -re -i "$BENCH/avatar.flv" -c copy -t 3 \
    -f flv "rtmp://$HOST:$P_RTMP/live/s_tls13?vhost=tls13.hook" 2>"$WORK/out/pub_tls13.err"
if [[ -s $HOOKS13 ]]; then
    info hook_tls13_only "accepted, $(jq -r '"\(.tls) \(.cipher)"' "$HOOKS13" | head -1)"
else
    info hook_tls13_only "rejected: the hook client does not offer TLS 1.3"
fi

#####################################################################################
# After unpublish: hooks and DVR
#####################################################################################
for p in $PUB_RTMP $PUB_RTMPS ${PUB_RTC:-} ${PUB_SRT:-}; do wait "$p" 2>/dev/null; done
sleep 4

hook_has() { jq -e --arg a "$1" --arg s "$2" 'select(.body.action==$a and .body.stream==$s)' "$HOOKS" >/dev/null 2>&1; }
for ev in on_publish on_unpublish on_hls on_dvr; do
    check hook_${ev} "stream s_rtmp" hook_has $ev s_rtmp
done
check hook_on_play "stream s_rtmp" hook_has on_play s_rtmp
check hook_on_stop "stream s_rtmp" hook_has on_stop s_rtmp
check hook_rtmps_publish "stream s_rtmps" hook_has on_publish s_rtmps
HOOK_TLS=$(jq -r '"\(.tls) \(.cipher)"' "$HOOKS" 2>/dev/null | sort | uniq -c | awk '{$1=$1};1' | paste -sd ';' -)
info hook_tls "${HOOK_TLS:-none}"
SNI=$(jq -r 'select(.body.action=="on_dvr") | .sni' "$HOOKS" 2>/dev/null | sort -u | paste -sd ',' -)
check hook_sni "on_dvr to https://localhost sent sni=${SNI:-none}" test "$SNI" = localhost

DVR_FILE=$(ls -1 "$WORK"/dvr/live/s_rtmp.*.mp4 2>/dev/null | head -1)
if [[ -n $DVR_FILE ]]; then
    DUR=$("$FFPROBE" -v error -show_entries format=duration -of csv=p=0 "$DVR_FILE" 2>/dev/null | cut -d. -f1)
    v=$(packets "$DVR_FILE" video)
    check dvr_mp4 "$(basename "$DVR_FILE") duration=${DUR:-0}s video_packets=${v:-0}" test "${DUR:-0}" -ge $((PUB_SECS-4))
    HOOK_FILE=$(jq -r 'select(.body.action=="on_dvr" and .body.stream=="s_rtmp") | .body.file' "$HOOKS" | head -1)
    check dvr_hook_file "on_dvr file=$HOOK_FILE" test "$(realpath -m "$HOOK_FILE" 2>/dev/null)" = "$(realpath "$DVR_FILE")"
else
    fail dvr_mp4 "no MP4 in $WORK/dvr/live"
fi
n=$(ls -1 "$WORK"/dvr/live/*.mp4 2>/dev/null | wc -l)
info dvr_files "$n MP4 files: $(ls "$WORK"/dvr/live 2>/dev/null | sed 's/\.[0-9]*\.mp4//' | sort -u | paste -sd, -)"

#####################################################################################
# Optional: the DTLS regression suite of srs-bench (pion), against the origin
#####################################################################################
if [[ $DTLS_SUITE == YES ]]; then
    if command -v "$GO" >/dev/null 2>&1; then
        (cd "$BENCH" && "$GO" test -mod=vendor ./srs -count=1 -run 'TestRtcDTLS|TestRtcBasic' -v -timeout 15m \
            -srs-server "$HOST:$P_API" -srs-stream /rtc/regression -srs-timeout 10000) >"$WORK/dtls_suite.log" 2>&1
        P=$(grep -c '^--- PASS' "$WORK/dtls_suite.log"); F=$(grep -c '^--- FAIL' "$WORK/dtls_suite.log")
        check dtls_suite "passed=$P failed=$F $(grep '^--- FAIL' "$WORK/dtls_suite.log" | awk '{print $3}' | paste -sd, -)" test "$F" -eq 0 -a "$P" -gt 0
    else
        skip dtls_suite "no Go toolchain ($GO)"
    fi
fi

#####################################################################################
# The servers must survive everything above
#####################################################################################
check srs_alive "origin pid $SRS_PID" kill -0 $SRS_PID
check edge_alive "edge pid $EDGE_PID" kill -0 $EDGE_PID
CRASH=$(grep -lE "AddressSanitizer|Assertion|core dumped|terminate called" "$WORK/srs.stdout" "$WORK/edge.stdout" "$LOG" "$ELOG" 2>/dev/null | paste -sd, -)
check no_crash "${CRASH:-no sanitizer/assert in logs}" test -z "$CRASH"

echo
echo "== $(grep -c '^PASS' "$RESULTS") passed, $FAILS failed, $(grep -c '^INFO' "$RESULTS") info, $(grep -c '^SKIP' "$RESULTS") skipped. ${OPENSSL_RUNTIME:-}"
exit $((FAILS > 0))
