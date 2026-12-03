#define _GNU_SOURCE
#include <errno.h>
#include <linux/usbdevice_fs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifdef ANDROID
#include <android/log.h>
#define LOG_TAG "EthBridgeNative"
#define RLOGI(...) __android_log_print (ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define RLOGW(...) __android_log_print (ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define RLOGE(...) __android_log_print (ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#else
#define RLOGI(...) fprintf (stderr, __VA_ARGS__)
#define RLOGW(...) fprintf (stderr, __VA_ARGS__)
#define RLOGE(...) fprintf (stderr, __VA_ARGS__)
#endif

#include "r8152-usb.h"

#define BIT(n) (1U << (n))

#define RTL8152_REQT_READ  0xC0
#define RTL8152_REQT_WRITE 0x40
#define RTL8152_REQ_GET_REGS 0x05
#define RTL8152_REQ_SET_REGS 0x05

#define MCU_TYPE_PLA 0x0100
#define MCU_TYPE_USB 0x0000

#define BYTE_EN_DWORD      0xFF
#define BYTE_EN_WORD       0x33
#define BYTE_EN_BYTE       0x11
#define BYTE_EN_SIX_BYTES  0x3F
#define BYTE_EN_START_MASK 0x0F
#define BYTE_EN_END_MASK   0xF0

/* PLA Registers */
#define PLA_IDR           0xC000
#define PLA_RCR           0xC010
#define PLA_RMS           0xC016
#define PLA_RXFIFO_CTRL0  0xC0A0
#define PLA_RXFIFO_FULL   0xC0A2
#define PLA_RXFIFO_CTRL1  0xC0A4
#define PLA_RX_FIFO_FULL  0xC0A6
#define PLA_RXFIFO_CTRL2  0xC0A8
#define PLA_RX_FIFO_EMPTY 0xC0AA
#define PLA_DMY_REG0      0xC0B0
#define PLA_FMC           0xC0B4
#define PLA_TEREDO_CFG    0xC0BC
#define PLA_MAR           0xCD00
#define PLA_BDC_CR        0xD1A0
#define PLA_EXTRA_STATUS  0xD398
#define PLA_EFUSE_DATA    0xDD00
#define PLA_EFUSE_CMD     0xDD02
#define PLA_LED_FEATURE   0xDD92
#define PLA_POL_GPIO_CTRL 0xDC6A
#define PLA_BOOT_CTRL     0xE004
#define PLA_GPHY_INTR_IMR 0xE022
#define PLA_EEEP_CR       0xE080
#define PLA_MAC_PWR_CTRL  0xE0C0
#define PLA_MAC_PWR_CTRL2 0xE0CA
#define PLA_MAC_PWR_CTRL3 0xE0CC
#define PLA_MAC_PWR_CTRL4 0xE0CE
#define PLA_TCR0          0xE610
#define PLA_TCR1          0xE612
#define PLA_MTPS          0xE615
#define PLA_TXFIFO_CTRL   0xE618
#define PLA_TXFIFO_FULL   0xE61A
#define PLA_RSTTALLY      0xE800
#define BIST_CTRL         0xE810
#define PLA_CR            0xE813
#define PLA_CRWECR        0xE81C
#define PLA_PHY_PWR       0xE84C
#define PLA_OOB_CTRL      0xE84F
#define PLA_CPCR          0xE854
#define PLA_MISC_1        0xE85A
#define PLA_OCP_GPHY_BASE 0xE86C
#define PLA_SFF_STS_7     0xE8DE
#define PLA_PHYSTATUS     0xE908

/* USB Registers */
#define USB_USB2PHY         0xB41E
#define USB_SSPHYLINK2      0xB428
#define USB_U2P3_CTRL       0xB460
#define USB_CSR_DUMMY1      0xB464
#define USB_CSR_DUMMY2      0xB466
#define USB_CONNECT_TIMER   0xCBF8
#define USB_MSC_TIMER       0xCBFC
#define USB_BURST_SIZE      0xCFC0
#define USB_LPM_CONFIG      0xCFD8
#define USB_ECM_OPTION      0xCFEE
#define USB_ECM_OP          0xD26B
#define USB_SPEED_OPTION    0xD32A
#define USB_FW_CTRL         0xD334
#define USB_FC_TIMER        0xD340
#define USB_USB_CTRL        0xD406
#define USB_TX_AGG          0xD40A
#define USB_RX_BUF_TH       0xD40C
#define USB_LPM_CTRL        0xD41A
#define USB_USB_TIMER       0xD428
#define USB_RX_EARLY_TIMEOUT 0xD42C
#define USB_RX_EARLY_SIZE   0xD42E
#define USB_PM_CTRL_STATUS  0xD432
#define USB_RX_EXTRA_AGGR_TMR 0xD432
#define USB_TX_DMA          0xD434
#define USB_UPT_RXDMA_OWN   0xD437
#define USB_TOLERANCE       0xD490
#define USB_BMU_RESET       0xD4B0
#define USB_BMU_CONFIG      0xD4B4
#define USB_U1U2_TIMER      0xD4DA
#define USB_FW_TASK         0xD4E8
#define USB_RX_AGGR_NUM     0xD4EE
#define USB_UPS_CTRL        0xD800
#define USB_POWER_CUT       0xD80A
#define USB_MISC_0          0xD81A
#define USB_AFE_CTRL2       0xD824
#define USB_UPS_CFG         0xD842
#define USB_WDT11_CTRL      0xE43C

/* OCP Registers */
#define OCP_ALDPS_CONFIG 0x2010
#define OCP_BASE_MII     0xA400
#define OCP_PHY_STATUS   0xA420
#define OCP_NCTL_CFG     0xA42C
#define OCP_POWER_CFG    0xA430
#define OCP_EEE_CFG      0xA432
#define OCP_SRAM_ADDR    0xA436
#define OCP_SRAM_DATA    0xA438
#define OCP_DOWN_SPEED   0xA442
#define OCP_ADC_CFG      0xBC06
#define OCP_ADC_IOFFSET  0xBCFC

/* SRAM Registers */
#define SRAM_GREEN_CFG 0x8011
#define SRAM_LPF_CFG   0x8012
#define SRAM_10M_AMP1  0x8080
#define SRAM_10M_AMP2  0x8082
#define SRAM_IMPEDANCE 0x8084

/* Bits & Masks */
#define RCR_AAP      0x00000001U
#define RCR_APM      0x00000002U
#define RCR_AM       0x00000004U
#define RCR_AB       0x00000008U
#define RCR_ACPT_ALL (RCR_AAP | RCR_APM | RCR_AM | RCR_AB)

#define RXFIFO_THR1_NORMAL 0x00080002U
#define RXFIFO_THR2_FULL   0x00000060U
#define RXFIFO_THR2_HIGH   0x00000038U
#define RXFIFO_THR2_NORMAL 0x00A0U
#define RXFIFO_THR3_FULL   0x00000078U
#define RXFIFO_THR3_HIGH   0x00000048U
#define RXFIFO_THR3_NORMAL 0x0110U

#define TXFIFO_THR_NORMAL  0x00400008U
#define TXFIFO_THR_NORMAL2 0x01000008U

