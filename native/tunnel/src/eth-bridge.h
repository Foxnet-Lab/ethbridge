#ifndef __ETH_BRIDGE_H__
#define __ETH_BRIDGE_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int eth_bridge_start (int usb_fd, int bridge_fd, int ep_in, int ep_out,
                      int max_pkt_size, int proto_mode, const uint8_t gw_mac[6]);
void eth_bridge_stop (void);
void eth_bridge_get_stats (uint64_t *rx_pkts, uint64_t *rx_bytes,
                           uint64_t *tx_pkts, uint64_t *tx_bytes);
void eth_bridge_get_client_info (char *out, size_t out_len);
void eth_bridge_get_gw_mac (uint8_t mac_out[6]);
int eth_bridge_get_max_pkt_size (void);
void eth_bridge_set_dns (const uint32_t *dns4_be, size_t count4,
                         const uint8_t (*dns6)[16], size_t count6);

#ifdef __cplusplus
}
#endif

#endif /* __ETH_BRIDGE_H__ */
