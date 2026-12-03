#ifndef __R8152_USB_H__
#define __R8152_USB_H__

#include <stdint.h>

#define ETH_MODE_CDC_ECM 0
#define ETH_MODE_R8152   1

#define R8152_RX_AGG_BUF_SZ 16384
#define R8152_TX_DESC_LEN   8
#define R8152_RX_DESC_LEN   24

#ifdef __cplusplus
extern "C" {
#endif

int r8152_usb_init (int usb_fd, int ep_in, int ep_out, int max_pkt_size,
                    uint8_t mac_out[6], uint8_t *ver_out);
void r8152_usb_disable (int usb_fd, uint8_t version);

#ifdef __cplusplus
}
#endif

#endif /* __R8152_USB_H__ */
