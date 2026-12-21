/**
 * @file    usb_rndis_netif.c
 * @brief   lwIP netif "ur" over CherryUSB host RNDIS (USB NIC uplink).
 *
 * Acquires PWR_USB_CELLULAR_NAME (module power) + PWR_USB (USB1 host), enumerates RNDIS
 * + optional USB virtual serial AT (NETIF_USB_MODEM_AT_IS_ENABLE), then DHCP.
 *
 *   RX: usbh_rndis_rx_thread (class) -> usbh_rndis_eth_input() -> pbuf -> netif
 *   TX: lwip output -> tx queue -> usbh_rndis_get_eth_txbuf/eth_output()
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "cmsis_os2.h"
#include "aicam_error.h"
#include "lwip/etharp.h"
#include "lwip/dhcp.h"
#include "lwip/tcpip.h"
#include "lwip/netifapi.h"
#include "Log/debug.h"
#include "mem.h"
#include "pwr.h"
#include "usb_cherry.h"
#include "usbh_rndis.h"
#include "chip_id_mac.h"
#if NETIF_USB_MODEM_AT_IS_ENABLE
#include "ms_modem.h"
#endif
#include "usb_rndis_netif.h"

// Basic RNDIS link events
#define USB_RNDIS_EVENT_UP                  (1 << 0)
#define USB_RNDIS_EVENT_DOWN                (1 << 1)
#define USB_RNDIS_EVENT_ACTIVATE            (1 << 2)

#define USB_RNDIS_TX_QUEUE_DEPTH            8
#define USB_RNDIS_RX_THREAD_STACK           2048

// RNDIS netif instance
static struct netif rndis_netif = {
    .name = {NETIF_NAME_USB_RNDIS[0], NETIF_NAME_USB_RNDIS[1]},
};

// Stored config (defaults from netif_manager.h)
static netif_config_t usb_rndis_netif_cfg = {
    .ip_mode = NETIF_USB_RNDIS_DEFAULT_IP_MODE,
    .ip_addr = NETIF_USB_RNDIS_DEFAULT_IP,
    .netmask = NETIF_USB_RNDIS_DEFAULT_MASK,
    .gw = NETIF_USB_RNDIS_DEFAULT_GW,
};

#if NETIF_USB_MODEM_AT_IS_ENABLE
/// @brief Cellular status (USB virtual serial AT); layouts match modem_info_t
static cellular_info_t usb_rndis_cellular_info = {0};
#endif

static osEventFlagsId_t usb_rndis_netif_events = NULL;
static osMutexId_t usb_rndis_netif_mutex = NULL;
static volatile uint32_t usb_rndis_netif_link_flags = 0;
static osMessageQueueId_t usb_rndis_tx_queue = NULL;
static osThreadId_t usb_rndis_tx_thread = NULL;
static volatile uint8_t usb_rndis_tx_run = 0;
static volatile struct usbh_rndis *g_rndis_host_class;
/* Set while usb_rndis_netif_init() drives the first enumeration of a session:
 * usbh_rndis_run() must not raise the lwip link then (init does it once the
 * media query says connected), only on a later hot-plug. */
static volatile uint8_t usb_rndis_netif_in_init;
static volatile uint8_t usb_rndis_link_down_reported;
static uint8_t usb_rndis_unplugged_retries;
static uint8_t usb_rndis_mod_pwr_held;
typedef struct {
    uint16_t len;
    uint8_t *buf;
} usb_rndis_tx_item_t;

/* ===================== CherryUSB class hooks ======================== */

static void usb_rndis_tcpip_link_up_fn(void *ctx);
static void usb_rndis_tcpip_link_down_fn(void *ctx);
static void usb_rndis_netif_teardown(void);
static void usb_rndis_mark_link_lost(uint8_t drop_class, const char *reason);

/* True while the dongle is enumerated and bound to the RNDIS class. */
static bool usb_rndis_device_present(void)
{
    return usbh_find_class_instance("/dev/rndis") != NULL;
}

static void usb_rndis_mark_link_lost(uint8_t drop_class, const char *reason)
{
    if (drop_class) {
        g_rndis_host_class = NULL;
    }
    usb_rndis_netif_link_flags |= USB_RNDIS_EVENT_DOWN;
    usb_rndis_netif_link_flags &= ~USB_RNDIS_EVENT_UP;
    if (usb_rndis_netif_events != NULL) {
        osEventFlagsSet(usb_rndis_netif_events, USB_RNDIS_EVENT_DOWN);
    }
    if (tcpip_try_callback(usb_rndis_tcpip_link_down_fn, NULL) != ERR_OK) {
        LOG_DRV_ERROR("ur: link-down try_callback failed (%s)", reason ? reason : "?");
    }
    if (!usb_rndis_netif_in_init && !usb_rndis_link_down_reported) {
        usb_rndis_link_down_reported = 1;
        LOG_DRV_WARN("ur: link lost (%s) -> sync DOWN", reason ? reason : "unknown");
        nm_report_netif_event(NETIF_NAME_USB_RNDIS, NETIF_EVT_LINK_DOWN, NULL);
    }
}

#if NETIF_USB_MODEM_AT_IS_ENABLE
static void usb_rndis_modem_event_cb(modem_event_t event)
{
    if (event == MODEM_EVENT_USB_DISCONNECTED) {
        if ((usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) != 0 || g_rndis_host_class != NULL) {
            usb_rndis_mark_link_lost(0, "usb-at-disconnect");
        }
    }
}

static int usb_rndis_refresh_modem_info(uint8_t is_update_all)
{
    int ret;

    if (!modem_device_is_at_ready()) {
        ret = modem_device_init_usb(2000);
        if (ret != MODEM_OK) {
            return AICAM_ERROR_UNAVAILABLE;
        }
        is_update_all = 1;
    }
    ret = modem_device_get_info((modem_info_t *)&usb_rndis_cellular_info, is_update_all);
    snprintf(usb_rndis_cellular_info.transport, sizeof(usb_rndis_cellular_info.transport), "USB (RNDIS)");
    if (ret != MODEM_OK) {
        return AICAM_ERROR;
    }
    (void)modem_device_get_config((modem_config_t *)&usb_rndis_netif_cfg.cellular_cfg);
    return AICAM_OK;
}
#endif

