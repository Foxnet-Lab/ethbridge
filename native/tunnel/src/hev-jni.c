/*
 ============================================================================
 Name        : hev-jni.c
 Author      : hev <r@hev.cc>
 Copyright   : Copyright (c) 2019 - 2023 hev
 Description : Java Native Interface for EthBridge
 ============================================================================
 */

#ifdef ANDROID

#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "eth-bridge.h"
#include "eth-speedtest.h"
#include "hev-jni.h"
#include "hev-main.h"
#include "hev-socks5-session.h"

#define PKGNAME ngo/xnet/ethbridge
#define CLSNAME EthBridgeNative

#define STR(s) STR_ARG (s)
#define STR_ARG(c) #c
#define N_ELEMENTS(arr) (sizeof (arr) / sizeof ((arr)[0]))

typedef struct
{
    char *path;
    int tun_fd;
} TunnelThreadData;

static int is_working = 0;
static int sock_pair[2] = { -1, -1 };
static pthread_t tunnel_thread;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

static jint native_start (JNIEnv *env, jobject thiz, jstring config_path,
                          jint usb_fd, jint ep_in, jint ep_out,
                          jint max_pkt_size, jint proto_mode, jbyteArray gw_mac,
                          jlong net_handle);
static void native_stop (JNIEnv *env, jobject thiz);
static void native_set_upstream_network (JNIEnv *env, jobject thiz,
                                         jlong net_handle);
static jlongArray native_get_stats (JNIEnv *env, jobject thiz);
static jstring native_get_client_info (JNIEnv *env, jobject thiz);
static jstring native_get_gateway_mac (JNIEnv *env, jobject thiz);
static void native_set_dns_servers (JNIEnv *env, jobject thiz,
                                    jbyteArray dns4_bytes,
                                    jbyteArray dns6_bytes);
static jdoubleArray native_get_speedtest_stats (JNIEnv *env, jobject thiz);

static JNINativeMethod native_methods[] = {
    { "nativeStart", "(Ljava/lang/String;IIIII[BJ)I", (void *)native_start },
    { "nativeStop", "()V", (void *)native_stop },
    { "nativeSetUpstreamNetwork", "(J)V",
      (void *)native_set_upstream_network },
    { "nativeGetStats", "()[J", (void *)native_get_stats },
    { "nativeGetClientInfo", "()Ljava/lang/String;",
      (void *)native_get_client_info },
    { "nativeGetGatewayMac", "()Ljava/lang/String;",
      (void *)native_get_gateway_mac },
    { "nativeSetDnsServers", "([B[B)V", (void *)native_set_dns_servers },
    { "nativeGetSpeedtestStats", "()[D",
      (void *)native_get_speedtest_stats },
};

jint
JNI_OnLoad (JavaVM *vm, void *reserved)
{
    (void)reserved;
    JNIEnv *env = NULL;
    jclass klass;

    if (JNI_OK != (*vm)->GetEnv (vm, (void **)&env, JNI_VERSION_1_4))
        return 0;

    klass = (*env)->FindClass (env, STR (PKGNAME) "/" STR (CLSNAME));
    if (!klass)
        return 0;

    (*env)->RegisterNatives (env, klass, native_methods,
                             N_ELEMENTS (native_methods));
    (*env)->DeleteLocalRef (env, klass);

    return JNI_VERSION_1_4;
}

static void *
tunnel_thread_handler (void *data)
{
    TunnelThreadData *tdata = (TunnelThreadData *)data;
    hev_socks5_tunnel_main (tdata->path, tdata->tun_fd);
    free (tdata->path);
    free (tdata);
    return NULL;
}

static void
bump_sockbuf (int fd)
{
    int sz = 2 * 1024 * 1024;
    setsockopt (fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof (sz));
    setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof (sz));
}

static jint
native_start (JNIEnv *env, jobject thiz, jstring config_path, jint usb_fd,
              jint ep_in, jint ep_out, jint max_pkt_size, jint proto_mode,
              jbyteArray gw_mac, jlong net_handle)
{
    (void)thiz;
    const char *path_str;
    TunnelThreadData *tdata;
    uint8_t mac[6] = { 0x02, 0x58, 0x4e, 0x45, 0x54, 0x01 };
    jsize mac_len;
    int res = -1;

    pthread_mutex_lock (&mutex);
    if (is_working) {
        pthread_mutex_unlock (&mutex);
        return -1;
    }

    if (socketpair (AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                    sock_pair) < 0) {
        pthread_mutex_unlock (&mutex);
        return -2;
    }

    bump_sockbuf (sock_pair[0]);
    bump_sockbuf (sock_pair[1]);

    if (gw_mac) {
        mac_len = (*env)->GetArrayLength (env, gw_mac);
        if (mac_len >= 6) {
            (*env)->GetByteArrayRegion (env, gw_mac, 0, 6, (jbyte *)mac);
        }
    }

    hev_direct_set_upstream_net ((uint64_t)net_handle);

    tdata = malloc (sizeof (TunnelThreadData));
    if (!tdata) {
        close (sock_pair[0]);
        close (sock_pair[1]);
        sock_pair[0] = sock_pair[1] = -1;
        pthread_mutex_unlock (&mutex);
        return -3;
    }

    path_str = (*env)->GetStringUTFChars (env, config_path, NULL);
    tdata->path = strdup (path_str ? path_str : "");
    if (path_str)
        (*env)->ReleaseStringUTFChars (env, config_path, path_str);
    tdata->tun_fd = sock_pair[0];

    res = pthread_create (&tunnel_thread, NULL, tunnel_thread_handler, tdata);
    if (res != 0) {
        free (tdata->path);
        free (tdata);
        close (sock_pair[0]);
        close (sock_pair[1]);
        sock_pair[0] = sock_pair[1] = -1;
        pthread_mutex_unlock (&mutex);
        return -4;
    }

    if (eth_bridge_start (usb_fd, sock_pair[1], ep_in, ep_out, max_pkt_size,
                          proto_mode, mac) < 0) {
        hev_socks5_tunnel_quit ();
        pthread_join (tunnel_thread, NULL);
        close (sock_pair[0]);
        close (sock_pair[1]);
        sock_pair[0] = sock_pair[1] = -1;
        pthread_mutex_unlock (&mutex);
        return -5;
    }

    is_working = 1;
    pthread_mutex_unlock (&mutex);
    return 0;
}