#define ECM_ALDPS          0x0002
#define FMC_FCR_MCU_EN     0x0001
#define EEEP_CR_EEEP_TX    0x0002
#define TCR0_TX_EMPTY      0x0800
#define TCR0_AUTO_FIFO     0x0080
#define VERSION_MASK       0x7CF0
#define MTPS_JUMBO         (12 * 1024 / 64)
#define TALLY_RESET        0x0001
#define PLA_CR_RE          0x08
#define PLA_CR_TE          0x04
#define BIST_CTRL_SW_RESET (0x10U << 24)
#define CRWECR_NORAML      0x00
#define NOW_IS_OOB         0x80
#define TXFIFO_EMPTY       0x20
#define LINK_LIST_READY    0x02
#define PLA_PHY_PWR_LLR    (LINK_LIST_READY << 24)
#define PLA_PHY_PWR_TXEMP  (TXFIFO_EMPTY << 24)
#define TEST_IO_OFF        BIT(4)
#define RXDY_GATED_EN      0x0008
#define RE_INIT_LL         0x8000
#define MCU_BORW_EN        0x4000
#define CPCR_RX_VLAN       0x0040
#define TEREDO_WAKE_MASK   0x7F00
#define EFUSE_READ_CMD     BIT(15)
#define EFUSE_DATA_BIT16   BIT(7)
#define LED_MODE_MASK      0x0700
#define TX_10M_IDLE_EN     0x0080
#define PFM_PWM_SWITCH     0x0040
#define D3_CLK_GATED_EN    0x00004000U
#define MCU_CLK_RATIO      0x07010F07U
#define MCU_CLK_RATIO_MASK 0x0F0F0F0FU
#define MAC_CLK_SPDWN_EN   BIT(15)
#define PLA_MCU_SPDWN_EN   BIT(14)
#define GPHY_STS_MSK       0x0001
#define SPEED_DOWN_MSK     0x0002
#define SPDWN_RXDV_MSK     0x0004
#define SPDWN_LINKCHG_MSK  0x0008
#define AUTOLOAD_DONE      0x0002

#define USB2PHY_SUSPEND    0x0001
#define USB2PHY_L1         0x0002
#define pwd_dn_scale_mask  0x3FFE
#define pwd_dn_scale(x)    ((x) << 1)
#define DYNAMIC_BURST      0x0001
#define EP4_FULL_FC        0x0001
#define LPM_U1U2_EN        BIT(0)
#define TX_AGG_MAX_THRESHOLD 0x03
#define RX_THR_HIGH        0x7A120180U
#define RX_AUXILIARY_TIMER 1264
#define TEST_MODE_DISABLE  0x00000001U
#define TX_SIZE_ADJUST1    0x00000100U
#define BMU_RESET_EP_IN    0x01
#define BMU_RESET_EP_OUT   0x02
#define OWN_UPDATE         BIT(0)
#define OWN_CLEAR          BIT(1)
#define POWER_CUT          0x0100
#define RESUME_INDICATE    0x0001
#define RX_AGG_DISABLE     0x0010
#define RX_ZERO_EN         0x0080
#define U2P3_ENABLE        0x0001
#define PWR_EN             0x0001
#define PHASE2_EN          0x0008
#define PCUT_STATUS        0x0001
#define TIMER11_EN         0x0001
#define FIFO_EMPTY_1FB     0x30
#define LPM_TIMER_500US    0x0C
#define ROK_EXIT_LPM       0x02
#define SEN_VAL_MASK       0xF800
#define SEN_VAL_NORMAL     0xA000
#define SEL_RXIDLE         0x0100
#define SAW_CNT_1MS_MASK   0x0FFF

#define ENPWRSAVE   0x8000
#define ENPDNPS     0x0200
#define LINKENA     0x0100
#define DIS_SDSAVE  0x0010
#define PHY_STAT_MASK      0x0007
#define PHY_STAT_EXT_INIT  2
#define PHY_STAT_LAN_ON    3
#define PHY_STAT_PWRDN     5
#define RXFIFO_FULL_MASK   0x0FFFU
#define EN_ALL_SPEED       BIT(0)
#define BYPASS_MAC_RESET   BIT(5)
#define RX_DETECT8         BIT(3)
#define ACT_ODMA           BIT(1)
#define SLOT_EN            BIT(11)
#define FLOW_CTRL_EN       BIT(0)
#define CTRL_TIMER_EN      BIT(15)
#define DACK_DET_EN        BIT(15)
#define FLOW_CTRL_PATCH_2  BIT(8)
#define AUTO_SPEEDUP       BIT(3)
#define FC_PATCH_TASK      BIT(1)
#define CUR_LINK_OK        BIT(15)
#define POLL_LINK_CHG      BIT(0)
#define IDLE_SPDWN_EN      BIT(6)
#define RX_AGGR_NUM_MASK   0x01FFU
#define RG_PWRDN_EN        BIT(8)
#define ALL_SPEED_OFF      BIT(9)
#define PGA_RETURN_EN   BIT(1)
#define EEE_CLKDIV_EN   0x8000
#define EN_ALDPS        0x0004
#define EN_10M_PLLOFF   0x0001
#define CTAP_SHORT_EN   0x0040
#define EN_10M_BGOFF    0x0080
#define CKADSEL_L       0x0100
#define ADC_EN          0x0080
#define EN_EMI_L        0x0040
#define R_TUNE_EN       BIT(11)

#define MII_BMCR            0x00
#define MII_ADVERTISE       0x04
#define MII_CTRL1000        0x09
#define BMCR_PDOWN          0x0800
#define BMCR_ANENABLE       0x1000
#define BMCR_ANRESTART      0x0200
#define BMCR_RESET          0x8000
#define ADVERTISE_10HALF    0x0020
#define ADVERTISE_10FULL    0x0040
#define ADVERTISE_100HALF   0x0080
#define ADVERTISE_100FULL   0x0100
#define ADVERTISE_PAUSE_CAP 0x0400
#define ADVERTISE_PAUSE_ASYM 0x0800
#define ADVERTISE_1000HALF  0x0100
#define ADVERTISE_1000FULL  0x0200

#define LINK_STATUS 0x02

#define RTL8152_ETH_FRAME_LEN 1514
#define CRC_SIZE              4
#define RTL8152_RMS           (RTL8152_ETH_FRAME_LEN + CRC_SIZE)
#define RTL8153_RMS           (RTL8152_ETH_FRAME_LEN + CRC_SIZE)
#define R8152_WAIT_TIMEOUT    2000

enum {
    RTL_VER_UNKNOWN = 0,
    RTL_VER_01,
    RTL_VER_02,
    RTL_VER_03,
    RTL_VER_04,
    RTL_VER_05,
    RTL_VER_06,
    RTL_VER_07,
    RTL_VER_08,
    RTL_VER_09,
    RTL_VER_10,
    RTL_VER_11,
    RTL_VER_12,
    RTL_VER_13,
    RTL_VER_14,
    RTL_VER_15,
};

typedef struct
{
    int usb_fd;
    bool supports_gmii;
    uint32_t coalesce;
    uint16_t ocp_base;
    uint8_t version;
} R8152Dev;

