/*
 * Host driver for USB cellular modem AT Port (vendor class 0xFF bulk serial).
 * - Fast path: known Quectel VID/PID -> known AT interface binds immediately.
 * - Universal path: for unlisted PIDs (e.g. RTOS 2c7c:1000 or other vendor
 *   modems), collects vendor 0xFF/0x00/0x00 2-endpoint bulk-serial candidates
 *   and auto-probes them with "AT\r\n" on first modem init to lock onto the
 *   real AT port without touching DIAG/Log/QMI interfaces.
 */
#include <stdio.h>
#include <string.h>
#include "usbh_core.h"
#include "usbh_quectel_at.h"

#undef USB_DBG_TAG
#define USB_DBG_TAG "usbh_qat"
#include "usb_log.h"

#ifndef CONFIG_USBHOST_QUECTEL_AT_RX_SIZE
#define CONFIG_USBHOST_QUECTEL_AT_RX_SIZE 512
#endif
#ifndef CONFIG_USBHOST_QUECTEL_AT_TX_SIZE
#define CONFIG_USBHOST_QUECTEL_AT_TX_SIZE 512
#endif

#define USBH_QAT_MAX_CANDIDATES 6

struct usbh_quectel_at {
    struct usbh_hubport *hport;
    struct usb_endpoint_descriptor *bulkin;
    struct usb_endpoint_descriptor *bulkout;
    struct usbh_urb bulkin_urb;
    struct usbh_urb bulkout_urb;
    uint16_t vid;
    uint16_t pid;
    uint8_t intf;
    uint8_t in_use;
};

static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_qat_rx_buf[USB_ALIGN_UP(CONFIG_USBHOST_QUECTEL_AT_RX_SIZE, CONFIG_USB_ALIGN_SIZE)];
static USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t g_qat_tx_buf[USB_ALIGN_UP(CONFIG_USBHOST_QUECTEL_AT_TX_SIZE, CONFIG_USB_ALIGN_SIZE)];

static struct usbh_quectel_at g_qat_cands[USBH_QAT_MAX_CANDIDATES];
static volatile int8_t g_qat_active_idx = -1;
static volatile uint8_t g_qat_stop_notified = 0;

/* Known (VID, PID) -> dedicated AT interface number; returns 0xFF if unknown. */
static uint8_t usbh_qat_lookup_known_intf(uint16_t vid, uint16_t pid)
{
    static const struct {
        uint16_t vid;
        uint16_t pid;
        uint8_t intf;
    } known[] = {
        {0x2C7C, 0x0900, 4}, /* RG155U / RG155UC Linux / RG500U / RM500U */
        {0x2C7C, 0x1000, 2}, /* RG155U / RG155UCCN_SA RTOS (UNISOC 8360) */
        {0x2C7C, 0x0904, 4}, /* RG500U / RM500U variant */
        {0x2C7C, 0x0901, 2}, /* EG912U / EG915U / EC200U */
        {0x2C7C, 0x0902, 2}, /* EC200D / EG912UG */
        {0x2C7C, 0x0125, 2}, /* EC25 / EC20 / EG25 */
        {0x2C7C, 0x0121, 2}, /* EC21 */
        {0x2C7C, 0x0296, 2}, /* BG96 */
        {0x2C7C, 0x0306, 2}, /* EG06 / EP06 / EM06 */
        {0x2C7C, 0x0316, 2}, /* RG255C / RM255C */
        {0x2C7C, 0x0435, 2}, /* AG35 */
        {0x2C7C, 0x0700, 2}, /* BG95 / BG77 */
        {0x2C7C, 0x0800, 2}, /* RM500Q / RG500Q / RM502Q */
        {0x2C7C, 0x0801, 2}, /* RM520N / RG520N / RM520F */
        {0x2C7C, 0x6001, 3}, /* EC200S / EC100Y */
        {0x2C7C, 0x6002, 3}, /* EC200T */
        {0x2C7C, 0x6005, 3}, /* EC200A */
        {0x2C7C, 0x6026, 3}, /* EC200M / EC200T */
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (known[i].vid == vid && known[i].pid == pid) {
            return known[i].intf;
        }
    }
    return 0xFF;
}

