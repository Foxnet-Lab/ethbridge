#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef ANDROID
#include <android/log.h>
#define LOG_TAG "EthBridgeNative"
#define SLOGI(...) __android_log_print (ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define SLOGW(...) __android_log_print (ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#else
#define SLOGI(...) fprintf (stderr, __VA_ARGS__)
#define SLOGW(...) fprintf (stderr, __VA_ARGS__)
#endif

#include "eth-bridge.h"
#include "eth-speedtest.h"
#include "hev-socks5-tunnel.h"

#define MAX_WORKERS      8
#define CHUNK_SIZE       65536
#define MAX_HDR_SIZE     8192
#define MAX_DOWN_BYTES   (1024ULL * 1024ULL * 1024ULL)
#define DEF_DOWN_BYTES   50000000ULL
#define MAX_DURATION_SEC 30

typedef struct
{
    int fd;
    uint16_t port;
} WorkerArgs;

static _Atomic int g_active_workers = 0;
static pthread_mutex_t g_stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static double g_last_dl_mbps = 0.0;
static double g_last_ul_mbps = 0.0;

static pthread_once_t g_tx_once = PTHREAD_ONCE_INIT;
static uint8_t g_tx_buf[CHUNK_SIZE];

static void
init_tx_buf (void)
{
    for (size_t i = 0; i < sizeof (g_tx_buf); i++)
        g_tx_buf[i] = (uint8_t)((i * 131u + 17u) & 0xFFu);
}

