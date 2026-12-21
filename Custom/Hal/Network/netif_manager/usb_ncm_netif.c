/**
 * @file    usb_ncm_netif.c
 * @brief   lwIP netif "un" over CherryUSB host CDC-NCM (USB NIC uplink).
 *
 * Host-side NIC ("un"), also auto-selected by "cell". Exclusive with "ur" (RNDIS): deinit the
 * other first. Modem must be in NCM mode (Quectel: AT+QCFG="usbnet",5 + reset).
 *
 *   RX: usbh_cdc_ncm_rx_thread -> usbh_cdc_ncm_eth_input() -> pbuf
 *   TX: lwip output -> tx queue -> usbh_cdc_ncm_get_eth_txbuf/eth_output()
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
#include "usb_osal.h"
#include "usbh_cdc_ncm.h"
#include "usbh_core.h"
#include "chip_id_mac.h"
#include "stm32n6xx_hal.h"
#include "usb_ncm_netif.h"
#if NETIF_USB_MODEM_AT_IS_ENABLE
#include "ms_modem.h"
#endif

#define USB_NCM_EVENT_UP                  (1 << 0)
#define USB_NCM_EVENT_DOWN                (1 << 1)
#define USB_NCM_EVENT_ACTIVATE            (1 << 2)

#define USB_NCM_TX_QUEUE_DEPTH            128
/* Multi-NTB still hurts TCP on RG155 (v68: 47.254 TCP 1.5→0.3). Keep 1. */
#define USB_NCM_TX_BATCH_MAX              4
#define USB_NCM_RX_THREAD_STACK           2048
#define USB_NCM_ALIGN4(n)                 (((uint32_t)(n) + 3U) & ~3U)

static struct netif ncm_netif = {
    .name = {NETIF_NAME_USB_NCM[0], NETIF_NAME_USB_NCM[1]},
};

static netif_config_t usb_ncm_netif_cfg = {
    .ip_mode = NETIF_USB_NCM_DEFAULT_IP_MODE,
    .ip_addr = NETIF_USB_NCM_DEFAULT_IP,
    .netmask = NETIF_USB_NCM_DEFAULT_MASK,
    .gw = NETIF_USB_NCM_DEFAULT_GW,
};

#if NETIF_USB_MODEM_AT_IS_ENABLE
static cellular_info_t usb_ncm_cellular_info = {0};
#endif

static osEventFlagsId_t usb_ncm_netif_events = NULL;
static osMutexId_t usb_ncm_netif_mutex = NULL;
static volatile uint32_t usb_ncm_netif_link_flags = 0;
static osMessageQueueId_t usb_ncm_tx_queue = NULL;
static osThreadId_t usb_ncm_tx_thread = NULL;
static volatile uint8_t usb_ncm_tx_run = 0;
static volatile struct usbh_cdc_ncm *g_ncm_host_class;
static volatile uint8_t usb_ncm_netif_in_init;
static volatile uint8_t usb_ncm_link_down_reported;
static uint8_t usb_ncm_unplugged_retries;
static uint8_t usb_ncm_mod_pwr_held;

/* Path counters: if tx_qfull/rx_drop climb during iperf, local USB/pbuf is
 * the limit; if they stay ~0 while send-delay floods, the stall is TCP/path. */
static volatile uint32_t usb_ncm_stat_tx_ok;
static volatile uint32_t usb_ncm_stat_tx_err;
static volatile uint32_t usb_ncm_stat_tx_qfull;
static volatile uint32_t usb_ncm_stat_rx_ok;
static volatile uint32_t usb_ncm_stat_rx_drop;

typedef struct {
    uint16_t len;
    uint8_t *buf;
} usb_ncm_tx_item_t;

static void usb_ncm_tcpip_link_up_fn(void *ctx);
static void usb_ncm_tcpip_link_down_fn(void *ctx);
static void usb_ncm_netif_teardown(void);
static void usb_ncm_mark_link_lost(uint8_t drop_class, const char *reason);

static bool usb_ncm_device_present(void)
{
    return usbh_find_class_instance("/dev/cdc_ncm") != NULL;
}

static void usb_ncm_mark_link_lost(uint8_t drop_class, const char *reason)
{
    if (drop_class) {
        g_ncm_host_class = NULL;
    }
    usb_ncm_netif_link_flags |= USB_NCM_EVENT_DOWN;
    usb_ncm_netif_link_flags &= ~USB_NCM_EVENT_UP;
    if (usb_ncm_netif_events != NULL) {
        osEventFlagsSet(usb_ncm_netif_events, USB_NCM_EVENT_DOWN);
    }
    /* Non-blocking: hub/RX/TX disconnect paths must not block on tcpip_thread.
     * usb_ncm_netif_state() checks usb_ncm_netif_link_flags + g_ncm_host_class
     * synchronously, so callers immediately observe NETIF_STATE_DOWN. */
    if (tcpip_try_callback(usb_ncm_tcpip_link_down_fn, NULL) != ERR_OK) {
        LOG_DRV_ERROR("un: link-down try_callback failed (%s)", reason ? reason : "?");
    }
    if (!usb_ncm_netif_in_init && !usb_ncm_link_down_reported) {
        usb_ncm_link_down_reported = 1;
        LOG_DRV_WARN("un: link lost (%s) -> sync DOWN", reason ? reason : "unknown");
        nm_report_netif_event(NETIF_NAME_USB_NCM, NETIF_EVT_LINK_DOWN, NULL);
    }
}

#if NETIF_USB_MODEM_AT_IS_ENABLE
static void usb_ncm_modem_event_cb(modem_event_t event)
{
    if (event == MODEM_EVENT_USB_DISCONNECTED) {
        if ((usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) != 0 || g_ncm_host_class != NULL) {
            usb_ncm_mark_link_lost(0, "usb-at-disconnect");
        }
    }
}

static int usb_ncm_refresh_modem_info(uint8_t is_update_all)
{
    int ret;

    if (!modem_device_is_at_ready()) {
        ret = modem_device_init_usb(2000);
        if (ret != MODEM_OK) {
            return AICAM_ERROR_UNAVAILABLE;
        }
        is_update_all = 1;
    }
    ret = modem_device_get_info((modem_info_t *)&usb_ncm_cellular_info, is_update_all);
    snprintf(usb_ncm_cellular_info.transport, sizeof(usb_ncm_cellular_info.transport), "USB (NCM)");
    if (ret != MODEM_OK) {
        return AICAM_ERROR;
    }
    (void)modem_device_get_config((modem_config_t *)&usb_ncm_netif_cfg.cellular_cfg);
    return AICAM_OK;
}
#endif

