/*
 * Copyright (c) 2024, sakumisu
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NE301: host CDC-NCM adapted to local CherryUSB (usbh_cdc_ecm-style sync
 * RX thread + NTB16 parse). Match Quectel AT+QCFG="usbnet",5.
 */
#include "usbh_core.h"
#include "usbh_cdc_ncm.h"

#undef USB_DBG_TAG
#define USB_DBG_TAG "usbh_cdc_ncm"
#include "usb_log.h"

#define DEV_FORMAT "/dev/cdc_ncm"

#define DESC_bLength            0
#define DESC_bDescriptorType    1
#define DESC_bDescriptorSubType 2
#define INTF_DESC_bInterfaceNumber  2

#define CONFIG_USBHOST_CDC_NCM_ETH_MAX_SEGSZE 1514U

#if CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE > (16 * 1024)
#error "CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE must be less than 16K"
#endif

static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_cdc_ncm_rx_buffer[USB_ALIGN_UP(CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE, CONFIG_USB_ALIGN_SIZE)];
static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_cdc_ncm_tx_buffer[USB_ALIGN_UP(CONFIG_USBHOST_CDC_NCM_ETH_MAX_TX_SIZE, CONFIG_USB_ALIGN_SIZE)];
static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_cdc_ncm_int_buffer[USB_ALIGN_UP(16, CONFIG_USB_ALIGN_SIZE)];
static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_cdc_ncm_buf[USB_ALIGN_UP(32, CONFIG_USB_ALIGN_SIZE)];

static struct usbh_cdc_ncm g_cdc_ncm_class;

uint32_t usbh_cdc_ncm_tx_ntb_max(void)
{
    uint32_t out_max = g_cdc_ncm_class.ntb_param.dwNtbOutMaxSize;
    if (out_max == 0 || out_max > CONFIG_USBHOST_CDC_NCM_ETH_MAX_TX_SIZE) {
        out_max = CONFIG_USBHOST_CDC_NCM_ETH_MAX_TX_SIZE;
    }
    return out_max;
}

uint8_t usbh_cdc_ncm_tx_max_datagrams(void)
{
    uint16_t dg = g_cdc_ncm_class.ntb_param.wNtbOutMaxDatagrams;
    if (dg == 0 || dg > 15) {
        return 15;
    }
    return (uint8_t)dg;
}

static int usbh_cdc_ncm_get_ntb_parameters(struct usbh_cdc_ncm *cdc_ncm_class)
{
    struct usb_setup_packet *setup;
    int ret;

    if (!cdc_ncm_class || !cdc_ncm_class->hport) {
        return -USB_ERR_INVAL;
    }
    setup = cdc_ncm_class->hport->setup;

    setup->bmRequestType = USB_REQUEST_DIR_IN | USB_REQUEST_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    setup->bRequest = CDC_REQUEST_GET_NTB_PARAMETERS;
    setup->wValue = 0;
    setup->wIndex = cdc_ncm_class->ctrl_intf;
    setup->wLength = sizeof(struct cdc_ncm_ntb_parameters);

    ret = usbh_control_transfer(cdc_ncm_class->hport, setup, g_cdc_ncm_buf);
    if (ret < 0) {
        return ret;
    }
    memcpy(&cdc_ncm_class->ntb_param, g_cdc_ncm_buf, sizeof(struct cdc_ncm_ntb_parameters));
    return 0;
}

/* Linux cdc_ncm always does these; without them some modems keep a tiny
 * default NTB input size and ACK/RX aggregation stays crippled. */
static int usbh_cdc_ncm_set_ntb_format(struct usbh_cdc_ncm *cdc_ncm_class, uint16_t ntb16)
{
    struct usb_setup_packet *setup;

    if (!cdc_ncm_class || !cdc_ncm_class->hport) {
        return -USB_ERR_INVAL;
    }
    setup = cdc_ncm_class->hport->setup;
    setup->bmRequestType = USB_REQUEST_DIR_OUT | USB_REQUEST_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    setup->bRequest = CDC_REQUEST_SET_NTB_FORMAT;
    setup->wValue = ntb16 ? 0x0000 : 0x0001; /* 0=NTB16, 1=NTB32 */
    setup->wIndex = cdc_ncm_class->ctrl_intf;
    setup->wLength = 0;
    return usbh_control_transfer(cdc_ncm_class->hport, setup, NULL);
}

