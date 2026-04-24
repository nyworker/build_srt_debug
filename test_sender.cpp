/* Minimal SRT test sender — connects to host:port and streams random data */
#include <srt/srt.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <arpa/inet.h>
#include <unistd.h>

int main(int argc, char** argv)
{
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    int port  = argc > 2 ? atoi(argv[2]) : 15002;
    int secs  = argc > 3 ? atoi(argv[3]) : 3;

    srt_startup();

    SRTSOCKET s = srt_create_socket();
    SRT_TRANSTYPE tt = SRTT_LIVE;
    srt_setsockopt(s, 0, SRTO_TRANSTYPE, &tt, sizeof(tt));

    struct sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    inet_pton(AF_INET, host, &sa.sin_addr);

    fprintf(stderr, "sender: connecting to %s:%d\n", host, port);
    if (srt_connect(s, (sockaddr*)&sa, sizeof(sa)) != 0) {
        fprintf(stderr, "sender: connect failed: %s\n", srt_getlasterror_str());
        srt_cleanup(); return 1;
    }
    fprintf(stderr, "sender: connected\n");

    // 1316-byte packets (standard TS payload size for SRT live)
    char buf[1316];
    for (int i = 0; i < (int)sizeof(buf); ++i) buf[i] = (char)(i & 0xFF);

    int pkt = 0;
    time_t start = time(nullptr);
    while (time(nullptr) - start < secs) {
        if (srt_send(s, buf, sizeof(buf)) == SRT_ERROR) {
            fprintf(stderr, "sender: send error: %s\n", srt_getlasterror_str());
            break;
        }
        pkt++;
        usleep(1000); // ~1Mbps
    }

    fprintf(stderr, "sender: sent %d packets, closing\n", pkt);
    srt_close(s);
    srt_cleanup();
    return 0;
}