void usbh_cdc_ncm_run(struct usbh_cdc_ncm *cdc_ncm_class)
{
    g_ncm_host_class = cdc_ncm_class;
    usb_ncm_link_down_reported = 0;

    uint8_t fallback_mac[6];
    netif_chip_id_get_mac(fallback_mac, NETIF_CHIP_MAC_USB_NCM);
    if (cdc_ncm_class != NULL) {
        bool mac_zero = true;
        for (int i = 0; i < 6; i++) {
            if (cdc_ncm_class->mac[i] != 0x00) {
                mac_zero = false;
                break;
            }
        }
        if (mac_zero) {
            memcpy(cdc_ncm_class->mac, fallback_mac, 6);
            printf("un: device reported all-zero MAC, using chip-derived MAC\r\n");
        }
        memcpy(ncm_netif.hwaddr, cdc_ncm_class->mac, 6);
    }

    usb_osal_thread_create("ncm_rx", USB_NCM_RX_THREAD_STACK,
                           CONFIG_USBHOST_PSC_PRIO, usbh_cdc_ncm_rx_thread, NULL);

    if (usb_ncm_netif_events != NULL) {
        osEventFlagsSet(usb_ncm_netif_events, USB_NCM_EVENT_ACTIVATE);
    }
    if (!usb_ncm_netif_in_init && netif_get_by_index(ncm_netif.num + 1) == &ncm_netif) {
        if (tcpip_callback(usb_ncm_tcpip_link_up_fn, NULL) != ERR_OK) {
            LOG_DRV_ERROR("un: hotplug link-up callback failed");
        }
    }
    nm_report_netif_event(NETIF_NAME_USB_NCM, NETIF_EVT_LINK_UP, NULL);
}

void usbh_cdc_ncm_stop(struct usbh_cdc_ncm *cdc_ncm_class)
{
    (void)cdc_ncm_class;
    usb_ncm_mark_link_lost(1, "usbh-stop");
}

void usbh_cdc_ncm_rx_fault(int err)
{
    LOG_DRV_ERROR("un: rx path fault (%d)", err);
    usb_ncm_mark_link_lost(1, "rx-fault");
}

void usbh_cdc_ncm_eth_input(uint8_t *buf, uint32_t buflen)
{
    struct pbuf *p;

    if (buf == NULL || buflen == 0) return;
    if (buflen > NETIF_MAX_TRANSFER_UNIT + 100) return;
    if ((usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) == 0) return;
    if (netif_get_by_index(ncm_netif.num + 1) != &ncm_netif) return;

    p = pbuf_alloc(PBUF_RAW, (u16_t)buflen, PBUF_POOL);
    if (p == NULL) {
        usb_ncm_stat_rx_drop++;
        return;
    }
    pbuf_take(p, buf, (u16_t)buflen);
    if (ncm_netif.input(p, &ncm_netif) != ERR_OK) {
        pbuf_free(p);
        usb_ncm_stat_rx_drop++;
        return;
    }
    usb_ncm_stat_rx_ok++;
}

static void usb_ncm_tx_worker(void *argument)
{
    (void)argument;
    usb_ncm_tx_item_t batch[USB_NCM_TX_BATCH_MAX];
    const uint8_t *frames[USB_NCM_TX_BATCH_MAX];
    uint16_t lens[USB_NCM_TX_BATCH_MAX];
    while (usb_ncm_tx_run) {
        uint8_t n = 0;
        uint32_t used = 16; /* NTH16 padded */
        uint8_t i;
        int ret;

        if (osMessageQueueGet(usb_ncm_tx_queue, &batch[0], NULL, osWaitForever) != osOK) {
            continue;
        }
        if (batch[0].buf == NULL || batch[0].len == 0) {
            continue;
        }
        n = 1;
        used += USB_NCM_ALIGN4(batch[0].len);

        {
            uint32_t ntb_max = usbh_cdc_ncm_tx_ntb_max();
            uint8_t dg_max = usbh_cdc_ncm_tx_max_datagrams();
            uint8_t batch_cap = USB_NCM_TX_BATCH_MAX;
            if (dg_max < batch_cap) {
                batch_cap = dg_max;
            }
            if (batch_cap < 1) {
                batch_cap = 1;
            }

            /* Non-blocking gather: one URB for many eth frames cuts USB round-trips. */
            while (n < batch_cap) {
                usb_ncm_tx_item_t next = {0};
                uint32_t next_aligned;
                uint32_t ndp_need;
                if (osMessageQueueGet(usb_ncm_tx_queue, &next, NULL, 0) != osOK) {
                    break;
                }
                if (next.buf == NULL || next.len == 0) {
                    continue;
                }
                next_aligned = USB_NCM_ALIGN4(next.len);
                ndp_need = 8 + 4U * ((uint32_t)n + 2U); /* +1 new dg + terminator */
                if (used + next_aligned + ndp_need > ntb_max) {
                    if (osMessageQueuePut(usb_ncm_tx_queue, &next, 0, 0) != osOK) {
                        hal_mem_free(next.buf);
                        usb_ncm_stat_tx_qfull++;
                    }
                    break;
                }
                batch[n] = next;
                used += next_aligned;
                n++;
            }
        }

        struct usbh_cdc_ncm *cls = (struct usbh_cdc_ncm *)g_ncm_host_class;
        if ((usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) == 0 || cls == NULL) {
            for (i = 0; i < n; i++) {
                hal_mem_free(batch[i].buf);
            }
            continue;
        }
        /* Carrier/PDP not connected yet while USB is healthy: drop batch
         * silently instead of treating -USB_ERR_NOTCONN as USB unplug. */
        if (!cls->connect_status) {
            if (!usb_ncm_device_present() || usb_cherry_host_is_port_gone()) {
                usb_ncm_mark_link_lost(1, "tx-unplugged");
            }
            for (i = 0; i < n; i++) {
                hal_mem_free(batch[i].buf);
            }
            continue;
        }

        for (i = 0; i < n; i++) {
            frames[i] = batch[i].buf;
            lens[i] = batch[i].len;
        }
        if (n == 1) {
            uint8_t *txbuf = usbh_cdc_ncm_get_eth_txbuf();
            if (txbuf != NULL && lens[0] <= (usbh_cdc_ncm_tx_ntb_max() - 32)) {
                memcpy(txbuf, frames[0], lens[0]);
                ret = usbh_cdc_ncm_eth_output(lens[0]);
            } else {
                ret = -USB_ERR_NOMEM;
            }
        } else {
            ret = usbh_cdc_ncm_eth_output_multi(frames, lens, n);
            /* Multi NTB rejected (size/modem) — fall back to single-frame URBs. */
            if (ret < 0 && ret != -USB_ERR_NOTCONN && ret != -USB_ERR_SHUTDOWN &&
                ret != -USB_ERR_NODEV) {
                ret = 0;
                for (i = 0; i < n; i++) {
                    uint8_t *txbuf = usbh_cdc_ncm_get_eth_txbuf();
                    int one;
                    if (txbuf == NULL || lens[i] > (usbh_cdc_ncm_tx_ntb_max() - 32)) {
                        ret = -USB_ERR_NOMEM;
                        break;
                    }
                    memcpy(txbuf, frames[i], lens[i]);
                    one = usbh_cdc_ncm_eth_output(lens[i]);
                    if (one < 0) {
                        ret = one;
                        break;
                    }
                }
            }
        }
        if (ret < 0) {
            static uint32_t last_err_log_ms;
            uint32_t now_ms = osKernelGetTickCount();
            int fatal;

            usb_ncm_stat_tx_err += n;
            /* Rate-limit: disconnect storms used to flood UART and starve WDG.
             * Do not call back into NCM helpers here — class may already be
             * mid-teardown after SHUTDOWN (-13). */
            if ((now_ms - last_err_log_ms) >= 1000U) {
                LOG_DRV_ERROR("un tx error: %d (batch=%u)", ret, (unsigned)n);
                last_err_log_ms = now_ms;
            }
            /* BUSY (-6) after unplug is a stale in-flight URB flag: treat like
             * disconnect. Without backoff, un_tx (PSC prio) tight-loops and
             * starves CLI until IWDG. */
            fatal = (ret == -USB_ERR_NOTCONN || ret == -USB_ERR_SHUTDOWN ||
                     ret == -USB_ERR_NODEV || ret == -USB_ERR_BUSY);
            if (fatal) {
                usb_ncm_mark_link_lost(1, "tx-fatal");
                for (i = 0; i < n; i++) {
                    hal_mem_free(batch[i].buf);
                    batch[i].buf = NULL;
                }
                while (osMessageQueueGet(usb_ncm_tx_queue, &batch[0], NULL, 0) == osOK) {
                    if (batch[0].buf != NULL) {
                        hal_mem_free(batch[0].buf);
                    }
                }
                osDelay(50);
                continue;
            }
            /* Any other TX error: free batch and back off — never spin. */
            for (i = 0; i < n; i++) {
                if (batch[i].buf != NULL) {
                    hal_mem_free(batch[i].buf);
                    batch[i].buf = NULL;
                }
            }
            osDelay(20);
            continue;
        } else {
            usb_ncm_stat_tx_ok += n;
        }
        for (i = 0; i < n; i++) {
            if (batch[i].buf != NULL) {
                hal_mem_free(batch[i].buf);
            }
        }
    }
}