static int usbh_cdc_ncm_set_ntb_input_size(struct usbh_cdc_ncm *cdc_ncm_class, uint32_t size)
{
    struct usb_setup_packet *setup;
    int ret;

    if (!cdc_ncm_class || !cdc_ncm_class->hport || size < 2048) {
        return -USB_ERR_INVAL;
    }
    setup = cdc_ncm_class->hport->setup;
    memset(g_cdc_ncm_buf, 0, 8);
    g_cdc_ncm_buf[0] = (uint8_t)(size & 0xff);
    g_cdc_ncm_buf[1] = (uint8_t)((size >> 8) & 0xff);
    g_cdc_ncm_buf[2] = (uint8_t)((size >> 16) & 0xff);
    g_cdc_ncm_buf[3] = (uint8_t)((size >> 24) & 0xff);

    setup->bmRequestType = USB_REQUEST_DIR_OUT | USB_REQUEST_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    setup->bRequest = CDC_REQUEST_SET_NTB_INPUT_SIZE;
    setup->wValue = 0;
    setup->wIndex = cdc_ncm_class->ctrl_intf;
    setup->wLength = 4;
    ret = usbh_control_transfer(cdc_ncm_class->hport, setup, g_cdc_ncm_buf);
    return ret < 0 ? ret : 0;
}

int usbh_cdc_ncm_get_connect_status(struct usbh_cdc_ncm *cdc_ncm_class)
{
    int ret;

    if (!cdc_ncm_class || !cdc_ncm_class->intin) {
        return -USB_ERR_INVAL;
    }

    usbh_int_urb_fill(&cdc_ncm_class->intin_urb, cdc_ncm_class->hport, cdc_ncm_class->intin,
                      g_cdc_ncm_int_buffer, 16, 2000, NULL, NULL);
    ret = usbh_submit_urb(&cdc_ncm_class->intin_urb);
    if (ret < 0) {
        return ret;
    }

    if (g_cdc_ncm_int_buffer[1] == CDC_ECM_NOTIFY_CODE_NETWORK_CONNECTION) {
        if (g_cdc_ncm_int_buffer[2] == CDC_ECM_NET_CONNECTED) {
            cdc_ncm_class->connect_status = true;
        } else {
            cdc_ncm_class->connect_status = false;
        }
    } else if (g_cdc_ncm_int_buffer[1] == CDC_ECM_NOTIFY_CODE_CONNECTION_SPEED_CHANGE) {
        memcpy(cdc_ncm_class->speed, &g_cdc_ncm_int_buffer[8], 8);
    }
    return 0;
}