static const struct {
    uint16_t tcr;
    uint8_t version;
    bool gmii;
} r8152_versions[] = {
    { 0x4C00, RTL_VER_01, false },
    { 0x4C10, RTL_VER_02, false },
    { 0x5C00, RTL_VER_03, true },
    { 0x5C10, RTL_VER_04, true },
    { 0x5C20, RTL_VER_05, true },
    { 0x5C30, RTL_VER_06, true },
    { 0x4800, RTL_VER_07, false },
    { 0x6000, RTL_VER_08, true },
    { 0x6010, RTL_VER_09, true },
    { 0x7020, RTL_VER_10, true },
    { 0x7030, RTL_VER_11, true },
    { 0x7400, RTL_VER_12, true },
    { 0x7410, RTL_VER_13, true },
    { 0x6400, RTL_VER_14, true },
    { 0x7420, RTL_VER_15, true },
};

static int
get_registers (R8152Dev *tp, uint16_t value, uint16_t index, uint16_t size,
               void *data)
{
    struct usbdevfs_ctrltransfer ctrl;
    memset (&ctrl, 0, sizeof (ctrl));
    ctrl.bRequestType = RTL8152_REQT_READ;
    ctrl.bRequest = RTL8152_REQ_GET_REGS;
    ctrl.wValue = value;
    ctrl.wIndex = index;
    ctrl.wLength = size;
    ctrl.timeout = 500;
    ctrl.data = data;
    int ret = ioctl (tp->usb_fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0)
        return -errno;
    return ret;
}

static int
set_registers (R8152Dev *tp, uint16_t value, uint16_t index, uint16_t size,
               void *data)
{
    struct usbdevfs_ctrltransfer ctrl;
    memset (&ctrl, 0, sizeof (ctrl));
    ctrl.bRequestType = RTL8152_REQT_WRITE;
    ctrl.bRequest = RTL8152_REQ_SET_REGS;
    ctrl.wValue = value;
    ctrl.wIndex = index;
    ctrl.wLength = size;
    ctrl.timeout = 500;
    ctrl.data = data;
    int ret = ioctl (tp->usb_fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0)
        return -errno;
    return ret;
}

static int
generic_ocp_read (R8152Dev *tp, uint16_t index, uint16_t size, void *data,
                  uint16_t type)
{
    uint16_t burst_size = 64;
    int ret = 0;
    uint8_t *p = (uint8_t *)data;

    if ((size & 3) || !size || (index & 3) || !data)
        return -EINVAL;

    while (size) {
        uint16_t txsize = (size < burst_size) ? size : burst_size;
        ret = get_registers (tp, index, type, txsize, p);
        if (ret < 0)
            break;
        index += txsize;
        p += txsize;
        size -= txsize;
    }
    return ret;
}

static int
generic_ocp_write (R8152Dev *tp, uint16_t index, uint16_t byteen,
                   uint16_t size, void *data, uint16_t type)
{
    int ret;
    uint16_t byteen_start, byteen_end, byte_en_to_hw;
    uint16_t burst_size = 512;
    uint8_t *p = (uint8_t *)data;

    if ((size & 3) || !size || (index & 3) || !data)
        return -EINVAL;

    byteen_start = byteen & BYTE_EN_START_MASK;
    byteen_end = byteen & BYTE_EN_END_MASK;
    byte_en_to_hw = byteen_start | (byteen_start << 4);
    ret = set_registers (tp, index, type | byte_en_to_hw, 4, p);
    if (ret < 0)
        return ret;

    index += 4;
    p += 4;
    size -= 4;

    if (size) {
        size -= 4;
        while (size) {
            uint16_t txsize = (size < burst_size) ? size : burst_size;
            ret = set_registers (tp, index, type | BYTE_EN_DWORD, txsize, p);
            if (ret < 0)
                return ret;
            index += txsize;
            p += txsize;
            size -= txsize;
        }
        byte_en_to_hw = byteen_end | (byteen_end >> 4);
        ret = set_registers (tp, index, type | byte_en_to_hw, 4, p);
        if (ret < 0)
            return ret;
    }
    return ret;
}

static uint32_t
ocp_read_dword (R8152Dev *tp, uint16_t type, uint16_t index)
{
    uint32_t data = 0;
    generic_ocp_read (tp, index, sizeof (data), &data, type);
    return data;
}

static void
ocp_write_dword (R8152Dev *tp, uint16_t type, uint16_t index, uint32_t data)
{
    generic_ocp_write (tp, index, BYTE_EN_DWORD, sizeof (data), &data, type);
}

static uint16_t
ocp_read_word (R8152Dev *tp, uint16_t type, uint16_t index)
{
    uint32_t data = 0;
    uint8_t shift = index & 2;
    index &= ~3;
    generic_ocp_read (tp, index, sizeof (data), &data, type);
    return (uint16_t)((data >> (shift * 8)) & 0xFFFF);
}

static void
ocp_write_word (R8152Dev *tp, uint16_t type, uint16_t index, uint32_t data)
{
    uint16_t byen = BYTE_EN_WORD;
    uint8_t shift = index & 2;
    data &= 0xFFFF;
    if (index & 2) {
        byen <<= shift;
        data <<= (shift * 8);
        index &= ~3;
    }
    generic_ocp_write (tp, index, byen, sizeof (data), &data, type);
}

static uint8_t
ocp_read_byte (R8152Dev *tp, uint16_t type, uint16_t index)
{
    uint32_t data = 0;
    uint8_t shift = index & 3;
    index &= ~3;
    generic_ocp_read (tp, index, sizeof (data), &data, type);
    return (uint8_t)((data >> (shift * 8)) & 0xFF);
}

static void
ocp_write_byte (R8152Dev *tp, uint16_t type, uint16_t index, uint32_t data)
{
    uint16_t byen = BYTE_EN_BYTE;
    uint8_t shift = index & 3;
    data &= 0xFF;
    if (index & 3) {
        byen <<= shift;
        data <<= (shift * 8);
        index &= ~3;
    }
    generic_ocp_write (tp, index, byen, sizeof (data), &data, type);
}

static uint16_t
ocp_reg_read (R8152Dev *tp, uint16_t addr)
{
    uint16_t ocp_base = addr & 0xF000;
    if (ocp_base != tp->ocp_base) {
        ocp_write_word (tp, MCU_TYPE_PLA, PLA_OCP_GPHY_BASE, ocp_base);
        tp->ocp_base = ocp_base;
    }
    return ocp_read_word (tp, MCU_TYPE_PLA, (addr & 0x0FFF) | 0xB000);
}

static void
ocp_reg_write (R8152Dev *tp, uint16_t addr, uint16_t data)
{
    uint16_t ocp_base = addr & 0xF000;
    if (ocp_base != tp->ocp_base) {
        ocp_write_word (tp, MCU_TYPE_PLA, PLA_OCP_GPHY_BASE, ocp_base);
        tp->ocp_base = ocp_base;
    }
    ocp_write_word (tp, MCU_TYPE_PLA, (addr & 0x0FFF) | 0xB000, data);
}

static uint16_t
r8152_mdio_read (R8152Dev *tp, uint32_t reg_addr)
{
    return ocp_reg_read (tp, OCP_BASE_MII + (uint16_t)(reg_addr * 2));
}

static void
r8152_mdio_write (R8152Dev *tp, uint32_t reg_addr, uint32_t value)
{
    ocp_reg_write (tp, OCP_BASE_MII + (uint16_t)(reg_addr * 2),
                   (uint16_t)value);
}

