/*
 * srt_debug_recv — SRT receiver with exhaustive debug logging
 *
 * Modes:
 *   Listener (default): bind and wait for incoming caller
 *   Caller  (-caller):  connect to a remote listener
 *
 * Usage:
 *   srt_debug_recv [options] <host> <port>
 *
 * Options:
 *   -caller              connect to host:port instead of listening
 *   -latency <ms>        TSBPD latency in milliseconds (default: 120)
 *   -passphrase <str>    AES passphrase (10-79 chars)
 *   -streamid <str>      SRT stream ID string
 *   -statsint <secs>     stats print interval in seconds (default: 1)
 *   -output <file>       write received payload to file ('-' = stdout)
 *   -loglevel <n>        SRT internal log level 0=crit..7=debug (default: 7)
 *   -timeout <secs>      idle receive timeout before exit (default: 30)
 *   -v                   verbose: also dump every received packet size
 */

#include <srt/srt.h>
#include <srt/logging_api.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <csignal>
#include <unistd.h>
#include <fcntl.h>

// ── ANSI colours ────────────────────────────────────────────────────────────
#define COL_RESET  "\033[0m"
#define COL_GREY   "\033[90m"
#define COL_CYAN   "\033[96m"
#define COL_GREEN  "\033[92m"
#define COL_YELLOW "\033[93m"
#define COL_RED    "\033[91m"
#define COL_MAGENTA "\033[95m"
#define COL_BOLD   "\033[1m"

static bool g_use_color = true;

static const char* level_color(int syslog_level)
{
    switch (syslog_level) {
        case LOG_CRIT:    return COL_RED COL_BOLD;
        case LOG_ERR:     return COL_RED;
        case LOG_WARNING: return COL_YELLOW;
        case LOG_NOTICE:  return COL_CYAN;
        case LOG_DEBUG:   return COL_GREY;
        default:          return COL_RESET;
    }
}

static const char* level_tag(int syslog_level)
{
    switch (syslog_level) {
        case LOG_CRIT:    return "CRIT ";
        case LOG_ERR:     return "ERROR";
        case LOG_WARNING: return "WARN ";
        case LOG_NOTICE:  return "NOTE ";
        case LOG_DEBUG:   return "DEBUG";
        default:          return "?    ";
    }
}

// ── Timestamps ──────────────────────────────────────────────────────────────
static std::string now_str()
{
    using namespace std::chrono;
    auto tp = system_clock::now();
    auto t  = system_clock::to_time_t(tp);
    auto ms = duration_cast<milliseconds>(tp.time_since_epoch()) % 1000;
    char buf[32];
    std::strftime(buf, sizeof(buf), "%H:%M:%S", std::localtime(&t));
    char out[40];
    std::snprintf(out, sizeof(out), "%s.%03d", buf, (int)ms.count());
    return out;
}

// ── Application-level logger ─────────────────────────────────────────────────
enum AppLevel { APP_DEBUG, APP_INFO, APP_WARN, APP_ERROR };

static void app_log(AppLevel lvl, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char msg[2048];
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    const char* tag;
    const char* col;
    switch (lvl) {
        case APP_DEBUG: tag = "DBG"; col = COL_GREY;   break;
        case APP_INFO:  tag = "INF"; col = COL_GREEN;  break;
        case APP_WARN:  tag = "WRN"; col = COL_YELLOW; break;
        case APP_ERROR: tag = "ERR"; col = COL_RED;    break;
        default:        tag = "   "; col = COL_RESET;  break;
    }

    if (g_use_color)
        fprintf(stderr, "%s[%s][%s] %s%s\n", col, now_str().c_str(), tag, msg, COL_RESET);
    else
        fprintf(stderr, "[%s][%s] %s\n", now_str().c_str(), tag, msg);
}