static void
native_stop (JNIEnv *env, jobject thiz)
{
    (void)env;
    (void)thiz;
    pthread_mutex_lock (&mutex);
    if (!is_working) {
        pthread_mutex_unlock (&mutex);
        return;
    }

    eth_bridge_stop ();
    hev_socks5_tunnel_quit ();
    pthread_join (tunnel_thread, NULL);

    if (sock_pair[0] >= 0) {
        close (sock_pair[0]);
        sock_pair[0] = -1;
    }
    if (sock_pair[1] >= 0) {
        close (sock_pair[1]);
        sock_pair[1] = -1;
    }

    is_working = 0;
    pthread_mutex_unlock (&mutex);
}

static void
native_set_upstream_network (JNIEnv *env, jobject thiz, jlong net_handle)
{
    (void)env;
    (void)thiz;
    hev_direct_set_upstream_net ((uint64_t)net_handle);
}

static jlongArray
native_get_stats (JNIEnv *env, jobject thiz)
{
    (void)thiz;
    uint64_t urx_p = 0, urx_b = 0, utx_p = 0, utx_b = 0;
    size_t ttx_p = 0, ttx_b = 0, trx_p = 0, trx_b = 0;
    jlong arr[8];
    jlongArray res;

    eth_bridge_get_stats (&urx_p, &urx_b, &utx_p, &utx_b);
    hev_socks5_tunnel_stats (&ttx_p, &ttx_b, &trx_p, &trx_b);

    arr[0] = (jlong)urx_p;
    arr[1] = (jlong)urx_b;
    arr[2] = (jlong)utx_p;
    arr[3] = (jlong)utx_b;
    arr[4] = (jlong)ttx_p;
    arr[5] = (jlong)ttx_b;
    arr[6] = (jlong)trx_p;
    arr[7] = (jlong)trx_b;

    res = (*env)->NewLongArray (env, 8);
    (*env)->SetLongArrayRegion (env, res, 0, 8, arr);
    return res;
}

static jstring
native_get_client_info (JNIEnv *env, jobject thiz)
{
    (void)thiz;
    char buf[128];
    eth_bridge_get_client_info (buf, sizeof (buf));
    return (*env)->NewStringUTF (env, buf);
}

static jstring
native_get_gateway_mac (JNIEnv *env, jobject thiz)
{
    (void)thiz;
    uint8_t m[6];
    char buf[32];
    eth_bridge_get_gw_mac (m);
    snprintf (buf, sizeof (buf), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1],
              m[2], m[3], m[4], m[5]);
    return (*env)->NewStringUTF (env, buf);
}

static void
native_set_dns_servers (JNIEnv *env, jobject thiz, jbyteArray dns4_bytes,
                        jbyteArray dns6_bytes)
{
    (void)thiz;
    uint32_t dns4[2];
    size_t cnt4 = 0;
    uint8_t dns6[2][16];
    size_t cnt6 = 0;

    if (dns4_bytes) {
        jsize len4 = (*env)->GetArrayLength (env, dns4_bytes);
        cnt4 = (size_t)(len4 / 4);
        if (cnt4 > 2)
            cnt4 = 2;
        if (cnt4 > 0) {
            (*env)->GetByteArrayRegion (env, dns4_bytes, 0, (jsize)(cnt4 * 4),
                                        (jbyte *)dns4);
        }
    }

    if (dns6_bytes) {
        jsize len6 = (*env)->GetArrayLength (env, dns6_bytes);
        cnt6 = (size_t)(len6 / 16);
        if (cnt6 > 2)
            cnt6 = 2;
        if (cnt6 > 0) {
            (*env)->GetByteArrayRegion (env, dns6_bytes, 0, (jsize)(cnt6 * 16),
                                        (jbyte *)dns6);
        }
    }

    eth_bridge_set_dns (dns4, cnt4, dns6, cnt6);
}

static jdoubleArray
native_get_speedtest_stats (JNIEnv *env, jobject thiz)
{
    (void)thiz;
    double dl = 0.0, ul = 0.0;
    eth_speedtest_get_last (&dl, &ul);
    jdouble arr[2] = { dl, ul };
    jdoubleArray res = (*env)->NewDoubleArray (env, 2);
    if (res)
        (*env)->SetDoubleArrayRegion (env, res, 0, 2, arr);
    return res;
}

#endif /* ANDROID */
