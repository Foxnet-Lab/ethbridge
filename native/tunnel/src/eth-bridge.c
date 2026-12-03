#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifdef ANDROID
#include <android/log.h>
#include <android/multinetwork.h>
#define LOG_TAG "EthBridgeNative"
#define BLOGI(...) __android_log_print (ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define BLOGW(...) __android_log_print (ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define BLOGE(...) __android_log_print (ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#else
#define BLOGI(...) fprintf (stderr, __VA_ARGS__)
#define BLOGW(...) fprintf (stderr, __VA_ARGS__)
#define BLOGE(...) fprintf (stderr, __VA_ARGS__)
#endif

#include "eth-bridge.h"
#include "eth-speedtest.h"
#include "hev-socks5-session.h"
#include "r8152-usb.h"

#define NUM_RX_URBS 16
#define NUM_TX_URBS 32
#define RX_BUF_SIZE R8152_RX_AGG_BUF_SZ
#define TX_BUF_SIZE 16384
#define MAX_ETH_FRAME 1518

#define MAX_LEASES 16
#define MAX_NDP6 32
#define ICMP_RING_SIZE 32
#define RA_INTERVAL_MS 15000
#define LAN_IPV6_MTU 1428

/* 10.200.0.1 / 24 in host byte order */
#define GW_IP_HOST 0x0AC80001u
#define NET_MASK_HOST 0xFFFFFF00u
#define POOL_START_LAST 2
#define POOL_END_LAST 250

typedef struct
{
    uint8_t mac[6];
    uint32_t ip_be;
    uint64_t last_seen_ms;
    int valid;
} LeaseEntry;

typedef struct
{
    uint8_t ip6[16];
    uint8_t mac[6];
    uint64_t last_seen_ms;
    int valid;
} Ndp6Entry;

typedef struct
{
    uint32_t dst_ip_be;
    uint16_t icmp_seq_be;
    uint16_t icmp_id_be;
    uint32_t client_ip_be;
    uint8_t client_mac[6];
    uint64_t ts_ms;
    int valid;
} IcmpMapEntry;

typedef struct
{
    uint8_t dst_ip6[16];
    uint16_t icmp_seq_be;
    uint16_t icmp_id_be;
    uint8_t client_ip6[16];
    uint8_t client_mac[6];
    uint64_t ts_ms;
    int valid;
} Icmp6MapEntry;

typedef struct
{
    int usb_fd;
    int bridge_fd;
    int stop_efd;
    int ep_in;
    int ep_out;
    int max_pkt_size;
    int proto_mode;
    uint8_t r8152_ver;
    uint8_t gw_mac[6];
    uint32_t gw_ip_be;
    uint32_t mask_be;
    uint8_t gw_ll[16];
    uint8_t gw_ula[16];

    struct usbdevfs_urb rx_urbs[NUM_RX_URBS];
    uint8_t rx_bufs[NUM_RX_URBS][RX_BUF_SIZE];
    int rx_in_flight[NUM_RX_URBS];

    struct usbdevfs_urb tx_urbs[NUM_TX_URBS];
    uint8_t tx_bufs[NUM_TX_URBS][TX_BUF_SIZE];
    int tx_in_flight[NUM_TX_URBS];
    int tx_active;

    LeaseEntry leases[MAX_LEASES];
    int last_client_idx;

    Ndp6Entry ndp6[MAX_NDP6];
    uint8_t last_client_ula[16];
    int has_client_ula;
    uint64_t last_ra_ms;
    int ra_burst_count;

    int icmp_fd;
    uint64_t bound_net_handle;
    IcmpMapEntry icmp_ring[ICMP_RING_SIZE];
    int icmp_ring_next;

    int icmp6_fd;
    uint64_t bound_net6_handle;
    Icmp6MapEntry icmp6_ring[ICMP_RING_SIZE];
    int icmp6_ring_next;
} BridgeState;

static pthread_t g_thread;
static int g_running = 0;
static int g_stop_efd = -1;

static _Atomic uint64_t g_rx_pkts = 0;
static _Atomic uint64_t g_rx_bytes = 0;
static _Atomic uint64_t g_tx_pkts = 0;
static _Atomic uint64_t g_tx_bytes = 0;
static _Atomic int g_max_pkt_size = 512;

static pthread_mutex_t g_info_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_client_info[128] = "Waiting for DHCP";
static uint8_t g_gw_mac[6] = { 0x02, 0x58, 0x4e, 0x45, 0x54, 0x01 };

static pthread_mutex_t g_dns_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_dns4_be[2] = { 0 };
static size_t g_dns4_count = 0;
static uint8_t g_dns6[2][16] = {
    { 0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 },
    { 0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88 }
};
static size_t g_dns6_count = 2;
static _Atomic uint32_t g_dns_gen = 0;