/*
 * Called by the class driver when the RNDIS interface is up: remember the
 * instance, adopt its MAC (chip-derived MAC when the device reports zeros)
 * and start the class rx thread.
 */
void usbh_rndis_run(struct usbh_rndis *rndis_class)
{
    g_rndis_host_class = rndis_class;
    usb_rndis_link_down_reported = 0;

    uint8_t fallback_mac[6];
    netif_chip_id_get_mac(fallback_mac, NETIF_CHIP_MAC_USB_RNDIS);
    if (rndis_class != NULL) {
        bool mac_zero = true;
        for (int i = 0; i < 6; i++) {
            if (rndis_class->mac[i] != 0x00) {
                mac_zero = false;
                break;
            }
        }
        if (mac_zero) {
            memcpy(rndis_class->mac, fallback_mac, 6);
            printf("ur: device reported all-zero MAC, using chip-derived MAC\r\n");
        }
        memcpy(rndis_netif.hwaddr, rndis_class->mac, 6);
    }

    usb_osal_thread_create("rndis_rx", USB_RNDIS_RX_THREAD_STACK,
                           CONFIG_USBHOST_PSC_PRIO, usbh_rndis_rx_thread, NULL);

    if (usb_rndis_netif_events != NULL) {
        osEventFlagsSet(usb_rndis_netif_events, USB_RNDIS_EVENT_ACTIVATE);
    }
    /* Hot-plug into a live session: raise L1 link and signal LINK_UP so the
     * communication service reconnect task immediately runs DHCP + AT init. */
    if (!usb_rndis_netif_in_init && netif_get_by_index(rndis_netif.num + 1) == &rndis_netif) {
        if (tcpip_callback(usb_rndis_tcpip_link_up_fn, NULL) != ERR_OK) {
            LOG_DRV_ERROR("ur: tcpip_callback(link up) failed");
        }
    }
    nm_report_netif_event(NETIF_NAME_USB_RNDIS, NETIF_EVT_LINK_UP, NULL);
}

/* Class disconnect: stop the TX path immediately; the class rx thread
 * self-deletes once it notices the device is gone. */
void usbh_rndis_stop(struct usbh_rndis *rndis_class)
{
    (void)rndis_class;
    usb_rndis_mark_link_lost(1, "usbh-stop");
}

void usbh_rndis_rx_fault(int err)
{
    LOG_DRV_ERROR("ur: rx path fault (%d), link down for recovery", err);
    usb_rndis_mark_link_lost(1, "rx-fault");
}

/* Class rx thread delivers raw ethernet frames (thread context). */
void usbh_rndis_eth_input(uint8_t *buf, uint32_t buflen)
{
    struct pbuf *p;

    if (buflen < NETIF_LWIP_FRAME_ALIGNMENT) buflen = NETIF_LWIP_FRAME_ALIGNMENT;
    if (buflen > NETIF_MAX_TRANSFER_UNIT + 100) return;

    p = pbuf_alloc(PBUF_RAW, buflen, PBUF_POOL);
    if (p == NULL) {
        return;
    }

    uint32_t off = 0;
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        memcpy((uint8_t *)q->payload, buf + off, q->len);
        off += q->len;
    }

    if (rndis_netif.input != NULL) {
        if (rndis_netif.input(p, &rndis_netif) != ERR_OK) {
            pbuf_free(p);
        }
    } else {
        pbuf_free(p);
    }
}

/* ========================= lwIP glue ================================ */

static void usb_rndis_tx_worker(void *argument)
{
    (void)argument;
    usb_rndis_tx_item_t item = {0};

    while (usb_rndis_tx_run) {
        if (osMessageQueueGet(usb_rndis_tx_queue, &item, NULL, osWaitForever) != osOK) continue;
        if (item.buf == NULL || item.len == 0) continue;

        struct usbh_rndis *cls = (struct usbh_rndis *)g_rndis_host_class;
        if ((usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) == 0 || cls == NULL) {
            hal_mem_free(item.buf);
            continue;
        }
        /* Carrier/PDP not connected yet while USB is healthy: drop frame
         * silently instead of treating -USB_ERR_NOTCONN as USB unplug. */
        if (!cls->connect_status) {
            if (!usb_rndis_device_present() || usb_cherry_host_is_port_gone()) {
                usb_rndis_mark_link_lost(1, "tx-unplugged");
            }
            hal_mem_free(item.buf);
            continue;
        }

        uint8_t *txbuf = usbh_rndis_get_eth_txbuf();
        if (txbuf != NULL && item.len <= CONFIG_USBHOST_RNDIS_ETH_MAX_TX_SIZE) {
            memcpy(txbuf, item.buf, item.len);
            /* Blocks until the bulk URB completes (class-internal semaphore). */
            int ret = usbh_rndis_eth_output(item.len);
            if (ret < 0) {
                LOG_DRV_DEBUG("ur tx error: %d", ret);
                if (ret == -USB_ERR_NOTCONN || ret == -USB_ERR_SHUTDOWN ||
                    ret == -USB_ERR_NODEV || ret == -USB_ERR_BUSY) {
                    usb_rndis_mark_link_lost(1, "tx-fatal");
                    hal_mem_free(item.buf);
                    while (osMessageQueueGet(usb_rndis_tx_queue, &item, NULL, 0) == osOK) {
                        if (item.buf != NULL) hal_mem_free(item.buf);
                    }
                    osDelay(50);
                    continue;
                }
            }
        }
        hal_mem_free(item.buf);
    }
}

static err_t usb_rndis_netif_low_level_output(struct netif *netif, struct pbuf *p)
{
    if (netif == NULL || p == NULL) return ERR_ARG;

    /* Do not transmit if link is down/deactivated. */
    if ((usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) == 0) return ERR_IF;
    if (usb_rndis_tx_queue == NULL) return ERR_IF;

    uint16_t len = (uint16_t)p->tot_len;
    if (len > CONFIG_USBHOST_RNDIS_ETH_MAX_TX_SIZE) return ERR_MEM;

    uint8_t *buf = hal_mem_alloc(len, MEM_LARGE);
    if (buf == NULL) return ERR_MEM;

    uint16_t off = 0;
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        memcpy(buf + off, (uint8_t *)q->payload, q->len);
        off += (uint16_t)q->len;
    }

    usb_rndis_tx_item_t item = {.len = len, .buf = buf};
    if (osMessageQueuePut(usb_rndis_tx_queue, &item, 0, 0) != osOK) {
        hal_mem_free(buf);
        return ERR_MEM;
    }
    return ERR_OK;
}