// ── SRT internal log handler ─────────────────────────────────────────────────
static void srt_log_handler(void* /*opaque*/, int level,
                             const char* file, int line,
                             const char* area, const char* message)
{
    const char* col   = g_use_color ? level_color(level) : "";
    const char* reset = g_use_color ? COL_RESET : "";
    const char* mag   = g_use_color ? COL_MAGENTA : "";

    // Strip directory prefix from file path for brevity
    const char* base = std::strrchr(file, '/');
    base = base ? base + 1 : file;

    fprintf(stderr,
        "%s[%s][SRT/%s]%s %s%s:%d%s {%s} %s\n",
        col, now_str().c_str(), level_tag(level), reset,
        mag, base, line, reset,
        area, message);
}

// ── Signal handling ───────────────────────────────────────────────────────────
static std::atomic<bool> g_stop{false};
static void sig_handler(int) { g_stop = true; }

// ── Stats printer ─────────────────────────────────────────────────────────────
static void print_stats(SRTSOCKET sock, bool clear)
{
    SRT_TRACEBSTATS s{};
    if (srt_bistats(sock, &s, clear ? 1 : 0, 1 /*instantaneous*/) != 0) {
        app_log(APP_WARN, "srt_bistats failed: %s", srt_getlasterror_str());
        return;
    }

    const char* sep = g_use_color ? COL_GREY " | " COL_RESET : " | ";

    fprintf(stderr,
        "%s[%s][STATS]%s"
        " RTT=%.2fms%s"
        " BW=%.2fMbps%s"
        " RecvRate=%.2fMbps%s"
        " RcvBuf=%dms%s"
        " Loss=%d%s"
        " Drop=%d%s"
        " NAKsent=%d%s"
        " Retrans=%d%s"
        " Belated=%lld%s"
        " RecvUniq=%lld pkt%s"
        " RecvBytes=%llu B\n",
        g_use_color ? COL_CYAN : "", now_str().c_str(),
        g_use_color ? COL_RESET : "",
        s.msRTT,          sep,
        s.mbpsBandwidth,  sep,
        s.mbpsRecvRate,   sep,
        s.msRcvBuf,       sep,
        s.pktRcvLoss,     sep,
        s.pktRcvDrop,     sep,
        s.pktSentNAK,     sep,
        s.pktRcvRetrans,  sep,
        (long long)s.pktRcvBelated, sep,
        (long long)s.pktRecvUnique, sep,
        (unsigned long long)s.byteRecvUnique);
}

static void print_totals(SRTSOCKET sock)
{
    SRT_TRACEBSTATS s{};
    if (srt_bistats(sock, &s, 0, 0) != 0) return;

    fprintf(stderr,
        "%s[%s][TOTAL]%s"
        " RecvPktsTotal=%lld%s"
        " RecvBytesTotal=%llu B%s"
        " LossTotal=%d%s"
        " DropTotal=%d%s"
        " RetransTotal=%d%s"
        " UndecryptTotal=%d\n",
        g_use_color ? COL_GREEN COL_BOLD : "", now_str().c_str(),
        g_use_color ? COL_RESET : "",
        (long long)s.pktRecvUniqueTotal,
        g_use_color ? COL_GREY " | " COL_RESET : " | ",
        (unsigned long long)s.byteRecvUniqueTotal,
        g_use_color ? COL_GREY " | " COL_RESET : " | ",
        s.pktRcvLossTotal,
        g_use_color ? COL_GREY " | " COL_RESET : " | ",
        s.pktRcvDropTotal,
        g_use_color ? COL_GREY " | " COL_RESET : " | ",
        s.pktRetransTotal,
        g_use_color ? COL_GREY " | " COL_RESET : " | ",
        s.pktRcvUndecryptTotal);
}