static uint16_t
sram_read (R8152Dev *tp, uint16_t addr)
{
    ocp_reg_write (tp, OCP_SRAM_ADDR, addr);
    return ocp_reg_read (tp, OCP_SRAM_DATA);
}

static void
sram_write (R8152Dev *tp, uint16_t addr, uint16_t data)
{
    ocp_reg_write (tp, OCP_SRAM_ADDR, addr);
    ocp_reg_write (tp, OCP_SRAM_DATA, data);
}

static int
r8152_wait_for_bit (R8152Dev *tp, bool ocp_reg, uint16_t type, uint16_t index,
                    uint32_t mask, bool set, unsigned int timeout)
{
    while (--timeout) {
        uint32_t val = ocp_reg ? ocp_reg_read (tp, index)
                               : ocp_read_dword (tp, type, index);
        if (!set)
            val = ~val;
        if ((val & mask) == mask)
            return 0;
        usleep (1000);
    }
    return -ETIMEDOUT;
}

static uint32_t
r8152_efuse_read (R8152Dev *tp, uint8_t addr)
{
    uint32_t d;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_EFUSE_CMD, EFUSE_READ_CMD | addr);
    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_EFUSE_CMD);
    d = (d & EFUSE_DATA_BIT16) << 9;
    d |= ocp_read_word (tp, MCU_TYPE_PLA, PLA_EFUSE_DATA);
    return d;
}

static void
rxdy_gated_en (R8152Dev *tp, bool enable)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_MISC_1);
    if (enable)
        d |= RXDY_GATED_EN;
    else
        d &= ~RXDY_GATED_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_MISC_1, d);
}

static void
rtl8152_wait_fifo_empty (R8152Dev *tp)
{
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_TXEMP, true, R8152_WAIT_TIMEOUT);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_TCR0, TCR0_TX_EMPTY,
                        true, R8152_WAIT_TIMEOUT);
}

static void
rtl8152_nic_reset (R8152Dev *tp)
{
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, 0x10);
    for (int i = 0; i < 1000; i++) {
        if (!(ocp_read_byte (tp, MCU_TYPE_PLA, PLA_CR) & 0x10))
            break;
        usleep (1000);
    }
}

static void
rtl8152_reinit_ll (R8152Dev *tp)
{
    uint32_t d;
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_LLR, true, R8152_WAIT_TIMEOUT);
    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7);
    d |= RE_INIT_LL;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7, d);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_LLR, true, R8152_WAIT_TIMEOUT);
}

static void
rtl_reset_bmu (R8152Dev *tp)
{
    uint8_t d = ocp_read_byte (tp, MCU_TYPE_USB, USB_BMU_RESET);
    d &= ~(BMU_RESET_EP_IN | BMU_RESET_EP_OUT);
    ocp_write_byte (tp, MCU_TYPE_USB, USB_BMU_RESET, d);
    d |= BMU_RESET_EP_IN | BMU_RESET_EP_OUT;
    ocp_write_byte (tp, MCU_TYPE_USB, USB_BMU_RESET, d);
}

static void
rtl_rx_vlan_en (R8152Dev *tp, bool enable)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_CPCR);
    if (enable)
        d |= CPCR_RX_VLAN;
    else
        d &= ~CPCR_RX_VLAN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_CPCR, d);
}

static void
rtl_tally_reset (R8152Dev *tp)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_RSTTALLY);
    d |= TALLY_RESET;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RSTTALLY, d);
}

static void
r8152b_enable_fc (R8152Dev *tp)
{
    uint16_t anar = r8152_mdio_read (tp, MII_ADVERTISE);
    anar |= ADVERTISE_PAUSE_CAP | ADVERTISE_PAUSE_ASYM;
    r8152_mdio_write (tp, MII_ADVERTISE, anar);
}

static void
r8152b_reset_packet_filter (R8152Dev *tp)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_FMC);
    d &= ~FMC_FCR_MCU_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_FMC, d);
    d |= FMC_FCR_MCU_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_FMC, d);
}

static void
rtl8152_set_rx_mode (R8152Dev *tp)
{
    uint32_t tmp[2] = { 0xFFFFFFFFU, 0xFFFFFFFFU };
    uint32_t d;
    generic_ocp_write (tp, PLA_MAR, BYTE_EN_DWORD, sizeof (tmp), tmp,
                       MCU_TYPE_PLA);
    d = ocp_read_dword (tp, MCU_TYPE_PLA, PLA_RCR);
    d |= RCR_APM | RCR_AM | RCR_AB;
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RCR, d);
}

static void
r8152_power_cut_en (R8152Dev *tp, bool enable)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_USB, USB_UPS_CTRL);
    if (enable)
        d |= POWER_CUT;
    else
        d &= ~POWER_CUT;
    ocp_write_word (tp, MCU_TYPE_USB, USB_UPS_CTRL, d);
    d = ocp_read_word (tp, MCU_TYPE_USB, USB_PM_CTRL_STATUS);
    d &= ~RESUME_INDICATE;
    ocp_write_word (tp, MCU_TYPE_USB, USB_PM_CTRL_STATUS, d);
}

static void
r8153_power_cut_en (R8152Dev *tp, bool enable)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_USB, USB_POWER_CUT);
    if (enable)
        d |= PWR_EN | PHASE2_EN;
    else
        d &= ~(PWR_EN | PHASE2_EN);
    ocp_write_word (tp, MCU_TYPE_USB, USB_POWER_CUT, d);
    d = ocp_read_word (tp, MCU_TYPE_USB, USB_MISC_0);
    d &= ~PCUT_STATUS;
    ocp_write_word (tp, MCU_TYPE_USB, USB_MISC_0, d);
}

static void
r8153_u1u2en (R8152Dev *tp, bool enable)
{
    uint8_t u1u2[8];
    memset (u1u2, enable ? 0xFF : 0x00, sizeof (u1u2));
    generic_ocp_write (tp, USB_TOLERANCE, BYTE_EN_SIX_BYTES, sizeof (u1u2),
                       u1u2, MCU_TYPE_USB);
}

static void
r8153b_u1u2en (R8152Dev *tp, bool enable)
{
    uint16_t d = ocp_read_word (tp, MCU_TYPE_USB, USB_LPM_CONFIG);
    if (enable)
        d |= LPM_U1U2_EN;
    else
        d &= ~LPM_U1U2_EN;
    ocp_write_word (tp, MCU_TYPE_USB, USB_LPM_CONFIG, d);
}

static void
r8153_u2p3en (R8152Dev *tp, bool enable)
{
    uint32_t d = ocp_read_word (tp, MCU_TYPE_USB, USB_U2P3_CTRL);
    if (enable && tp->version != RTL_VER_03 && tp->version != RTL_VER_04)
        d |= U2P3_ENABLE;
    else
        d &= ~U2P3_ENABLE;
    ocp_write_word (tp, MCU_TYPE_USB, USB_U2P3_CTRL, d);
}

static void
r8152b_disable_aldps (R8152Dev *tp)
{
    ocp_reg_write (tp, OCP_ALDPS_CONFIG, ENPDNPS | LINKENA | DIS_SDSAVE);
    usleep (20000);
}

static void
r8152b_enable_aldps (R8152Dev *tp)
{
    ocp_reg_write (tp, OCP_ALDPS_CONFIG,
                   ENPWRSAVE | ENPDNPS | LINKENA | DIS_SDSAVE);
}