static err_t usb_rndis_netif_ethernetif_init(struct netif *netif)
{
    if (netif == NULL) return ERR_ARG;

    netif->hwaddr_len = ETH_HWADDR_LEN;
    if ((netif->hwaddr[0] | netif->hwaddr[1] | netif->hwaddr[2] |
         netif->hwaddr[3] | netif->hwaddr[4] | netif->hwaddr[5]) == 0) {
        netif_chip_id_get_mac(netif->hwaddr, NETIF_CHIP_MAC_USB_RNDIS);
    }
#if LWIP_NETIF_HOSTNAME
    netif->hostname = usb_rndis_netif_cfg.host_name;
#endif
#if LWIP_IPV4 && LWIP_ARP
    netif->output = etharp_output;
#endif
    netif->linkoutput = usb_rndis_netif_low_level_output;

    netif->mtu = NETIF_MAX_TRANSFER_UNIT;
    netif->flags |= NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_IGMP;

    return ERR_OK;
}

/* Run lwIP netif changes on tcpip thread — never block USB threads on netifapi. */
static void usb_rndis_tcpip_link_up_fn(void *ctx)
{
    (void)ctx;
    usb_rndis_link_down_reported = 0;
    netif_set_link_up(&rndis_netif);
    if (usb_rndis_netif_events != NULL) {
        osEventFlagsSet(usb_rndis_netif_events, USB_RNDIS_EVENT_UP);
    }
    usb_rndis_netif_link_flags |= USB_RNDIS_EVENT_UP;
    usb_rndis_netif_link_flags &= ~USB_RNDIS_EVENT_DOWN;
}

static void usb_rndis_tcpip_link_down_fn(void *ctx)
{
    (void)ctx;
    if (netif_get_by_index(rndis_netif.num + 1) == &rndis_netif) {
        /* Running in tcpip_thread context: call dhcp_stop directly (never netifapi_*). */
        dhcp_stop(&rndis_netif);
        netif_set_down(&rndis_netif);
        netif_set_link_down(&rndis_netif);
        ip_addr_set_zero_ip4(&rndis_netif.ip_addr);
        ip_addr_set_zero_ip4(&rndis_netif.netmask);
        ip_addr_set_zero_ip4(&rndis_netif.gw);
    }
    usb_rndis_netif_link_flags |= USB_RNDIS_EVENT_DOWN;
    usb_rndis_netif_link_flags &= ~USB_RNDIS_EVENT_UP;
    if (usb_rndis_netif_events != NULL) {
        osEventFlagsSet(usb_rndis_netif_events, USB_RNDIS_EVENT_DOWN);
    }
}

static void usb_rndis_host_event_cb(uint8_t busid, uint8_t hub_index, uint8_t hub_port,
                                     uint8_t intf, uint8_t event)
{
    (void)busid; (void)hub_index; (void)hub_port; (void)intf;
    if (event == USBH_EVENT_DEVICE_DISCONNECTED || event == USBH_EVENT_INTERFACE_STOP) {
        usb_rndis_mark_link_lost(1, "usb-host-disconnect");
    }
}

/* ===================== init / up / down / deinit ===================== */