static uint64_t
now_ms (void)
{
    struct timespec ts;
    clock_gettime (CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static uint16_t
csum_add (uint32_t sum, const uint8_t *data, size_t len)
{
    while (len > 1) {
        sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1)
        sum += ((uint32_t)data[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFu);
}

static uint16_t
ipv4_checksum (const uint8_t *hdr, size_t ihl)
{
    return csum_add (0, hdr, ihl);
}

static uint16_t
udp_checksum (uint32_t src_be, uint32_t dst_be, const uint8_t *udp, size_t len)
{
    uint32_t sum = 0;
    const uint8_t *s = (const uint8_t *)&src_be;
    const uint8_t *d = (const uint8_t *)&dst_be;
    uint16_t res;

    sum += ((uint32_t)s[0] << 8) | s[1];
    sum += ((uint32_t)s[2] << 8) | s[3];
    sum += ((uint32_t)d[0] << 8) | d[1];
    sum += ((uint32_t)d[2] << 8) | d[3];
    sum += 17u;
    sum += (uint32_t)len;
    res = csum_add (sum, udp, len);
    return res ? res : 0xFFFFu;
}

static uint16_t
icmpv6_checksum (const uint8_t src[16], const uint8_t dst[16],
                 const uint8_t *icmp6, size_t len)
{
    uint32_t sum = 0;
    int i;
    for (i = 0; i < 16; i += 2)
        sum += ((uint32_t)src[i] << 8) | src[i + 1];
    for (i = 0; i < 16; i += 2)
        sum += ((uint32_t)dst[i] << 8) | dst[i + 1];
    sum += (uint32_t)(len >> 16);
    sum += (uint32_t)(len & 0xFFFFu);
    sum += 58u;
    return csum_add (sum, icmp6, len);
}

static void
init_gw_ipv6 (BridgeState *st)
{
    memset (st->gw_ll, 0, 16);
    st->gw_ll[0] = 0xFE;
    st->gw_ll[1] = 0x80;
    st->gw_ll[8] = st->gw_mac[0] ^ 0x02u;
    st->gw_ll[9] = st->gw_mac[1];
    st->gw_ll[10] = st->gw_mac[2];
    st->gw_ll[11] = 0xFF;
    st->gw_ll[12] = 0xFE;
    st->gw_ll[13] = st->gw_mac[3];
    st->gw_ll[14] = st->gw_mac[4];
    st->gw_ll[15] = st->gw_mac[5];

    memset (st->gw_ula, 0, 16);
    st->gw_ula[0] = 0xFD;
    st->gw_ula[1] = 0x00;
    st->gw_ula[2] = 0xC8;
    st->gw_ula[3] = 0x00;
    st->gw_ula[15] = 0x01;
}

static void
update_client_info_v6 (BridgeState *st, const uint8_t mac[6],
                       const uint8_t ula[16])
{
    char ip6buf[INET6_ADDRSTRLEN];
    char ip4buf[INET_ADDRSTRLEN];
    inet_ntop (AF_INET6, ula, ip6buf, sizeof (ip6buf));

    pthread_mutex_lock (&g_info_mutex);
    if (st->last_client_idx >= 0 && st->leases[st->last_client_idx].valid) {
        inet_ntop (AF_INET, &st->leases[st->last_client_idx].ip_be, ip4buf,
                   sizeof (ip4buf));
        snprintf (g_client_info, sizeof (g_client_info),
                  "%s | %s (%02x:%02x:%02x:%02x:%02x:%02x)", ip4buf, ip6buf,
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf (g_client_info, sizeof (g_client_info),
                  "%s (%02x:%02x:%02x:%02x:%02x:%02x)", ip6buf, mac[0],
                  mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    pthread_mutex_unlock (&g_info_mutex);
}

static void
ndp6_learn (BridgeState *st, const uint8_t ip6[16], const uint8_t mac[6])
{
    static const uint8_t zeros[16] = { 0 };
    if (memcmp (ip6, zeros, 16) == 0 || ip6[0] == 0xFF)
        return;

    int i, free_idx = -1, oldest_idx = 0;
    uint64_t oldest_ts = UINT64_MAX;
    uint64_t ts = now_ms ();

    for (i = 0; i < MAX_NDP6; i++) {
        if (st->ndp6[i].valid && memcmp (st->ndp6[i].ip6, ip6, 16) == 0) {
            memcpy (st->ndp6[i].mac, mac, 6);
            st->ndp6[i].last_seen_ms = ts;
            goto check_ula;
        }
        if (!st->ndp6[i].valid && free_idx < 0)
            free_idx = i;
        if (st->ndp6[i].valid && st->ndp6[i].last_seen_ms < oldest_ts) {
            oldest_ts = st->ndp6[i].last_seen_ms;
            oldest_idx = i;
        }
    }

    int idx = (free_idx >= 0) ? free_idx : oldest_idx;
    memcpy (st->ndp6[idx].ip6, ip6, 16);
    memcpy (st->ndp6[idx].mac, mac, 6);
    st->ndp6[idx].last_seen_ms = ts;
    st->ndp6[idx].valid = 1;

check_ula:
    if (memcmp (ip6, st->gw_ula, 8) == 0 &&
        memcmp (ip6, st->gw_ula, 16) != 0) {
        int changed = !st->has_client_ula ||
                      memcmp (st->last_client_ula, ip6, 16) != 0;
        memcpy (st->last_client_ula, ip6, 16);
        st->has_client_ula = 1;
        if (changed)
            update_client_info_v6 (st, mac, ip6);
    }
}

static int
ndp6_lookup (BridgeState *st, const uint8_t ip6[16], uint8_t out_mac[6])
{
    int i;
    for (i = 0; i < MAX_NDP6; i++) {
        if (st->ndp6[i].valid && memcmp (st->ndp6[i].ip6, ip6, 16) == 0) {
            memcpy (out_mac, st->ndp6[i].mac, 6);
            return 0;
        }
    }
    return -1;
}

static void
update_client_info (const uint8_t mac[6], uint32_t ip_be)
{
    char ipbuf[INET_ADDRSTRLEN];
    inet_ntop (AF_INET, &ip_be, ipbuf, sizeof (ipbuf));
    pthread_mutex_lock (&g_info_mutex);
    snprintf (g_client_info, sizeof (g_client_info),
              "%s (%02x:%02x:%02x:%02x:%02x:%02x)", ipbuf, mac[0], mac[1],
              mac[2], mac[3], mac[4], mac[5]);
    pthread_mutex_unlock (&g_info_mutex);
}

static int
tx_submit (BridgeState *st, const uint8_t *frame, size_t len)
{
    int slot = -1;
    int i;
    size_t total_len;

    if (len < 14 || len > MAX_ETH_FRAME)
        return -1;

    for (i = 0; i < NUM_TX_URBS; i++) {
        if (!st->tx_in_flight[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return -1;

    if (st->proto_mode == ETH_MODE_R8152) {
        if (R8152_TX_DESC_LEN + len > TX_BUF_SIZE)
            return -1;
        uint32_t opts1 = (uint32_t)len | (1u << 31) | (1u << 30); /* TX_FS | TX_LS */
        uint32_t opts2 = 0;
        memcpy (st->tx_bufs[slot], &opts1, 4);
        memcpy (st->tx_bufs[slot] + 4, &opts2, 4);
        memcpy (st->tx_bufs[slot] + R8152_TX_DESC_LEN, frame, len);
        total_len = R8152_TX_DESC_LEN + len;
    } else {
        memcpy (st->tx_bufs[slot], frame, len);
        total_len = len;
    }

    memset (&st->tx_urbs[slot], 0, sizeof (struct usbdevfs_urb));
    st->tx_urbs[slot].type = USBDEVFS_URB_TYPE_BULK;
    st->tx_urbs[slot].endpoint = (unsigned char)st->ep_out;
    st->tx_urbs[slot].buffer = st->tx_bufs[slot];
    st->tx_urbs[slot].buffer_length = (int)total_len;
    if (st->max_pkt_size > 0 && (total_len % (size_t)st->max_pkt_size) == 0)
        st->tx_urbs[slot].flags = USBDEVFS_URB_ZERO_PACKET;
    st->tx_urbs[slot].usercontext = (void *)(uintptr_t)(0x1000u + (unsigned)slot);

    if (ioctl (st->usb_fd, USBDEVFS_SUBMITURB, &st->tx_urbs[slot]) < 0) {
        if (errno != ENODEV && errno != ESHUTDOWN)
            BLOGW ("TX submit URB failed: errno=%d", errno);
        return -1;
    }

    st->tx_in_flight[slot] = 1;
    st->tx_active++;
    atomic_fetch_add_explicit (&g_tx_pkts, 1, memory_order_relaxed);
    atomic_fetch_add_explicit (&g_tx_bytes, len, memory_order_relaxed);
    return 0;
}

static void
arp_learn (BridgeState *st, uint32_t ip_be, const uint8_t mac[6])
{
    uint32_t ip_h = ntohl (ip_be);
    uint64_t t = now_ms ();
    int i, free_idx = -1, oldest_idx = 0;
    uint64_t oldest_t = UINT64_MAX;

    if ((ip_h & NET_MASK_HOST) != (GW_IP_HOST & NET_MASK_HOST) ||
        ip_h == GW_IP_HOST || (ip_h & 0xFFu) == 0xFFu || (ip_h & 0xFFu) == 0)
        return;

    for (i = 0; i < MAX_LEASES; i++) {
        if (st->leases[i].valid && st->leases[i].ip_be == ip_be) {
            memcpy (st->leases[i].mac, mac, 6);
            st->leases[i].last_seen_ms = t;
            st->last_client_idx = i;
            return;
        }
        if (!st->leases[i].valid && free_idx < 0)
            free_idx = i;
        if (st->leases[i].valid && st->leases[i].last_seen_ms < oldest_t) {
            oldest_t = st->leases[i].last_seen_ms;
            oldest_idx = i;
        }
    }

    int idx = (free_idx >= 0) ? free_idx : oldest_idx;
    st->leases[idx].valid = 1;
    st->leases[idx].ip_be = ip_be;
    memcpy (st->leases[idx].mac, mac, 6);
    st->leases[idx].last_seen_ms = t;
    st->last_client_idx = idx;
}

static int
arp_lookup (BridgeState *st, uint32_t ip_be, uint8_t mac_out[6])
{
    int i;
    for (i = 0; i < MAX_LEASES; i++) {
        if (st->leases[i].valid && st->leases[i].ip_be == ip_be) {
            memcpy (mac_out, st->leases[i].mac, 6);
            return 0;
        }
    }
    if (st->last_client_idx >= 0 && st->last_client_idx < MAX_LEASES &&
        st->leases[st->last_client_idx].valid) {
        memcpy (mac_out, st->leases[st->last_client_idx].mac, 6);
        return 0;
    }
    return -1;
}

static uint32_t
lease_for_mac (BridgeState *st, const uint8_t mac[6])
{
    int i, free_idx = -1;
    uint64_t t = now_ms ();

    for (i = 0; i < MAX_LEASES; i++) {
        if (st->leases[i].valid && memcmp (st->leases[i].mac, mac, 6) == 0) {
            st->leases[i].last_seen_ms = t;
            st->last_client_idx = i;
            return st->leases[i].ip_be;
        }
        if (!st->leases[i].valid && free_idx < 0)
            free_idx = i;
    }

    int idx = (free_idx >= 0) ? free_idx : 0;
    uint32_t ip_h = (GW_IP_HOST & NET_MASK_HOST) | (uint32_t)(POOL_START_LAST + idx);
    if ((ip_h & 0xFFu) > POOL_END_LAST)
        ip_h = (GW_IP_HOST & NET_MASK_HOST) | POOL_START_LAST;

    st->leases[idx].valid = 1;
    st->leases[idx].ip_be = htonl (ip_h);
    memcpy (st->leases[idx].mac, mac, 6);
    st->leases[idx].last_seen_ms = t;
    st->last_client_idx = idx;
    return st->leases[idx].ip_be;
}

static void
handle_arp (BridgeState *st, const uint8_t *frame, size_t len)
{
    if (len < 14 + 28)
        return;

    const uint8_t *arp = frame + 14;
    uint16_t htype = (uint16_t)((arp[0] << 8) | arp[1]);
    uint16_t ptype = (uint16_t)((arp[2] << 8) | arp[3]);
    uint16_t oper = (uint16_t)((arp[6] << 8) | arp[7]);

    if (htype != 1 || ptype != 0x0800 || arp[4] != 6 || arp[5] != 4)
        return;

    const uint8_t *sha = arp + 8;
    uint32_t spa_be;
    uint32_t tpa_be;
    memcpy (&spa_be, arp + 14, 4);
    memcpy (&tpa_be, arp + 24, 4);

    arp_learn (st, spa_be, sha);

    if (oper == 1 && tpa_be == st->gw_ip_be) {
        uint8_t reply[60];
        memset (reply, 0, sizeof (reply));

        memcpy (reply, sha, 6);
        memcpy (reply + 6, st->gw_mac, 6);
        reply[12] = 0x08;
        reply[13] = 0x06;

        uint8_t *r = reply + 14;
        r[0] = 0x00;
        r[1] = 0x01;
        r[2] = 0x08;
        r[3] = 0x00;
        r[4] = 6;
        r[5] = 4;
        r[6] = 0x00;
        r[7] = 0x02;
        memcpy (r + 8, st->gw_mac, 6);
        memcpy (r + 14, &st->gw_ip_be, 4);
        memcpy (r + 18, sha, 6);
        memcpy (r + 24, &spa_be, 4);

        tx_submit (st, reply, 42);
    }
}

static void
handle_dhcp (BridgeState *st, const uint8_t *eth_src, const uint8_t *bootp,
             size_t bootp_len)
{
    if (bootp_len < 240 || bootp[0] != 1 || bootp[1] != 1 || bootp[2] != 6)
        return;
    if (bootp[236] != 0x63 || bootp[237] != 0x82 || bootp[238] != 0x53 ||
        bootp[239] != 0x63)
        return;

    uint16_t flags_be;
    uint32_t ciaddr_be;
    memcpy (&flags_be, bootp + 10, 2);
    memcpy (&ciaddr_be, bootp + 12, 4);

    const uint8_t *chaddr = bootp + 28;
    uint8_t msg_type = 0;
    uint32_t req_ip_be = 0;
    int has_req_ip = 0;

    size_t pos = 240;
    while (pos < bootp_len) {
        uint8_t opt = bootp[pos++];
        if (opt == 0)
            continue;
        if (opt == 255)
            break;
        if (pos >= bootp_len)
            break;
        uint8_t olen = bootp[pos++];
        if (pos + olen > bootp_len)
            break;
        if (opt == 53 && olen >= 1)
            msg_type = bootp[pos];
        else if (opt == 50 && olen == 4) {
            memcpy (&req_ip_be, bootp + pos, 4);
            has_req_ip = 1;
        }
        pos += olen;
    }

    uint8_t reply_type = 0;
    uint32_t yiaddr_be = 0;

    if (msg_type == 1) {
        yiaddr_be = lease_for_mac (st, chaddr);
        reply_type = 2;
    } else if (msg_type == 3) {
        uint32_t target_be = has_req_ip ? req_ip_be : ciaddr_be;
        uint32_t target_h = ntohl (target_be);
        if (target_be != 0 &&
            ((target_h & NET_MASK_HOST) != (GW_IP_HOST & NET_MASK_HOST) ||
             target_h == GW_IP_HOST)) {
            reply_type = 6;
            yiaddr_be = 0;
        } else {
            yiaddr_be = lease_for_mac (st, chaddr);
            reply_type = 5;
            update_client_info (chaddr, yiaddr_be);
            BLOGI ("DHCPACK leased IP to %02x:%02x:%02x:%02x:%02x:%02x",
                   chaddr[0], chaddr[1], chaddr[2], chaddr[3], chaddr[4],
                   chaddr[5]);
        }
    } else if (msg_type == 8) {
        reply_type = 5;
        yiaddr_be = 0;
    } else {
        return;
    }

    uint8_t pkt[590];
    memset (pkt, 0, sizeof (pkt));

    uint8_t *eth = pkt;
    uint8_t *ip = pkt + 14;
    uint8_t *udp = ip + 20;
    uint8_t *rep = udp + 8;

    rep[0] = 2;
    rep[1] = 1;
    rep[2] = 6;
    rep[3] = 0;
    memcpy (rep + 4, bootp + 4, 4);
    memcpy (rep + 10, &flags_be, 2);
    if (msg_type == 8)
        memcpy (rep + 12, &ciaddr_be, 4);
    memcpy (rep + 16, &yiaddr_be, 4);
    if (reply_type != 6)
        memcpy (rep + 20, &st->gw_ip_be, 4);
    memcpy (rep + 28, chaddr, 16);

    rep[236] = 0x63;
    rep[237] = 0x82;
    rep[238] = 0x53;
    rep[239] = 0x63;

    size_t op = 240;
    rep[op++] = 53;
    rep[op++] = 1;
    rep[op++] = reply_type;
    rep[op++] = 54;
    rep[op++] = 4;
    memcpy (rep + op, &st->gw_ip_be, 4);
    op += 4;

    if (reply_type != 6) {
        if (msg_type != 8) {
            uint32_t lease = htonl (86400u);
            uint32_t t1 = htonl (43200u);
            uint32_t t2 = htonl (75600u);
            rep[op++] = 51;
            rep[op++] = 4;
            memcpy (rep + op, &lease, 4);
            op += 4;
            rep[op++] = 58;
            rep[op++] = 4;
            memcpy (rep + op, &t1, 4);
            op += 4;
            rep[op++] = 59;
            rep[op++] = 4;
            memcpy (rep + op, &t2, 4);
            op += 4;
        }
        rep[op++] = 1;
        rep[op++] = 4;
        memcpy (rep + op, &st->mask_be, 4);
        op += 4;
        rep[op++] = 3;
        rep[op++] = 4;
        memcpy (rep + op, &st->gw_ip_be, 4);
        op += 4;
        uint32_t dns4[2];
        size_t dns4_cnt = 0;
        pthread_mutex_lock (&g_dns_mutex);
        if (g_dns4_count == 0) {
            dns4[0] = htonl (0x01010101u);
            dns4[1] = htonl (0x08080808u);
            dns4_cnt = 2;
        } else {
            dns4_cnt = g_dns4_count > 2 ? 2 : g_dns4_count;
            memcpy (dns4, g_dns4_be, dns4_cnt * sizeof (uint32_t));
        }
        pthread_mutex_unlock (&g_dns_mutex);

        rep[op++] = 6;
        rep[op++] = (uint8_t)(dns4_cnt * 4u);
        for (size_t i = 0; i < dns4_cnt; i++) {
            memcpy (rep + op, &dns4[i], 4);
            op += 4;
        }
    }
    rep[op++] = 255;

    if (op < 300)
        op = 300;

    size_t udp_len = 8 + op;
    size_t ip_len = 20 + udp_len;
    size_t eth_len = 14 + ip_len;

    int bcast = (reply_type == 6) || ((ntohs (flags_be) & 0x8000u) != 0);
    uint32_t dst_ip_be;
    if (bcast) {
        memset (eth, 0xFF, 6);
        dst_ip_be = 0xFFFFFFFFu;
    } else {
        memcpy (eth, eth_src, 6);
        dst_ip_be = (msg_type == 8 && ciaddr_be != 0) ? ciaddr_be : yiaddr_be;
        if (dst_ip_be == 0)
            dst_ip_be = 0xFFFFFFFFu;
    }
    memcpy (eth + 6, st->gw_mac, 6);
    eth[12] = 0x08;
    eth[13] = 0x00;

    ip[0] = 0x45;
    ip[1] = 0x00;
    ip[2] = (uint8_t)(ip_len >> 8);
    ip[3] = (uint8_t)(ip_len & 0xFF);
    ip[4] = 0;
    ip[5] = 1;
    ip[6] = 0;
    ip[7] = 0;
    ip[8] = 64;
    ip[9] = 17;
    memcpy (ip + 12, &st->gw_ip_be, 4);
    memcpy (ip + 16, &dst_ip_be, 4);
    uint16_t ip_csum = ipv4_checksum (ip, 20);
    ip[10] = (uint8_t)(ip_csum >> 8);
    ip[11] = (uint8_t)(ip_csum & 0xFF);

    udp[0] = 0;
    udp[1] = 67;
    udp[2] = 0;
    udp[3] = 68;
    udp[4] = (uint8_t)(udp_len >> 8);
    udp[5] = (uint8_t)(udp_len & 0xFF);
    udp[6] = 0;
    udp[7] = 0;
    uint16_t ucsum = udp_checksum (st->gw_ip_be, dst_ip_be, udp, udp_len);
    udp[6] = (uint8_t)(ucsum >> 8);
    udp[7] = (uint8_t)(ucsum & 0xFF);

    tx_submit (st, pkt, eth_len);
}

static void
ensure_icmp_socket (BridgeState *st)
{
    uint64_t wanted = hev_direct_get_upstream_net ();
    if (st->icmp_fd >= 0 && st->bound_net_handle == wanted)
        return;

    if (st->icmp_fd >= 0) {
        close (st->icmp_fd);
        st->icmp_fd = -1;
    }

    int fd = socket (AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
    if (fd < 0) {
        BLOGW ("ICMP socket open failed: errno=%d", errno);
        return;
    }
#ifdef ANDROID
    if (wanted != NETWORK_UNSPECIFIED) {
        if (android_setsocknetwork ((net_handle_t)wanted, fd) != 0) {
            BLOGW ("ICMP android_setsocknetwork(%llu) failed: errno=%d",
                   (unsigned long long)wanted, errno);
        }
    }
#endif
    st->icmp_fd = fd;
    st->bound_net_handle = wanted;
}

static void
handle_icmp_request (BridgeState *st, const uint8_t *eth_src,
                     const uint8_t *ip, size_t ip_len, size_t ihl)
{
    if (ip_len < ihl + 8)
        return;

    const uint8_t *icmp = ip + ihl;
    size_t icmp_len = ip_len - ihl;
    if (icmp[0] != 8 || icmp[1] != 0)
        return;

    uint32_t src_ip_be, dst_ip_be;
    memcpy (&src_ip_be, ip + 12, 4);
    memcpy (&dst_ip_be, ip + 16, 4);

    if (dst_ip_be == st->gw_ip_be) {
        if (14 + 20 + icmp_len > MAX_ETH_FRAME)
            return;
        uint8_t pkt[MAX_ETH_FRAME];
        memcpy (pkt, eth_src, 6);
        memcpy (pkt + 6, st->gw_mac, 6);
        pkt[12] = 0x08;
        pkt[13] = 0x00;

        uint8_t *rip = pkt + 14;
        memset (rip, 0, 20);
        size_t tot = 20 + icmp_len;
        rip[0] = 0x45;
        rip[2] = (uint8_t)(tot >> 8);
        rip[3] = (uint8_t)(tot & 0xFF);
        rip[8] = 64;
        rip[9] = 1;
        memcpy (rip + 12, &dst_ip_be, 4);
        memcpy (rip + 16, &src_ip_be, 4);
        uint16_t ipcs = ipv4_checksum (rip, 20);
        rip[10] = (uint8_t)(ipcs >> 8);
        rip[11] = (uint8_t)(ipcs & 0xFF);

        uint8_t *ricmp = rip + 20;
        memcpy (ricmp, icmp, icmp_len);
        ricmp[0] = 0;
        ricmp[2] = 0;
        ricmp[3] = 0;
        uint16_t iccs = csum_add (0, ricmp, icmp_len);
        ricmp[2] = (uint8_t)(iccs >> 8);
        ricmp[3] = (uint8_t)(iccs & 0xFF);

        tx_submit (st, pkt, 14 + tot);
        return;
    }

    ensure_icmp_socket (st);
    if (st->icmp_fd < 0)
        return;

    int slot = st->icmp_ring_next;
    st->icmp_ring_next = (slot + 1) % ICMP_RING_SIZE;
    st->icmp_ring[slot].valid = 1;
    st->icmp_ring[slot].dst_ip_be = dst_ip_be;
    memcpy (&st->icmp_ring[slot].icmp_id_be, icmp + 4, 2);
    memcpy (&st->icmp_ring[slot].icmp_seq_be, icmp + 6, 2);
    st->icmp_ring[slot].client_ip_be = src_ip_be;
    memcpy (st->icmp_ring[slot].client_mac, eth_src, 6);
    st->icmp_ring[slot].ts_ms = now_ms ();

    struct sockaddr_in da;
    memset (&da, 0, sizeof (da));
    da.sin_family = AF_INET;
    da.sin_addr.s_addr = dst_ip_be;
    sendto (st->icmp_fd, icmp, icmp_len, 0, (struct sockaddr *)&da, sizeof (da));
}

static void
drain_icmp_replies (BridgeState *st)
{
    uint8_t buf[2048];
    struct sockaddr_in from;
    socklen_t flen = sizeof (from);

    for (;;) {
        ssize_t n = recvfrom (st->icmp_fd, buf, sizeof (buf), MSG_DONTWAIT,
                              (struct sockaddr *)&from, &flen);
        if (n <= 0)
            break;
        if (n < 8 || buf[0] != 0)
            continue;

        uint16_t seq_be;
        memcpy (&seq_be, buf + 6, 2);
        uint32_t from_be = from.sin_addr.s_addr;

        IcmpMapEntry *match = NULL;
        int i;
        for (i = 0; i < ICMP_RING_SIZE; i++) {
            int idx = (st->icmp_ring_next - 1 - i + ICMP_RING_SIZE) % ICMP_RING_SIZE;
            IcmpMapEntry *e = &st->icmp_ring[idx];
            if (e->valid && e->dst_ip_be == from_be && e->icmp_seq_be == seq_be) {
                match = e;
                break;
            }
        }
        if (!match)
            continue;

        if (14 + 20 + (size_t)n > MAX_ETH_FRAME)
            continue;

        uint8_t pkt[MAX_ETH_FRAME];
        memcpy (pkt, match->client_mac, 6);
        memcpy (pkt + 6, st->gw_mac, 6);
        pkt[12] = 0x08;
        pkt[13] = 0x00;

        uint8_t *rip = pkt + 14;
        memset (rip, 0, 20);
        size_t tot = 20 + (size_t)n;
        rip[0] = 0x45;
        rip[2] = (uint8_t)(tot >> 8);
        rip[3] = (uint8_t)(tot & 0xFF);
        rip[8] = 64;
        rip[9] = 1;
        memcpy (rip + 12, &from_be, 4);
        memcpy (rip + 16, &match->client_ip_be, 4);
        uint16_t ipcs = ipv4_checksum (rip, 20);
        rip[10] = (uint8_t)(ipcs >> 8);
        rip[11] = (uint8_t)(ipcs & 0xFF);

        uint8_t *ricmp = rip + 20;
        memcpy (ricmp, buf, (size_t)n);
        memcpy (ricmp + 4, &match->icmp_id_be, 2);
        ricmp[2] = 0;
        ricmp[3] = 0;
        uint16_t iccs = csum_add (0, ricmp, (size_t)n);
        ricmp[2] = (uint8_t)(iccs >> 8);
        ricmp[3] = (uint8_t)(iccs & 0xFF);

        tx_submit (st, pkt, 14 + tot);
    }
}

static void
ensure_icmp6_socket (BridgeState *st)
{
    uint64_t wanted = hev_direct_get_upstream_net ();
    if (st->icmp6_fd >= 0 && st->bound_net6_handle == wanted)
        return;

    if (st->icmp6_fd >= 0) {
        close (st->icmp6_fd);
        st->icmp6_fd = -1;
    }

    int fd = socket (AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMPV6);
    if (fd < 0) {
        BLOGW ("ICMPv6 socket open failed: errno=%d", errno);
        return;
    }
#ifdef ANDROID
    if (wanted != NETWORK_UNSPECIFIED) {
        if (android_setsocknetwork ((net_handle_t)wanted, fd) != 0) {
            BLOGW ("ICMPv6 android_setsocknetwork(%llu) failed: errno=%d",
                   (unsigned long long)wanted, errno);
        }
    }
#endif
    st->icmp6_fd = fd;
    st->bound_net6_handle = wanted;
}

static void
send_icmpv6_ra (BridgeState *st, const uint8_t *dst_mac,
                const uint8_t *dst_ip6)
{
    static const uint8_t all_nodes_mac[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
    static const uint8_t all_nodes_ip6[16] = {
        0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
    };

    uint8_t dns6[2][16];
    size_t dns6_cnt = 0;
    pthread_mutex_lock (&g_dns_mutex);
    dns6_cnt = g_dns6_count > 2 ? 2 : g_dns6_count;
    if (dns6_cnt > 0)
        memcpy (dns6, g_dns6, dns6_cnt * 16u);
    pthread_mutex_unlock (&g_dns_mutex);

    const uint8_t *dmac = dst_mac ? dst_mac : all_nodes_mac;
    const uint8_t *dip6 = dst_ip6 ? dst_ip6 : all_nodes_ip6;

    size_t rdnss_len = (dns6_cnt > 0) ? (8u + 16u * dns6_cnt) : 0u;
    size_t ra_len = 16u + 8u + 8u + 32u + rdnss_len;
    /* Max: 14 Eth + 40 IPv6 + 104 RA */
    uint8_t pkt[14 + 40 + 104];
    memset (pkt, 0, sizeof (pkt));

    memcpy (pkt, dmac, 6);
    memcpy (pkt + 6, st->gw_mac, 6);
    pkt[12] = 0x86;
    pkt[13] = 0xDD;

    uint8_t *ip6 = pkt + 14;
    ip6[0] = 0x60;
    ip6[4] = 0x00;
    ip6[5] = (uint8_t)ra_len;
    ip6[6] = 58;
    ip6[7] = 255;
    memcpy (ip6 + 8, st->gw_ll, 16);
    memcpy (ip6 + 24, dip6, 16);

    uint8_t *ra = ip6 + 40;
    ra[0] = 134; /* Router Advertisement */
    ra[1] = 0;
    ra[4] = 64;  /* Cur Hop Limit */
    ra[5] = 0x00; /* SLAAC */
    ra[6] = 0x07;
    ra[7] = 0x08; /* Router Lifetime = 1800s */

    /* Option 1: Source Link-Layer Address (8 bytes) */
    uint8_t *opt = ra + 16;
    opt[0] = 1;
    opt[1] = 1;
    memcpy (opt + 2, st->gw_mac, 6);
    opt += 8;

    /* Option 5: MTU (8 bytes) */
    opt[0] = 5;
    opt[1] = 1;
    opt[4] = (uint8_t)((LAN_IPV6_MTU >> 24) & 0xFF);
    opt[5] = (uint8_t)((LAN_IPV6_MTU >> 16) & 0xFF);
    opt[6] = (uint8_t)((LAN_IPV6_MTU >> 8) & 0xFF);
    opt[7] = (uint8_t)(LAN_IPV6_MTU & 0xFF);
    opt += 8;

    /* Option 3: Prefix Information fd00:c800::/64 (32 bytes) */
    opt[0] = 3;
    opt[1] = 4;
    opt[2] = 64;
    opt[3] = 0xC0; /* L=1, A=1 */
    opt[4] = 0x00; opt[5] = 0x01; opt[6] = 0x51; opt[7] = 0x80; /* Valid: 86400 */
    opt[8] = 0x00; opt[9] = 0x00; opt[10] = 0x38; opt[11] = 0x40; /* Pref: 14400 */
    memcpy (opt + 16, st->gw_ula, 8);
    opt += 32;

    if (dns6_cnt > 0) {
        /* Option 25: RDNSS */
        opt[0] = 25;
        opt[1] = (uint8_t)(1u + 2u * dns6_cnt);
        opt[4] = 0x00; opt[5] = 0x00; opt[6] = 0x0E; opt[7] = 0x10; /* 3600s */
        for (size_t i = 0; i < dns6_cnt; i++) {
            memcpy (opt + 8u + i * 16u, dns6[i], 16);
        }
    }

    uint16_t cs = icmpv6_checksum (st->gw_ll, dip6, ra, ra_len);
    ra[2] = (uint8_t)(cs >> 8);
    ra[3] = (uint8_t)(cs & 0xFF);

    tx_submit (st, pkt, 14u + 40u + ra_len);
}

static void
handle_icmpv6 (BridgeState *st, const uint8_t *eth_src, const uint8_t *ip6,
               size_t plen)
{
    if (plen < 4)
        return;

    const uint8_t *src = ip6 + 8;
    const uint8_t *dst = ip6 + 24;
    const uint8_t *icmp6 = ip6 + 40;
    uint8_t type = icmp6[0];

    static const uint8_t zeros[16] = { 0 };
    static const uint8_t all_nodes_mac[6] = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
    static const uint8_t all_nodes_ip6[16] = {
        0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1
    };

    if (type == 133) {
        static int ndp_log = 0;
        if (ndp_log < 3) {
            ndp_log++;
            BLOGI ("ICMPv6 RS received from %02x:%02x:%02x:%02x:%02x:%02x",
                   eth_src[0], eth_src[1], eth_src[2], eth_src[3], eth_src[4],
                   eth_src[5]);
        }
        /* Router Solicitation */
        if (memcmp (src, zeros, 16) == 0)
            send_icmpv6_ra (st, NULL, NULL);
        else
            send_icmpv6_ra (st, eth_src, src);
        return;
    }

    if (type == 135 && plen >= 24) {
        /* Neighbor Solicitation */
        const uint8_t *target = icmp6 + 8;
        if (memcmp (target, st->gw_ll, 16) != 0 &&
            memcmp (target, st->gw_ula, 16) != 0)
            return;
        static int ndp_ns_log = 0;
        if (ndp_ns_log < 3) {
            ndp_ns_log++;
            BLOGI ("ICMPv6 NS for gateway from %02x:%02x:%02x:%02x:%02x:%02x",
                   eth_src[0], eth_src[1], eth_src[2], eth_src[3], eth_src[4],
                   eth_src[5]);
        }

        uint8_t pkt[14 + 40 + 32];
        memset (pkt, 0, sizeof (pkt));

        int is_dad = (memcmp (src, zeros, 16) == 0);
        const uint8_t *dmac = is_dad ? all_nodes_mac : eth_src;
        const uint8_t *dip6 = is_dad ? all_nodes_ip6 : src;

        memcpy (pkt, dmac, 6);
        memcpy (pkt + 6, st->gw_mac, 6);
        pkt[12] = 0x86;
        pkt[13] = 0xDD;

        uint8_t *rip6 = pkt + 14;
        rip6[0] = 0x60;
        rip6[4] = 0x00;
        rip6[5] = 32;
        rip6[6] = 58;
        rip6[7] = 255;
        memcpy (rip6 + 8, target, 16);
        memcpy (rip6 + 24, dip6, 16);

        uint8_t *na = rip6 + 40;
        na[0] = 136; /* Neighbor Advertisement */
        na[1] = 0;
        na[4] = is_dad ? 0xA0 : 0xE0; /* R=1, S=(!dad), O=1 */
        memcpy (na + 8, target, 16);
        na[24] = 2; /* Target Link-Layer Address */
        na[25] = 1;
        memcpy (na + 26, st->gw_mac, 6);

        uint16_t cs = icmpv6_checksum (target, dip6, na, 32);
        na[2] = (uint8_t)(cs >> 8);
        na[3] = (uint8_t)(cs & 0xFF);

        tx_submit (st, pkt, sizeof (pkt));
        return;
    }

    if (type == 136 && plen >= 24) {
        ndp6_learn (st, icmp6 + 8, eth_src);
        return;
    }

    if (type == 128 && icmp6[1] == 0 && plen >= 8) {
        /* Echo Request */
        if (memcmp (dst, st->gw_ll, 16) == 0 ||
            memcmp (dst, st->gw_ula, 16) == 0) {
            if (14 + 40 + plen > MAX_ETH_FRAME)
                return;
            uint8_t pkt[MAX_ETH_FRAME];
            memcpy (pkt, eth_src, 6);
            memcpy (pkt + 6, st->gw_mac, 6);
            pkt[12] = 0x86;
            pkt[13] = 0xDD;

            uint8_t *rip6 = pkt + 14;
            memset (rip6, 0, 40);
            rip6[0] = 0x60;
            rip6[4] = (uint8_t)(plen >> 8);
            rip6[5] = (uint8_t)(plen & 0xFF);
            rip6[6] = 58;
            rip6[7] = 64;
            memcpy (rip6 + 8, dst, 16);
            memcpy (rip6 + 24, src, 16);

            uint8_t *ricmp6 = rip6 + 40;
            memcpy (ricmp6, icmp6, plen);
            ricmp6[0] = 129; /* Echo Reply */
            ricmp6[2] = 0;
            ricmp6[3] = 0;
            uint16_t cs = icmpv6_checksum (dst, src, ricmp6, plen);
            ricmp6[2] = (uint8_t)(cs >> 8);
            ricmp6[3] = (uint8_t)(cs & 0xFF);

            tx_submit (st, pkt, 14 + 40 + plen);
            return;
        }

        if (dst[0] == 0xFF ||
            (dst[0] == 0xFE && (dst[1] & 0xC0) == 0x80))
            return;

        ensure_icmp6_socket (st);
        if (st->icmp6_fd < 0)
            return;

        int slot = st->icmp6_ring_next;
        st->icmp6_ring_next = (slot + 1) % ICMP_RING_SIZE;
        st->icmp6_ring[slot].valid = 1;
        memcpy (st->icmp6_ring[slot].dst_ip6, dst, 16);
        memcpy (&st->icmp6_ring[slot].icmp_id_be, icmp6 + 4, 2);
        memcpy (&st->icmp6_ring[slot].icmp_seq_be, icmp6 + 6, 2);
        memcpy (st->icmp6_ring[slot].client_ip6, src, 16);
        memcpy (st->icmp6_ring[slot].client_mac, eth_src, 6);
        st->icmp6_ring[slot].ts_ms = now_ms ();

        struct sockaddr_in6 da6;
        memset (&da6, 0, sizeof (da6));
        da6.sin6_family = AF_INET6;
        memcpy (&da6.sin6_addr, dst, 16);
        sendto (st->icmp6_fd, icmp6, plen, 0, (struct sockaddr *)&da6,
                sizeof (da6));
    }
}

static void
drain_icmp6_replies (BridgeState *st)
{
    uint8_t buf[2048];
    struct sockaddr_in6 from6;
    socklen_t flen = sizeof (from6);

    for (;;) {
        ssize_t n = recvfrom (st->icmp6_fd, buf, sizeof (buf), MSG_DONTWAIT,
                              (struct sockaddr *)&from6, &flen);
        if (n <= 0)
            break;
        if (n < 8 || buf[0] != 129)
            continue;

        uint16_t seq_be;
        memcpy (&seq_be, buf + 6, 2);

        Icmp6MapEntry *match = NULL;
        int i;
        for (i = 0; i < ICMP_RING_SIZE; i++) {
            int idx = (st->icmp6_ring_next - 1 - i + ICMP_RING_SIZE) % ICMP_RING_SIZE;
            Icmp6MapEntry *e = &st->icmp6_ring[idx];
            if (e->valid &&
                memcmp (e->dst_ip6, &from6.sin6_addr, 16) == 0 &&
                e->icmp_seq_be == seq_be) {
                match = e;
                break;
            }
        }
        if (!match)
            continue;

        if (14 + 40 + (size_t)n > MAX_ETH_FRAME)
            continue;

        uint8_t pkt[MAX_ETH_FRAME];
        memcpy (pkt, match->client_mac, 6);
        memcpy (pkt + 6, st->gw_mac, 6);
        pkt[12] = 0x86;
        pkt[13] = 0xDD;

        uint8_t *rip6 = pkt + 14;
        memset (rip6, 0, 40);
        rip6[0] = 0x60;
        rip6[4] = (uint8_t)((size_t)n >> 8);
        rip6[5] = (uint8_t)((size_t)n & 0xFF);
        rip6[6] = 58;
        rip6[7] = 64;
        memcpy (rip6 + 8, match->dst_ip6, 16);
        memcpy (rip6 + 24, match->client_ip6, 16);

        uint8_t *ricmp6 = rip6 + 40;
        memcpy (ricmp6, buf, (size_t)n);
        memcpy (ricmp6 + 4, &match->icmp_id_be, 2);
        ricmp6[2] = 0;
        ricmp6[3] = 0;
        uint16_t cs = icmpv6_checksum (match->dst_ip6, match->client_ip6,
                                       ricmp6, (size_t)n);
        ricmp6[2] = (uint8_t)(cs >> 8);
        ricmp6[3] = (uint8_t)(cs & 0xFF);

        tx_submit (st, pkt, 14 + 40 + (size_t)n);
    }
}

/* Walk IPv6 extension headers (bounded) and return the TCP destination port,
 * or -1 when the transport header isn't a directly-parseable TCP segment.
 * Handles Hop-by-Hop (0), Routing (43), Fragment (44), Dest-Options (60) and
 * AH (51) so the speedtest prefilter doesn't assume a bare 40-byte header. */
static int
ipv6_tcp_dport (const uint8_t *ip6, size_t plen, uint16_t *dport)
{
    uint8_t nh = ip6[6];
    size_t off = 40; /* absolute offset into the IPv6 packet */
    size_t end = 40 + plen; /* first byte past the packet's payload */
    int i;

    for (i = 0; i < 8; i++) {
        if (nh == 6) { /* TCP */
            if (end < off + 20)
                return -1;
            *dport = (uint16_t)((ip6[off + 2] << 8) | ip6[off + 3]);
            return 0;
        }
        if (nh == 44) { /* fragment header: fixed 8 bytes */
            if (end < off + 8)
                return -1;
            /* only the first fragment carries the transport header */
            uint16_t frag_field =
                (uint16_t)((ip6[off + 2] << 8) | ip6[off + 3]);
            if ((frag_field & 0xFFF8u) != 0)
                return -1;
            nh = ip6[off];
            off += 8;
        } else if (nh == 0 || nh == 43 || nh == 60) {
            /* HBH / Routing / Dest-Options: (HdrExtLen + 1) * 8 bytes */
            if (end < off + 8)
                return -1;
            size_t hlen = ((size_t)(ip6[off + 1]) + 1) * 8;
            if (end < off + hlen)
                return -1;
            nh = ip6[off];
            off += hlen;
        } else if (nh == 51) { /* AH: (Payload Len + 2) * 4 bytes */
            if (end < off + 12)
                return -1;
            size_t hlen = ((size_t)(ip6[off + 1]) + 2) * 4;
            if (end < off + hlen)
                return -1;
            nh = ip6[off];
            off += hlen;
        } else {
            return -1;
        }
    }
    return -1;
}

static void
handle_rx_frame (BridgeState *st, const uint8_t *frame, size_t len)
{
    if (len < 14)
        return;

    atomic_fetch_add_explicit (&g_rx_pkts, 1, memory_order_relaxed);
    atomic_fetch_add_explicit (&g_rx_bytes, len, memory_order_relaxed);

    uint16_t etype = (uint16_t)((frame[12] << 8) | frame[13]);
    if (etype == 0x0806) {
        handle_arp (st, frame, len);
        return;
    }
    if (etype == 0x86DD) {
        const uint8_t *ip6 = frame + 14;
        size_t avail = len - 14;
        if (avail < 40 || (ip6[0] >> 4) != 6)
            return;
        uint16_t plen = (uint16_t)((ip6[4] << 8) | ip6[5]);
        if (40u + plen > avail)
            return;

        ndp6_learn (st, ip6 + 8, frame + 6);

        uint8_t next_hdr = ip6[6];
        if (next_hdr == 58) {
            handle_icmpv6 (st, frame + 6, ip6, plen);
            return;
        }

        const uint8_t *dst6 = ip6 + 24;
        int is_speedtest6 = 0;
        if (next_hdr == 6 || next_hdr == 0 || next_hdr == 43 ||
            next_hdr == 44 || next_hdr == 51 || next_hdr == 60) {
            uint16_t dport = 0;
            if (ipv6_tcp_dport (ip6, plen, &dport) == 0)
                is_speedtest6 = eth_speedtest_is_target_v6 (dst6, dport);
        }
        if (dst6[0] == 0xFF ||
            (dst6[0] == 0xFE && (dst6[1] & 0xC0) == 0x80) ||
            memcmp (dst6, st->gw_ll, 16) == 0 ||
            (!is_speedtest6 && memcmp (dst6, st->gw_ula, 16) == 0))
            return;

        send (st->bridge_fd, ip6, 40u + plen, MSG_DONTWAIT);
        return;
    }
    if (etype != 0x0800)
        return;

    const uint8_t *ip = frame + 14;
    size_t avail = len - 14;
    if (avail < 20 || (ip[0] >> 4) != 4)
        return;

    size_t ihl = (size_t)(ip[0] & 0x0Fu) * 4u;
    uint16_t tot_len = (uint16_t)((ip[2] << 8) | ip[3]);
    if (ihl < 20 || tot_len < ihl || tot_len > avail)
        return;

    uint32_t src_ip_be, dst_ip_be;
    memcpy (&src_ip_be, ip + 12, 4);
    memcpy (&dst_ip_be, ip + 16, 4);
    uint8_t proto = ip[9];

    arp_learn (st, src_ip_be, frame + 6);

    if (proto == 17 && tot_len >= ihl + 8) {
        const uint8_t *udp = ip + ihl;
        uint16_t sport = (uint16_t)((udp[0] << 8) | udp[1]);
        uint16_t dport = (uint16_t)((udp[2] << 8) | udp[3]);
        if (sport == 68 && dport == 67) {
            handle_dhcp (st, frame + 6, udp + 8, tot_len - ihl - 8);
            return;
        }
    }

    if (proto == 1) {
        handle_icmp_request (st, frame + 6, ip, tot_len, ihl);
        return;
    }

    uint32_t dst_h = ntohl (dst_ip_be);
    int is_speedtest4 = 0;
    if (proto == 6 && tot_len >= ihl + 20) {
        uint16_t dport = (uint16_t)((ip[ihl + 2] << 8) | ip[ihl + 3]);
        is_speedtest4 = eth_speedtest_is_target_v4 (dst_ip_be, dport);
    }
    if ((dst_h & 0xF0000000u) == 0xE0000000u || dst_ip_be == 0xFFFFFFFFu ||
        (!is_speedtest4 && dst_ip_be == st->gw_ip_be) ||
        ((dst_h & NET_MASK_HOST) == (GW_IP_HOST & NET_MASK_HOST) &&
         (dst_h & 0xFFu) == 0xFFu)) {
        return;
    }

    static int fwd_in_log = 0;
    ssize_t sret = send (st->bridge_fd, ip, tot_len, MSG_DONTWAIT);
    if (fwd_in_log < 5) {
        fwd_in_log++;
        BLOGI ("bridge_fd TX -> tun: proto=%u len=%u ret=%zd errno=%d",
               proto, tot_len, sret, sret < 0 ? errno : 0);
    }
}

static void
handle_r8152_rx_urb (BridgeState *st, const uint8_t *buf, size_t actual_len)
{
    size_t off = 0;
    while (off + R8152_RX_DESC_LEN <= actual_len) {
        uint32_t opts1;
        memcpy (&opts1, buf + off, 4);
        size_t pkt_len = (size_t)(opts1 & 0x7FFFu);
        if (pkt_len < 18 || off + R8152_RX_DESC_LEN + pkt_len > actual_len)
            break;
        handle_rx_frame (st, buf + off + R8152_RX_DESC_LEN, pkt_len - 4);
        off += (R8152_RX_DESC_LEN + pkt_len + 7u) & ~7u;
    }
}

static void *
bridge_thread_fn (void *arg)
{
    BridgeState *st = (BridgeState *)arg;
    int i;
    int disconnected = 0;

    BLOGI ("Bridge thread started (mode=%d usb_fd=%d ep_in=0x%02x ep_out=0x%02x mps=%d)",
           st->proto_mode, st->usb_fd, st->ep_in, st->ep_out,
           st->max_pkt_size);

    if (st->proto_mode != ETH_MODE_R8152) {
        unsigned int ep_in_u = (unsigned int)st->ep_in;
        unsigned int ep_out_u = (unsigned int)st->ep_out;
        int r_in = ioctl (st->usb_fd, USBDEVFS_CLEAR_HALT, &ep_in_u);
        int r_out = ioctl (st->usb_fd, USBDEVFS_CLEAR_HALT, &ep_out_u);
        BLOGI ("USBDEVFS_CLEAR_HALT ep_in=0x%02x (rc=%d errno=%d) ep_out=0x%02x (rc=%d errno=%d)",
               ep_in_u, r_in, r_in < 0 ? errno : 0, ep_out_u, r_out, r_out < 0 ? errno : 0);
    }

    for (i = 0; i < NUM_RX_URBS; i++) {
        memset (&st->rx_urbs[i], 0, sizeof (struct usbdevfs_urb));
        st->rx_urbs[i].type = USBDEVFS_URB_TYPE_BULK;
        st->rx_urbs[i].endpoint = (unsigned char)st->ep_in;
        st->rx_urbs[i].buffer = st->rx_bufs[i];
        st->rx_urbs[i].buffer_length = RX_BUF_SIZE;
        st->rx_urbs[i].usercontext = (void *)(uintptr_t)i;
        if (ioctl (st->usb_fd, USBDEVFS_SUBMITURB, &st->rx_urbs[i]) < 0) {
            BLOGE ("Initial RX submit %d failed: errno=%d", i, errno);
            disconnected = 1;
            break;
        }
        st->rx_in_flight[i] = 1;
    }

    ensure_icmp_socket (st);
    ensure_icmp6_socket (st);
    send_icmpv6_ra (st, NULL, NULL);
    st->last_ra_ms = now_ms ();
    st->ra_burst_count = 1;
    uint32_t seen_dns_gen = atomic_load_explicit (&g_dns_gen, memory_order_acquire);

    while (!disconnected) {
        ensure_icmp_socket (st);
        ensure_icmp6_socket (st);

        uint32_t cur_dns_gen = atomic_load_explicit (&g_dns_gen, memory_order_acquire);
        uint64_t now = now_ms ();
        uint64_t ra_wait = (st->ra_burst_count == 1) ? 500 :
                           (st->ra_burst_count == 2) ? 1500 : RA_INTERVAL_MS;
        if (cur_dns_gen != seen_dns_gen || now - st->last_ra_ms >= ra_wait) {
            seen_dns_gen = cur_dns_gen;
            send_icmpv6_ra (st, NULL, NULL);
            st->last_ra_ms = now;
            if (st->ra_burst_count < 3)
                st->ra_burst_count++;
        }

        struct pollfd pfds[5];
        pfds[0].fd = st->usb_fd;
        pfds[0].events = POLLOUT;
        pfds[0].revents = 0;

        pfds[1].fd = st->bridge_fd;
        pfds[1].events = (st->tx_active < NUM_TX_URBS) ? POLLIN : 0;
        pfds[1].revents = 0;

        pfds[2].fd = st->icmp_fd;
        pfds[2].events = (st->icmp_fd >= 0) ? POLLIN : 0;
        pfds[2].revents = 0;

        pfds[3].fd = st->stop_efd;
        pfds[3].events = POLLIN;
        pfds[3].revents = 0;

        pfds[4].fd = st->icmp6_fd;
        pfds[4].events = (st->icmp6_fd >= 0) ? POLLIN : 0;
        pfds[4].revents = 0;

        int poll_ms = (st->ra_burst_count < 3) ? 500 : 1000;
        int pr = poll (pfds, 5, poll_ms);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        if (pfds[3].revents & POLLIN) {
            uint64_t val;
            read (st->stop_efd, &val, sizeof (val));
            break;
        }

        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            BLOGI ("USB fd hangup/error revents=0x%x", pfds[0].revents);
            disconnected = 1;
            break;
        }

        if (pfds[0].revents & POLLOUT) {
            for (;;) {
                struct usbdevfs_urb *reaped = NULL;
                int rr = ioctl (st->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr < 0) {
                    if (errno == EAGAIN)
                        break;
                    if (errno == ENODEV || errno == ESHUTDOWN)
                        disconnected = 1;
                    break;
                }
                if (!reaped)
                    break;

                uintptr_t tag = (uintptr_t)reaped->usercontext;
                if (tag < NUM_RX_URBS) {
                    int idx = (int)tag;
                    st->rx_in_flight[idx] = 0;
                    if (reaped->status == 0 && reaped->actual_length >= 14) {
                        static int rx_ok_log = 0;
                        if (rx_ok_log < 2) {
                            rx_ok_log++;
                            BLOGI ("RX URB %d ok actual=%d", idx,
                                   reaped->actual_length);
                        }
                        if (st->proto_mode == ETH_MODE_R8152) {
                            handle_r8152_rx_urb (st, st->rx_bufs[idx],
                                                 (size_t)reaped->actual_length);
                        } else {
                            handle_rx_frame (st, st->rx_bufs[idx],
                                             (size_t)reaped->actual_length);
                        }
                    } else {
                        static int rx_err_log = 0;
                        if (reaped->status != 0 && rx_err_log < 5) {
                            rx_err_log++;
                            BLOGW ("RX URB %d status=%d actual=%d", idx,
                                   reaped->status, reaped->actual_length);
                        }
                        if (reaped->status == -ENODEV ||
                            reaped->status == -ESHUTDOWN) {
                            disconnected = 1;
                            continue;
                        }
                    }
                    reaped->status = 0;
                    reaped->actual_length = 0;
                    if (ioctl (st->usb_fd, USBDEVFS_SUBMITURB, reaped) < 0) {
                        if (errno == ENODEV || errno == ESHUTDOWN)
                            disconnected = 1;
                    } else {
                        st->rx_in_flight[idx] = 1;
                    }
                } else if (tag >= 0x1000u && tag < 0x1000u + NUM_TX_URBS) {
                    int idx = (int)(tag - 0x1000u);
                    if (reaped->status == 0) {
                        static int tx_ok_log = 0;
                        if (tx_ok_log < 2) {
                            tx_ok_log++;
                            BLOGI ("TX URB %d ok actual=%d", idx,
                                   reaped->actual_length);
                        }
                    } else {
                        static int tx_err_log = 0;
                        if (tx_err_log < 5) {
                            tx_err_log++;
                            BLOGW ("TX URB %d status=%d actual=%d", idx,
                                   reaped->status, reaped->actual_length);
                        }
                    }
                    if (st->tx_in_flight[idx]) {
                        st->tx_in_flight[idx] = 0;
                        if (st->tx_active > 0)
                            st->tx_active--;
                    }
                }
            }
        }

        if (disconnected)
            break;

        if (pfds[1].revents & POLLIN) {
            if (st->proto_mode == ETH_MODE_R8152) {
                int eagain_hit = 0;
                while (st->tx_active < NUM_TX_URBS && !eagain_hit) {
                    int slot = -1;
                    for (i = 0; i < NUM_TX_URBS; i++) {
                        if (!st->tx_in_flight[i]) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0)
                        break;

                    uint8_t *buf = st->tx_bufs[slot];
                    size_t off = 0;
                    uint64_t agg_pkts = 0;
                    uint64_t agg_bytes = 0;

                    for (;;) {
                        size_t aligned = (off + 3u) & ~3u;
                        if (aligned + R8152_TX_DESC_LEN + 14u + 1504u >
                            TX_BUF_SIZE)
                            break;

                        uint8_t *eth_dst = buf + aligned + R8152_TX_DESC_LEN;
                        ssize_t n = recv (st->bridge_fd, eth_dst + 14u, 1504u,
                                          MSG_DONTWAIT);
                        if (n <= 0) {
                            eagain_hit = 1;
                            break;
                        }
                        if (n < 20)
                            continue;

                        uint8_t ip_ver = eth_dst[14] >> 4;
                        uint8_t dst_mac[6];
                        if (ip_ver == 4) {
                            static int fwd_out_log = 0;
                            if (fwd_out_log < 5) {
                                fwd_out_log++;
                                BLOGI ("bridge_fd RX <- tun: proto=%u len=%zd",
                                       eth_dst[14 + 9], n);
                            }
                            uint32_t dst_ip_be;
                            memcpy (&dst_ip_be, eth_dst + 14 + 16, 4);
                            if (arp_lookup (st, dst_ip_be, dst_mac) < 0)
                                continue;
                            eth_dst[12] = 0x08;
                            eth_dst[13] = 0x00;
                        } else if (ip_ver == 6 && n >= 40) {
                            if (ndp6_lookup (st, eth_dst + 14 + 24, dst_mac) < 0)
                                continue;
                            eth_dst[12] = 0x86;
                            eth_dst[13] = 0xDD;
                        } else {
                            continue;
                        }

                        memcpy (eth_dst, dst_mac, 6);
                        memcpy (eth_dst + 6, st->gw_mac, 6);

                        size_t eth_len = 14u + (size_t)n;
                        uint32_t opts1 =
                            (uint32_t)eth_len | (1u << 31) | (1u << 30);
                        uint32_t opts2 = 0;
                        memcpy (buf + aligned, &opts1, 4);
                        memcpy (buf + aligned + 4, &opts2, 4);

                        off = aligned + R8152_TX_DESC_LEN + eth_len;
                        agg_pkts++;
                        agg_bytes += eth_len;
                    }

                    if (agg_pkts > 0) {
                        memset (&st->tx_urbs[slot], 0,
                                sizeof (struct usbdevfs_urb));
                        st->tx_urbs[slot].type = USBDEVFS_URB_TYPE_BULK;
                        st->tx_urbs[slot].endpoint = (unsigned char)st->ep_out;
                        st->tx_urbs[slot].buffer = buf;
                        st->tx_urbs[slot].buffer_length = (int)off;
                        if (st->max_pkt_size > 0 &&
                            (off % (size_t)st->max_pkt_size) == 0)
                            st->tx_urbs[slot].flags = USBDEVFS_URB_ZERO_PACKET;
                        st->tx_urbs[slot].usercontext =
                            (void *)(uintptr_t)(0x1000u + (unsigned)slot);

                        if (ioctl (st->usb_fd, USBDEVFS_SUBMITURB,
                                   &st->tx_urbs[slot]) < 0) {
                            if (errno != ENODEV && errno != ESHUTDOWN)
                                BLOGW ("TX agg submit URB failed: errno=%d",
                                       errno);
                            break;
                        }
                        st->tx_in_flight[slot] = 1;
                        st->tx_active++;
                        atomic_fetch_add_explicit (&g_tx_pkts, agg_pkts,
                                                   memory_order_relaxed);
                        atomic_fetch_add_explicit (&g_tx_bytes, agg_bytes,
                                                   memory_order_relaxed);
                    }
                }
            } else {
                while (st->tx_active < NUM_TX_URBS) {
                    uint8_t frame[14 + 1504];
                    ssize_t n = recv (st->bridge_fd, frame + 14,
                                      sizeof (frame) - 14, MSG_DONTWAIT);
                    if (n <= 0)
                        break;
                    if (n < 20)
                        continue;
                    uint8_t ip_ver = frame[14] >> 4;
                    uint8_t dst_mac[6];
                    if (ip_ver == 4) {
                        static int fwd_out_log = 0;
                        if (fwd_out_log < 5) {
                            fwd_out_log++;
                            BLOGI ("bridge_fd RX <- tun: proto=%u len=%zd",
                                   frame[14 + 9], n);
                        }
                        uint32_t dst_ip_be;
                        memcpy (&dst_ip_be, frame + 14 + 16, 4);
                        if (arp_lookup (st, dst_ip_be, dst_mac) < 0)
                            continue;
                        frame[12] = 0x08;
                        frame[13] = 0x00;
                    } else if (ip_ver == 6 && n >= 40) {
                        if (ndp6_lookup (st, frame + 14 + 24, dst_mac) < 0)
                            continue;
                        frame[12] = 0x86;
                        frame[13] = 0xDD;
                    } else {
                        continue;
                    }
                    memcpy (frame, dst_mac, 6);
                    memcpy (frame + 6, st->gw_mac, 6);
                    tx_submit (st, frame, 14 + (size_t)n);
                }
            }
        }

        if (st->icmp_fd >= 0 && (pfds[2].revents & POLLIN)) {
            drain_icmp_replies (st);
        }

        if (st->icmp6_fd >= 0 && (pfds[4].revents & POLLIN)) {
            drain_icmp6_replies (st);
        }
    }

    for (i = 0; i < NUM_RX_URBS; i++) {
        if (st->rx_in_flight[i])
            ioctl (st->usb_fd, USBDEVFS_DISCARDURB, &st->rx_urbs[i]);
    }
    for (i = 0; i < NUM_TX_URBS; i++) {
        if (st->tx_in_flight[i])
            ioctl (st->usb_fd, USBDEVFS_DISCARDURB, &st->tx_urbs[i]);
    }
    for (i = 0; i < (NUM_RX_URBS + NUM_TX_URBS) * 2; i++) {
        struct usbdevfs_urb *reaped = NULL;
        if (ioctl (st->usb_fd, USBDEVFS_REAPURBNDELAY, &reaped) < 0)
            break;
    }

    if (st->proto_mode == ETH_MODE_R8152 && !disconnected) {
        r8152_usb_disable (st->usb_fd, st->r8152_ver);
    }

    if (st->icmp_fd >= 0) {
        close (st->icmp_fd);
        st->icmp_fd = -1;
    }

    if (st->icmp6_fd >= 0) {
        close (st->icmp6_fd);
        st->icmp6_fd = -1;
    }

    BLOGI ("Bridge thread exited");
    free (st);
    return NULL;
}

int
eth_bridge_start (int usb_fd, int bridge_fd, int ep_in, int ep_out,
                  int max_pkt_size, int proto_mode, const uint8_t gw_mac[6])
{
    if (g_running)
        return -1;

    BridgeState *st = calloc (1, sizeof (BridgeState));
    if (!st)
        return -1;

    int efd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (efd < 0) {
        free (st);
        return -1;
    }

    st->usb_fd = usb_fd;
    st->bridge_fd = bridge_fd;
    st->stop_efd = efd;
    st->ep_in = ep_in;
    st->ep_out = ep_out;
    st->max_pkt_size = max_pkt_size > 0 ? max_pkt_size : 512;
    atomic_store_explicit (&g_max_pkt_size, st->max_pkt_size,
                           memory_order_release);
    st->proto_mode = proto_mode;
    memcpy (st->gw_mac, gw_mac, 6);
    st->gw_ip_be = htonl (GW_IP_HOST);
    st->mask_be = htonl (NET_MASK_HOST);
    st->last_client_idx = -1;
    st->icmp_fd = -1;
    st->icmp6_fd = -1;

    if (proto_mode == ETH_MODE_R8152) {
        if (r8152_usb_init (usb_fd, st->ep_in, st->ep_out, st->max_pkt_size,
                            st->gw_mac, &st->r8152_ver) < 0) {
            close (efd);
            free (st);
            return -1;
        }
    }
    init_gw_ipv6 (st);

    pthread_mutex_lock (&g_info_mutex);
    memcpy (g_gw_mac, st->gw_mac, 6);
    snprintf (g_client_info, sizeof (g_client_info), "Waiting for DHCP");
    pthread_mutex_unlock (&g_info_mutex);

    atomic_store_explicit (&g_rx_pkts, 0, memory_order_relaxed);
    atomic_store_explicit (&g_rx_bytes, 0, memory_order_relaxed);
    atomic_store_explicit (&g_tx_pkts, 0, memory_order_relaxed);
    atomic_store_explicit (&g_tx_bytes, 0, memory_order_relaxed);

    g_stop_efd = efd;
    if (pthread_create (&g_thread, NULL, bridge_thread_fn, st) != 0) {
        close (efd);
        g_stop_efd = -1;
        free (st);
        return -1;
    }

    g_running = 1;
    return 0;
}

void
eth_bridge_stop (void)
{
    if (!g_running)
        return;

    if (g_stop_efd >= 0) {
        uint64_t val = 1;
        write (g_stop_efd, &val, sizeof (val));
    }
    pthread_join (g_thread, NULL);
    if (g_stop_efd >= 0) {
        close (g_stop_efd);
        g_stop_efd = -1;
    }
    g_running = 0;
}

void
eth_bridge_get_stats (uint64_t *rx_pkts, uint64_t *rx_bytes,
                      uint64_t *tx_pkts, uint64_t *tx_bytes)
{
    if (rx_pkts)
        *rx_pkts = atomic_load_explicit (&g_rx_pkts, memory_order_relaxed);
    if (rx_bytes)
        *rx_bytes = atomic_load_explicit (&g_rx_bytes, memory_order_relaxed);
    if (tx_pkts)
        *tx_pkts = atomic_load_explicit (&g_tx_pkts, memory_order_relaxed);
    if (tx_bytes)
        *tx_bytes = atomic_load_explicit (&g_tx_bytes, memory_order_relaxed);
}

void
eth_bridge_get_client_info (char *out, size_t out_len)
{
    if (!out || out_len == 0)
        return;
    pthread_mutex_lock (&g_info_mutex);
    snprintf (out, out_len, "%s", g_client_info);
    pthread_mutex_unlock (&g_info_mutex);
}

void
eth_bridge_get_gw_mac (uint8_t mac_out[6])
{
    if (!mac_out)
        return;
    pthread_mutex_lock (&g_info_mutex);
    memcpy (mac_out, g_gw_mac, 6);
    pthread_mutex_unlock (&g_info_mutex);
}

int
eth_bridge_get_max_pkt_size (void)
{
    return atomic_load_explicit (&g_max_pkt_size, memory_order_acquire);
}

void
eth_bridge_set_dns (const uint32_t *dns4_be, size_t count4,
                    const uint8_t (*dns6)[16], size_t count6)
{
    static const uint8_t def6[2][16] = {
        { 0x26, 0x06, 0x47, 0x00, 0x47, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0x11, 0x11 },
        { 0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88 }
    };

    pthread_mutex_lock (&g_dns_mutex);
    if (dns4_be && count4 > 0) {
        g_dns4_count = count4 > 2 ? 2 : count4;
        memcpy (g_dns4_be, dns4_be, g_dns4_count * sizeof (uint32_t));
    } else {
        g_dns4_be[0] = htonl (0x01010101u);
        g_dns4_be[1] = htonl (0x08080808u);
        g_dns4_count = 2;
    }

    if (dns6 && count6 > 0) {
        g_dns6_count = count6 > 2 ? 2 : count6;
        memcpy (g_dns6, dns6, g_dns6_count * 16u);
    } else {
        memcpy (g_dns6, def6, sizeof (def6));
        g_dns6_count = 2;
    }

    char v4_str[INET_ADDRSTRLEN] = "-";
    char v6_str[INET6_ADDRSTRLEN] = "-";
    if (g_dns4_count > 0)
        inet_ntop (AF_INET, &g_dns4_be[0], v4_str, sizeof (v4_str));
    if (g_dns6_count > 0)
        inet_ntop (AF_INET6, g_dns6[0], v6_str, sizeof (v6_str));
    BLOGI ("Upstream DNS updated: v4_cnt=%zu (%s) v6_cnt=%zu (%s)",
           g_dns4_count, v4_str, g_dns6_count, v6_str);
    pthread_mutex_unlock (&g_dns_mutex);

    atomic_fetch_add_explicit (&g_dns_gen, 1u, memory_order_release);
}