// ── Socket option dump ────────────────────────────────────────────────────────
static void dump_socket_opts(SRTSOCKET sock)
{
    auto get_int = [&](SRT_SOCKOPT opt, const char* name) {
        int val = 0; int len = sizeof(val);
        if (srt_getsockopt(sock, 0, opt, &val, &len) == 0)
            app_log(APP_INFO, "  %-30s = %d", name, val);
        else
            app_log(APP_WARN, "  %-30s = <error: %s>", name, srt_getlasterror_str());
    };
    auto get_int64 = [&](SRT_SOCKOPT opt, const char* name) {
        int64_t val = 0; int len = sizeof(val);
        if (srt_getsockopt(sock, 0, opt, &val, &len) == 0)
            app_log(APP_INFO, "  %-30s = %lld", name, (long long)val);
    };
    auto get_str = [&](SRT_SOCKOPT opt, const char* name) {
        char val[512] = {}; int len = sizeof(val);
        if (srt_getsockopt(sock, 0, opt, val, &len) == 0)
            app_log(APP_INFO, "  %-30s = \"%s\"", name, val);
    };
    auto get_bool = [&](SRT_SOCKOPT opt, const char* name) {
        int val = 0; int len = sizeof(val);
        if (srt_getsockopt(sock, 0, opt, &val, &len) == 0)
            app_log(APP_INFO, "  %-30s = %s", name, val ? "true" : "false");
    };

    app_log(APP_INFO, "--- Socket options ---");
    get_int  (SRTO_MSS,          "MSS (MTU)");
    get_int  (SRTO_FC,           "FlowControlWindow");
    get_int  (SRTO_SNDBUF,       "SndBuf");
    get_int  (SRTO_RCVBUF,       "RcvBuf");
    get_int64(SRTO_MAXBW,        "MaxBW (bytes/s)");
    get_bool (SRTO_TSBPDMODE,    "TSBPD");
    get_int  (SRTO_RCVLATENCY,   "RcvLatency (ms)");
    get_int  (SRTO_PEERLATENCY,  "PeerLatency (ms)");
    get_int  (SRTO_ISN,          "InitSeqNum");
    get_int  (SRTO_VERSION,      "LocalVersion");
    get_int  (SRTO_PEERVERSION,  "PeerVersion");
    get_int  (SRTO_KMSTATE,      "KMState");
    get_int  (SRTO_RCVKMSTATE,   "RcvKMState");
    get_bool (SRTO_TLPKTDROP,    "TLPktDrop");
    get_bool (SRTO_NAKREPORT,    "NAKReport");
    get_int  (SRTO_LOSSMAXTTL,   "LossMaxTTL");
    get_int  (SRTO_PEERIDLETIMEO,"PeerIdleTimeout (ms)");
    get_str  (SRTO_STREAMID,     "StreamID");
    get_str  (SRTO_CONGESTION,   "CongestionCtrl");
    get_bool (SRTO_MESSAGEAPI,   "MessageAPI");
    get_int  (SRTO_PAYLOADSIZE,  "PayloadSize");
    get_int  (SRTO_RETRANSMITALGO, "RetransmitAlgo");
    app_log(APP_INFO, "--- End socket options ---");
}

// ── KM state to string ────────────────────────────────────────────────────────
static const char* km_state_str(int s)
{
    switch (s) {
        case SRT_KM_S_UNSECURED: return "UNSECURED";
        case SRT_KM_S_SECURING:  return "SECURING";
        case SRT_KM_S_SECURED:   return "SECURED";
        case SRT_KM_S_NOSECRET:  return "NOSECRET";
        case SRT_KM_S_BADSECRET: return "BADSECRET";
        default: return "UNKNOWN";
    }
}

// ── SRT socket state to string ────────────────────────────────────────────────
static const char* srt_state_str(SRT_SOCKSTATUS s)
{
    switch (s) {
        case SRTS_INIT:       return "INIT";
        case SRTS_OPENED:     return "OPENED";
        case SRTS_LISTENING:  return "LISTENING";
        case SRTS_CONNECTING: return "CONNECTING";
        case SRTS_CONNECTED:  return "CONNECTED";
        case SRTS_BROKEN:     return "BROKEN";
        case SRTS_CLOSING:    return "CLOSING";
        case SRTS_CLOSED:     return "CLOSED";
        case SRTS_NONEXIST:   return "NONEXIST";
        default: return "?";
    }
}