static int usbh_cdc_ncm_connect(struct usbh_hubport *hport, uint8_t intf)
{
    struct usb_endpoint_descriptor *ep_desc;
    int ret;
    uint8_t altsetting = 0;
    char mac_buffer[12];
    uint8_t *p;
    uint8_t cur_iface = 0xff;
    uint8_t mac_str_idx = 0xff;
    uint32_t desc_len = 0;

    struct usbh_cdc_ncm *cdc_ncm_class = &g_cdc_ncm_class;

    memset(cdc_ncm_class, 0, sizeof(struct usbh_cdc_ncm));

    cdc_ncm_class->hport = hport;
    cdc_ncm_class->ctrl_intf = intf;
    cdc_ncm_class->data_intf = intf + 1;

    hport->config.intf[intf].priv = cdc_ncm_class;
    hport->config.intf[intf + 1].priv = NULL;

    p = hport->raw_config_desc;
    while (p[DESC_bLength]) {
        switch (p[DESC_bDescriptorType]) {
            case USB_DESCRIPTOR_TYPE_INTERFACE:
                cur_iface = p[INTF_DESC_bInterfaceNumber];
                break;
            case CDC_CS_INTERFACE:
                if ((cur_iface == cdc_ncm_class->ctrl_intf) &&
                    p[DESC_bDescriptorSubType] == CDC_FUNC_DESC_ETHERNET_NETWORKING) {
                    struct cdc_eth_descriptor *desc = (struct cdc_eth_descriptor *)p;
                    mac_str_idx = desc->iMACAddress;
                    cdc_ncm_class->max_segment_size = desc->wMaxSegmentSize;
                    goto get_mac;
                }
                break;
            default:
                break;
        }
        desc_len += p[DESC_bLength];
        p += p[DESC_bLength];
        if (desc_len > hport->config.config_desc.wTotalLength) {
            return -USB_ERR_INVAL;
        }
    }

get_mac:
    if (mac_str_idx == 0xff) {
        USB_LOG_ERR("Do not find cdc ncm mac string\r\n");
        return -1;
    }

    memset(mac_buffer, 0, 12);
    ret = usbh_get_string_desc(cdc_ncm_class->hport, mac_str_idx, (uint8_t *)mac_buffer, 12);
    if (ret < 0) {
        return ret;
    }

    for (int i = 0, j = 0; i < 12; i += 2, j++) {
        char byte_str[3];
        byte_str[0] = mac_buffer[i];
        byte_str[1] = mac_buffer[i + 1];
        byte_str[2] = '\0';
        cdc_ncm_class->mac[j] = (uint8_t)strtoul(byte_str, NULL, 16);
    }

    USB_LOG_INFO("CDC NCM MAC %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                 cdc_ncm_class->mac[0], cdc_ncm_class->mac[1], cdc_ncm_class->mac[2],
                 cdc_ncm_class->mac[3], cdc_ncm_class->mac[4], cdc_ncm_class->mac[5]);

    if (cdc_ncm_class->max_segment_size > CONFIG_USBHOST_CDC_NCM_ETH_MAX_SEGSZE) {
        USB_LOG_WRN("NCM Max Segment Size %u > %u\r\n",
                    cdc_ncm_class->max_segment_size, CONFIG_USBHOST_CDC_NCM_ETH_MAX_SEGSZE);
    }

    ret = usbh_cdc_ncm_get_ntb_parameters(cdc_ncm_class);
    if (ret < 0) {
        USB_LOG_ERR("GET_NTB_PARAMETERS failed %d\r\n", ret);
        return ret;
    }
    USB_LOG_INFO("NCM NTB in/out max: %u / %u (fmt=0x%x dg_out=%u)\r\n",
                 (unsigned)cdc_ncm_class->ntb_param.dwNtbInMaxSize,
                 (unsigned)cdc_ncm_class->ntb_param.dwNtbOutMaxSize,
                 (unsigned)cdc_ncm_class->ntb_param.bmNtbFormatsSupported,
                 (unsigned)cdc_ncm_class->ntb_param.wNtbOutMaxDatagrams);
    USB_LOG_INFO("NCM NDP out div/rem/align: %u / %u / %u\r\n",
                 (unsigned)cdc_ncm_class->ntb_param.wNdbOutDivisor,
                 (unsigned)cdc_ncm_class->ntb_param.wNdbOutPayloadRemainder,
                 (unsigned)cdc_ncm_class->ntb_param.wNdbOutAlignment);

    /* Prefer NTB16 (we only build NTH16/NDP16). */
    if (cdc_ncm_class->ntb_param.bmNtbFormatsSupported & 0x1) {
        ret = usbh_cdc_ncm_set_ntb_format(cdc_ncm_class, 1);
        if (ret < 0) {
            USB_LOG_WRN("SET_NTB_FORMAT(NTB16) failed %d (continue)\r\n", ret);
        }
    }

    {
        uint32_t ntb_in = cdc_ncm_class->ntb_param.dwNtbInMaxSize;
        if (ntb_in == 0 || ntb_in > CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE) {
            ntb_in = CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE;
        }
        ret = usbh_cdc_ncm_set_ntb_input_size(cdc_ncm_class, ntb_in);
        if (ret < 0) {
            USB_LOG_WRN("SET_NTB_INPUT_SIZE(%u) failed %d (continue)\r\n",
                        (unsigned)ntb_in, ret);
        } else {
            USB_LOG_INFO("NCM SET_NTB_INPUT_SIZE %u\r\n", (unsigned)ntb_in);
        }
    }

    ep_desc = &hport->config.intf[intf].altsetting[0].ep[0].ep_desc;
    USBH_EP_INIT(cdc_ncm_class->intin, ep_desc);

    if (hport->config.intf[intf + 1].altsetting_num > 1) {
        altsetting = hport->config.intf[intf + 1].altsetting_num - 1;
        for (uint8_t i = 0; i < hport->config.intf[intf + 1].altsetting[altsetting].intf_desc.bNumEndpoints; i++) {
            ep_desc = &hport->config.intf[intf + 1].altsetting[altsetting].ep[i].ep_desc;
            if (ep_desc->bEndpointAddress & 0x80) {
                USBH_EP_INIT(cdc_ncm_class->bulkin, ep_desc);
            } else {
                USBH_EP_INIT(cdc_ncm_class->bulkout, ep_desc);
            }
        }
        USB_LOG_INFO("Select cdc ncm altsetting: %d\r\n", altsetting);
        usbh_set_interface(cdc_ncm_class->hport, cdc_ncm_class->data_intf, altsetting);
    } else {
        for (uint8_t i = 0; i < hport->config.intf[intf + 1].altsetting[0].intf_desc.bNumEndpoints; i++) {
            ep_desc = &hport->config.intf[intf + 1].altsetting[0].ep[i].ep_desc;
            if (ep_desc->bEndpointAddress & 0x80) {
                USBH_EP_INIT(cdc_ncm_class->bulkin, ep_desc);
            } else {
                USBH_EP_INIT(cdc_ncm_class->bulkout, ep_desc);
            }
        }
    }

    strncpy(hport->config.intf[intf].devname, DEV_FORMAT, CONFIG_USBHOST_DEV_NAMELEN);
    USB_LOG_INFO("Register CDC NCM Class:%s\r\n", hport->config.intf[intf].devname);

    usbh_cdc_ncm_run(cdc_ncm_class);
    return 0;
}