static void
r8153_disable_aldps (R8152Dev *tp)
{
    uint16_t d = ocp_reg_read (tp, OCP_POWER_CFG);
    d &= ~EN_ALDPS;
    ocp_reg_write (tp, OCP_POWER_CFG, d);
    usleep (20000);
}

static void
r8153_hw_phy_cfg (R8152Dev *tp)
{
    uint32_t ocp_data;
    uint16_t data;

    if (tp->version == RTL_VER_03 || tp->version == RTL_VER_04 ||
        tp->version == RTL_VER_05)
        ocp_reg_write (tp, OCP_ADC_CFG, CKADSEL_L | ADC_EN | EN_EMI_L);

    data = r8152_mdio_read (tp, MII_BMCR);
    if (data & BMCR_PDOWN) {
        data &= ~BMCR_PDOWN;
        r8152_mdio_write (tp, MII_BMCR, data);
    }

    if (tp->version == RTL_VER_03) {
        data = ocp_reg_read (tp, OCP_EEE_CFG);
        data &= ~CTAP_SHORT_EN;
        ocp_reg_write (tp, OCP_EEE_CFG, data);
    }

    data = ocp_reg_read (tp, OCP_POWER_CFG);
    data |= EEE_CLKDIV_EN | EN_10M_PLLOFF;
    ocp_reg_write (tp, OCP_POWER_CFG, data);

    data = ocp_reg_read (tp, OCP_DOWN_SPEED);
    data |= EN_10M_BGOFF;
    ocp_reg_write (tp, OCP_DOWN_SPEED, data);

    sram_write (tp, SRAM_IMPEDANCE, 0x0B13);

    ocp_data = ocp_read_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR);
    ocp_data |= PFM_PWM_SWITCH;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR, ocp_data);

    sram_write (tp, SRAM_LPF_CFG, 0xF70F);
    sram_write (tp, SRAM_10M_AMP1, 0x00AF);
    sram_write (tp, SRAM_10M_AMP2, 0x0208);
}

static void
r8153b_hw_phy_cfg (R8152Dev *tp)
{
    uint32_t ocp_data;
    uint16_t data;

    data = r8152_mdio_read (tp, MII_BMCR);
    if (data & BMCR_PDOWN) {
        data &= ~BMCR_PDOWN;
        r8152_mdio_write (tp, MII_BMCR, data);
    }

    ocp_write_word (tp, MCU_TYPE_USB, USB_U1U2_TIMER, 500);

    data = sram_read (tp, SRAM_GREEN_CFG);
    data |= R_TUNE_EN;
    sram_write (tp, SRAM_GREEN_CFG, data);
    data = ocp_reg_read (tp, OCP_NCTL_CFG);
    data |= PGA_RETURN_EN;
    ocp_reg_write (tp, OCP_NCTL_CFG, data);

    ocp_data = r8152_efuse_read (tp, 0x7D);
    ocp_data = ((ocp_data & 0x1FFF0U) >> 1) | (ocp_data & 0x7U);
    if (ocp_data != 0xFFFFU)
        ocp_reg_write (tp, OCP_ADC_IOFFSET, (uint16_t)ocp_data);

    ocp_data = ocp_reg_read (tp, 0xC426) & 0x3FFFU;
    if (ocp_data) {
        uint32_t swr = (16000000U / ocp_data) & SAW_CNT_1MS_MASK;
        ocp_data = ocp_read_word (tp, MCU_TYPE_USB, USB_UPS_CFG);
        ocp_data = (ocp_data & ~SAW_CNT_1MS_MASK) | swr;
        ocp_write_word (tp, MCU_TYPE_USB, USB_UPS_CFG, ocp_data);
    }

    ocp_data = ocp_read_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR);
    ocp_data |= PFM_PWM_SWITCH;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR, ocp_data);
}

static void
r8153_first_init (R8152Dev *tp)
{
    uint32_t d;

    rxdy_gated_en (tp, true);

    d = ocp_read_dword (tp, MCU_TYPE_PLA, PLA_RCR);
    d &= ~RCR_ACPT_ALL;
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RCR, d);

    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, 0x00);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_TXEMP, true, 50);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_TCR0, TCR0_TX_EMPTY,
                        true, 50);

    if (tp->version == RTL_VER_08 || tp->version == RTL_VER_09)
        r8153b_hw_phy_cfg (tp);
    else
        r8153_hw_phy_cfg (tp);

    rtl8152_nic_reset (tp);
    rtl_reset_bmu (tp);

    d = ocp_read_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL);
    d &= ~NOW_IS_OOB;
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7);
    d &= ~MCU_BORW_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7, d);

    rtl8152_reinit_ll (tp);
    rtl_rx_vlan_en (tp, false);

    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RMS, RTL8153_RMS);
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_MTPS, MTPS_JUMBO);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_TCR0);
    d |= TCR0_AUTO_FIFO;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_TCR0, d);

    rtl8152_nic_reset (tp);

    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL0, RXFIFO_THR1_NORMAL);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL1, RXFIFO_THR2_NORMAL);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL2, RXFIFO_THR3_NORMAL);
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_TXFIFO_CTRL, TXFIFO_THR_NORMAL2);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_USB_CTRL);
    d &= ~(RX_AGG_DISABLE | RX_ZERO_EN);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_CTRL, d);
}

static void
r8153_init (R8152Dev *tp)
{
    int i;
    uint32_t d;

    r8153_disable_aldps (tp);
    r8153_u1u2en (tp, false);

    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_BOOT_CTRL,
                        AUTOLOAD_DONE, true, R8152_WAIT_TIMEOUT);

    for (i = 0; i < R8152_WAIT_TIMEOUT; i++) {
        d = ocp_reg_read (tp, OCP_PHY_STATUS) & PHY_STAT_MASK;
        if (d == PHY_STAT_LAN_ON || d == PHY_STAT_PWRDN)
            break;
        usleep (1000);
    }

    r8153_u2p3en (tp, false);

    if (tp->version == RTL_VER_04) {
        d = ocp_read_word (tp, MCU_TYPE_USB, USB_SSPHYLINK2);
        d &= ~pwd_dn_scale_mask;
        d |= pwd_dn_scale (96);
        ocp_write_word (tp, MCU_TYPE_USB, USB_SSPHYLINK2, d);

        d = ocp_read_byte (tp, MCU_TYPE_USB, USB_USB2PHY);
        d |= USB2PHY_L1 | USB2PHY_SUSPEND;
        ocp_write_byte (tp, MCU_TYPE_USB, USB_USB2PHY, d);
    } else if (tp->version == RTL_VER_05 || tp->version == RTL_VER_06) {
        if (tp->version == RTL_VER_05) {
            d = ocp_read_byte (tp, MCU_TYPE_PLA, PLA_DMY_REG0);
            d &= ~ECM_ALDPS;
            ocp_write_byte (tp, MCU_TYPE_PLA, PLA_DMY_REG0, d);
        }
        d = ocp_read_byte (tp, MCU_TYPE_USB, USB_CSR_DUMMY1);
        if (ocp_read_word (tp, MCU_TYPE_USB, USB_BURST_SIZE) == 0)
            d &= ~DYNAMIC_BURST;
        else
            d |= DYNAMIC_BURST;
        ocp_write_byte (tp, MCU_TYPE_USB, USB_CSR_DUMMY1, d);
    }

    d = ocp_read_byte (tp, MCU_TYPE_USB, USB_CSR_DUMMY2);
    d |= EP4_FULL_FC;
    ocp_write_byte (tp, MCU_TYPE_USB, USB_CSR_DUMMY2, d);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_WDT11_CTRL);
    d &= ~TIMER11_EN;
    ocp_write_word (tp, MCU_TYPE_USB, USB_WDT11_CTRL, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_LED_FEATURE);
    d &= ~LED_MODE_MASK;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_LED_FEATURE, d);

    d = FIFO_EMPTY_1FB | ROK_EXIT_LPM | LPM_TIMER_500US;
    ocp_write_byte (tp, MCU_TYPE_USB, USB_LPM_CTRL, d);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_AFE_CTRL2);
    d &= ~SEN_VAL_MASK;
    d |= SEN_VAL_NORMAL | SEL_RXIDLE;
    ocp_write_word (tp, MCU_TYPE_USB, USB_AFE_CTRL2, d);

    ocp_write_word (tp, MCU_TYPE_USB, USB_CONNECT_TIMER, 0x0001);

    r8153_power_cut_en (tp, false);
    r8152b_enable_fc (tp);
    rtl_tally_reset (tp);
}