static struct usbh_quectel_at *usbh_qat_get_active(void)
{
    int8_t idx = g_qat_active_idx;
    if (idx < 0 || idx >= USBH_QAT_MAX_CANDIDATES) {
        return NULL;
    }
    struct usbh_quectel_at *q = &g_qat_cands[idx];
    if (!q->in_use || q->hport == NULL || !q->hport->connected ||
        q->bulkin == NULL || q->bulkout == NULL) {
        return NULL;
    }
    return q;
}

static bool usbh_qat_has_any_candidate(void)
{
    for (int i = 0; i < USBH_QAT_MAX_CANDIDATES; i++) {
        struct usbh_quectel_at *q = &g_qat_cands[i];
        if (q->in_use && q->hport != NULL && q->hport->connected &&
            q->bulkin != NULL && q->bulkout != NULL) {
            return true;
        }
    }
    return false;
}

bool usbh_quectel_at_is_ready(void)
{
    return (usbh_qat_get_active() != NULL) || usbh_qat_has_any_candidate();
}

static int usbh_qat_slot_write(struct usbh_quectel_at *q, const uint8_t *data, uint32_t len, uint32_t timeout_ms)
{
    int ret;

    if (q == NULL || !q->in_use || q->hport == NULL || !q->hport->connected ||
        q->bulkout == NULL || data == NULL || len == 0) {
        return -USB_ERR_NOTCONN;
    }
    if (len > CONFIG_USBHOST_QUECTEL_AT_TX_SIZE) {
        return -USB_ERR_RANGE;
    }

    memcpy(g_qat_tx_buf, data, len);
    usbh_bulk_urb_fill(&q->bulkout_urb, q->hport, q->bulkout,
                       g_qat_tx_buf, len, timeout_ms ? timeout_ms : 3000,
                       NULL, NULL);
    ret = usbh_submit_urb(&q->bulkout_urb);
    if (ret < 0) {
        return ret;
    }
    return (int)len;
}

static int usbh_qat_set_dtr_rts(struct usbh_quectel_at *q, bool dtr, bool rts)
{
    struct usb_setup_packet *setup;

    if (q == NULL || !q->in_use || q->hport == NULL || !q->hport->connected ||
        q->hport->setup == NULL) {
        return -USB_ERR_NOTCONN;
    }

    setup = q->hport->setup;
    setup->bmRequestType = USB_REQUEST_DIR_OUT | USB_REQUEST_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    setup->bRequest = 0x22; /* CDC_REQUEST_SET_CONTROL_LINE_STATE */
    setup->wValue = (uint16_t)((dtr ? 0x0001U : 0U) | (rts ? 0x0002U : 0U));
    setup->wIndex = q->intf;
    setup->wLength = 0;

    return usbh_control_transfer(q->hport, setup, NULL);
}

static int usbh_qat_slot_read(struct usbh_quectel_at *q, uint8_t *buf, uint32_t buflen, uint32_t timeout_ms)
{
    int ret;
    uint32_t n;

    if (q == NULL || !q->in_use || q->hport == NULL || !q->hport->connected ||
        q->bulkin == NULL || buf == NULL || buflen == 0) {
        return -USB_ERR_NOTCONN;
    }

    /* Always submit full MPS-aligned DMA buffer (512B) to DWC2 HS host. */
    usbh_bulk_urb_fill(&q->bulkin_urb, q->hport, q->bulkin,
                       g_qat_rx_buf, CONFIG_USBHOST_QUECTEL_AT_RX_SIZE,
                       timeout_ms ? timeout_ms : 3000,
                       NULL, NULL);
    ret = usbh_submit_urb(&q->bulkin_urb);
    if (ret == -USB_ERR_NAK) {
        return 0;
    }
    if (ret < 0) {
        return ret;
    }
    n = q->bulkin_urb.actual_length;
    if (n > buflen) {
        n = buflen;
    }
    if (n > 0) {
        memcpy(buf, g_qat_rx_buf, n);
    }
    return (int)n;
}