static int usbh_cdc_ncm_disconnect(struct usbh_hubport *hport, uint8_t intf)
{
    struct usbh_cdc_ncm *cdc_ncm_class = (struct usbh_cdc_ncm *)hport->config.intf[intf].priv;

    if (cdc_ncm_class) {
        /* Freeze TX/RX and unpublish the name BEFORE kill/memset.
         *
         * Prior bug (iperf + USB jiggle → `un tx error: -13` then dead CLI /
         * IWDG): kill woke ncm_rx, hub msleep'd, ncm_rx still found
         * `/dev/cdc_ncm` (devname+priv intact) and called
         * get_connect_status() which re-submitted int URB on a dying class;
         * then memset wiped the URB under that submit → silent hang.
         * schedule_other() before kill made this worse (hub dropped prio
         * while waiters were still blocked). */
        cdc_ncm_class->connect_status = false;
        if (hport->config.intf[intf].devname[0] != '\0') {
            USB_LOG_INFO("Unregister CDC NCM Class:%s\r\n", hport->config.intf[intf].devname);
            hport->config.intf[intf].devname[0] = '\0';
            usbh_cdc_ncm_stop(cdc_ncm_class);
        }
        hport->config.intf[intf].priv = NULL;
        if ((intf + 1U) < CONFIG_USBHOST_MAX_INTERFACES) {
            hport->config.intf[intf + 1].priv = NULL;
        }

        if (cdc_ncm_class->bulkin) {
            usbh_kill_urb(&cdc_ncm_class->bulkin_urb);
        }
        if (cdc_ncm_class->bulkout) {
            usbh_kill_urb(&cdc_ncm_class->bulkout_urb);
        }
        if (cdc_ncm_class->intin) {
            usbh_kill_urb(&cdc_ncm_class->intin_urb);
        }

        /* Fail any late eth_output/rx check without touching USB again. */
        cdc_ncm_class->bulkin = NULL;
        cdc_ncm_class->bulkout = NULL;
        cdc_ncm_class->intin = NULL;
        cdc_ncm_class->hport = NULL;

        /* Same-prio ncm_rx must observe SHUTDOWN, fail find_class (name
         * cleared), and finish chan_free before we wipe URB memory. */
        usb_osal_msleep(50);

        memset(cdc_ncm_class, 0, sizeof(struct usbh_cdc_ncm));
    }
    return 0;
}