static void
r8153b_init (R8152Dev *tp)
{
    uint32_t d;
    int i;

    r8153_disable_aldps (tp);
    r8153b_u1u2en (tp, false);

    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_BOOT_CTRL,
                        AUTOLOAD_DONE, true, R8152_WAIT_TIMEOUT);

    for (i = 0; i < R8152_WAIT_TIMEOUT; i++) {
        d = ocp_reg_read (tp, OCP_PHY_STATUS) & PHY_STAT_MASK;
        if (d == PHY_STAT_LAN_ON || d == PHY_STAT_PWRDN)
            break;
        usleep (1000);
    }

    r8153_u2p3en (tp, false);
    ocp_write_word (tp, MCU_TYPE_USB, USB_MSC_TIMER, 0x0FFF);
    r8153_power_cut_en (tp, false);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL2);
    d |= MAC_CLK_SPDWN_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL2, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3);
    d &= ~PLA_MCU_SPDWN_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3, d);

    if (tp->version == RTL_VER_09) {
        if (ocp_read_byte (tp, MCU_TYPE_PLA, 0xDC00) & BIT(5)) {
            d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR);
            d |= TEST_IO_OFF;
            ocp_write_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR, d);
        }
    }

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_USB_CTRL);
    d &= ~(RX_AGG_DISABLE | RX_ZERO_EN);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_CTRL, d);

    rtl_tally_reset (tp);
    r8153b_hw_phy_cfg (tp);
    r8152b_enable_fc (tp);
}

static void
r8156_init (R8152Dev *tp)
{
    uint32_t d;
    uint16_t data;

    d = ocp_read_byte (tp, MCU_TYPE_USB, USB_ECM_OP);
    d &= ~EN_ALL_SPEED;
    ocp_write_byte (tp, MCU_TYPE_USB, USB_ECM_OP, d);

    ocp_write_word (tp, MCU_TYPE_USB, USB_SPEED_OPTION, 0);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_ECM_OPTION);
    d |= BYPASS_MAC_RESET;
    ocp_write_word (tp, MCU_TYPE_USB, USB_ECM_OPTION, d);

    if (tp->version >= RTL_VER_12 && tp->version <= RTL_VER_15) {
        d = ocp_read_word (tp, MCU_TYPE_USB, USB_U2P3_CTRL);
        d |= RX_DETECT8;
        ocp_write_word (tp, MCU_TYPE_USB, USB_U2P3_CTRL, d);
    }

    r8153b_u1u2en (tp, false);

    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_BOOT_CTRL,
                        AUTOLOAD_DONE, true, R8152_WAIT_TIMEOUT);

    for (int i = 0; i < R8152_WAIT_TIMEOUT; i++) {
        d = ocp_reg_read (tp, OCP_PHY_STATUS) & PHY_STAT_MASK;
        if (d == PHY_STAT_EXT_INIT) {
            data = ocp_reg_read (tp, 0xA468);
            data &= ~(BIT (3) | BIT (1));
            ocp_reg_write (tp, 0xA468, data);
            if (tp->version >= RTL_VER_12) {
                data = ocp_reg_read (tp, 0xA466);
                data &= ~BIT (0);
                ocp_reg_write (tp, 0xA466, data);
            }
        }
        if (d == PHY_STAT_LAN_ON || d == PHY_STAT_PWRDN)
            break;
        usleep (1000);
    }

    data = r8152_mdio_read (tp, MII_BMCR);
    if (data & BMCR_PDOWN) {
        data &= ~BMCR_PDOWN;
        r8152_mdio_write (tp, MII_BMCR, data);
    }

    r8153_u2p3en (tp, false);
    ocp_write_word (tp, MCU_TYPE_USB, USB_MSC_TIMER, 0x0FFF);
    ocp_write_word (tp, MCU_TYPE_USB, USB_U1U2_TIMER, 500);
    r8153_power_cut_en (tp, false);

    if (tp->version >= RTL_VER_12 && tp->version <= RTL_VER_15) {
        d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_RCR);
        d &= ~SLOT_EN;
        ocp_write_word (tp, MCU_TYPE_PLA, PLA_RCR, d);

        d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_CPCR);
        d |= FLOW_CTRL_EN;
        ocp_write_word (tp, MCU_TYPE_PLA, PLA_CPCR, d);

        ocp_write_word (tp, MCU_TYPE_USB, USB_FC_TIMER,
                        CTRL_TIMER_EN | (600 / 8));

        d = ocp_read_word (tp, MCU_TYPE_USB, USB_FW_CTRL);
        if (!(ocp_read_word (tp, MCU_TYPE_PLA, PLA_POL_GPIO_CTRL) &
              DACK_DET_EN))
            d |= FLOW_CTRL_PATCH_2;
        d &= ~AUTO_SPEEDUP;
        ocp_write_word (tp, MCU_TYPE_USB, USB_FW_CTRL, d);

        d = ocp_read_word (tp, MCU_TYPE_USB, USB_FW_TASK);
        d |= FC_PATCH_TASK;
        ocp_write_word (tp, MCU_TYPE_USB, USB_FW_TASK, d);
    }

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3);
    d &= ~PLA_MCU_SPDWN_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_EXTRA_STATUS);
    if (ocp_read_byte (tp, MCU_TYPE_PLA, PLA_PHYSTATUS) & LINK_STATUS)
        d |= CUR_LINK_OK;
    else
        d &= ~CUR_LINK_OK;
    d |= POLL_LINK_CHG;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_EXTRA_STATUS, d);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_USB_CTRL);
    d &= ~(RX_AGG_DISABLE | RX_ZERO_EN);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_CTRL, d);

    if (tp->version < RTL_VER_12) {
        d = ocp_read_byte (tp, MCU_TYPE_USB, USB_BMU_CONFIG);
        d |= ACT_ODMA;
        ocp_write_byte (tp, MCU_TYPE_USB, USB_BMU_CONFIG, d);
    }

    rtl_tally_reset (tp);
    tp->coalesce = 15000U;
}

