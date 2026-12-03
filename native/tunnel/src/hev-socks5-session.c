/*
 ============================================================================
 Name        : hev-socks5-session.c
 Author      : hev <r@hev.cc>
 Copyright   : Copyright (c) 2017 - 2023 hev
 Description : Socks5 Session (patched for direct connect + net binding)
 ============================================================================
 */

#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#ifdef ANDROID
#include <android/multinetwork.h>
#endif

#include <lwip/udp.h>

#include <hev-task.h>
#include <hev-task-io.h>
#include <hev-task-io-socket.h>
#include <hev-task-mutex.h>
#include <hev-memory-allocator.h>
#include <hev-socks5-misc.h>

#include "hev-logger.h"
#include "hev-config.h"
#include "hev-compiler.h"
#include "hev-socks5-client.h"
#include "hev-socks5-session-udp.h"
#include "hev-socks5-tunnel.h"
#include "eth-speedtest.h"

#include "hev-socks5-session.h"

/* Duplicated from hev-socks5-session-udp.c (not in header) */
typedef struct _HevSocks5UDPFrame HevSocks5UDPFrame;
struct _HevSocks5UDPFrame
{
    HevListNode node;
    HevSocks5Addr addr;
    struct pbuf *data;
};

static _Atomic uint64_t g_upstream_net_handle = 0;

void
hev_direct_set_upstream_net (uint64_t handle)
{
    atomic_store_explicit (&g_upstream_net_handle, handle, memory_order_release);
}

uint64_t
hev_direct_get_upstream_net (void)
{
    return atomic_load_explicit (&g_upstream_net_handle, memory_order_acquire);
}

static void
bind_upstream_network (int fd)
{
#ifdef ANDROID
    uint64_t h = hev_direct_get_upstream_net ();
    if (h != NETWORK_UNSPECIFIED) {
        if (android_setsocknetwork ((net_handle_t)h, fd) != 0) {
            LOG_W ("android_setsocknetwork(%llu, %d) failed: errno=%d",
                   (unsigned long long)h, fd, errno);
        }
    }
#else
    (void)fd;
#endif
}

static int
session_task_io_yielder (HevTaskYieldType type, void *data)
{
    HevSocks5Session *self = data;
    HevListNode *node;
    int res;

    res = hev_socks5_task_io_yielder (type, data);
    node = hev_socks5_session_get_node (self);
    hev_socks5_tunnel_update_session (node);

    return res;
}

static void
set_mark (int fd)
{
    HevConfigServer *srv = hev_config_get_socks5_server ();
    if (srv && srv->mark) {
        unsigned int mark = srv->mark;
        setsockopt (fd, SOL_SOCKET, SO_MARK, &mark, sizeof (mark));
    }
}

static int
addr_to_sockaddr (HevSocks5Addr *addr, struct sockaddr_in6 *sa6,
                  struct sockaddr_in *sa4, struct sockaddr **out,
                  socklen_t *len)
{
    if (addr->atype == 1) {
        memset (sa4, 0, sizeof (*sa4));
        sa4->sin_family = AF_INET;
        memcpy (&sa4->sin_addr, addr->ipv4.addr, 4);
        sa4->sin_port = addr->ipv4.port;
        *out = (struct sockaddr *)sa4;
        *len = sizeof (*sa4);
        return AF_INET;
    } else if (addr->atype == 4) {
        memset (sa6, 0, sizeof (*sa6));
        sa6->sin6_family = AF_INET6;
        memcpy (&sa6->sin6_addr, addr->ipv6.addr, 16);
        sa6->sin6_port = addr->ipv6.port;
        *out = (struct sockaddr *)sa6;
        *len = sizeof (*sa6);
        return AF_INET6;
    }
    return -1;
}

/* ── Direct TCP connect ─────────────────────────────────────── */