static void usbh_qat_format_preview(const uint8_t *src, int len, char *dst, size_t dst_sz)
{
    size_t j = 0;
    if (dst_sz == 0) return;
    for (int i = 0; i < len && j + 1 < dst_sz; i++) {
        uint8_t c = src[i];
        if (c >= 0x20 && c <= 0x7E) {
            dst[j++] = (char)c;
        } else if (c == '\r') {
            if (j + 2 < dst_sz) { dst[j++] = '\\'; dst[j++] = 'r'; }
        } else if (c == '\n') {
            if (j + 2 < dst_sz) { dst[j++] = '\\'; dst[j++] = 'n'; }
        } else {
            dst[j++] = '.';
        }
    }
    dst[j] = '\0';
}

int usbh_quectel_at_auto_select(void)
{
    struct usbh_quectel_at *active = usbh_qat_get_active();
    if (active != NULL) {
        (void)usbh_qat_set_dtr_rts(active, true, true);
        usb_osal_msleep(20);
        return 0;
    }
    if (!usbh_qat_has_any_candidate()) {
        return -USB_ERR_NODEV;
    }

    /* Try each candidate bulk-serial interface with DTR/RTS + "AT\r\n" -> "OK". */
    static const uint8_t probe_cmd[] = "AT\r\n";
    static uint8_t s_probe_rsp[512];
    char preview[64];

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < USBH_QAT_MAX_CANDIDATES; i++) {
            struct usbh_quectel_at *q = &g_qat_cands[i];
            if (!q->in_use || q->hport == NULL || !q->hport->connected ||
                q->bulkin == NULL || q->bulkout == NULL) {
                continue;
            }
            int dtr_ret = usbh_qat_set_dtr_rts(q, true, true);
            usb_osal_msleep(20);

            /* Drain any pending boot URC/noise briefly. */
            int dr = usbh_qat_slot_read(q, s_probe_rsp, sizeof(s_probe_rsp) - 1, 80);

            int w = usbh_qat_slot_write(q, probe_cmd, sizeof(probe_cmd) - 1, 400);
            if (w < 0) {
                printf("[usbh_qat] probe p%d intf=%u dtr=%d drain=%d w=%d\r\n",
                       pass, (unsigned)q->intf, dtr_ret, dr, w);
                continue;
            }
            int last_r = 0;
            preview[0] = '\0';
            for (int rtry = 0; rtry < 3; rtry++) {
                memset(s_probe_rsp, 0, sizeof(s_probe_rsp));
                int n = usbh_qat_slot_read(q, s_probe_rsp, sizeof(s_probe_rsp) - 1, 350);
                last_r = n;
                if (n > 0) {
                    s_probe_rsp[n] = '\0';
                    usbh_qat_format_preview(s_probe_rsp, n, preview, sizeof(preview));
                    if (strstr((const char *)s_probe_rsp, "OK") != NULL ||
                        strstr((const char *)s_probe_rsp, "AT") != NULL) {
                        /* If only echo came back, read one more chunk for OK */
                        if (strstr((const char *)s_probe_rsp, "OK") == NULL) {
                            memset(s_probe_rsp, 0, sizeof(s_probe_rsp));
                            int n2 = usbh_qat_slot_read(q, s_probe_rsp, sizeof(s_probe_rsp) - 1, 350);
                            if (n2 > 0) {
                                s_probe_rsp[n2] = '\0';
                                usbh_qat_format_preview(s_probe_rsp, n2, preview, sizeof(preview));
                            } else {
                                continue;
                            }
                        }
                        if (strstr((const char *)s_probe_rsp, "OK") != NULL) {
                            g_qat_active_idx = (int8_t)i;
                            snprintf(q->hport->config.intf[q->intf].devname,
                                     CONFIG_USBHOST_DEV_NAMELEN, "%s", USBH_QUECTEL_AT_DEVNAME);
                            printf("[usbh_qat] Auto-selected AT port: VID=%04x PID=%04x intf=%u (dtr=%d rsp='%s')\r\n",
                                   q->vid, q->pid, (unsigned)q->intf, dtr_ret, preview);
                            return 0;
                        }
                    }
                } else if (n < 0) {
                    break;
                }
            }
            printf("[usbh_qat] probe p%d intf=%u (in=0x%02x out=0x%02x) dtr=%d drain=%d w=%d r=%d '%s'\r\n",
                   pass, (unsigned)q->intf,
                   (unsigned)q->bulkin->bEndpointAddress,
                   (unsigned)q->bulkout->bEndpointAddress,
                   dtr_ret, dr, w, last_r, preview);
        }
        if (pass == 0) {
            usb_osal_msleep(300);
        }
    }
    return -USB_ERR_TIMEOUT;
}