// ── Version integer to dotted string ─────────────────────────────────────────
static std::string version_str(int v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d.%d.%d",
        (v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return buf;
}

// ── Program options ───────────────────────────────────────────────────────────
struct Options {
    std::string host        = "0.0.0.0";
    int         port        = 1234;
    bool        caller_mode = false;
    int         latency_ms  = 120;
    std::string passphrase;
    std::string streamid;
    int         stats_int_s = 1;
    std::string output_file;
    int         srt_loglevel = LOG_DEBUG;
    int         timeout_s   = 30;
    bool        verbose_pkts = false;
};

static void usage(const char* prog)
{
    fprintf(stderr,
        "Usage: %s [options] <host> <port>\n"
        "\n"
        "Options:\n"
        "  -caller              connect to host:port (default: listen)\n"
        "  -latency <ms>        TSBPD latency (default: 120)\n"
        "  -passphrase <str>    AES passphrase\n"
        "  -streamid <str>      SRT stream ID\n"
        "  -statsint <secs>     stats interval in seconds (default: 1)\n"
        "  -output <file>       write payload to file ('-' = stdout)\n"
        "  -loglevel <n>        SRT log level 2=crit..7=debug (default: 7)\n"
        "  -timeout <secs>      idle timeout (default: 30)\n"
        "  -v                   log every received payload size\n"
        "  -nocolor             disable ANSI color output\n"
        "\n"
        "Examples:\n"
        "  # Listen on port 4201:\n"
        "  %s 0.0.0.0 4201\n"
        "\n"
        "  # Connect to sender at 192.168.1.10:4201:\n"
        "  %s -caller 192.168.1.10 4201\n",
        prog, prog, prog);
}

static Options parse_args(int argc, char** argv)
{
    Options o;
    int i = 1;
    while (i < argc) {
        std::string a = argv[i];
        if (a == "-caller")      { o.caller_mode = true;                      }
        else if (a == "-v")      { o.verbose_pkts = true;                     }
        else if (a == "-nocolor"){ g_use_color = false;                       }
        else if (a == "-latency" && i+1 < argc)    { o.latency_ms  = std::stoi(argv[++i]); }
        else if (a == "-passphrase" && i+1 < argc) { o.passphrase  = argv[++i]; }
        else if (a == "-streamid" && i+1 < argc)   { o.streamid    = argv[++i]; }
        else if (a == "-statsint" && i+1 < argc)   { o.stats_int_s = std::stoi(argv[++i]); }
        else if (a == "-output" && i+1 < argc)     { o.output_file = argv[++i]; }
        else if (a == "-loglevel" && i+1 < argc)   { o.srt_loglevel = std::stoi(argv[++i]); }
        else if (a == "-timeout" && i+1 < argc)    { o.timeout_s   = std::stoi(argv[++i]); }
        else if (a[0] != '-') {
            // positional: host port
            if (o.host == "0.0.0.0" && i+1 < argc && argv[i+1][0] != '-') {
                o.host = a;
                o.port = std::stoi(argv[++i]);
            } else {
                // single positional treated as port for listener
                o.port = std::stoi(a);
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", a.c_str());
            usage(argv[0]);
            std::exit(1);
        }
        ++i;
    }
    return o;
}

// ── Configure pre-connect socket options ─────────────────────────────────────
static void configure_socket(SRTSOCKET sock, const Options& o)
{
    // Live streaming mode
    SRT_TRANSTYPE tt = SRTT_LIVE;
    srt_setsockopt(sock, 0, SRTO_TRANSTYPE, &tt, sizeof(tt));

    // Latency
    srt_setsockopt(sock, 0, SRTO_RCVLATENCY, &o.latency_ms, sizeof(o.latency_ms));

    // Passphrase
    if (!o.passphrase.empty()) {
        srt_setsockopt(sock, 0, SRTO_PASSPHRASE,
                       o.passphrase.c_str(), (int)o.passphrase.size());
        app_log(APP_INFO, "Encryption: passphrase set (%zu chars)", o.passphrase.size());
    }

    // Stream ID
    if (!o.streamid.empty()) {
        srt_setsockopt(sock, 0, SRTO_STREAMID,
                       o.streamid.c_str(), (int)o.streamid.size());
        app_log(APP_INFO, "StreamID: \"%s\"", o.streamid.c_str());
    }

    // Enable NAK reports for better debug visibility
    int one = 1;
    srt_setsockopt(sock, 0, SRTO_NAKREPORT, &one, sizeof(one));
    // SRTO_RCVSYN is left as default (blocking) here so srt_accept/srt_connect work;
    // the data socket is switched to non-blocking individually after handshake.
}

// ── Main receive loop ─────────────────────────────────────────────────────────
// Classify and log a disconnect event with a best-effort root cause.
//
// SRT has no separate EOF — the only end-of-stream signal is SRT_ECONNLOST from
// srt_recv(), or an ERR epoll event on the socket.  All four root causes produce
// the same error code; we distinguish them via socket state + a pre-saved stats
// snapshot (the socket may be unqueryable by the time we are called):
//
//   SRTS_BROKEN, data_was_flowing=true, idle_before_break=false
//       → peer called srt_close() (normal end-of-stream via UMSG_SHUTDOWN)
//   SRTS_BROKEN, idle_before_break=true
//       → SRTO_PEERIDLETIMEO expired (no packets received for N ms)
//   SRTS_BROKEN, data_was_flowing=true, loss_total high
//       → congestion / buffer overflow forced the break
//   SRTS_NONEXIST
//       → socket was already destroyed before we got here
static void diagnose_disconnect(SRT_SOCKSTATUS state,
                                const SRT_TRACEBSTATS& last,
                                double idle_secs_before_break,
                                uint64_t app_pkts, uint64_t app_bytes)
{
    const char* cause = "unknown";
    AppLevel    lvl   = APP_ERROR;

    if (state == SRTS_NONEXIST) {
        cause = "socket already destroyed";
        lvl   = APP_WARN;
    } else if (idle_secs_before_break > 1.0) {
        // No data arrived for a meaningful window before the break
        cause = "peer idle timeout (SRTO_PEERIDLETIMEO) — no data for >1s before disconnect";
        lvl   = APP_WARN;
    } else if (app_pkts == 0) {
        cause = "disconnected before any data was received (handshake-only connection)";
        lvl   = APP_WARN;
    } else if (last.pktRcvUndecryptTotal > 0) {
        cause = "encryption key mismatch — packets could not be decrypted";
        lvl   = APP_ERROR;
    } else {
        // Data was flowing right up to the disconnect — almost always means
        // the sender called srt_close() cleanly after finishing its stream.
        // A crash/network drop would typically be preceded by loss and then silence.
        cause = "peer closed after active stream (normal end-of-stream via UMSG_SHUTDOWN)";
        lvl   = APP_INFO;
    }

    app_log(lvl, "Disconnect [state=%s] cause: %s", srt_state_str(state), cause);
    app_log(APP_INFO,
        "  last stats: RTT=%.2fms  BW=%.2fMbps  RecvRate=%.2fMbps"
        "  LossTotal=%d  DropTotal=%d  UndecryptTotal=%d"
        "  idle_before_break=%.2fs  app_pkts=%llu  app_bytes=%llu",
        last.msRTT, last.mbpsBandwidth, last.mbpsRecvRate,
        last.pktRcvLossTotal, last.pktRcvDropTotal, last.pktRcvUndecryptTotal,
        idle_secs_before_break,
        (unsigned long long)app_pkts,
        (unsigned long long)app_bytes);
}

static int receive_loop(SRTSOCKET conn, const Options& o, int out_fd)
{
    app_log(APP_INFO, "Starting receive loop (stats every %ds, idle timeout %ds)",
            o.stats_int_s, o.timeout_s);

    // Epoll
    int eid = srt_epoll_create();
    if (eid < 0) {
        app_log(APP_ERROR, "srt_epoll_create: %s", srt_getlasterror_str());
        return 1;
    }

    int events = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    srt_epoll_add_usock(eid, conn, &events);

    static constexpr int BUFSIZE = 1456 * 7; // ~10KB, safe for live payload
    std::vector<char> buf(BUFSIZE);

    auto last_stats_time = std::chrono::steady_clock::now();
    auto last_data       = std::chrono::steady_clock::now();

    // Kept current so diagnose_disconnect can use it after the socket is dead
    SRT_TRACEBSTATS saved_stats{};

    uint64_t total_pkts  = 0;
    uint64_t total_bytes = 0;
    int      ret         = 0;

    while (!g_stop) {
        // Check idle timeout
        auto now = std::chrono::steady_clock::now();
        double idle_s = std::chrono::duration<double>(now - last_data).count();
        if (idle_s > o.timeout_s) {
            app_log(APP_WARN, "Idle timeout after %.1fs with no data", idle_s);
            ret = 2;
            break;
        }

        // Print stats on interval and save snapshot for disconnect diagnosis
        double elapsed = std::chrono::duration<double>(now - last_stats_time).count();
        if (elapsed >= o.stats_int_s) {
            print_stats(conn, /*clear=*/true);
            srt_bistats(conn, &saved_stats, 0, 0); // non-clearing total snapshot
            last_stats_time = now;
        }

        // Poll with 200ms timeout
        SRTSOCKET read_fds[2];
        SRTSOCKET err_fds[2];
        int nread = 2, nerr = 2;
        int rdy = srt_epoll_wait(eid, read_fds, &nread, nullptr, nullptr,
                                 200 /*ms*/, err_fds, &nerr, nullptr, nullptr);

        if (rdy < 0) {
            int ec = srt_getlasterror(nullptr);
            if (ec == SRT_ETIMEOUT) continue;
            app_log(APP_ERROR, "srt_epoll_wait error: %s", srt_getlasterror_str());
            ret = 1;
            break;
        }

        // Handle error events first
        for (int i = 0; i < nerr; ++i) {
            SRT_SOCKSTATUS st = srt_getsockstate(err_fds[i]);
            if (st == SRTS_BROKEN || st == SRTS_CLOSED || st == SRTS_NONEXIST) {
                // Refresh snapshot one last time — may still succeed here
                srt_bistats(err_fds[i], &saved_stats, 0, 0);
                double idle = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - last_data).count();
                diagnose_disconnect(st, saved_stats, idle, total_pkts, total_bytes);
                g_stop = true;
            } else {
                app_log(APP_WARN, "Epoll error event on socket %d, state=%s",
                        err_fds[i], srt_state_str(st));
            }
        }
        if (g_stop) break;

        // Drain all pending data
        for (int i = 0; i < nread; ++i) {
            while (true) {
                int n = srt_recv(read_fds[i], buf.data(), (int)buf.size());
                if (n == SRT_ERROR) {
                    int ec = srt_getlasterror(nullptr);
                    if (ec == SRT_EASYNCRCV) break; // no more data
                    if (ec == SRT_ECONNLOST || ec == SRT_ENOCONN) {
                        SRT_SOCKSTATUS st = srt_getsockstate(read_fds[i]);
                        // Refresh snapshot — try the socket first, fall back to saved
                        SRT_TRACEBSTATS tmp{};
                        if (srt_bistats(read_fds[i], &tmp, 0, 0) == 0)
                            saved_stats = tmp;
                        double idle = std::chrono::duration<double>(
                            std::chrono::steady_clock::now() - last_data).count();
                        diagnose_disconnect(st, saved_stats, idle, total_pkts, total_bytes);
                        g_stop = true;
                        break;
                    }
                    app_log(APP_WARN, "srt_recv error: %s", srt_getlasterror_str());
                    break;
                }
                if (n == 0) break;

                total_pkts++;
                total_bytes += (uint64_t)n;
                last_data = std::chrono::steady_clock::now();

                if (o.verbose_pkts)
                    app_log(APP_DEBUG, "recv pkt #%llu  %d bytes  (total %.2f MB)",
                            (unsigned long long)total_pkts, n,
                            total_bytes / 1048576.0);

                if (out_fd >= 0) {
                    ssize_t w = write(out_fd, buf.data(), n);
                    if (w < 0) {
                        app_log(APP_WARN, "write to output failed: %s", strerror(errno));
                        g_stop = true;
                        break;
                    }
                }
            }
        }
    }

    // Final totals
    app_log(APP_INFO, "Receive loop ended. Pkts=%llu  Bytes=%llu (%.2f MB)",
            (unsigned long long)total_pkts,
            (unsigned long long)total_bytes,
            total_bytes / 1048576.0);

    print_totals(conn);

    srt_epoll_release(eid);
    return ret;
}

// ─────────────────────────────────────────────────────────────────────────────
int main(int argc, char** argv)
{
    if (argc < 2) { usage(argv[0]); return 1; }

    Options o = parse_args(argc, argv);

    // Signals
    std::signal(SIGINT,  sig_handler);
    std::signal(SIGTERM, sig_handler);
    std::signal(SIGPIPE, SIG_IGN);

    // ── Init SRT ──────────────────────────────────────────────────────────────
    srt_startup();

    // Install log handler before setting level so we capture everything
    srt_setloghandler(nullptr, srt_log_handler);
    srt_setloglevel(o.srt_loglevel);

    // Enable all log facility areas for maximum verbosity
    if (o.srt_loglevel >= LOG_DEBUG) {
        for (int fa : {
            SRT_LOGFA_GENERAL, SRT_LOGFA_SOCKMGMT, SRT_LOGFA_CONN,
            SRT_LOGFA_TSBPD,   SRT_LOGFA_CONGEST,  SRT_LOGFA_PFILTER,
            SRT_LOGFA_API_CTRL, SRT_LOGFA_QUE_CTRL,
            SRT_LOGFA_API_RECV, SRT_LOGFA_BUF_RECV,
            SRT_LOGFA_QUE_RECV, SRT_LOGFA_CHN_RECV,
            SRT_LOGFA_INTERNAL, SRT_LOGFA_QUE_MGMT,
            SRT_LOGFA_APPLOG
        }) {
            srt_addlogfa(fa);
        }
    }

    app_log(APP_INFO, "SRT version %s  (lib %s)",
            SRT_VERSION_STRING, version_str(srt_getversion()).c_str());
    app_log(APP_INFO, "Mode: %s  Host: %s  Port: %d",
            o.caller_mode ? "CALLER" : "LISTENER", o.host.c_str(), o.port);
    app_log(APP_INFO, "Latency: %d ms  StatsInterval: %ds  IdleTimeout: %ds",
            o.latency_ms, o.stats_int_s, o.timeout_s);

    // ── Output file ───────────────────────────────────────────────────────────
    int out_fd = -1;
    if (!o.output_file.empty()) {
        if (o.output_file == "-") {
            out_fd = STDOUT_FILENO;
            app_log(APP_INFO, "Output: stdout");
        } else {
            out_fd = open(o.output_file.c_str(),
                          O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out_fd < 0) {
                app_log(APP_ERROR, "Cannot open output '%s': %s",
                        o.output_file.c_str(), strerror(errno));
                srt_cleanup();
                return 1;
            }
            app_log(APP_INFO, "Output: %s", o.output_file.c_str());
        }
    } else {
        app_log(APP_INFO, "Output: discarded (use -output to save)");
    }

    // ── Create socket ─────────────────────────────────────────────────────────
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) {
        app_log(APP_ERROR, "srt_create_socket: %s", srt_getlasterror_str());
        srt_cleanup();
        return 1;
    }
    app_log(APP_INFO, "Socket created: fd=%d", sock);

    configure_socket(sock, o);

    int conn_sock = SRT_INVALID_SOCK;
    int exit_code = 0;

    if (o.caller_mode) {
        // ── Caller mode ───────────────────────────────────────────────────────
        app_log(APP_INFO, "Connecting to %s:%d …", o.host.c_str(), o.port);

        struct sockaddr_in peer_addr{};
        peer_addr.sin_family = AF_INET;
        peer_addr.sin_port   = htons(o.port);
        inet_pton(AF_INET, o.host.c_str(), &peer_addr.sin_addr);

        if (srt_connect(sock, (sockaddr*)&peer_addr, sizeof(peer_addr)) != 0) {
            app_log(APP_ERROR, "srt_connect: %s", srt_getlasterror_str());
            srt_close(sock);
            srt_cleanup();
            return 1;
        }

        // Switch to non-blocking for the epoll receive loop
        int zero = 0;
        srt_setsockopt(sock, 0, SRTO_RCVSYN, &zero, sizeof(zero));

        app_log(APP_INFO, "Connected!");
        conn_sock = sock;

    } else {
        // ── Listener mode ─────────────────────────────────────────────────────
        struct sockaddr_in sa{};
        sa.sin_family      = AF_INET;
        sa.sin_port        = htons(o.port);
        inet_pton(AF_INET, o.host.c_str(), &sa.sin_addr);

        if (srt_bind(sock, (sockaddr*)&sa, sizeof(sa)) != 0) {
            app_log(APP_ERROR, "srt_bind: %s", srt_getlasterror_str());
            srt_close(sock);
            srt_cleanup();
            return 1;
        }
        app_log(APP_INFO, "Bound to %s:%d", o.host.c_str(), o.port);

        if (srt_listen(sock, 1) != 0) {
            app_log(APP_ERROR, "srt_listen: %s", srt_getlasterror_str());
            srt_close(sock);
            srt_cleanup();
            return 1;
        }
        app_log(APP_INFO, "Listening … (Ctrl-C to stop)");

        // Wait for a single connection (blocking)
        struct sockaddr_in peer{};
        int plen = sizeof(peer);
        conn_sock = srt_accept(sock, (sockaddr*)&peer, &plen);
        if (conn_sock == SRT_INVALID_SOCK) {
            app_log(APP_ERROR, "srt_accept: %s", srt_getlasterror_str());
            srt_close(sock);
            srt_cleanup();
            return 1;
        }

        char peer_ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        app_log(APP_INFO, "Accepted connection from %s:%d  (socket fd=%d)",
                peer_ip, ntohs(peer.sin_port), conn_sock);

        // Make accepted socket non-blocking
        int zero = 0;
        srt_setsockopt(conn_sock, 0, SRTO_RCVSYN, &zero, sizeof(zero));
    }

    // ── Log post-connect socket info ──────────────────────────────────────────
    {
        int local_ver = 0, peer_ver = 0, km = 0;
        int llen = sizeof(local_ver);
        srt_getsockopt(conn_sock, 0, SRTO_VERSION,     &local_ver, &llen); llen=sizeof(peer_ver);
        srt_getsockopt(conn_sock, 0, SRTO_PEERVERSION, &peer_ver,  &llen); llen=sizeof(km);
        srt_getsockopt(conn_sock, 0, SRTO_RCVKMSTATE,  &km, &llen);

        app_log(APP_INFO, "Handshake: localSRT=%s  peerSRT=%s  crypto=%s",
                version_str(local_ver).c_str(),
                version_str(peer_ver).c_str(),
                km_state_str(km));
    }

    dump_socket_opts(conn_sock);

    // ── Receive ───────────────────────────────────────────────────────────────
    exit_code = receive_loop(conn_sock, o, out_fd);

    // ── Cleanup ───────────────────────────────────────────────────────────────
    srt_close(conn_sock);
    if (!o.caller_mode) srt_close(sock);
    if (out_fd > 0 && out_fd != STDOUT_FILENO) close(out_fd);

    srt_cleanup();
    app_log(APP_INFO, "Done.");
    return exit_code;
}