static void
session_run_tcp (HevSocks5Session *self)
{
    HevSocks5SessionIface *iface;
    HevSocks5ClientClass *klass;
    HevSocks5Addr *addr;
    struct sockaddr_in6 sa6;
    struct sockaddr_in sa4;
    struct sockaddr *sap;
    socklen_t salen;
    int fd, res, af;
    int one = 1;
    int timeout;

    klass = HEV_OBJECT_GET_CLASS (self);
    addr = klass->get_upstream_addr (HEV_SOCKS5_CLIENT (self));
    if (!addr) {
        LOG_I ("%p tcp: no upstream addr", self);
        return;
    }

    af = addr_to_sockaddr (addr, &sa6, &sa4, &sap, &salen);
    hev_free (addr);
    if (af < 0)
        return;

    uint16_t dport = (af == AF_INET) ? ntohs (sa4.sin_port)
                                     : ntohs (sa6.sin6_port);
    int is_speedtest =
        (af == AF_INET &&
         eth_speedtest_is_target_v4 (sa4.sin_addr.s_addr, dport)) ||
        (af == AF_INET6 &&
         eth_speedtest_is_target_v6 ((const uint8_t *)&sa6.sin6_addr, dport));
    if (is_speedtest) {
        fd = eth_speedtest_open_session (dport);
        if (fd < 0)
            return;
        hev_task_add_fd (hev_task_self (), fd, POLLIN | POLLOUT);
        timeout = hev_config_get_misc_tcp_read_write_timeout ();
        if (timeout > 0)
            hev_socks5_set_timeout (HEV_SOCKS5 (self), timeout);
        HEV_SOCKS5 (self)->fd = fd;
        iface = HEV_OBJECT_GET_IFACE (self, HEV_SOCKS5_SESSION_TYPE);
        iface->splicer (self);
        return;
    }

    fd = hev_task_io_socket_socket (af, SOCK_STREAM, 0);
    if (fd < 0)
        return;

    set_mark (fd);
    bind_upstream_network (fd);
    hev_task_add_fd (hev_task_self (), fd, POLLIN | POLLOUT);
    setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));

    timeout = hev_config_get_misc_connect_timeout ();
    if (timeout > 0)
        hev_socks5_set_timeout (HEV_SOCKS5 (self), timeout);

    res = hev_task_io_socket_connect (fd, sap, salen,
                                      session_task_io_yielder, self);
    if (res < 0) {
        LOG_I ("%p tcp: connect failed (errno=%d)", self, errno);
        hev_task_del_fd (hev_task_self (), fd);
        close (fd);
        return;
    }

    timeout = hev_config_get_misc_tcp_read_write_timeout ();
    if (timeout > 0)
        hev_socks5_set_timeout (HEV_SOCKS5 (self), timeout);

    HEV_SOCKS5 (self)->fd = fd;
    LOG_D ("%p tcp: connected fd %d", self, fd);

    iface = HEV_OBJECT_GET_IFACE (self, HEV_SOCKS5_SESSION_TYPE);
    iface->splicer (self);
}

/* ── Direct UDP relay ───────────────────────────────────────── */

#define UDP_BUF_SIZE 4096

