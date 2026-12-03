#ifndef __ETH_SPEEDTEST_H__
#define __ETH_SPEEDTEST_H__

#include <stdint.h>

#define ETH_SPEEDTEST_PORT_HTTP   5201
#define ETH_SPEEDTEST_PORT_RAW_DL 5202
#define ETH_SPEEDTEST_PORT_RAW_UL 5203

#ifdef __cplusplus
extern "C" {
#endif

int eth_speedtest_is_target_v4 (uint32_t dst_ip_be, uint16_t dport_host);
int eth_speedtest_is_target_v6 (const uint8_t dst_ip6[16], uint16_t dport_host);
int eth_speedtest_open_session (uint16_t dport_host);
void eth_speedtest_get_last (double *dl_mbps, double *ul_mbps);

#ifdef __cplusplus
}
#endif

#endif /* __ETH_SPEEDTEST_H__ */