static err_t usb_ncm_netif_low_level_output(struct netif *netif, struct pbuf *p)
{
    if (netif == NULL || p == NULL) return ERR_ARG;
    if ((usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) == 0) return ERR_IF;
    if (usb_ncm_tx_queue == NULL) return ERR_IF;

    uint16_t len = (uint16_t)p->tot_len;
    if (len > (CONFIG_USBHOST_CDC_NCM_ETH_MAX_TX_SIZE - 32)) return ERR_MEM;

    uint8_t *buf = hal_mem_alloc(len, MEM_LARGE);
    if (buf == NULL) return ERR_MEM;

    uint16_t off = 0;
    for (struct pbuf *q = p; q != NULL; q = q->next) {
        memcpy(buf + off, (uint8_t *)q->payload, q->len);
        off += (uint16_t)q->len;
    }

    usb_ncm_tx_item_t item = {.len = len, .buf = buf};
    if (osMessageQueuePut(usb_ncm_tx_queue, &item, 0, 0) != osOK) {
        hal_mem_free(buf);
        usb_ncm_stat_tx_qfull++;
        return ERR_MEM;
    }
    return ERR_OK;
}

static err_t usb_ncm_netif_ethernetif_init(struct netif *netif)
{
    if (netif == NULL) return ERR_ARG;

    netif->hwaddr_len = ETH_HWADDR_LEN;
    if ((netif->hwaddr[0] | netif->hwaddr[1] | netif->hwaddr[2] |
         netif->hwaddr[3] | netif->hwaddr[4] | netif->hwaddr[5]) == 0) {
        netif_chip_id_get_mac(netif->hwaddr, NETIF_CHIP_MAC_USB_NCM);
    }
#if LWIP_NETIF_HOSTNAME
    netif->hostname = usb_ncm_netif_cfg.host_name;
#endif
#if LWIP_IPV4 && LWIP_ARP
    netif->output = etharp_output;
#endif
    netif->linkoutput = usb_ncm_netif_low_level_output;
    netif->mtu = NETIF_MAX_TRANSFER_UNIT;
    netif->flags |= NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_IGMP;
    return ERR_OK;
}

static void usb_ncm_tcpip_link_up_fn(void *ctx)
{
    (void)ctx;
    usb_ncm_link_down_reported = 0;
    netif_set_link_up(&ncm_netif);
    if (usb_ncm_netif_events != NULL) {
        osEventFlagsSet(usb_ncm_netif_events, USB_NCM_EVENT_UP);
    }
    usb_ncm_netif_link_flags |= USB_NCM_EVENT_UP;
    usb_ncm_netif_link_flags &= ~USB_NCM_EVENT_DOWN;
}

static void usb_ncm_tcpip_link_down_fn(void *ctx)
{
    (void)ctx;
    if (netif_get_by_index(ncm_netif.num + 1) == &ncm_netif) {
        /* Running in tcpip_thread context: call dhcp_stop directly (never netifapi_*). */
        dhcp_stop(&ncm_netif);
        netif_set_down(&ncm_netif);
        netif_set_link_down(&ncm_netif);
        ip_addr_set_zero_ip4(&ncm_netif.ip_addr);
        ip_addr_set_zero_ip4(&ncm_netif.netmask);
        ip_addr_set_zero_ip4(&ncm_netif.gw);
    }
    usb_ncm_netif_link_flags |= USB_NCM_EVENT_DOWN;
    usb_ncm_netif_link_flags &= ~USB_NCM_EVENT_UP;
    if (usb_ncm_netif_events != NULL) {
        osEventFlagsSet(usb_ncm_netif_events, USB_NCM_EVENT_DOWN);
    }
}