void usbh_cdc_ncm_rx_thread(CONFIG_USB_OSAL_THREAD_SET_ARGV)
{
    uint32_t rx_len;
    int ret;

    (void)CONFIG_USB_OSAL_THREAD_GET_ARGV;
    USB_LOG_INFO("Create cdc ncm rx thread\r\n");

find_class:
    g_cdc_ncm_class.connect_status = false;
    if (usbh_find_class_instance("/dev/cdc_ncm") == NULL) {
        goto delete;
    }
    /* Never re-arm URBs against a half-dead class (disconnect nulls these
     * before memset; find_class may briefly race until priv is cleared). */
    if (g_cdc_ncm_class.hport == NULL || g_cdc_ncm_class.intin == NULL ||
        !g_cdc_ncm_class.hport->connected) {
        usb_osal_msleep(50);
        if (usbh_find_class_instance("/dev/cdc_ncm") == NULL) {
            goto delete;
        }
        goto find_class;
    }

    while (g_cdc_ncm_class.connect_status == false) {
        if (g_cdc_ncm_class.hport == NULL || g_cdc_ncm_class.intin == NULL ||
            !g_cdc_ncm_class.hport->connected ||
            usbh_find_class_instance("/dev/cdc_ncm") == NULL) {
            goto find_class;
        }
        ret = usbh_cdc_ncm_get_connect_status(&g_cdc_ncm_class);
        if (ret < 0) {
            if (ret == -USB_ERR_NAK) {
                g_cdc_ncm_class.connect_status = true;
                USB_LOG_WRN("ncm: no NETWORK_CONNECTION yet, assume link up\r\n");
                break;
            }
            if (ret == -USB_ERR_NOTCONN || ret == -USB_ERR_SHUTDOWN ||
                ret == -USB_ERR_NODEV) {
                goto find_class;
            }
            usb_osal_msleep(100);
            goto find_class;
        }
        usb_osal_msleep(128);
    }

    while (1) {
        if (g_cdc_ncm_class.hport == NULL || g_cdc_ncm_class.bulkin == NULL ||
            !g_cdc_ncm_class.hport->connected) {
            goto find_class;
        }
        /* Finite RX timeout so a missed kill/DISCINT cannot park forever. */
        usbh_bulk_urb_fill(&g_cdc_ncm_class.bulkin_urb, g_cdc_ncm_class.hport, g_cdc_ncm_class.bulkin,
                           g_cdc_ncm_rx_buffer, CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE,
                           1000, NULL, NULL);
        ret = usbh_submit_urb(&g_cdc_ncm_class.bulkin_urb);
        if (ret < 0) {
            if (ret == -USB_ERR_TIMEOUT) {
                continue;
            }
            if (ret == -USB_ERR_NAK) {
                usb_osal_thread_schedule_other();
                continue;
            }
            if (ret == -USB_ERR_NOTCONN || ret == -USB_ERR_SHUTDOWN ||
                ret == -USB_ERR_NODEV) {
                /* Port/class is gone — do not re-enter get_connect_status.
                 * run() creates a fresh RX thread on the next enumerate. */
                USB_LOG_WRN("ncm rx: port gone (submit %d)\r\n", ret);
                usbh_cdc_ncm_rx_fault(ret);
                goto delete;
            }
            usbh_cdc_ncm_rx_fault(ret);
            goto find_class;
        }

        rx_len = g_cdc_ncm_class.bulkin_urb.actual_length;
        if (rx_len == 0) {
            continue;
        }
        if (rx_len > CONFIG_USBHOST_CDC_NCM_ETH_MAX_RX_SIZE) {
            USB_LOG_ERR("ncm rx overflow %u\r\n", (unsigned)rx_len);
            continue;
        }
        if (rx_len < sizeof(struct cdc_ncm_nth16)) {
            continue;
        }

        {
            struct cdc_ncm_nth16 *nth16 = (struct cdc_ncm_nth16 *)&g_cdc_ncm_rx_buffer[0];
            struct cdc_ncm_ndp16 *ndp16;
            uint16_t datagram_num;
            uint16_t i;

            if ((nth16->dwSignature != CDC_NCM_NTH16_SIGNATURE) ||
                (nth16->wHeaderLength != 12) ||
                (nth16->wBlockLength > rx_len)) {
                USB_LOG_ERR("invalid rx nth16\r\n");
                continue;
            }
            if (nth16->wNdpIndex < sizeof(struct cdc_ncm_nth16) ||
                (nth16->wNdpIndex & 3) ||
                nth16->wNdpIndex > rx_len - sizeof(struct cdc_ncm_ndp16)) {
                USB_LOG_ERR("invalid rx ndp16 index\r\n");
                continue;
            }

            ndp16 = (struct cdc_ncm_ndp16 *)&g_cdc_ncm_rx_buffer[nth16->wNdpIndex];
            if ((ndp16->dwSignature != CDC_NCM_NDP16_SIGNATURE_NCM0) &&
                (ndp16->dwSignature != CDC_NCM_NDP16_SIGNATURE_NCM1)) {
                USB_LOG_ERR("invalid rx ndp16\r\n");
                continue;
            }
            if (ndp16->wLength < 8 + 4 || (ndp16->wLength & 3) ||
                ndp16->wLength > rx_len - nth16->wNdpIndex) {
                USB_LOG_ERR("invalid rx ndp16 length\r\n");
                continue;
            }

            datagram_num = (uint16_t)((ndp16->wLength - 8) / 4);
            for (i = 0; i < datagram_num; i++) {
                struct cdc_ncm_ndp16_datagram *dg =
                    (struct cdc_ncm_ndp16_datagram *)&g_cdc_ncm_rx_buffer[nth16->wNdpIndex + 8 + 4 * i];
                if (!dg->wDatagramIndex && !dg->wDatagramLength) {
                    break;
                }
                if (dg->wDatagramIndex < sizeof(struct cdc_ncm_nth16) ||
                    dg->wDatagramIndex > rx_len ||
                    !dg->wDatagramLength ||
                    dg->wDatagramLength > rx_len - dg->wDatagramIndex) {
                    USB_LOG_ERR("invalid rx datagram range\r\n");
                    break;
                }
                usbh_cdc_ncm_eth_input(&g_cdc_ncm_rx_buffer[dg->wDatagramIndex], dg->wDatagramLength);
            }
        }
    }

delete:
    USB_LOG_INFO("Delete cdc ncm rx thread\r\n");
    usb_osal_thread_delete(NULL);
}