bool usbh_quectel_at_get_vid_pid(uint16_t *vid, uint16_t *pid)
{
    struct usbh_quectel_at *q = usbh_qat_get_active();
    if (q == NULL) {
        for (int i = 0; i < USBH_QAT_MAX_CANDIDATES; i++) {
            if (g_qat_cands[i].in_use && g_qat_cands[i].hport && g_qat_cands[i].hport->connected) {
                q = &g_qat_cands[i];
                break;
            }
        }
    }
    if (q == NULL) {
        return false;
    }
    if (vid != NULL) *vid = q->vid;
    if (pid != NULL) *pid = q->pid;
    return true;
}

uint8_t usbh_quectel_at_get_intf(void)
{
    struct usbh_quectel_at *q = usbh_qat_get_active();
    return (q != NULL) ? q->intf : 0xFF;
}

int usbh_quectel_at_write(const uint8_t *data, uint32_t len, uint32_t timeout_ms)
{
    return usbh_qat_slot_write(usbh_qat_get_active(), data, len, timeout_ms);
}

int usbh_quectel_at_read(uint8_t *buf, uint32_t buflen, uint32_t timeout_ms)
{
    return usbh_qat_slot_read(usbh_qat_get_active(), buf, buflen, timeout_ms);
}

static int usbh_quectel_at_connect(struct usbh_hubport *hport, uint8_t intf)
{
    struct usb_interface_descriptor *id = &hport->config.intf[intf].altsetting[0].intf_desc;
    struct usb_endpoint_descriptor *ep_desc;
    struct usb_endpoint_descriptor *ep_in = NULL;
    struct usb_endpoint_descriptor *ep_out = NULL;
    uint16_t vid = hport->device_desc.idVendor;
    uint16_t pid = hport->device_desc.idProduct;
    uint8_t known_intf = usbh_qat_lookup_known_intf(vid, pid);

    /* Ignore 2-interface BootROM/download modes (no network/AT function) */
    if (known_intf == 0xFF && hport->config.config_desc.bNumInterfaces <= 2) {
        return -USB_ERR_NODEV;
    }
    /* For known PIDs, only bind the exact known AT interface. */
    if (known_intf != 0xFF && known_intf != intf) {
        return -USB_ERR_NODEV;
    }
    /* Skip ADB (0xFF/0x42) and 3-EP QMI/RMNET interfaces on unknown PIDs. */
    if (known_intf == 0xFF && (id->bInterfaceSubClass == 0x42 || id->bNumEndpoints > 3)) {
        return -USB_ERR_NODEV;
    }

    for (uint8_t i = 0; i < id->bNumEndpoints; i++) {
        ep_desc = &hport->config.intf[intf].altsetting[0].ep[i].ep_desc;
        if ((ep_desc->bmAttributes & USB_ENDPOINT_TYPE_MASK) != USB_ENDPOINT_TYPE_BULK) {
            continue;
        }
        if (ep_desc->bEndpointAddress & 0x80) {
            ep_in = ep_desc;
        } else {
            ep_out = ep_desc;
        }
    }
    if (ep_in == NULL || ep_out == NULL) {
        return -USB_ERR_NODEV;
    }

    int slot = -1;
    for (int i = 0; i < USBH_QAT_MAX_CANDIDATES; i++) {
        if (!g_qat_cands[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -USB_ERR_NOMEM;
    }

    struct usbh_quectel_at *q = &g_qat_cands[slot];
    memset(q, 0, sizeof(*q));
    q->hport = hport;
    q->intf = intf;
    q->vid = vid;
    q->pid = pid;
    q->in_use = 1;
    USBH_EP_INIT(q->bulkin, ep_in);
    USBH_EP_INIT(q->bulkout, ep_out);
    hport->config.intf[intf].priv = q;
    g_qat_stop_notified = 0;

    if (known_intf == intf) {
        g_qat_active_idx = (int8_t)slot;
        snprintf(hport->config.intf[intf].devname, CONFIG_USBHOST_DEV_NAMELEN, "%s", USBH_QUECTEL_AT_DEVNAME);
        USB_LOG_INFO("Register Quectel AT:%s (VID=%04x PID=%04x intf=%u)\r\n",
                     hport->config.intf[intf].devname, q->vid, q->pid, intf);
        usbh_quectel_at_run(q);
    } else {
        snprintf(hport->config.intf[intf].devname, CONFIG_USBHOST_DEV_NAMELEN, "/dev/qat_%u", (unsigned)intf);
        USB_LOG_INFO("Quectel AT candidate: VID=%04x PID=%04x intf=%u (slot %d)\r\n",
                     q->vid, q->pid, intf, slot);
    }
    return 0;
}

static int usbh_quectel_at_disconnect(struct usbh_hubport *hport, uint8_t intf)
{
    struct usbh_quectel_at *q = (struct usbh_quectel_at *)hport->config.intf[intf].priv;
    int slot = -1;

    hport->config.intf[intf].devname[0] = '\0';
    hport->config.intf[intf].priv = NULL;

    if (q >= &g_qat_cands[0] && q < &g_qat_cands[USBH_QAT_MAX_CANDIDATES]) {
        slot = (int)(q - &g_qat_cands[0]);
    }
    if (slot >= 0) {
        bool was_active = (g_qat_active_idx == slot);
        if (was_active) {
            g_qat_active_idx = -1;
        }
        q->in_use = 0;
        if (q->bulkin) {
            usbh_kill_urb(&q->bulkin_urb);
        }
        if (q->bulkout) {
            usbh_kill_urb(&q->bulkout_urb);
        }
        if ((was_active || !usbh_qat_has_any_candidate()) && !g_qat_stop_notified) {
            g_qat_stop_notified = 1;
            usbh_quectel_at_stop(q);
        }
        q->hport = NULL;
        q->bulkin = NULL;
        q->bulkout = NULL;
        usb_osal_msleep(20);
        memset(q, 0, sizeof(*q));
    }
    return 0;
}

__WEAK void usbh_quectel_at_run(void *priv)
{
    (void)priv;
}

__WEAK void usbh_quectel_at_stop(void *priv)
{
    (void)priv;
}

static const struct usbh_class_driver quectel_at_class_driver = {
    .driver_name = "quectel_at",
    .connect = usbh_quectel_at_connect,
    .disconnect = usbh_quectel_at_disconnect
};

/* Match vendor-specific bulk serial interfaces (0xFF/0x00/0x00 and 0xFF/0xFF/0xFF);
 * usbh_quectel_at_connect() filters by known table or auto-probe candidates. */
CLASS_INFO_DEFINE const struct usbh_class_info quectel_at_vendor_00_class_info = {
    .match_flags = USB_CLASS_MATCH_INTF_CLASS | USB_CLASS_MATCH_INTF_SUBCLASS | USB_CLASS_MATCH_INTF_PROTOCOL,
    .bInterfaceClass = 0xFF,
    .bInterfaceSubClass = 0x00,
    .bInterfaceProtocol = 0x00,
    .id_table = NULL,
    .class_driver = &quectel_at_class_driver
};

CLASS_INFO_DEFINE const struct usbh_class_info quectel_at_vendor_ff_class_info = {
    .match_flags = USB_CLASS_MATCH_INTF_CLASS | USB_CLASS_MATCH_INTF_SUBCLASS | USB_CLASS_MATCH_INTF_PROTOCOL,
    .bInterfaceClass = 0xFF,
    .bInterfaceSubClass = 0xFF,
    .bInterfaceProtocol = 0xFF,
    .id_table = NULL,
    .class_driver = &quectel_at_class_driver
};