static uint64_t
mono_ns (void)
{
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int
is_speedtest_port (uint16_t dport_host)
{
    return dport_host == ETH_SPEEDTEST_PORT_HTTP ||
           dport_host == ETH_SPEEDTEST_PORT_RAW_DL ||
           dport_host == ETH_SPEEDTEST_PORT_RAW_UL;
}

int
eth_speedtest_is_target_v4 (uint32_t dst_ip_be, uint16_t dport_host)
{
    /* 10.200.0.1 in network byte order */
    return is_speedtest_port (dport_host) && (dst_ip_be == htonl (0x0AC80001u));
}

int
eth_speedtest_is_target_v6 (const uint8_t dst_ip6[16], uint16_t dport_host)
{
    static const uint8_t gw_ula[16] = {
        0xFD, 0x00, 0xC8, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
    };
    return is_speedtest_port (dport_host) &&
           (memcmp (dst_ip6, gw_ula, 16) == 0);
}

void
eth_speedtest_get_last (double *dl_mbps, double *ul_mbps)
{
    pthread_mutex_lock (&g_stats_mutex);
    if (dl_mbps)
        *dl_mbps = g_last_dl_mbps;
    if (ul_mbps)
        *ul_mbps = g_last_ul_mbps;
    pthread_mutex_unlock (&g_stats_mutex);
}

static void
record_dl (uint64_t bytes, uint64_t elapsed_ns)
{
    /* Sub-64 KB or instant (elapsed==0) runs are treated as noise and do not
     * update the benchmark readout (same for UL below). Short ?bytes= probes
     * therefore show live Mbps but a stale "Bench" figure. */
    if (bytes < 65536ULL || elapsed_ns == 0)
        return;
    double sec = (double)elapsed_ns / 1e9;
    double mbps = ((double)bytes * 8.0) / (sec * 1e6);
    pthread_mutex_lock (&g_stats_mutex);
    g_last_dl_mbps = mbps;
    pthread_mutex_unlock (&g_stats_mutex);
    SLOGI ("Speedtest DL: %llu bytes in %.3fs = %.2f Mbps (%.2f MB/s)",
           (unsigned long long)bytes, sec, mbps,
           (double)bytes / (sec * 1e6));
}

static void
record_ul (uint64_t bytes, uint64_t elapsed_ns)
{
    /* See record_dl(): sub-64 KB measurements are not recorded. */
    if (bytes < 65536ULL || elapsed_ns == 0)
        return;
    double sec = (double)elapsed_ns / 1e9;
    double mbps = ((double)bytes * 8.0) / (sec * 1e6);
    pthread_mutex_lock (&g_stats_mutex);
    g_last_ul_mbps = mbps;
    pthread_mutex_unlock (&g_stats_mutex);
    SLOGI ("Speedtest UL: %llu bytes in %.3fs = %.2f Mbps (%.2f MB/s)",
           (unsigned long long)bytes, sec, mbps,
           (double)bytes / (sec * 1e6));
}

static int
send_all (int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send (fd, p + off, len - off, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static void
run_raw_dl (int fd)
{
    uint64_t start = mono_ns ();
    uint64_t limit_ns = (uint64_t)MAX_DURATION_SEC * 1000000000ULL;
    uint64_t total = 0;

    while ((mono_ns () - start) < limit_ns) {
        ssize_t n = send (fd, g_tx_buf, sizeof (g_tx_buf), MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        total += (uint64_t)n;
    }

    uint64_t elapsed = mono_ns () - start;
    if (total >= 1048576ULL)
        record_dl (total, elapsed);
}

static void
run_raw_ul (int fd)
{
    uint8_t rx_buf[CHUNK_SIZE];
    uint64_t start = mono_ns ();
    uint64_t total = 0;

    for (;;) {
        ssize_t n = recv (fd, rx_buf, sizeof (rx_buf), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        total += (uint64_t)n;
    }

    uint64_t elapsed = mono_ns () - start;
    if (elapsed == 0)
        elapsed = 1;
    double sec = (double)elapsed / 1e9;
    double mbps = ((double)total * 8.0) / (sec * 1e6);
    double mb_s = (double)total / (sec * 1e6);
    record_ul (total, elapsed);

    char msg[160];
    int mlen = snprintf (msg, sizeof (msg),
                         "RX %llu bytes in %.3fs = %.2f Mbps (%.2f MB/s)\n",
                         (unsigned long long)total, sec, mbps, mb_s);
    if (mlen > 0)
        send_all (fd, msg, (size_t)mlen);
}

static const char *
find_hdr_ci (const char *hdrs, const char *name)
{
    size_t nlen = strlen (name);
    const char *p = hdrs;
    while (*p) {
        const char *eol = strstr (p, "\r\n");
        if (!eol || eol == p)
            break;
        if ((size_t)(eol - p) > nlen && strncasecmp (p, name, nlen) == 0 &&
            p[nlen] == ':') {
            const char *val = p + nlen + 1;
            while (val < eol && (*val == ' ' || *val == '\t'))
                val++;
            return val;
        }
        p = eol + 2;
    }
    return NULL;
}

static int
parse_query_u64 (const char *query, const char *key, uint64_t *out)
{
    if (!query)
        return 0;
    size_t klen = strlen (key);
    const char *p = query;
    while (*p) {
        if (strncmp (p, key, klen) == 0 && p[klen] == '=') {
            *out = strtoull (p + klen + 1, NULL, 10);
            return 1;
        }
        const char *amp = strchr (p, '&');
        if (!amp)
            break;
        p = amp + 1;
    }
    return 0;
}

static void
serve_http_ui (int fd)
{
    static const char html[] =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>EthBridge Speedtest</title>"
        "<style>body{font-family:system-ui,sans-serif;background:#0f1419;color:#f1f5f9;"
        "max-width:640px;margin:2rem auto;padding:0 1rem}button{background:#3b82f6;"
        "color:#fff;border:0;padding:12px 20px;border-radius:10px;font-size:16px;"
        "font-weight:600;cursor:pointer}pre{background:#1b222c;padding:14px;"
        "border-radius:10px;overflow:auto;font-size:13px}.card{background:#1b222c;"
        "padding:16px;border-radius:12px;margin:16px 0}</style></head><body>"
        "<h2>EthBridge Line Speedtest</h2><div class='card'>"
        "<button id='btn' onclick='run()'>Run Speed Test</button>"
        "<pre id='out'>Ready (zero cellular data used)</pre></div>"
        "<pre>CLI examples:\n"
        "curl -o /dev/null http://10.200.0.1:5201/down?bytes=50000000\n"
        "dd if=/dev/zero bs=1M count=50 | curl -T - http://10.200.0.1:5201/up\n"
        "curl -6 -o /dev/null http://[fd00:c800::1]:5201/down?bytes=50000000\n"
        "Raw TCP: nc 10.200.0.1 5202 (DL) | nc 10.200.0.1 5203 (UL)</pre>"
        "<script>async function run(){const o=document.getElementById('out');"
        "const b=document.getElementById('btn');b.disabled=true;try{"
        "o.textContent='Pinging...\\n';const t0=performance.now();"
        "await fetch('/ping');const rtt=(performance.now()-t0).toFixed(2);"
        "o.textContent+='Ping: '+rtt+' ms\\nDownloading 50 MB...\\n';"
        "const d0=performance.now();const r=await fetch('/down?bytes=50000000');"
        "const ab=await r.arrayBuffer();const ds=(performance.now()-d0)/1e3;"
        "const dmbps=(ab.byteLength*8/(ds*1e6)).toFixed(2);"
        "o.textContent+='Download: '+dmbps+' Mbps ('+(ab.byteLength/(ds*1e6)).toFixed(2)+' MB/s)\\nUploading 25 MB...\\n';"
        "const buf=new Uint8Array(25*1024*1024);const u0=performance.now();"
        "const ur=await fetch('/up',{method:'POST',body:buf});const uj=await ur.json();"
        "const us=(performance.now()-u0)/1e3;"
        "o.textContent+='Upload: '+uj.mbps.toFixed(2)+' Mbps ('+uj.MBps.toFixed(2)+' MB/s, '+us.toFixed(2)+'s)\\n';"
        "}catch(e){o.textContent+='Error: '+e;}b.disabled=false;}</script></body></html>";

    char hdr[256];
    int hlen = snprintf (hdr, sizeof (hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: text/html; charset=utf-8\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n\r\n",
                         sizeof (html) - 1);
    if (hlen > 0 && send_all (fd, hdr, (size_t)hlen) == 0)
        send_all (fd, html, sizeof (html) - 1);
}

static void
serve_http_down (int fd, const char *query, int is_head)
{
    uint64_t bytes = DEF_DOWN_BYTES;
    uint64_t sec = 0;
    int timed = 0;

    if (parse_query_u64 (query, "sec", &sec)) {
        if (sec < 1)
            sec = 1;
        if (sec > MAX_DURATION_SEC)
            sec = MAX_DURATION_SEC;
        timed = 1;
    } else if (parse_query_u64 (query, "bytes", &bytes)) {
        if (bytes < 1)
            bytes = 1;
        if (bytes > MAX_DOWN_BYTES)
            bytes = MAX_DOWN_BYTES;
    }

    char hdr[256];
    int hlen;
    if (timed) {
        hlen = snprintf (hdr, sizeof (hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/octet-stream\r\n"
                         "Cache-Control: no-store\r\n"
                         "Connection: close\r\n\r\n");
    } else {
        hlen = snprintf (hdr, sizeof (hdr),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/octet-stream\r\n"
                         "Content-Length: %llu\r\n"
                         "Cache-Control: no-store\r\n"
                         "Connection: close\r\n\r\n",
                         (unsigned long long)bytes);
    }

    if (hlen <= 0 || send_all (fd, hdr, (size_t)hlen) < 0 || is_head)
        return;

    uint64_t start = mono_ns ();
    uint64_t sent_total = 0;
    uint64_t limit_ns = sec * 1000000000ULL;

    while (timed ? ((mono_ns () - start) < limit_ns) : (sent_total < bytes)) {
        size_t chunk = sizeof (g_tx_buf);
        if (!timed && (bytes - sent_total) < chunk)
            chunk = (size_t)(bytes - sent_total);
        ssize_t n = send (fd, g_tx_buf, chunk, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        sent_total += (uint64_t)n;
    }

    record_dl (sent_total, mono_ns () - start);
}

static uint64_t
drain_chunked_body (int fd, const char *init_buf, size_t init_len)
{
    uint8_t *buf = malloc (CHUNK_SIZE * 2u);
    if (!buf)
        return 0;

    size_t len = init_len > (CHUNK_SIZE * 2u) ? (CHUNK_SIZE * 2u) : init_len;
    if (len > 0)
        memcpy (buf, init_buf, len);

    uint64_t total = 0;
    uint64_t chunk_rem = 0;
    int need_crlf = 0;
    int done = 0;

    while (!done) {
        if (chunk_rem > 0) {
            size_t take = len < chunk_rem ? len : (size_t)chunk_rem;
            if (take > 0) {
                total += take;
                chunk_rem -= take;
                len -= take;
                if (len > 0)
                    memmove (buf, buf + take, len);
                if (chunk_rem == 0)
                    need_crlf = 1;
                continue;
            }
        } else if (need_crlf) {
            if (len >= 2) {
                len -= 2;
                if (len > 0)
                    memmove (buf, buf + 2, len);
                need_crlf = 0;
                continue;
            }
        } else {
            char *crlf = memmem (buf, len, "\r\n", 2);
            if (crlf) {
                size_t line_len = (size_t)(crlf - (char *)buf);
                char hex[32];
                size_t copy_len = line_len < sizeof (hex) - 1 ? line_len : sizeof (hex) - 1;
                memcpy (hex, buf, copy_len);
                hex[copy_len] = '\0';
                uint64_t csz = strtoull (hex, NULL, 16);
                size_t consume = line_len + 2;
                len -= consume;
                if (len > 0)
                    memmove (buf, buf + consume, len);
                if (csz == 0) {
                    done = 1;
                    break;
                }
                chunk_rem = csz;
                continue;
            }
        }

        if (len >= CHUNK_SIZE * 2u)
            break;
        ssize_t n = recv (fd, buf + len, (CHUNK_SIZE * 2u) - len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        len += (size_t)n;
    }

    free (buf);
    return total;
}

static void
serve_http_up (int fd, const char *hdrs, const char *init_body,
               size_t init_len)
{
    uint8_t rx_buf[CHUNK_SIZE];
    uint64_t start = mono_ns ();
    uint64_t total = 0;

    const char *te = find_hdr_ci (hdrs, "Transfer-Encoding");
    const char *cl = find_hdr_ci (hdrs, "Content-Length");

    if (te && strcasestr (te, "chunked")) {
        total = drain_chunked_body (fd, init_body, init_len);
    } else if (cl) {
        uint64_t expected = strtoull (cl, NULL, 10);
        total = init_len > expected ? expected : (uint64_t)init_len;
        while (total < expected) {
            size_t want = sizeof (rx_buf);
            if ((expected - total) < want)
                want = (size_t)(expected - total);
            ssize_t n = recv (fd, rx_buf, want, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR)
                    continue;
                break;
            }
            total += (uint64_t)n;
        }
    } else {
        total = init_len;
        for (;;) {
            ssize_t n = recv (fd, rx_buf, sizeof (rx_buf), 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR)
                    continue;
                break;
            }
            total += (uint64_t)n;
        }
    }

    uint64_t elapsed = mono_ns () - start;
    if (elapsed == 0)
        elapsed = 1;
    double sec = (double)elapsed / 1e9;
    double mbps = ((double)total * 8.0) / (sec * 1e6);
    double mb_s = (double)total / (sec * 1e6);
    record_ul (total, elapsed);

    char body[256];
    int blen = snprintf (body, sizeof (body),
                         "{\"direction\":\"upload\",\"bytes\":%llu,"
                         "\"seconds\":%.4f,\"mbps\":%.2f,\"MBps\":%.2f}\n",
                         (unsigned long long)total, sec, mbps, mb_s);
    char resp[512];
    int rlen = snprintf (resp, sizeof (resp),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: %d\r\n"
                         "Connection: close\r\n\r\n%s",
                         blen, body);
    if (rlen > 0)
        send_all (fd, resp, (size_t)rlen);
}

static void
serve_http_stats (int fd)
{
    uint64_t urx_p = 0, urx_b = 0, utx_p = 0, utx_b = 0;
    size_t ttx_p = 0, ttx_b = 0, trx_p = 0, trx_b = 0;
    double dl_mbps = 0.0, ul_mbps = 0.0;

    eth_bridge_get_stats (&urx_p, &urx_b, &utx_p, &utx_b);
    hev_socks5_tunnel_stats (&ttx_p, &ttx_b, &trx_p, &trx_b);
    eth_speedtest_get_last (&dl_mbps, &ul_mbps);
    int mps = eth_bridge_get_max_pkt_size ();
    const char *bus = (mps >= 1024) ? "USB 3.x (5 Gbps)"
                      : (mps == 512) ? "USB 2.0 (480 Mbps)"
                                     : "USB 1.1 (12 Mbps)";

    char body[640];
    int blen = snprintf (
        body, sizeof (body),
        "{\"usb_mps\":%d,\"usb_bus\":\"%s\","
        "\"usb_rx_pkts\":%llu,\"usb_rx_bytes\":%llu,"
        "\"usb_tx_pkts\":%llu,\"usb_tx_bytes\":%llu,"
        "\"tun_tx_pkts\":%zu,\"tun_tx_bytes\":%zu,"
        "\"tun_rx_pkts\":%zu,\"tun_rx_bytes\":%zu,"
        "\"last_dl_mbps\":%.2f,\"last_ul_mbps\":%.2f}\n",
        mps, bus,
        (unsigned long long)urx_p, (unsigned long long)urx_b,
        (unsigned long long)utx_p, (unsigned long long)utx_b,
        ttx_p, ttx_b, trx_p, trx_b, dl_mbps, ul_mbps);
    char resp[896];
    int rlen = snprintf (resp, sizeof (resp),
                         "HTTP/1.1 200 OK\r\n"
                         "Content-Type: application/json\r\n"
                         "Content-Length: %d\r\n"
                         "Connection: close\r\n\r\n%s",
                         blen, body);
    if (rlen > 0)
        send_all (fd, resp, (size_t)rlen);
}

static void
run_http (int fd)
{
    char req[MAX_HDR_SIZE + 1];
    size_t len = 0;
    char *hdr_end = NULL;

    while (len < MAX_HDR_SIZE) {
        ssize_t n = recv (fd, req + len, MAX_HDR_SIZE - len, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return;
        }
        len += (size_t)n;
        req[len] = '\0';
        hdr_end = strstr (req, "\r\n\r\n");
        if (hdr_end)
            break;
    }
    if (!hdr_end)
        return;

    *(hdr_end + 2) = '\0';
    char *body_ptr = hdr_end + 4;
    size_t body_len = len - (size_t)(body_ptr - req);

    char *eol = strstr (req, "\r\n");
    const char *hdrs = eol ? (eol + 2) : "";
    if (eol)
        *eol = '\0';

    char method[16] = { 0 };
    char target[512] = { 0 };
    if (sscanf (req, "%15s %511s", method, target) != 2)
        return;

    const char *expect = find_hdr_ci (hdrs, "Expect");
    if (expect && strcasestr (expect, "100-continue")) {
        static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (send_all (fd, cont, sizeof (cont) - 1) < 0)
            return;
    }

    char *q = strchr (target, '?');
    const char *query = NULL;
    if (q) {
        *q = '\0';
        query = q + 1;
    }

    int is_head = (strcmp (method, "HEAD") == 0);
    if ((strcmp (method, "GET") == 0 || is_head) &&
        strcmp (target, "/") == 0) {
        serve_http_ui (fd);
    } else if ((strcmp (method, "GET") == 0 || is_head) &&
               strcmp (target, "/ping") == 0) {
        static const char resp[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
            "Content-Length: 5\r\nConnection: close\r\n\r\npong\n";
        send_all (fd, resp, sizeof (resp) - 1);
    } else if ((strcmp (method, "GET") == 0 || is_head) &&
               strcmp (target, "/down") == 0) {
        serve_http_down (fd, query, is_head);
    } else if ((strcmp (method, "POST") == 0 || strcmp (method, "PUT") == 0) &&
               strcmp (target, "/up") == 0) {
        serve_http_up (fd, hdrs, body_ptr, body_len);
    } else if ((strcmp (method, "GET") == 0 || is_head) &&
               strcmp (target, "/stats") == 0) {
        serve_http_stats (fd);
    } else {
        static const char nf[] =
            "HTTP/1.1 404 Not Found\r\nContent-Length: 10\r\n"
            "Connection: close\r\n\r\nNot Found\n";
        send_all (fd, nf, sizeof (nf) - 1);
    }
}

static void *
speedtest_worker (void *arg)
{
    WorkerArgs *wa = (WorkerArgs *)arg;
    int fd = wa->fd;
    uint16_t port = wa->port;
    free (wa);

    pthread_once (&g_tx_once, init_tx_buf);

    struct timeval tv;
    tv.tv_sec = MAX_DURATION_SEC;
    tv.tv_usec = 0;
    setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
    setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));

    if (port == ETH_SPEEDTEST_PORT_HTTP)
        run_http (fd);
    else if (port == ETH_SPEEDTEST_PORT_RAW_DL)
        run_raw_dl (fd);
    else if (port == ETH_SPEEDTEST_PORT_RAW_UL)
        run_raw_ul (fd);

    shutdown (fd, SHUT_RDWR);
    close (fd);
    atomic_fetch_sub_explicit (&g_active_workers, 1, memory_order_release);
    return NULL;
}

int
eth_speedtest_open_session (uint16_t dport_host)
{
    int cur;
    int rc;

    /* Atomic reservation: reject when already at the cap. */
    cur = atomic_load_explicit (&g_active_workers, memory_order_relaxed);
    do {
        if (cur >= MAX_WORKERS) {
            SLOGW ("Speedtest max workers (%d) reached", MAX_WORKERS);
            return -1;
        }
    } while (!atomic_compare_exchange_weak_explicit (
        &g_active_workers, &cur, cur + 1, memory_order_acq_rel,
        memory_order_relaxed));

    int sp[2];
    if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sp) < 0) {
        atomic_fetch_sub_explicit (&g_active_workers, 1, memory_order_release);
        return -1;
    }

    int sz = 1024 * 1024;
    setsockopt (sp[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof (sz));
    setsockopt (sp[0], SOL_SOCKET, SO_RCVBUF, &sz, sizeof (sz));
    setsockopt (sp[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof (sz));
    setsockopt (sp[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof (sz));

    int flags = fcntl (sp[0], F_GETFL, 0);
    if (flags >= 0)
        fcntl (sp[0], F_SETFL, flags | O_NONBLOCK);

    WorkerArgs *wa = malloc (sizeof (*wa));
    if (!wa) {
        close (sp[0]);
        close (sp[1]);
        atomic_fetch_sub_explicit (&g_active_workers, 1, memory_order_release);
        return -1;
    }
    wa->fd = sp[1];
    wa->port = dport_host;

    pthread_attr_t attr;
    pthread_attr_init (&attr);
    pthread_attr_setdetachstate (&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    rc = pthread_create (&th, &attr, speedtest_worker, wa);
    pthread_attr_destroy (&attr);
    if (rc != 0) {
        atomic_fetch_sub_explicit (&g_active_workers, 1, memory_order_release);
        free (wa);
        close (sp[0]);
        close (sp[1]);
        return -1;
    }

    return sp[0];
}