int usb_rndis_netif_init(void)
{
    int ret = AICAM_OK;
    struct netif *ue = NULL;
    uint32_t event = 0;

    /* Idempotent: boot auto-start or a prior init may already own the session. */
    ue = netif_get_by_index(rndis_netif.num + 1);
    if (ue != NULL && ue == &rndis_netif) {
        LOG_DRV_INFO("ur: already initialized (use 'ifconfig ur up' or deinit first)");
        return AICAM_OK;
    }
    ue = NULL;

    usb_rndis_netif_events = osEventFlagsNew(NULL);
    if (usb_rndis_netif_events == NULL) {
        LOG_DRV_ERROR("ur: event flags create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_rndis_netif_init_exit;
    }
    /* Kept across a fault re-init: NETIF_CMD_UP holds it while rebuilding
     * the session (see usb_rndis_netif_reinit). */
    if (usb_rndis_netif_mutex == NULL) {
        usb_rndis_netif_mutex = osMutexNew(NULL);
        if (usb_rndis_netif_mutex == NULL) {
            LOG_DRV_ERROR("ur: mutex create failed");
            ret = AICAM_ERROR_NO_MEMORY;
            goto usb_rndis_netif_init_exit;
        }
    }

    usb_rndis_tx_queue = osMessageQueueNew(USB_RNDIS_TX_QUEUE_DEPTH, sizeof(usb_rndis_tx_item_t), NULL);
    if (usb_rndis_tx_queue == NULL) {
        LOG_DRV_ERROR("ur: tx queue create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_rndis_netif_init_exit;
    }
    usb_rndis_tx_run = 1;
    /* named attrs: an attribute-less osThreadNew gets a generated default
     * name (shows up as garbage/"0 N" rows in system tools) */
    static const osThreadAttr_t ue_tx_thread_attr = {
        .name = "ur_tx",
        .priority = (osPriority_t) osPriorityNormal,
        .stack_size = 2048,
    };
    usb_rndis_tx_thread = osThreadNew(usb_rndis_tx_worker, NULL, &ue_tx_thread_attr);
    if (usb_rndis_tx_thread == NULL) {
        usb_rndis_tx_run = 0;
        LOG_DRV_ERROR("ur: tx thread create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_rndis_netif_init_exit;
    }

    // Register lwIP netif (run on tcpip thread)
    err_t nif_err = netifapi_netif_add(&rndis_netif, NULL, NULL, NULL, NULL, &usb_rndis_netif_ethernetif_init, &tcpip_input);
    if (nif_err != ERR_OK) {
        LOG_DRV_ERROR("ur: netif_add failed (err=%d)", (int)nif_err);
        ret = AICAM_ERROR;
        goto usb_rndis_netif_init_exit;
    }

    osEventFlagsClear(usb_rndis_netif_events, USB_RNDIS_EVENT_ACTIVATE);

    /* Starts the CherryUSB host stack on USB1 (idempotent). The modem
     * enumerates and the usbh_rndis class fires usbh_rndis_run(). */
    usb_rndis_netif_in_init = 1;
    usb_rndis_link_down_reported = 0;
    if (!usb_rndis_mod_pwr_held) {
        pwr_manager_acquire(pwr_manager_get_handle(PWR_USB_CELLULAR_NAME));
        usb_rndis_mod_pwr_held = 1;
    }
    ret = usb_cherry_host_init(usb_rndis_host_event_cb);
    if (ret != 0) {
        LOG_DRV_ERROR("ur: usb host init failed (ret=%d)", ret);
        ret = AICAM_ERROR;
        goto usb_rndis_netif_init_exit;
    }

    /* Adopt class if already enumerated before netif init (e.g. adaptive probe). */
    if (usb_rndis_device_present() && g_rndis_host_class != NULL) {
        osEventFlagsSet(usb_rndis_netif_events, USB_RNDIS_EVENT_ACTIVATE);
    }

    // Wait for the class to come up (device may already be plugged or
    // appear later; hotplug after init re-fires ACTIVATE).
    LOG_DRV_INFO("ur: waiting for RNDIS enumerate (timeout %u ms)...",
                 (unsigned)NETIF_USB_RNDIS_ACTIVATE_TIMEOUT_MS);
    {
        uint32_t waited = 0;
        uint32_t timeout_ms = NETIF_USB_RNDIS_ACTIVATE_TIMEOUT_MS;
        uint8_t port_gone_retries = 0;
        event = osFlagsErrorTimeout;
        while (waited < timeout_ms) {
            event = osEventFlagsWait(usb_rndis_netif_events, USB_RNDIS_EVENT_ACTIVATE,
                                     osFlagsWaitAny, 200);
            if ((event & osFlagsError) == 0) {
                break;
            }
            if (usb_rndis_device_present() && g_rndis_host_class != NULL) {
                event = USB_RNDIS_EVENT_ACTIVATE;
                break;
            }
            if (usb_cherry_host_is_port_gone() && port_gone_retries < 4) {
                port_gone_retries++;
                timeout_ms = 28000U;
                LOG_DRV_WARN("ur: USB1 host quiesced (port_gone) during init, soft-resetting (%u/4)",
                             (unsigned)port_gone_retries);
                osDelay(1000);
                if (usb_cherry_host_soft_reset() != 0) {
                    LOG_DRV_ERROR("ur: USB1 host soft reset failed");
                    break;
                }
                waited += 1800;
                continue;
            }
            waited += 200;
        }
    }
    if (event & osFlagsError) {
        LOG_DRV_ERROR("ur: RNDIS device not found (USB1 host, no enumerate within %u ms)",
                      (unsigned)NETIF_USB_RNDIS_ACTIVATE_TIMEOUT_MS);
        ret = AICAM_ERROR_TIMEOUT;
        goto usb_rndis_netif_init_exit;
    }

#if NETIF_USB_MODEM_AT_IS_ENABLE
    memset(&usb_rndis_cellular_info, 0, sizeof(usb_rndis_cellular_info));
    usb_rndis_cellular_info.csq_value = 99;
    usb_rndis_cellular_info.ber_value = 99;
    usb_rndis_cellular_info.rssi = -113;
    usb_rndis_cellular_info.arfcn = -1;
    usb_rndis_cellular_info.pci = -1;
    usb_rndis_cellular_info.rsrp = MODEM_RF_VALUE_INVALID;
    usb_rndis_cellular_info.rsrq = MODEM_RF_VALUE_INVALID;
    usb_rndis_cellular_info.sinr = MODEM_RF_VALUE_INVALID;
    snprintf(usb_rndis_cellular_info.transport, sizeof(usb_rndis_cellular_info.transport), "USB (RNDIS)");
    modem_device_set_event_cb(usb_rndis_modem_event_cb);
    ret = modem_device_init_usb(5000);
    if (ret != 0) {
        LOG_DRV_WARN("ur: USB AT init failed(ret=%d), continue without modem info", ret);
        ret = AICAM_OK;
    } else {
        if (!nm_cellular_is_fast_boot()) {
            if (modem_device_get_info((modem_info_t *)&usb_rndis_cellular_info, 1) != 0) {
                LOG_DRV_WARN("ur: modem get info failed");
            }
            snprintf(usb_rndis_cellular_info.transport, sizeof(usb_rndis_cellular_info.transport), "USB (RNDIS)");
            (void)modem_device_get_config((modem_config_t *)&usb_rndis_netif_cfg.cellular_cfg);
        }
        int cid = (usb_rndis_netif_cfg.cellular_cfg.apn_context_id >= 1)
                  ? usb_rndis_netif_cfg.cellular_cfg.apn_context_id : 1;
        int ad_ret = modem_device_ensure_netdev_autodial(cid);
        if (ad_ret != MODEM_OK && ad_ret != MODEM_ERR_NOT_SUPPORT) {
            LOG_DRV_WARN("ur: ensure QNETDEVCTL auto-dial failed(ret=%d)", ad_ret);
        }
    }
#endif

    /* Class connected: wait briefly for media up, then raise the netif. The
     * class rx thread polls OID_GEN_MEDIA_CONNECT_STATUS and records the
     * answer in connect_status; read that instead of issuing control
     * transfers here as well — two threads driving the same ep0 URB, setup
     * buffer and g_rndis_buf raced at every session start. */
    for (uint32_t waited = 0; waited < NETIF_USB_RNDIS_UP_TIMEOUT_MS; waited += 128) {
        struct usbh_rndis *cls = (struct usbh_rndis *)g_rndis_host_class;
        if (cls == NULL || usb_cherry_host_is_port_gone()) {
            break;
        }
        if (cls->connect_status) {
            break;
        }
        osDelay(128);
    }
    if (g_rndis_host_class == NULL || !usb_rndis_device_present() ||
        usb_cherry_host_is_port_gone()) {
        LOG_DRV_WARN("ur: USB link lost during init (port_gone=%d), deferring recovery to up",
                     (int)usb_cherry_host_is_port_gone());
        netifapi_netif_set_link_down(&rndis_netif);
    } else {
        if (tcpip_callback(usb_rndis_tcpip_link_up_fn, NULL) != ERR_OK) {
            LOG_DRV_ERROR("ur: link-up callback failed");
            ret = AICAM_ERROR;
            goto usb_rndis_netif_init_exit;
        }
        LOG_DRV_INFO("ur: RNDIS session ready");
    }

usb_rndis_netif_init_exit:
    usb_rndis_netif_in_init = 0;
    if (ret != AICAM_OK) {
        usb_rndis_netif_teardown();
    }
    return ret;
}

/* Release everything a session owns except the ctrl mutex, which the caller
 * of NETIF_CMD_UP holds across a fault re-init. Tolerates a half-built
 * session (init failure) and a repeated call. */
static void usb_rndis_netif_teardown(void)
{
    if (netif_get_by_index(rndis_netif.num + 1) == &rndis_netif) {
        (void)netifapi_dhcp_stop(&rndis_netif);
        netifapi_netif_set_down(&rndis_netif);
        netifapi_netif_set_link_down(&rndis_netif);
        (void)netifapi_netif_remove(&rndis_netif);
    }
#if NETIF_USB_MODEM_AT_IS_ENABLE
    modem_device_set_event_cb(NULL);
    if (modem_device_get_state() != MODEM_STATE_UNINIT) {
        modem_device_deinit();
    }
#endif
    usb_cherry_host_deinit();
    if (usb_rndis_mod_pwr_held) {
        pwr_manager_release(pwr_manager_get_handle(PWR_USB_CELLULAR_NAME));
        usb_rndis_mod_pwr_held = 0;
        osDelay(200);
    }
    g_rndis_host_class = NULL;
    usb_rndis_netif_link_flags &= ~USB_RNDIS_EVENT_UP;

    if (usb_rndis_tx_thread != NULL) {
        usb_rndis_tx_run = 0;
        (void)osThreadTerminate(usb_rndis_tx_thread);
        usb_rndis_tx_thread = NULL;
    }
    if (usb_rndis_tx_queue != NULL) {
        usb_rndis_tx_item_t item = {0};
        while (osMessageQueueGet(usb_rndis_tx_queue, &item, NULL, 0) == osOK) {
            if (item.buf != NULL) hal_mem_free(item.buf);
        }
        osMessageQueueDelete(usb_rndis_tx_queue);
        usb_rndis_tx_queue = NULL;
    }
    if (usb_rndis_netif_events != NULL) {
        osEventFlagsDelete(usb_rndis_netif_events);
        usb_rndis_netif_events = NULL;
    }
}

/* Fault recovery for NETIF_CMD_UP: rebuild the whole session (host stack,
 * class, rx thread, lwip netif) from scratch. Re-creating the class rx
 * thread is the one thing that cannot be done in place. Returns the init
 * result; the caller keeps the ctrl mutex. */
static int usb_rndis_netif_reinit(void)
{
    LOG_DRV_WARN("ur: re-initialising the RNDIS session (link recovery)");
    usb_rndis_netif_teardown();
    return usb_rndis_netif_init();
}

int usb_rndis_netif_up(void)
{
    struct netif *ue = NULL;
    int ret = 0;
    ip_addr_t ipaddr  = { 0 };
    ip_addr_t gateway = { 0 };
    ip_addr_t netmask = { 0 };
    uint32_t event = 0;

    /* UP alone must be able to revive the interface: the service's
     * auto-reconnect only ever issues NETIF_CMD_UP for ur, and a previous
     * recovery may have left the session DEINIT (its init failed, e.g. the
     * dongle was unplugged at the time). */
    ue = netif_get_by_index(rndis_netif.num + 1);
    if (ue == NULL || ue != &rndis_netif) {
        ret = usb_rndis_netif_init();
        if (ret != AICAM_OK) return ret;
    }

    int link_ok = (netif_is_link_up(&rndis_netif) &&
                   (usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) != 0 &&
                   g_rndis_host_class != NULL &&
                   usb_rndis_device_present() &&
                   !usb_cherry_host_is_port_gone());
    if (!link_ok) {
        /* The class raises the link from usbh_rndis_run() (a re-plugged
         * dongle) or at the end of init. Poll the netif flag: the event-flag
         * wait used to race a link-up landing between the check above and
         * the flags clear. */
        if (!usb_cherry_host_is_port_gone()) {
            for (uint32_t waited = 0; waited < NETIF_USB_RNDIS_UP_TIMEOUT_MS; waited += 50) {
                if (netif_is_link_up(&rndis_netif) &&
                    (usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) != 0 &&
                    g_rndis_host_class != NULL &&
                    usb_rndis_device_present()) {
                    link_ok = 1;
                    break;
                }
                if (usb_cherry_host_is_port_gone()) {
                    break;
                }
                osDelay(50);
            }
        }
        if (!link_ok) {
            if (usb_cherry_host_is_port_gone()) {
                usb_rndis_unplugged_retries = 0;
                LOG_DRV_WARN("ur: USB1 host quiesced (port_gone), re-initialising RNDIS session");
            } else if (!usb_rndis_device_present()) {
                if (++usb_rndis_unplugged_retries < 4) {
                    return AICAM_ERROR_TIMEOUT;
                }
                usb_rndis_unplugged_retries = 0;
                LOG_DRV_WARN("ur: device absent for 4 retries, power-cycling USB host");
            }
            /* Enumerated but no link (or periodic USB host recovery). */
            ret = usb_rndis_netif_reinit();
            if (ret != AICAM_OK) return ret;
            for (uint32_t waited = 0; waited < NETIF_USB_RNDIS_UP_TIMEOUT_MS; waited += 50) {
                if (netif_is_link_up(&rndis_netif) &&
                    (usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) != 0 &&
                    g_rndis_host_class != NULL &&
                    usb_rndis_device_present() &&
                    !usb_cherry_host_is_port_gone()) {
                    link_ok = 1;
                    break;
                }
                osDelay(50);
            }
            if (!link_ok) return AICAM_ERROR_TIMEOUT;
        }
    }
    usb_rndis_unplugged_retries = 0;
    osEventFlagsClear(usb_rndis_netif_events, USB_RNDIS_EVENT_DOWN);

#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (!modem_device_is_at_ready()) {
        if (modem_device_init_usb(3000) == MODEM_OK) {
            if (!nm_cellular_is_fast_boot()) {
                (void)modem_device_get_info((modem_info_t *)&usb_rndis_cellular_info, 1);
                snprintf(usb_rndis_cellular_info.transport, sizeof(usb_rndis_cellular_info.transport), "USB (RNDIS)");
                (void)modem_device_get_config((modem_config_t *)&usb_rndis_netif_cfg.cellular_cfg);
            }
        }
    }
    if (modem_device_is_at_ready()) {
        int cid = (usb_rndis_netif_cfg.cellular_cfg.apn_context_id >= 1)
                  ? usb_rndis_netif_cfg.cellular_cfg.apn_context_id : 1;
        int ad_ret = modem_device_ensure_netdev_autodial(cid);
        if (ad_ret != MODEM_OK && ad_ret != MODEM_ERR_NOT_SUPPORT) {
            LOG_DRV_WARN("ur: ensure QNETDEVCTL auto-dial before DHCP failed(ret=%d)", ad_ret);
        }
    }
#endif

    IP4_ADDR(&ipaddr, usb_rndis_netif_cfg.ip_addr[0], usb_rndis_netif_cfg.ip_addr[1], usb_rndis_netif_cfg.ip_addr[2], usb_rndis_netif_cfg.ip_addr[3]);
    IP4_ADDR(&gateway, usb_rndis_netif_cfg.gw[0], usb_rndis_netif_cfg.gw[1], usb_rndis_netif_cfg.gw[2], usb_rndis_netif_cfg.gw[3]);
    IP4_ADDR(&netmask, usb_rndis_netif_cfg.netmask[0], usb_rndis_netif_cfg.netmask[1], usb_rndis_netif_cfg.netmask[2], usb_rndis_netif_cfg.netmask[3]);
    netifapi_netif_set_addr(&rndis_netif, &ipaddr, &netmask, &gateway);
    ret = netifapi_netif_set_up(&rndis_netif);
    if (ret != ERR_OK) return AICAM_ERROR;

    if (usb_rndis_netif_cfg.ip_mode == NETIF_IP_MODE_DHCP) {
        ip_addr_set_zero_ip4(&(rndis_netif.ip_addr));
        ip_addr_set_zero_ip4(&(rndis_netif.netmask));
        ip_addr_set_zero_ip4(&(rndis_netif.gw));
        ret = netifapi_dhcp_start(&rndis_netif);
        if (ret != ERR_OK){
            netifapi_netif_set_down(&rndis_netif);
            return AICAM_ERROR;
        }
        uint32_t start_tick = HAL_GetTick();
        uint32_t last_poke_tick = start_tick;
        uint32_t diff_tick;
        uint8_t prev_carrier = (g_rndis_host_class != NULL &&
                                ((struct usbh_rndis *)g_rndis_host_class)->connect_status) ? 1U : 0U;
        do {
            event = osEventFlagsWait(usb_rndis_netif_events, USB_RNDIS_EVENT_DOWN, osFlagsWaitAny, 100);
            if (!(event & osFlagsError) ||
                (usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) == 0 ||
                g_rndis_host_class == NULL ||
                usb_cherry_host_is_port_gone()) {
                LOG_DRV_WARN("ur: link lost during DHCP (port_gone=%d)",
                             (int)usb_cherry_host_is_port_gone());
                (void)netifapi_dhcp_stop(&rndis_netif);
                netifapi_netif_set_down(&rndis_netif);
                netifapi_netif_set_link_down(&rndis_netif);
                return AICAM_ERROR;
            }
            if (dhcp_supplied_address(&rndis_netif)) {
                LOG_DRV_INFO(NETIF_NAME_STR_FMT " dhcp ip: %s", NETIF_NAME_PARAMETER(&rndis_netif), ip4addr_ntoa((const ip4_addr_t *)&rndis_netif.ip_addr));
                break;
            }
            uint32_t end_tick = HAL_GetTick();
            diff_tick = (end_tick >= start_tick) ? (end_tick - start_tick) : (0xFFFFFFFFU - start_tick + end_tick);
            uint32_t since_poke = (end_tick >= last_poke_tick) ? (end_tick - last_poke_tick) : (0xFFFFFFFFU - last_poke_tick + end_tick);
            uint8_t cur_carrier = ((struct usbh_rndis *)g_rndis_host_class)->connect_status ? 1U : 0U;
            if ((cur_carrier && !prev_carrier) ||
                (since_poke >= 6000U && diff_tick < (NETIF_USB_RNDIS_DHCP_TIMEOUT_MS - 1000U))) {
                prev_carrier = cur_carrier;
                last_poke_tick = end_tick;
                (void)netifapi_dhcp_stop(&rndis_netif);
                (void)netifapi_dhcp_start(&rndis_netif);
            } else {
                prev_carrier = cur_carrier;
            }
        } while (diff_tick < NETIF_USB_RNDIS_DHCP_TIMEOUT_MS);
        if (!dhcp_supplied_address(&rndis_netif)) {
            (void)netifapi_dhcp_stop(&rndis_netif);
            netifapi_netif_set_down(&rndis_netif);
            return AICAM_ERROR_TIMEOUT;
        }
        usb_rndis_netif_cfg.ip_addr[0] = ip4_addr1(&rndis_netif.ip_addr);
        usb_rndis_netif_cfg.ip_addr[1] = ip4_addr2(&rndis_netif.ip_addr);
        usb_rndis_netif_cfg.ip_addr[2] = ip4_addr3(&rndis_netif.ip_addr);
        usb_rndis_netif_cfg.ip_addr[3] = ip4_addr4(&rndis_netif.ip_addr);
        usb_rndis_netif_cfg.gw[0] = ip4_addr1(&rndis_netif.gw);
        usb_rndis_netif_cfg.gw[1] = ip4_addr2(&rndis_netif.gw);
        usb_rndis_netif_cfg.gw[2] = ip4_addr3(&rndis_netif.gw);
        usb_rndis_netif_cfg.gw[3] = ip4_addr4(&rndis_netif.gw);
        usb_rndis_netif_cfg.netmask[0] = ip4_addr1(&rndis_netif.netmask);
        usb_rndis_netif_cfg.netmask[1] = ip4_addr2(&rndis_netif.netmask);
        usb_rndis_netif_cfg.netmask[2] = ip4_addr3(&rndis_netif.netmask);
        usb_rndis_netif_cfg.netmask[3] = ip4_addr4(&rndis_netif.netmask);
    }
#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (modem_device_is_at_ready() && !nm_cellular_is_fast_boot()) {
        uint8_t need_full = (strstr(usb_rndis_cellular_info.sim_status, "Ready") == NULL &&
                             strstr(usb_rndis_cellular_info.sim_status, "READY") == NULL) ||
                            usb_rndis_cellular_info.iccid[0] == '\0' ||
                            strcmp(usb_rndis_cellular_info.iccid, "-") == 0 ||
                            usb_rndis_cellular_info.model_name[0] == '\0' ? 1 : 0;
        (void)usb_rndis_refresh_modem_info(need_full);
    }
#endif
    return AICAM_OK;
}

int usb_rndis_netif_down(void)
{
    struct netif *ue = NULL;

    ue = netif_get_by_index(rndis_netif.num + 1);
    if (ue == NULL || ue != &rndis_netif) return AICAM_ERROR_NOT_SUPPORTED;

    (void)netifapi_dhcp_stop(&rndis_netif);
    netifapi_netif_set_down(&rndis_netif);
    return AICAM_OK;
}

void usb_rndis_netif_deinit(void)
{
    struct netif *ue = NULL;

    ue = netif_get_by_index(rndis_netif.num + 1);
    if (ue == NULL || ue != &rndis_netif) return;

    usb_rndis_netif_teardown();

    if (usb_rndis_netif_mutex != NULL) {
        osMutexDelete(usb_rndis_netif_mutex);
        usb_rndis_netif_mutex = NULL;
    }
}

int usb_rndis_netif_config(netif_config_t *netif_cfg)
{
    netif_state_t st;
    int ip_changed = 0;

    if (netif_cfg == NULL) return AICAM_ERROR_INVALID_PARAM;
    st = usb_rndis_netif_state();

    if (netif_cfg->ip_mode != usb_rndis_netif_cfg.ip_mode ||
        (netif_cfg->ip_mode != NETIF_IP_MODE_DHCP &&
         (memcmp(usb_rndis_netif_cfg.ip_addr, netif_cfg->ip_addr, 4) != 0 ||
          memcmp(usb_rndis_netif_cfg.netmask, netif_cfg->netmask, 4) != 0 ||
          memcmp(usb_rndis_netif_cfg.gw, netif_cfg->gw, 4) != 0))) {
        ip_changed = 1;
    }

    if (ip_changed) {
        if (st != NETIF_STATE_DOWN) return AICAM_ERROR_BUSY;
        usb_rndis_netif_cfg.ip_mode = netif_cfg->ip_mode;
        if (netif_cfg->ip_mode != NETIF_IP_MODE_DHCP) {
            memcpy(usb_rndis_netif_cfg.ip_addr, netif_cfg->ip_addr, 4);
            memcpy(usb_rndis_netif_cfg.netmask, netif_cfg->netmask, 4);
            memcpy(usb_rndis_netif_cfg.gw, netif_cfg->gw, 4);
        }
    }

#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (memcmp(&usb_rndis_netif_cfg.cellular_cfg, &netif_cfg->cellular_cfg, sizeof(cellular_config_t)) != 0) {
        memcpy(&usb_rndis_netif_cfg.cellular_cfg, &netif_cfg->cellular_cfg, sizeof(cellular_config_t));
        if (modem_device_is_at_ready()) {
            int ret = modem_device_set_config((const modem_config_t *)&usb_rndis_netif_cfg.cellular_cfg);
            if (ret != MODEM_OK) {
                LOG_DRV_ERROR("ur: modem set config failed(ret=%d)", ret);
                return AICAM_ERROR;
            }
            int cid = (usb_rndis_netif_cfg.cellular_cfg.apn_context_id >= 1)
                      ? usb_rndis_netif_cfg.cellular_cfg.apn_context_id : 1;
            (void)modem_device_ensure_netdev_autodial(cid);
        }
    }
#endif
    return AICAM_OK;
}

