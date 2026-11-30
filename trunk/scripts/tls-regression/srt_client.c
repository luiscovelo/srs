// Minimal SRT live client for run.sh, linked with the libsrt and libcrypto that SRS uses, so the
// SRT encryption on both sides goes through the OpenSSL under test.
//
//   srt_client publish <ip> <port> <streamid> <passphrase|-> < input.ts
//   srt_client play    <ip> <port> <streamid> <passphrase|-> <seconds> > output.ts
//
// It prints the key material state to stderr, "kmstate=2" when the connection is encrypted.
#include <srt/srt.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SRT_LIVE_PAYLOAD 1316 // 7 TS packets

// Report the error, then close and clean up, because exiting with the SRT threads still running
// crashes in the static destructors of libsrt.
static int fail(SRTSOCKET s, const char* what)
{
    fprintf(stderr, "srt_client: %s: %s\n", what, srt_getlasterror_str());
    if (s != SRT_INVALID_SOCK) srt_close(s);
    srt_cleanup();
    return 1;
}

int main(int argc, char** argv)
{
    if (argc < 6) {
        fprintf(stderr, "usage: %s publish|play <ip> <port> <streamid> <passphrase|-> [seconds]\n", argv[0]);
        return 2;
    }
    int publish = strcmp(argv[1], "publish") == 0;
    const char* sid = argv[4];
    const char* pass = argv[5];
    int seconds = argc > 6 ? atoi(argv[6]) : 5;

    srt_startup();
    SRTSOCKET s = srt_create_socket();
    if (s == SRT_INVALID_SOCK) return fail(s, "create");

    int live = SRTT_LIVE;
    srt_setsockflag(s, SRTO_TRANSTYPE, &live, sizeof(live));
    if (srt_setsockflag(s, SRTO_STREAMID, sid, (int)strlen(sid)) < 0) return fail(s, "streamid");
    if (strcmp(pass, "-") != 0) {
        int pbkeylen = 16;
        if (srt_setsockflag(s, SRTO_PASSPHRASE, pass, (int)strlen(pass)) < 0) return fail(s, "passphrase");
        srt_setsockflag(s, SRTO_PBKEYLEN, &pbkeylen, sizeof(pbkeylen));
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(atoi(argv[3]));
    inet_pton(AF_INET, argv[2], &sa.sin_addr);
    if (srt_connect(s, (struct sockaddr*)&sa, sizeof(sa)) < 0) return fail(s, "connect");

    int km = 0, kmlen = sizeof(km);
    srt_getsockflag(s, SRTO_KMSTATE, &km, &kmlen);
    fprintf(stderr, "srt_client: connected kmstate=%d\n", km);

    char buf[1500];
    long long total = 0;
    if (publish) {
        size_t n;
        while ((n = fread(buf, 1, SRT_LIVE_PAYLOAD, stdin)) > 0) {
            if (srt_sendmsg(s, buf, (int)n, -1, 0) < 0) return fail(s, "send");
            total += n;
        }
    } else {
        time_t end = time(NULL) + seconds;
        int timeout = 1000;
        srt_setsockflag(s, SRTO_RCVTIMEO, &timeout, sizeof(timeout));
        while (time(NULL) < end) {
            int n = srt_recvmsg(s, buf, sizeof(buf));
            if (n < 0) {
                if (srt_getlasterror(NULL) == SRT_EASYNCRCV) continue;
                return fail(s, "recv");
            }
            fwrite(buf, 1, n, stdout);
            total += n;
        }
    }
    fprintf(stderr, "srt_client: done bytes=%lld\n", total);

    srt_close(s);
    srt_cleanup();
    return 0;
}