__WEAK void usbh_cdc_ncm_rx_fault(int err)
{
    (void)err;
}

uint8_t *usbh_cdc_ncm_get_eth_txbuf(void)
{
    /* eth payload starts after NTH16 (12) + pad to 16 for 4-byte align */
    return &g_cdc_ncm_tx_buffer[16];
}

int usbh_cdc_ncm_eth_output_multi(const uint8_t *const *frames, const uint16_t *lens, uint8_t count)
{
    struct cdc_ncm_nth16 *nth16;
    struct cdc_ncm_ndp16 *ndp16;
    uint32_t payload_end;
    uint32_t ndp_index;
    uint32_t ndp_len;
    uint32_t block;
    uint32_t out_max;
    uint32_t dg_div;
    uint32_t dg_rem;
    uint32_t ndp_align;
    uint16_t mps;
    uint16_t idx[16];
    uint8_t i;
    uint8_t dg_max;

    if (g_cdc_ncm_class.connect_status == false ||
        g_cdc_ncm_class.hport == NULL ||
        g_cdc_ncm_class.bulkout == NULL ||
        !g_cdc_ncm_class.hport->connected) {
        return -USB_ERR_NOTCONN;
    }
    if (frames == NULL || lens == NULL || count == 0 || count > 15) {
        return -USB_ERR_INVAL;
    }

    dg_max = usbh_cdc_ncm_tx_max_datagrams();
    if (count > dg_max) {
        return -USB_ERR_INVAL;
    }

    out_max = usbh_cdc_ncm_tx_ntb_max();
    dg_div = g_cdc_ncm_class.ntb_param.wNdbOutDivisor;
    dg_rem = g_cdc_ncm_class.ntb_param.wNdbOutPayloadRemainder;
    ndp_align = g_cdc_ncm_class.ntb_param.wNdbOutAlignment;
    if (dg_div < 4) {
        dg_div = 4;
    }
    if (ndp_align < 4) {
        ndp_align = 4;
    }
    mps = USB_GET_MAXPACKETSIZE(g_cdc_ncm_class.bulkout->wMaxPacketSize);
    if (mps == 0) {
        mps = 512;
    }

    /* First datagram at a legal NDP-out payload remainder (min 16 for NTH16 pad). */
    payload_end = 16;
    if (payload_end < dg_rem) {
        payload_end = dg_rem;
    }
    while ((payload_end % dg_div) != (dg_rem % dg_div)) {
        payload_end++;
    }

    memset(g_cdc_ncm_tx_buffer, 0, out_max);

    for (i = 0; i < count; i++) {
        uint32_t next;
        if (frames[i] == NULL || lens[i] == 0) {
            return -USB_ERR_INVAL;
        }
        if (i > 0) {
            next = payload_end;
            while ((next % dg_div) != (dg_rem % dg_div)) {
                next++;
            }
            payload_end = next;
        }
        if (payload_end + lens[i] + 8 + 4U * (count + 1U) + ndp_align > out_max) {
            return -USB_ERR_NOMEM;
        }
        idx[i] = (uint16_t)payload_end;
        memcpy(&g_cdc_ncm_tx_buffer[payload_end], frames[i], lens[i]);
        payload_end += lens[i];
    }

    ndp_len = 8 + 4U * ((uint32_t)count + 1U);
    ndp_index = payload_end;
    while ((ndp_index % ndp_align) != 0) {
        ndp_index++;
    }
    block = ndp_index + ndp_len;
    /* Avoid transfer length multiple of MPS (no ZLP) — bump wBlockLength. */
    if ((block % mps) == 0) {
        block += 4;
    }
    if (block > out_max) {
        return -USB_ERR_NOMEM;
    }

    nth16 = (struct cdc_ncm_nth16 *)&g_cdc_ncm_tx_buffer[0];
    nth16->dwSignature = CDC_NCM_NTH16_SIGNATURE;
    nth16->wHeaderLength = 12;
    nth16->wSequence = g_cdc_ncm_class.bulkout_sequence++;
    nth16->wBlockLength = (uint16_t)block;
    nth16->wNdpIndex = (uint16_t)ndp_index;

    ndp16 = (struct cdc_ncm_ndp16 *)&g_cdc_ncm_tx_buffer[ndp_index];
    ndp16->dwSignature = CDC_NCM_NDP16_SIGNATURE_NCM0;
    ndp16->wLength = (uint16_t)ndp_len;
    ndp16->wNextNdpIndex = 0;
    for (i = 0; i < count; i++) {
        struct cdc_ncm_ndp16_datagram *dg =
            (struct cdc_ncm_ndp16_datagram *)&g_cdc_ncm_tx_buffer[ndp_index + 8 + 4 * i];
        dg->wDatagramIndex = idx[i];
        dg->wDatagramLength = lens[i];
    }
    {
        struct cdc_ncm_ndp16_datagram *dg_end =
            (struct cdc_ncm_ndp16_datagram *)&g_cdc_ncm_tx_buffer[ndp_index + 8 + 4 * count];
        dg_end->wDatagramIndex = 0;
        dg_end->wDatagramLength = 0;
    }

    /* Finite TX timeout; on expiry submit must NOT HCCHAR-halt (see dwc2). */
    usbh_bulk_urb_fill(&g_cdc_ncm_class.bulkout_urb, g_cdc_ncm_class.hport, g_cdc_ncm_class.bulkout,
                       g_cdc_ncm_tx_buffer, block, 800, NULL, NULL);
    return usbh_submit_urb(&g_cdc_ncm_class.bulkout_urb);
}