static void usb_ncm_host_event_cb(uint8_t busid, uint8_t hub_index, uint8_t hub_port,
                                  uint8_t intf, uint8_t event)
{
    (void)busid;
    (void)hub_index;
    (void)hub_port;
    (void)intf;
    if (event == USBH_EVENT_DEVICE_DISCONNECTED || event == USBH_EVENT_INTERFACE_STOP) {
        usb_ncm_mark_link_lost(1, "usb-host-disconnect");
    }
}

int usb_ncm_netif_init(void)
{
    int ret = AICAM_OK;
    struct netif *un = NULL;
    uint32_t event = 0;

    un = netif_get_by_index(ncm_netif.num + 1);
    if (un != NULL && un == &ncm_netif) {
        LOG_DRV_INFO("un: already initialized (use 'ifconfig un up' or deinit first)");
        return AICAM_OK;
    }

    usb_ncm_netif_events = osEventFlagsNew(NULL);
    if (usb_ncm_netif_events == NULL) {
        LOG_DRV_ERROR("un: event flags create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_ncm_netif_init_exit;
    }
    if (usb_ncm_netif_mutex == NULL) {
        usb_ncm_netif_mutex = osMutexNew(NULL);
        if (usb_ncm_netif_mutex == NULL) {
            LOG_DRV_ERROR("un: mutex create failed");
            ret = AICAM_ERROR_NO_MEMORY;
            goto usb_ncm_netif_init_exit;
        }
    }

    usb_ncm_tx_queue = osMessageQueueNew(USB_NCM_TX_QUEUE_DEPTH, sizeof(usb_ncm_tx_item_t), NULL);
    if (usb_ncm_tx_queue == NULL) {
        LOG_DRV_ERROR("un: tx queue create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_ncm_netif_init_exit;
    }
    usb_ncm_tx_run = 1;
    /* AboveNormal is enough; matching PSC made un_tx compete with hub under
     * load. Disconnect safety is port_gone + soft reclaim, not TX prio. */
    static const osThreadAttr_t un_tx_thread_attr = {
        .name = "un_tx",
        .priority = (osPriority_t)osPriorityAboveNormal,
        .stack_size = 2048,
    };
    usb_ncm_tx_thread = osThreadNew(usb_ncm_tx_worker, NULL, &un_tx_thread_attr);
    if (usb_ncm_tx_thread == NULL) {
        usb_ncm_tx_run = 0;
        LOG_DRV_ERROR("un: tx thread create failed");
        ret = AICAM_ERROR_NO_MEMORY;
        goto usb_ncm_netif_init_exit;
    }

    err_t nif_err = netifapi_netif_add(&ncm_netif, NULL, NULL, NULL, NULL,
                                       &usb_ncm_netif_ethernetif_init, &tcpip_input);
    if (nif_err != ERR_OK) {
        LOG_DRV_ERROR("un: netif_add failed (err=%d)", (int)nif_err);
        ret = AICAM_ERROR;
        goto usb_ncm_netif_init_exit;
    }

    osEventFlagsClear(usb_ncm_netif_events, USB_NCM_EVENT_ACTIVATE);
    usb_ncm_netif_in_init = 1;
    usb_ncm_link_down_reported = 0;
    if (!usb_ncm_mod_pwr_held) {
        pwr_manager_acquire(pwr_manager_get_handle(PWR_USB_CELLULAR_NAME));
        usb_ncm_mod_pwr_held = 1;
    }
    ret = usb_cherry_host_init(usb_ncm_host_event_cb);
    if (ret != 0) {
        LOG_DRV_ERROR("un: usb host init failed (ret=%d)", ret);
        ret = AICAM_ERROR;
        goto usb_ncm_netif_init_exit;
    }

    /* Adopt class if already enumerated before netif init (e.g. adaptive probe). */
    if (usb_ncm_device_present() && g_ncm_host_class != NULL) {
        osEventFlagsSet(usb_ncm_netif_events, USB_NCM_EVENT_ACTIVATE);
    }

    LOG_DRV_INFO("un: waiting for NCM enumerate (timeout %u ms)...",
                 (unsigned)NETIF_USB_NCM_ACTIVATE_TIMEOUT_MS);
    {
        uint32_t waited = 0;
        uint32_t timeout_ms = NETIF_USB_NCM_ACTIVATE_TIMEOUT_MS;
        uint8_t port_gone_retries = 0;
        event = osFlagsErrorTimeout;
        while (waited < timeout_ms) {
            event = osEventFlagsWait(usb_ncm_netif_events, USB_NCM_EVENT_ACTIVATE,
                                     osFlagsWaitAny, 200);
            if ((event & osFlagsError) == 0) {
                break;
            }
            if (usb_ncm_device_present() && g_ncm_host_class != NULL) {
                event = USB_NCM_EVENT_ACTIVATE;
                break;
            }
            if (usb_cherry_host_is_port_gone() && port_gone_retries < 4) {
                port_gone_retries++;
                timeout_ms = 28000U;
                LOG_DRV_WARN("un: USB1 host quiesced (port_gone) during init, soft-resetting (%u/4)",
                             (unsigned)port_gone_retries);
                osDelay(1000);
                if (usb_cherry_host_soft_reset() != 0) {
                    LOG_DRV_ERROR("un: USB1 host soft reset failed");
                    break;
                }
                waited += 1800;
                continue;
            }
            waited += 200;
        }
    }
    if (event & osFlagsError) {
        LOG_DRV_ERROR("un: NCM device not found within %u ms",
                      (unsigned)NETIF_USB_NCM_ACTIVATE_TIMEOUT_MS);
        ret = AICAM_ERROR_TIMEOUT;
        goto usb_ncm_netif_init_exit;
    }

    /* Give NCM/AT endpoints a beat after enumerate before AT traffic. */
    osDelay(nm_cellular_is_fast_boot() ? 200 : 400);

#if NETIF_USB_MODEM_AT_IS_ENABLE
    memset(&usb_ncm_cellular_info, 0, sizeof(usb_ncm_cellular_info));
    usb_ncm_cellular_info.csq_value = 99;
    usb_ncm_cellular_info.ber_value = 99;
    usb_ncm_cellular_info.rssi = -113;
    usb_ncm_cellular_info.arfcn = -1;
    usb_ncm_cellular_info.pci = -1;
    usb_ncm_cellular_info.rsrp = MODEM_RF_VALUE_INVALID;
    usb_ncm_cellular_info.rsrq = MODEM_RF_VALUE_INVALID;
    usb_ncm_cellular_info.sinr = MODEM_RF_VALUE_INVALID;
    snprintf(usb_ncm_cellular_info.transport, sizeof(usb_ncm_cellular_info.transport), "USB (NCM)");
    modem_device_set_event_cb(usb_ncm_modem_event_cb);
    ret = modem_device_init_usb(nm_cellular_is_fast_boot() ? 5000 : 8000);
    if (ret != 0) {
        LOG_DRV_WARN("un: USB AT init failed(ret=%d), continue without modem info", ret);
        ret = AICAM_OK;
    } else {
        if (!nm_cellular_is_fast_boot()) {
            if (modem_device_get_info((modem_info_t *)&usb_ncm_cellular_info, 1) != 0) {
                LOG_DRV_WARN("un: modem get info failed");
            }
            snprintf(usb_ncm_cellular_info.transport, sizeof(usb_ncm_cellular_info.transport), "USB (NCM)");
            (void)modem_device_get_config((modem_config_t *)&usb_ncm_netif_cfg.cellular_cfg);
        }
        int cid = (usb_ncm_netif_cfg.cellular_cfg.apn_context_id >= 1)
                  ? usb_ncm_netif_cfg.cellular_cfg.apn_context_id : 1;
        int ad_ret = modem_device_ensure_netdev_autodial(cid);
        if (ad_ret != MODEM_OK && ad_ret != MODEM_ERR_NOT_SUPPORT) {
            LOG_DRV_WARN("un: ensure QNETDEVCTL auto-dial failed(ret=%d)", ad_ret);
        }
    }
#endif

    for (uint32_t waited = 0; waited < NETIF_USB_NCM_UP_TIMEOUT_MS; waited += 128) {
        struct usbh_cdc_ncm *cls = (struct usbh_cdc_ncm *)g_ncm_host_class;
        if (cls == NULL || usb_cherry_host_is_port_gone()) {
            break;
        }
        if (cls->connect_status) {
            break;
        }
        osDelay(128);
    }
    if (g_ncm_host_class == NULL || !usb_ncm_device_present() ||
        usb_cherry_host_is_port_gone()) {
        /* USB link dropped mid-init (e.g. rx path fault / port_gone): leave LwIP
         * link DOWN so usb_ncm_netif_up() triggers usb_ncm_netif_reinit() right
         * away instead of running DHCP on a dead session. */
        LOG_DRV_WARN("un: USB link lost during init (port_gone=%d), deferring recovery to up",
                     (int)usb_cherry_host_is_port_gone());
        netifapi_netif_set_link_down(&ncm_netif);
    } else {
        if (tcpip_callback(usb_ncm_tcpip_link_up_fn, NULL) != ERR_OK) {
            LOG_DRV_ERROR("un: link-up callback failed");
            ret = AICAM_ERROR;
            goto usb_ncm_netif_init_exit;
        }
        LOG_DRV_INFO("un: NCM session ready");
    }

usb_ncm_netif_init_exit:
    usb_ncm_netif_in_init = 0;
    if (ret != AICAM_OK) {
        usb_ncm_netif_teardown();
    }
    return ret;
}

static void usb_ncm_netif_teardown(void)
{
    if (netif_get_by_index(ncm_netif.num + 1) == &ncm_netif) {
        (void)netifapi_dhcp_stop(&ncm_netif);
        netifapi_netif_set_down(&ncm_netif);
        netifapi_netif_set_link_down(&ncm_netif);
        (void)netifapi_netif_remove(&ncm_netif);
    }
#if NETIF_USB_MODEM_AT_IS_ENABLE
    modem_device_set_event_cb(NULL);
    if (modem_device_get_state() != MODEM_STATE_UNINIT) {
        modem_device_deinit();
    }
#endif
    usb_cherry_host_deinit();
    if (usb_ncm_mod_pwr_held) {
        pwr_manager_release(pwr_manager_get_handle(PWR_USB_CELLULAR_NAME));
        usb_ncm_mod_pwr_held = 0;
        osDelay(200);
    }
    g_ncm_host_class = NULL;
    usb_ncm_netif_link_flags &= ~USB_NCM_EVENT_UP;

    if (usb_ncm_tx_thread != NULL) {
        usb_ncm_tx_run = 0;
        (void)osThreadTerminate(usb_ncm_tx_thread);
        usb_ncm_tx_thread = NULL;
    }
    if (usb_ncm_tx_queue != NULL) {
        usb_ncm_tx_item_t item = {0};
        while (osMessageQueueGet(usb_ncm_tx_queue, &item, NULL, 0) == osOK) {
            if (item.buf != NULL) hal_mem_free(item.buf);
        }
        osMessageQueueDelete(usb_ncm_tx_queue);
        usb_ncm_tx_queue = NULL;
    }
    if (usb_ncm_netif_events != NULL) {
        osEventFlagsDelete(usb_ncm_netif_events);
        usb_ncm_netif_events = NULL;
    }
}

static int usb_ncm_netif_reinit(void)
{
    LOG_DRV_WARN("un: re-initialising the NCM session");
    usb_ncm_netif_teardown();
    return usb_ncm_netif_init();
}

int usb_ncm_netif_up(void)
{
    struct netif *un = NULL;
    int ret = 0;
    ip_addr_t ipaddr = {0};
    ip_addr_t gateway = {0};
    ip_addr_t netmask = {0};
    uint32_t event = 0;

    /* Concurrent `ifconfig un up` while init is still enumerating races AT
     * and NCM submit (v118: up during init → AT -14, up ret -5). */
    if (usb_ncm_netif_in_init) {
        LOG_DRV_WARN("un: init in progress — wait for it to finish before up");
        return AICAM_ERROR_BUSY;
    }

    un = netif_get_by_index(ncm_netif.num + 1);
    if (un == NULL || un != &ncm_netif) {
        ret = usb_ncm_netif_init();
        if (ret != AICAM_OK) return ret;
    }

    int link_ok = (netif_is_link_up(&ncm_netif) &&
                   (usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) != 0 &&
                   g_ncm_host_class != NULL &&
                   usb_ncm_device_present() &&
                   !usb_cherry_host_is_port_gone());
    if (!link_ok) {
        if (!usb_cherry_host_is_port_gone()) {
            for (uint32_t waited = 0; waited < NETIF_USB_NCM_UP_TIMEOUT_MS; waited += 50) {
                if (netif_is_link_up(&ncm_netif) &&
                    (usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) != 0 &&
                    g_ncm_host_class != NULL &&
                    usb_ncm_device_present()) {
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
                usb_ncm_unplugged_retries = 0;
                LOG_DRV_WARN("un: USB1 host quiesced (port_gone), re-initialising NCM session");
            } else if (!usb_ncm_device_present()) {
                /* Periodically power-cycle USB host if unplugged/wedged so a
                 * brownout or missed DISCINT still recovers automatically. */
                if (++usb_ncm_unplugged_retries < 4) {
                    return AICAM_ERROR_TIMEOUT;
                }
                usb_ncm_unplugged_retries = 0;
                LOG_DRV_WARN("un: device absent for 4 retries, power-cycling USB host");
            }
            ret = usb_ncm_netif_reinit();
            if (ret != AICAM_OK) return ret;
            for (uint32_t waited = 0; waited < NETIF_USB_NCM_UP_TIMEOUT_MS; waited += 50) {
                if (netif_is_link_up(&ncm_netif) &&
                    (usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) != 0 &&
                    g_ncm_host_class != NULL &&
                    usb_ncm_device_present() &&
                    !usb_cherry_host_is_port_gone()) {
                    link_ok = 1;
                    break;
                }
                osDelay(50);
            }
            if (!link_ok) return AICAM_ERROR_TIMEOUT;
        }
    }
    usb_ncm_unplugged_retries = 0;
    osEventFlagsClear(usb_ncm_netif_events, USB_NCM_EVENT_DOWN);

#if NETIF_USB_MODEM_AT_IS_ENABLE
    /* After USB hot-replug, rebind USB AT if it was lost during disconnect. */
    if (!modem_device_is_at_ready()) {
        if (modem_device_init_usb(3000) == MODEM_OK) {
            if (!nm_cellular_is_fast_boot()) {
                (void)modem_device_get_info((modem_info_t *)&usb_ncm_cellular_info, 1);
                snprintf(usb_ncm_cellular_info.transport, sizeof(usb_ncm_cellular_info.transport), "USB (NCM)");
                (void)modem_device_get_config((modem_config_t *)&usb_ncm_netif_cfg.cellular_cfg);
            }
        }
    }
    if (modem_device_is_at_ready()) {
        int cid = (usb_ncm_netif_cfg.cellular_cfg.apn_context_id >= 1)
                  ? usb_ncm_netif_cfg.cellular_cfg.apn_context_id : 1;
        int ad_ret = modem_device_ensure_netdev_autodial(cid);
        if (ad_ret != MODEM_OK && ad_ret != MODEM_ERR_NOT_SUPPORT) {
            LOG_DRV_WARN("un: ensure QNETDEVCTL auto-dial before DHCP failed(ret=%d)", ad_ret);
        }
    }
#endif

    IP4_ADDR(&ipaddr, usb_ncm_netif_cfg.ip_addr[0], usb_ncm_netif_cfg.ip_addr[1],
             usb_ncm_netif_cfg.ip_addr[2], usb_ncm_netif_cfg.ip_addr[3]);
    IP4_ADDR(&gateway, usb_ncm_netif_cfg.gw[0], usb_ncm_netif_cfg.gw[1],
             usb_ncm_netif_cfg.gw[2], usb_ncm_netif_cfg.gw[3]);
    IP4_ADDR(&netmask, usb_ncm_netif_cfg.netmask[0], usb_ncm_netif_cfg.netmask[1],
             usb_ncm_netif_cfg.netmask[2], usb_ncm_netif_cfg.netmask[3]);
    netifapi_netif_set_addr(&ncm_netif, &ipaddr, &netmask, &gateway);
    ret = netifapi_netif_set_up(&ncm_netif);
    if (ret != ERR_OK) return AICAM_ERROR;

    if (usb_ncm_netif_cfg.ip_mode == NETIF_IP_MODE_DHCP) {
        ip_addr_set_zero_ip4(&(ncm_netif.ip_addr));
        ip_addr_set_zero_ip4(&(ncm_netif.netmask));
        ip_addr_set_zero_ip4(&(ncm_netif.gw));
        ret = netifapi_dhcp_start(&ncm_netif);
        if (ret != ERR_OK) {
            netifapi_netif_set_down(&ncm_netif);
            return AICAM_ERROR;
        }
        uint32_t start_tick = HAL_GetTick();
        uint32_t last_poke_tick = start_tick;
        uint32_t diff_tick;
        uint8_t prev_carrier = (g_ncm_host_class != NULL &&
                                ((struct usbh_cdc_ncm *)g_ncm_host_class)->connect_status) ? 1U : 0U;
        do {
            event = osEventFlagsWait(usb_ncm_netif_events, USB_NCM_EVENT_DOWN, osFlagsWaitAny, 100);
            if (!(event & osFlagsError) ||
                (usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) == 0 ||
                g_ncm_host_class == NULL ||
                usb_cherry_host_is_port_gone()) {
                LOG_DRV_WARN("un: link lost during DHCP (port_gone=%d)",
                             (int)usb_cherry_host_is_port_gone());
                (void)netifapi_dhcp_stop(&ncm_netif);
                netifapi_netif_set_down(&ncm_netif);
                netifapi_netif_set_link_down(&ncm_netif);
                return AICAM_ERROR;
            }
            if (dhcp_supplied_address(&ncm_netif)) {
                LOG_DRV_INFO(NETIF_NAME_STR_FMT " dhcp ip: %s",
                             NETIF_NAME_PARAMETER(&ncm_netif),
                             ip4addr_ntoa((const ip4_addr_t *)&ncm_netif.ip_addr));
                break;
            }
            uint32_t end_tick = HAL_GetTick();
            diff_tick = (end_tick >= start_tick) ? (end_tick - start_tick) : (0xFFFFFFFFU - start_tick + end_tick);
            uint32_t since_poke = (end_tick >= last_poke_tick) ? (end_tick - last_poke_tick) : (0xFFFFFFFFU - last_poke_tick + end_tick);
            uint8_t cur_carrier = ((struct usbh_cdc_ncm *)g_ncm_host_class)->connect_status ? 1U : 0U;
            if ((cur_carrier && !prev_carrier) ||
                (since_poke >= 6000U && diff_tick < (NETIF_USB_NCM_DHCP_TIMEOUT_MS - 1000U))) {
                prev_carrier = cur_carrier;
                last_poke_tick = end_tick;
                (void)netifapi_dhcp_stop(&ncm_netif);
                (void)netifapi_dhcp_start(&ncm_netif);
            } else {
                prev_carrier = cur_carrier;
            }
        } while (diff_tick < NETIF_USB_NCM_DHCP_TIMEOUT_MS);
        if (!dhcp_supplied_address(&ncm_netif)) {
            (void)netifapi_dhcp_stop(&ncm_netif);
            netifapi_netif_set_down(&ncm_netif);
            return AICAM_ERROR_TIMEOUT;
        }
        usb_ncm_netif_cfg.ip_addr[0] = ip4_addr1(&ncm_netif.ip_addr);
        usb_ncm_netif_cfg.ip_addr[1] = ip4_addr2(&ncm_netif.ip_addr);
        usb_ncm_netif_cfg.ip_addr[2] = ip4_addr3(&ncm_netif.ip_addr);
        usb_ncm_netif_cfg.ip_addr[3] = ip4_addr4(&ncm_netif.ip_addr);
        usb_ncm_netif_cfg.gw[0] = ip4_addr1(&ncm_netif.gw);
        usb_ncm_netif_cfg.gw[1] = ip4_addr2(&ncm_netif.gw);
        usb_ncm_netif_cfg.gw[2] = ip4_addr3(&ncm_netif.gw);
        usb_ncm_netif_cfg.gw[3] = ip4_addr4(&ncm_netif.gw);
        usb_ncm_netif_cfg.netmask[0] = ip4_addr1(&ncm_netif.netmask);
        usb_ncm_netif_cfg.netmask[1] = ip4_addr2(&ncm_netif.netmask);
        usb_ncm_netif_cfg.netmask[2] = ip4_addr3(&ncm_netif.netmask);
        usb_ncm_netif_cfg.netmask[3] = ip4_addr4(&ncm_netif.netmask);
    }
#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (modem_device_is_at_ready() && !nm_cellular_is_fast_boot()) {
        uint8_t need_full = (strstr(usb_ncm_cellular_info.sim_status, "Ready") == NULL &&
                             strstr(usb_ncm_cellular_info.sim_status, "READY") == NULL) ||
                            usb_ncm_cellular_info.iccid[0] == '\0' ||
                            strcmp(usb_ncm_cellular_info.iccid, "-") == 0 ||
                            usb_ncm_cellular_info.model_name[0] == '\0' ? 1 : 0;
        (void)usb_ncm_refresh_modem_info(need_full);
    }
#endif
    return AICAM_OK;
}

int usb_ncm_netif_down(void)
{
    if (netif_get_by_index(ncm_netif.num + 1) != &ncm_netif) return AICAM_ERROR_NOT_SUPPORTED;
    (void)netifapi_dhcp_stop(&ncm_netif);
    netifapi_netif_set_down(&ncm_netif);
    return AICAM_OK;
}

void usb_ncm_netif_deinit(void)
{
    if (netif_get_by_index(ncm_netif.num + 1) != &ncm_netif) return;
    usb_ncm_netif_teardown();
    if (usb_ncm_netif_mutex != NULL) {
        osMutexDelete(usb_ncm_netif_mutex);
        usb_ncm_netif_mutex = NULL;
    }
}

int usb_ncm_netif_config(netif_config_t *netif_cfg)
{
    netif_state_t st;
    int ip_changed = 0;

    if (netif_cfg == NULL) return AICAM_ERROR_INVALID_PARAM;
    st = usb_ncm_netif_state();

    if (netif_cfg->ip_mode != usb_ncm_netif_cfg.ip_mode ||
        (netif_cfg->ip_mode != NETIF_IP_MODE_DHCP &&
         (memcmp(usb_ncm_netif_cfg.ip_addr, netif_cfg->ip_addr, 4) != 0 ||
          memcmp(usb_ncm_netif_cfg.netmask, netif_cfg->netmask, 4) != 0 ||
          memcmp(usb_ncm_netif_cfg.gw, netif_cfg->gw, 4) != 0))) {
        ip_changed = 1;
    }

    if (ip_changed) {
        if (st != NETIF_STATE_DOWN) return AICAM_ERROR_BUSY;
        usb_ncm_netif_cfg.ip_mode = netif_cfg->ip_mode;
        if (netif_cfg->ip_mode != NETIF_IP_MODE_DHCP) {
            memcpy(usb_ncm_netif_cfg.ip_addr, netif_cfg->ip_addr, 4);
            memcpy(usb_ncm_netif_cfg.netmask, netif_cfg->netmask, 4);
            memcpy(usb_ncm_netif_cfg.gw, netif_cfg->gw, 4);
        }
    }

#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (memcmp(&usb_ncm_netif_cfg.cellular_cfg, &netif_cfg->cellular_cfg, sizeof(cellular_config_t)) != 0) {
        memcpy(&usb_ncm_netif_cfg.cellular_cfg, &netif_cfg->cellular_cfg, sizeof(cellular_config_t));
        if (modem_device_is_at_ready()) {
            int ret = modem_device_set_config((const modem_config_t *)&usb_ncm_netif_cfg.cellular_cfg);
            if (ret != MODEM_OK) {
                LOG_DRV_ERROR("un: modem set config failed(ret=%d)", ret);
                return AICAM_ERROR;
            }
            int cid = (usb_ncm_netif_cfg.cellular_cfg.apn_context_id >= 1)
                      ? usb_ncm_netif_cfg.cellular_cfg.apn_context_id : 1;
            (void)modem_device_ensure_netdev_autodial(cid);
        }
    }
#endif
    return AICAM_OK;
}

int usb_ncm_netif_info(netif_info_t *netif_info)
{
    if (netif_info == NULL) return AICAM_ERROR_INVALID_PARAM;
    memset(netif_info, 0, sizeof(*netif_info));
#if LWIP_NETIF_HOSTNAME
    netif_info->host_name = ncm_netif.hostname;
#else
    netif_info->host_name = NULL;
#endif
    netif_info->if_name = NETIF_NAME_USB_NCM;
    netif_info->type = NETIF_TYPE_4G;
    netif_info->state = usb_ncm_netif_state();
    netif_info->rssi = 0;
    netif_info->ip_mode = usb_ncm_netif_cfg.ip_mode;
#if NETIF_USB_MODEM_AT_IS_ENABLE
    if (usb_ncm_cellular_info.transport[0] == '\0') {
        snprintf(usb_ncm_cellular_info.transport, sizeof(usb_ncm_cellular_info.transport), "USB (NCM)");
    }
    snprintf(netif_info->fw_version, sizeof(netif_info->fw_version), "%s",
             usb_ncm_cellular_info.version[0] ? usb_ncm_cellular_info.version : "ncm");
    memcpy(&netif_info->cellular_info, &usb_ncm_cellular_info, sizeof(cellular_info_t));
    memcpy(&netif_info->cellular_cfg, &usb_ncm_netif_cfg.cellular_cfg, sizeof(cellular_config_t));
    netif_info->rssi = usb_ncm_cellular_info.rssi;
#else
    snprintf(netif_info->fw_version, sizeof(netif_info->fw_version), "ncm");
#endif
    memcpy(netif_info->if_mac, ncm_netif.hwaddr, sizeof(netif_info->if_mac));
    memcpy(netif_info->ip_addr, &ncm_netif.ip_addr, sizeof(netif_info->ip_addr));
    memcpy(netif_info->gw, &ncm_netif.gw, sizeof(netif_info->gw));
    memcpy(netif_info->netmask, &ncm_netif.netmask, sizeof(netif_info->netmask));
    LOG_DRV_DEBUG("un stats: tx_ok=%lu tx_err=%lu tx_qfull=%lu rx_ok=%lu rx_drop=%lu",
                  (unsigned long)usb_ncm_stat_tx_ok,
                  (unsigned long)usb_ncm_stat_tx_err,
                  (unsigned long)usb_ncm_stat_tx_qfull,
                  (unsigned long)usb_ncm_stat_rx_ok,
                  (unsigned long)usb_ncm_stat_rx_drop);
    return AICAM_OK;
}

netif_state_t usb_ncm_netif_state(void)
{
    if (netif_get_by_index(ncm_netif.num + 1) != &ncm_netif) return NETIF_STATE_DEINIT;
    if ((usb_ncm_netif_link_flags & USB_NCM_EVENT_UP) == 0 || g_ncm_host_class == NULL) {
        return NETIF_STATE_DOWN;
    }
    if (!netif_is_up(&ncm_netif)) return NETIF_STATE_DOWN;
    if (!netif_is_link_up(&ncm_netif)) return NETIF_STATE_DOWN;
    if (usb_ncm_netif_cfg.ip_mode == NETIF_IP_MODE_DHCP &&
        ip4_addr_isany_val(*netif_ip4_addr(&ncm_netif))) {
        return NETIF_STATE_DOWN;
    }
    return NETIF_STATE_UP;
}

struct netif *usb_ncm_netif_ptr(void)
{
    if (netif_get_by_index(ncm_netif.num + 1) != &ncm_netif) return NULL;
    return &ncm_netif;
}

int usb_ncm_netif_ctrl(const char *if_name, netif_cmd_t cmd, void *param)
{
    int ret = AICAM_ERROR;
    netif_state_t if_state = NETIF_STATE_DEINIT;
    netif_state_t state_before;

    (void)if_name;
    /* STATE and INFO are read-only snapshots queried constantly by HTTP/UI
     * polls: answer them without the ctrl mutex, which NETIF_CMD_UP holds
     * for up to 45s while waiting for cellular registration + DHCP. */
    if (cmd == NETIF_CMD_STATE) {
        if (param == NULL) return AICAM_ERROR_INVALID_PARAM;
        *(netif_state_t *)param = usb_ncm_netif_state();
        return AICAM_OK;
    }
    if (cmd == NETIF_CMD_INFO) {
        return usb_ncm_netif_info((netif_info_t *)param);
    }
    if (usb_ncm_netif_mutex == NULL) usb_ncm_netif_mutex = osMutexNew(NULL);
    if (usb_ncm_netif_mutex == NULL) return AICAM_ERROR_NO_MEMORY;
    if (cmd == NETIF_CMD_REFRESH) {
        if (osMutexAcquire(usb_ncm_netif_mutex, 200) != osOK) {
#if NETIF_USB_MODEM_AT_IS_ENABLE
            if (modem_device_is_at_ready() && usb_ncm_device_present() &&
                !usb_cherry_host_is_port_gone()) {
                return usb_ncm_refresh_modem_info(0);
            }
#endif
            return AICAM_ERROR_BUSY;
        }
#if NETIF_USB_MODEM_AT_IS_ENABLE
        ret = usb_ncm_refresh_modem_info(0);
#else
        ret = AICAM_OK;
#endif
        osMutexRelease(usb_ncm_netif_mutex);
        return ret;
    }
    if (osMutexAcquire(usb_ncm_netif_mutex, osWaitForever) != osOK) {
        return AICAM_ERROR_BUSY;
    }
    state_before = usb_ncm_netif_state();
    switch (cmd) {
        case NETIF_CMD_CFG:
            ret = usb_ncm_netif_config((netif_config_t *)param);
            break;
        case NETIF_CMD_INIT:
            ret = usb_ncm_netif_init();
            break;
        case NETIF_CMD_UP:
            ret = usb_ncm_netif_up();
            break;
        case NETIF_CMD_INFO:
            ret = usb_ncm_netif_info((netif_info_t *)param);
            break;
        case NETIF_CMD_DOWN:
            ret = usb_ncm_netif_down();
            break;
        case NETIF_CMD_UNINIT:
            usb_ncm_netif_deinit();
            ret = AICAM_OK;
            break;
        case NETIF_CMD_CFG_EX:
            if_state = usb_ncm_netif_state();
            if (if_state == NETIF_STATE_UP) {
                ret = usb_ncm_netif_down();
                if (ret) break;
            }
            ret = usb_ncm_netif_config((netif_config_t *)param);
            if (ret) break;
            if (if_state == NETIF_STATE_UP) ret = usb_ncm_netif_up();
            break;
        case NETIF_CMD_REFRESH:
#if NETIF_USB_MODEM_AT_IS_ENABLE
            ret = usb_ncm_refresh_modem_info(0);
#else
            ret = AICAM_OK;
#endif
            break;
        default:
            ret = AICAM_ERROR_INVALID_PARAM;
            break;
    }
    osMutexRelease(usb_ncm_netif_mutex);
    if (cmd == NETIF_CMD_UP && ret != AICAM_OK && state_before != NETIF_STATE_DEINIT) {
        nm_report_netif_event(NETIF_NAME_USB_NCM, NETIF_EVT_LINK_DOWN, NULL);
    }
    return ret;
}