int usb_rndis_netif_info(netif_info_t *netif_info)
{
    if (netif_info == NULL) return AICAM_ERROR_INVALID_PARAM;
    memset(netif_info, 0, sizeof(*netif_info));
#if LWIP_NETIF_HOSTNAME
    netif_info->host_name = rndis_netif.hostname;
#else
    netif_info->host_name = NULL;
#endif
    netif_info->if_name = NETIF_NAME_USB_RNDIS;
    netif_info->type = NETIF_TYPE_4G;
    netif_info->state = usb_rndis_netif_state();
    netif_info->rssi = 0;
    netif_info->ip_mode = usb_rndis_netif_cfg.ip_mode;
    /* the info display prints fw_version unconditionally — always fill it */
#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (usb_rndis_cellular_info.transport[0] == '\0') {
        snprintf(usb_rndis_cellular_info.transport, sizeof(usb_rndis_cellular_info.transport), "USB (RNDIS)");
    }
    snprintf(netif_info->fw_version, sizeof(netif_info->fw_version), "%s",
             usb_rndis_cellular_info.version[0] ? usb_rndis_cellular_info.version : "-");
#else
    snprintf(netif_info->fw_version, sizeof(netif_info->fw_version), "-");
#endif
    memcpy(netif_info->if_mac, rndis_netif.hwaddr, sizeof(netif_info->if_mac));
    memcpy(netif_info->ip_addr, &rndis_netif.ip_addr, sizeof(netif_info->ip_addr));
    memcpy(netif_info->gw, &rndis_netif.gw, sizeof(netif_info->gw));
    memcpy(netif_info->netmask, &rndis_netif.netmask, sizeof(netif_info->netmask));