int usbh_cdc_ncm_eth_output(uint32_t buflen)
{
    struct cdc_ncm_nth16 *nth16;
    struct cdc_ncm_ndp16 *ndp16;
    struct cdc_ncm_ndp16_datagram *dg0;
    struct cdc_ncm_ndp16_datagram *dg1;
    uint32_t aligned;
    uint32_t block;
    uint16_t mps;

    if (g_cdc_ncm_class.connect_status == false ||
        g_cdc_ncm_class.hport == NULL ||
        g_cdc_ncm_class.bulkout == NULL ||
        !g_cdc_ncm_class.hport->connected) {
        return -USB_ERR_NOTCONN;
    }

    /* Single-datagram path (data already at offset 16 via get_eth_txbuf). */
    aligned = USB_ALIGN_UP(buflen, 4);
    block = 16 + aligned + 16;
    mps = USB_GET_MAXPACKETSIZE(g_cdc_ncm_class.bulkout->wMaxPacketSize);
    if (mps == 0) {
        mps = 512;
    }
    if ((block % mps) == 0) {
        block += 4;
    }
    if (block > CONFIG_USBHOST_CDC_NCM_ETH_MAX_TX_SIZE) {
        return -USB_ERR_NOMEM;
    }

    /* Zero pad between payload and NDP. */
    if (aligned > buflen) {
        memset(&g_cdc_ncm_tx_buffer[16 + buflen], 0, aligned - buflen);
    }

    nth16 = (struct cdc_ncm_nth16 *)&g_cdc_ncm_tx_buffer[0];
    nth16->dwSignature = CDC_NCM_NTH16_SIGNATURE;
    nth16->wHeaderLength = 12;
    nth16->wSequence = g_cdc_ncm_class.bulkout_sequence++;
    nth16->wBlockLength = (uint16_t)block;
    nth16->wNdpIndex = (uint16_t)(16 + aligned);

    ndp16 = (struct cdc_ncm_ndp16 *)&g_cdc_ncm_tx_buffer[nth16->wNdpIndex];
    ndp16->dwSignature = CDC_NCM_NDP16_SIGNATURE_NCM0;
    ndp16->wLength = 16;
    ndp16->wNextNdpIndex = 0;

    dg0 = (struct cdc_ncm_ndp16_datagram *)&g_cdc_ncm_tx_buffer[nth16->wNdpIndex + 8];
    dg0->wDatagramIndex = 16;
    dg0->wDatagramLength = (uint16_t)buflen;

    dg1 = (struct cdc_ncm_ndp16_datagram *)&g_cdc_ncm_tx_buffer[nth16->wNdpIndex + 12];
    dg1->wDatagramIndex = 0;
    dg1->wDatagramLength = 0;

    usbh_bulk_urb_fill(&g_cdc_ncm_class.bulkout_urb, g_cdc_ncm_class.hport, g_cdc_ncm_class.bulkout,
                       g_cdc_ncm_tx_buffer, block, 800, NULL, NULL);
    return usbh_submit_urb(&g_cdc_ncm_class.bulkout_urb);
}

const struct usbh_class_driver cdc_ncm_class_driver = {
    .driver_name = "cdc_ncm",
    .connect = usbh_cdc_ncm_connect,
    .disconnect = usbh_cdc_ncm_disconnect
};

CLASS_INFO_DEFINE const struct usbh_class_info cdc_ncm_class_info = {
    .match_flags = USB_CLASS_MATCH_INTF_CLASS | USB_CLASS_MATCH_INTF_SUBCLASS | USB_CLASS_MATCH_INTF_PROTOCOL,
    .bInterfaceClass = USB_DEVICE_CLASS_CDC,
    .bInterfaceSubClass = CDC_NETWORK_CONTROL_MODEL,
    .bInterfaceProtocol = CDC_COMMON_PROTOCOL_NONE,
    .id_table = NULL,
    .class_driver = &cdc_ncm_class_driver
};