static void
session_run_udp (HevSocks5Session *self)
{
    HevSocks5SessionUDP *udp = HEV_SOCKS5_SESSION_UDP (self);
    int fd, timeout, is_v6 = 0;
    int running = 1;

    hev_task_mutex_lock (udp->mutex);
    if (udp->pcb && IP_IS_V6 (&udp->pcb->local_ip))
        is_v6 = 1;
    hev_task_mutex_unlock (udp->mutex);

    fd = hev_task_io_socket_socket (is_v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        LOG_E ("%p udp: socket failed (v6=%d)", self, is_v6);
        return;
    }

    set_mark (fd);
    bind_upstream_network (fd);
    hev_task_add_fd (hev_task_self (), fd, POLLIN);

    timeout = hev_config_get_misc_udp_read_write_timeout ();
    if (timeout <= 0)
        timeout = 60000;
    hev_socks5_set_timeout (HEV_SOCKS5 (self), timeout);

    LOG_D ("%p udp: relay started fd %d", self, fd);

    while (running) {
        /* Forward: lwip frames -> real UDP socket */
        while (udp->frames > 0) {
            HevListNode *node = hev_list_first (&udp->frame_list);
            HevSocks5UDPFrame *frame =
                container_of (node, HevSocks5UDPFrame, node);
            struct sockaddr_in6 da6;
            struct sockaddr_in da4;
            struct sockaddr *dap;
            socklen_t dalen;
            int af;

            af = addr_to_sockaddr (&frame->addr, &da6, &da4, &dap, &dalen);
            if (af >= 0) {
                ssize_t sent = sendto (fd, frame->data->payload,
                                       frame->data->len, 0, dap, dalen);
                if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    LOG_D ("%p udp: sendto err=%d", self, errno);
                }
            }

            hev_list_del (&udp->frame_list, node);
            pbuf_free (frame->data);
            hev_free (frame);
            udp->frames--;
        }

        /* Backward: drain all available UDP responses */
        for (;;) {
            char buf[UDP_BUF_SIZE];
            struct sockaddr_in6 from6;
            socklen_t fromlen = sizeof (from6);
            ssize_t n;

            n = recvfrom (fd, buf, sizeof (buf), MSG_DONTWAIT,
                          (struct sockaddr *)&from6, &fromlen);
            if (n > 0) {
                struct pbuf *p = pbuf_alloc (PBUF_TRANSPORT, n, PBUF_RAM);
                if (p) {
                    memcpy (p->payload, buf, n);
                    hev_task_mutex_lock (udp->mutex);
                    if (udp->pcb) {
                        ip_addr_t saddr;
                        uint16_t sport;
                        memset (&saddr, 0, sizeof (saddr));
                        if (udp->addr && udp->port) {
                            ip_2_ip4 (&saddr)->addr = udp->addr;
                            IP_SET_TYPE_VAL (saddr, IPADDR_TYPE_V4);
                            sport = udp->port;
                        } else if (from6.sin6_family == AF_INET) {
                            struct sockaddr_in *f4 =
                                (struct sockaddr_in *)&from6;
                            ip_2_ip4 (&saddr)->addr = f4->sin_addr.s_addr;
                            IP_SET_TYPE_VAL (saddr, IPADDR_TYPE_V4);
                            sport = f4->sin_port;
                        } else {
                            memcpy (ip_2_ip6 (&saddr),
                                    &from6.sin6_addr, 16);
                            IP_SET_TYPE_VAL (saddr, IPADDR_TYPE_V6);
                            ip6_addr_clear_zone (ip_2_ip6 (&saddr));
                            sport = from6.sin6_port;
                        }
                        udp_sendfrom (udp->pcb, p, &saddr, ntohs (sport));
                    }
                    hev_task_mutex_unlock (udp->mutex);
                    pbuf_free (p);
                }
            } else {
                if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                    running = 0;
                }
                break;
            }
        }

        if (!running)
            break;

        hev_socks5_tunnel_update_session (hev_socks5_session_get_node (self));

        if (!udp->frames) {
            if (session_task_io_yielder (HEV_TASK_WAITIO, self) < 0)
                break;
        } else {
            hev_task_yield (HEV_TASK_YIELD);
        }
    }

    hev_task_del_fd (hev_task_self (), fd);
    close (fd);
    LOG_D ("%p udp: relay done", self);
}

/* ── Main entry ─────────────────────────────────────────────── */

void
hev_socks5_session_run (HevSocks5Session *self)
{
    LOG_D ("%p socks5 session run (direct)", self);

    if (HEV_SOCKS5 (self)->type == HEV_SOCKS5_TYPE_TCP) {
        session_run_tcp (self);
    } else {
        session_run_udp (self);
    }
}

void
hev_socks5_session_terminate (HevSocks5Session *self)
{
    HevSocks5SessionIface *iface;

    LOG_D ("%p socks5 session terminate", self);

    iface = HEV_OBJECT_GET_IFACE (self, HEV_SOCKS5_SESSION_TYPE);
    hev_socks5_set_timeout (HEV_SOCKS5 (self), 0);
    hev_task_wakeup (iface->get_task (self));
}

void
hev_socks5_session_set_task (HevSocks5Session *self, HevTask *task)
{
    HevSocks5SessionIface *iface;

    iface = HEV_OBJECT_GET_IFACE (self, HEV_SOCKS5_SESSION_TYPE);
    iface->set_task (self, task);
}

HevListNode *
hev_socks5_session_get_node (HevSocks5Session *self)
{
    HevSocks5SessionIface *iface;

    iface = HEV_OBJECT_GET_IFACE (self, HEV_SOCKS5_SESSION_TYPE);
    return iface->get_node (self);
}

void *
hev_socks5_session_iface (void)
{
    static char type;

    return &type;
}