#if NETIF_USB_MODEM_AT_IS_ENABLE
    memcpy(&netif_info->cellular_info, &usb_rndis_cellular_info, sizeof(cellular_info_t));
    memcpy(&netif_info->cellular_cfg, &usb_rndis_netif_cfg.cellular_cfg, sizeof(cellular_config_t));
    netif_info->rssi = usb_rndis_cellular_info.rssi;
#endif
    return AICAM_OK;
}

netif_state_t usb_rndis_netif_state(void)
{
    if (netif_get_by_index(rndis_netif.num + 1) != &rndis_netif) return NETIF_STATE_DEINIT;
    if ((usb_rndis_netif_link_flags & USB_RNDIS_EVENT_UP) == 0 || g_rndis_host_class == NULL) {
        return NETIF_STATE_DOWN;
    }
    if (!netif_is_up(&rndis_netif)) return NETIF_STATE_DOWN;
    if (!netif_is_link_up(&rndis_netif)) return NETIF_STATE_DOWN;
    if (usb_rndis_netif_cfg.ip_mode == NETIF_IP_MODE_DHCP &&
        ip4_addr_isany_val(*netif_ip4_addr(&rndis_netif))) {
        return NETIF_STATE_DOWN;
    }
    return NETIF_STATE_UP;
}