static void
rtl8156_up (R8152Dev *tp)
{
    uint32_t d;

    r8153b_u1u2en (tp, false);
    r8153_u2p3en (tp, false);
    r8153_disable_aldps (tp);

    rxdy_gated_en (tp, true);

    d = ocp_read_dword (tp, MCU_TYPE_PLA, PLA_RCR);
    d &= ~RCR_ACPT_ALL;
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RCR, d);

    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, 0x00);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_TXEMP, true, 50);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_TCR0, TCR0_TX_EMPTY,
                        true, 50);

    rtl8152_nic_reset (tp);
    rtl_reset_bmu (tp);

    d = ocp_read_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL);
    d &= ~NOW_IS_OOB;
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7);
    d &= ~MCU_BORW_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7, d);

    rtl_rx_vlan_en (tp, false);

    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RMS, RTL8153_RMS);
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_MTPS, MTPS_JUMBO);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RX_FIFO_FULL, 6144 / 16);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RX_FIFO_EMPTY, 12288 / 16);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_TXFIFO_CTRL, 512 / 64);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_TXFIFO_FULL, 2048 / 16);

    if (tp->version == RTL_VER_10 || tp->version == RTL_VER_11) {
        d = ocp_read_word (tp, MCU_TYPE_USB, USB_BMU_CONFIG);
        d |= ACT_ODMA;
        ocp_write_word (tp, MCU_TYPE_USB, USB_BMU_CONFIG, d);
    }

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_RXFIFO_FULL);
    d = (d & ~RXFIFO_FULL_MASK) | 0x08;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RXFIFO_FULL, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3);
    d &= ~PLA_MCU_SPDWN_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL3, d);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_SPEED_OPTION);
    d &= ~(RG_PWRDN_EN | ALL_SPEED_OFF);
    ocp_write_word (tp, MCU_TYPE_USB, USB_SPEED_OPTION, d);

    ocp_write_dword (tp, MCU_TYPE_USB, USB_RX_BUF_TH, 0x00600400U);
}

static void
r8152b_init (R8152Dev *tp)
{
    uint32_t d;
    uint16_t data;

    r8152b_disable_aldps (tp);
    data = r8152_mdio_read (tp, MII_BMCR);
    if (data & BMCR_PDOWN) {
        data &= ~BMCR_PDOWN;
        r8152_mdio_write (tp, MII_BMCR, data);
    }

    if (tp->version == RTL_VER_01) {
        d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_LED_FEATURE);
        d &= ~LED_MODE_MASK;
        ocp_write_word (tp, MCU_TYPE_PLA, PLA_LED_FEATURE, d);
    }

    r8152_power_cut_en (tp, false);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR);
    d |= TX_10M_IDLE_EN | PFM_PWM_SWITCH;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_PHY_PWR, d);

    d = ocp_read_dword (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL);
    d &= ~MCU_CLK_RATIO_MASK;
    d |= MCU_CLK_RATIO | D3_CLK_GATED_EN;
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_MAC_PWR_CTRL, d);

    d = GPHY_STS_MSK | SPEED_DOWN_MSK | SPDWN_RXDV_MSK | SPDWN_LINKCHG_MSK;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_GPHY_INTR_IMR, d);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_USB_TIMER);
    d |= BIT(15);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_TIMER, d);
    ocp_write_word (tp, MCU_TYPE_USB, 0xCBFC, 0x03E8);
    d &= ~BIT(15);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_TIMER, d);

    r8152b_enable_fc (tp);
    rtl_tally_reset (tp);

    d = ocp_read_word (tp, MCU_TYPE_USB, USB_USB_CTRL);
    d &= ~(RX_AGG_DISABLE | RX_ZERO_EN);
    ocp_write_word (tp, MCU_TYPE_USB, USB_USB_CTRL, d);
}

static void
r8152b_up (R8152Dev *tp)
{
    uint32_t d;
    r8152b_disable_aldps (tp);

    d = ocp_read_dword (tp, MCU_TYPE_PLA, PLA_RCR);
    d &= ~RCR_ACPT_ALL;
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RCR, d);

    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, 0x00);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_PHY_PWR,
                        PLA_PHY_PWR_TXEMP, true, 50);
    r8152_wait_for_bit (tp, false, MCU_TYPE_PLA, PLA_TCR0, TCR0_TX_EMPTY,
                        true, 50);
    rxdy_gated_en (tp, true);

    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CRWECR, CRWECR_NORAML);
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, 0x00);

    d = ocp_read_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL);
    d &= ~NOW_IS_OOB;
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_OOB_CTRL, d);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7);
    d &= ~MCU_BORW_EN;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_SFF_STS_7, d);

    rtl8152_reinit_ll (tp);
    rtl8152_nic_reset (tp);

    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL0, RXFIFO_THR1_NORMAL);
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL1, RXFIFO_THR2_HIGH);
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_RXFIFO_CTRL2, RXFIFO_THR3_HIGH);
    ocp_write_dword (tp, MCU_TYPE_PLA, PLA_TXFIFO_CTRL, TXFIFO_THR_NORMAL);

    ocp_write_byte (tp, MCU_TYPE_USB, USB_TX_AGG, TX_AGG_MAX_THRESHOLD);
    ocp_write_dword (tp, MCU_TYPE_USB, USB_RX_BUF_TH, RX_THR_HIGH);
    ocp_write_dword (tp, MCU_TYPE_USB, USB_TX_DMA,
                     TEST_MODE_DISABLE | TX_SIZE_ADJUST1);
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_RMS, RTL8152_RMS);

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_TCR0);
    d |= TCR0_AUTO_FIFO;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_TCR0, d);

    r8152b_enable_aldps (tp);
}

static void
rtl8153_enable (R8152Dev *tp)
{
    uint32_t d;
    uint32_t early_sz = (R8152_RX_AGG_BUF_SZ - RTL8153_RMS - R8152_RX_DESC_LEN);
    uint32_t early_tmr = tp->coalesce / 8;

    d = ocp_read_word (tp, MCU_TYPE_PLA, PLA_EEEP_CR);
    d &= ~EEEP_CR_EEEP_TX;
    ocp_write_word (tp, MCU_TYPE_PLA, PLA_EEEP_CR, d);

    if (tp->version >= RTL_VER_12 && tp->version <= RTL_VER_15) {
        d = ocp_read_word (tp, MCU_TYPE_USB, USB_RX_AGGR_NUM);
        d &= ~RX_AGGR_NUM_MASK;
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_AGGR_NUM, d);
    }

    if (tp->version == RTL_VER_08 || tp->version == RTL_VER_09 ||
        tp->version == RTL_VER_14) {
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_TIMEOUT, 128 / 8);
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EXTRA_AGGR_TMR, early_tmr);
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_SIZE, early_sz / 8);
    } else if (tp->version >= RTL_VER_10 && tp->version <= RTL_VER_15) {
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_TIMEOUT, 640 / 8);
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EXTRA_AGGR_TMR, early_tmr);
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_SIZE, early_sz / 8);
    } else {
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_TIMEOUT, early_tmr);
        ocp_write_word (tp, MCU_TYPE_USB, USB_RX_EARLY_SIZE, early_sz / 4);
    }

    if (tp->version >= RTL_VER_09 && tp->version <= RTL_VER_15) {
        d = ocp_read_word (tp, MCU_TYPE_USB, USB_FW_TASK);
        d &= ~FC_PATCH_TASK;
        ocp_write_word (tp, MCU_TYPE_USB, USB_FW_TASK, d);
        usleep (1500);
        d |= FC_PATCH_TASK;
        ocp_write_word (tp, MCU_TYPE_USB, USB_FW_TASK, d);
    }

    r8152b_reset_packet_filter (tp);
    d = ocp_read_byte (tp, MCU_TYPE_PLA, PLA_CR);
    d |= PLA_CR_RE | PLA_CR_TE;
    ocp_write_byte (tp, MCU_TYPE_PLA, PLA_CR, d);

    if (tp->version >= RTL_VER_08) {
        ocp_write_byte (tp, MCU_TYPE_USB, USB_UPT_RXDMA_OWN,
                        OWN_UPDATE | OWN_CLEAR);
    }

    rxdy_gated_en (tp, false);
    rtl8152_set_rx_mode (tp);
}

static void
rtl8152_set_autoneg_1000 (R8152Dev *tp)
{
    uint16_t anar = r8152_mdio_read (tp, MII_ADVERTISE);
    anar |= ADVERTISE_10HALF | ADVERTISE_10FULL | ADVERTISE_100HALF |
            ADVERTISE_100FULL;
    if (tp->supports_gmii) {
        uint16_t gbcr = r8152_mdio_read (tp, MII_CTRL1000);
        gbcr |= ADVERTISE_1000FULL | ADVERTISE_1000HALF;
        r8152_mdio_write (tp, MII_CTRL1000, gbcr);
    }
    r8152_mdio_write (tp, MII_ADVERTISE, anar);
    r8152_mdio_write (tp, MII_BMCR,
                      BMCR_ANENABLE | BMCR_ANRESTART | BMCR_RESET);
}

int
r8152_usb_init (int usb_fd, int ep_in, int ep_out, int max_pkt_size,
                uint8_t mac_out[6], uint8_t *ver_out)
{
    R8152Dev tp;
    memset (&tp, 0, sizeof (tp));
    tp.usb_fd = usb_fd;
    tp.coalesce = (max_pkt_size >= 1024) ? 15000U : 85000U;

    uint16_t tcr_raw = ocp_read_word (&tp, MCU_TYPE_PLA, PLA_TCR1);
    uint16_t tcr = tcr_raw & VERSION_MASK;
    for (size_t i = 0; i < sizeof (r8152_versions) / sizeof (r8152_versions[0]);
         i++) {
        if (tcr == r8152_versions[i].tcr) {
            tp.version = r8152_versions[i].version;
            tp.supports_gmii = r8152_versions[i].gmii;
            break;
        }
    }

    RLOGI ("r8152_usb_init: tcr=0x%04x version=%u gmii=%d", tcr, tp.version,
           tp.supports_gmii ? 1 : 0);
    if (tp.version == RTL_VER_UNKNOWN) {
        RLOGE ("r8152_usb_init: unknown chip version (tcr=0x%04x)", tcr_raw);
        return -1;
    }

    uint8_t idr[8] = { 0 };
    if (generic_ocp_read (&tp, PLA_IDR, 8, idr, MCU_TYPE_PLA) < 0) {
        RLOGE ("r8152_usb_init: failed to read PLA_IDR MAC");
        return -2;
    }
    memcpy (mac_out, idr, 6);
    RLOGI ("r8152_usb_init: MAC=%02x:%02x:%02x:%02x:%02x:%02x", mac_out[0],
           mac_out[1], mac_out[2], mac_out[3], mac_out[4], mac_out[5]);

    if (tp.version >= RTL_VER_10 && tp.version <= RTL_VER_15 &&
        tp.version != RTL_VER_14) {
        r8156_init (&tp);
        rtl8156_up (&tp);
    } else if (tp.version == RTL_VER_08 || tp.version == RTL_VER_09 ||
               tp.version == RTL_VER_14) {
        r8153b_init (&tp);
        r8153_first_init (&tp);
    } else if (tp.version >= RTL_VER_03 && tp.version <= RTL_VER_06) {
        r8153_init (&tp);
        r8153_u1u2en (&tp, false);
        r8153_disable_aldps (&tp);
        r8153_first_init (&tp);
        r8153_u2p3en (&tp, false);
    } else {
        r8152b_init (&tp);
        r8152b_up (&tp);
    }

    uint8_t speed = ocp_read_byte (&tp, MCU_TYPE_PLA, PLA_PHYSTATUS);
    if (!(speed & LINK_STATUS)) {
        RLOGI ("r8152_usb_init: link down (0x%02x), restarting autoneg", speed);
        rtl8152_set_autoneg_1000 (&tp);
        for (int i = 0; i < 30; i++) {
            usleep (100000);
            speed = ocp_read_byte (&tp, MCU_TYPE_PLA, PLA_PHYSTATUS);
            if (speed & LINK_STATUS)
                break;
        }
    }
    RLOGI ("r8152_usb_init: PLA_PHYSTATUS=0x%02x (link=%s)", speed,
           (speed & LINK_STATUS) ? "UP" : "DOWN");

    {
        unsigned int ep_in_u = (unsigned int)ep_in;
        unsigned int ep_out_u = (unsigned int)ep_out;
        int r_in = ioctl (usb_fd, USBDEVFS_CLEAR_HALT, &ep_in_u);
        int r_out = ioctl (usb_fd, USBDEVFS_CLEAR_HALT, &ep_out_u);
        RLOGI ("r8152_usb_init: CLEAR_HALT ep_in=0x%02x (rc=%d errno=%d) ep_out=0x%02x (rc=%d errno=%d)",
               ep_in_u, r_in, r_in < 0 ? errno : 0, ep_out_u, r_out,
               r_out < 0 ? errno : 0);
    }

    rtl8153_enable (&tp);
    RLOGI ("r8152_usb_init: enabled PLA_CR=0x%02x PLA_RCR=0x%08x",
           ocp_read_byte (&tp, MCU_TYPE_PLA, PLA_CR),
           ocp_read_dword (&tp, MCU_TYPE_PLA, PLA_RCR));

    if (ver_out)
        *ver_out = tp.version;
    return 0;
}

void
r8152_usb_disable (int usb_fd, uint8_t version)
{
    R8152Dev tp;
    memset (&tp, 0, sizeof (tp));
    tp.usb_fd = usb_fd;
    tp.version = version;

    if (version >= RTL_VER_10 && version <= RTL_VER_15 &&
        version != RTL_VER_14) {
        ocp_write_word (&tp, MCU_TYPE_PLA, PLA_RX_FIFO_FULL, 0);
        ocp_write_word (&tp, MCU_TYPE_PLA, PLA_RX_FIFO_EMPTY, 0);
    }

    uint32_t d = ocp_read_dword (&tp, MCU_TYPE_PLA, PLA_RCR);
    d &= ~RCR_ACPT_ALL;
    ocp_write_dword (&tp, MCU_TYPE_PLA, PLA_RCR, d);
    rxdy_gated_en (&tp, true);
    rtl8152_wait_fifo_empty (&tp);
    rtl8152_nic_reset (&tp);
    if (version >= RTL_VER_03)
        rtl_reset_bmu (&tp);
}