struct netif *usb_rndis_netif_ptr(void)
{
    if (netif_get_by_index(rndis_netif.num + 1) != &rndis_netif) return NULL;
    return &rndis_netif;
}

int usb_rndis_netif_ctrl(const char *if_name, netif_cmd_t cmd, void *param)
{
    int ret = AICAM_ERROR;
    netif_state_t if_state = NETIF_STATE_DEINIT;
    netif_state_t state_before;
    /* STATE and INFO are read-only snapshots queried constantly by HTTP/UI
     * polls: answer them without the ctrl mutex, which NETIF_CMD_UP holds
     * for up to 45s while waiting for cellular registration + DHCP. */
    if (cmd == NETIF_CMD_STATE) {
        if (param == NULL) return AICAM_ERROR_INVALID_PARAM;
        *(netif_state_t *)param = usb_rndis_netif_state();
        return AICAM_OK;
    }
    if (cmd == NETIF_CMD_INFO) {
        return usb_rndis_netif_info((netif_info_t *)param);
    }
    if (usb_rndis_netif_mutex == NULL) usb_rndis_netif_mutex = osMutexNew(NULL);
    if (usb_rndis_netif_mutex == NULL) return AICAM_ERROR_NO_MEMORY;

    /* REFRESH only queries USB AT (which has its own send/recv mutexes):
     * avoid hanging HTTP callers for 45s while UP waits on DHCP. */
    if (cmd == NETIF_CMD_REFRESH) {
        if (osMutexAcquire(usb_rndis_netif_mutex, 200) != osOK) {
#if NETIF_USB_MODEM_AT_IS_ENABLE
            if (modem_device_is_at_ready() && usb_rndis_device_present() &&
                !usb_cherry_host_is_port_gone()) {
                return usb_rndis_refresh_modem_info(0);
            }
#endif
            return AICAM_ERROR_BUSY;
        }
#if NETIF_USB_MODEM_AT_IS_ENABLE
        ret = usb_rndis_refresh_modem_info(0);
#else
        ret = AICAM_OK;
#endif
        osMutexRelease(usb_rndis_netif_mutex);
        return ret;
    }

    /* Must not run unlocked: NETIF_CMD_UNINIT deletes the mutex, which fails
     * every thread suspended on it — such a caller (e.g. a reconnect attempt
     * that queued behind a user's deinit) used to carry on regardless. */
    if (osMutexAcquire(usb_rndis_netif_mutex, osWaitForever) != osOK) {
        return AICAM_ERROR_BUSY;
    }
    state_before = usb_rndis_netif_state();
    switch (cmd) {
        case NETIF_CMD_CFG:
            ret = usb_rndis_netif_config((netif_config_t *)param);
            break;
        case NETIF_CMD_INIT:
            ret = usb_rndis_netif_init();
            break;
        case NETIF_CMD_UP:
            ret = usb_rndis_netif_up();
            break;
        case NETIF_CMD_INFO:
            ret = usb_rndis_netif_info((netif_info_t *)param);
            break;
        case NETIF_CMD_DOWN:
            ret = usb_rndis_netif_down();
            break;
        case NETIF_CMD_UNINIT:
            usb_rndis_netif_deinit();
            ret = AICAM_OK;
            break;
        case NETIF_CMD_CFG_EX:
            if_state = usb_rndis_netif_state();
            if (if_state == NETIF_STATE_UP) {
                ret = usb_rndis_netif_down();
                if (ret) break;
            }
            ret = usb_rndis_netif_config((netif_config_t *)param);
            if (ret) break;
            if (if_state == NETIF_STATE_UP) ret = usb_rndis_netif_up();
            break;
        case NETIF_CMD_REFRESH:
#if NETIF_USB_MODEM_AT_IS_ENABLE
            ret = usb_rndis_refresh_modem_info(0);
#else
            ret = AICAM_OK;
#endif
            break;
        default:
            ret = AICAM_ERROR_INVALID_PARAM;
            break;
    }
    osMutexRelease(usb_rndis_netif_mutex);

    /* A failed UP on an existing session leaves the link down: tell the
     * service so its reconnect monitor stays armed. Without this the
     * LINK_UP that usbh_rndis_run() reports during a recovery re-init
     * cleared link_lost, and a later DHCP failure was never retried. A
     * fresh session (DEINIT before, e.g. the first CLI "ifconfig ur up")
     * reports nothing: that is not a link loss. */
    if (cmd == NETIF_CMD_UP && ret != AICAM_OK && state_before != NETIF_STATE_DEINIT) {
        nm_report_netif_event(NETIF_NAME_USB_RNDIS, NETIF_EVT_LINK_DOWN, NULL);
    }
    return ret;
}
