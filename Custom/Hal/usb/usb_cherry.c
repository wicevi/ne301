/**
 * @file    usb_cherry.c
 * @brief   CherryUSB host bring-up seam for NE301 (USB1_OTG_HS).
 *          USB device side is disabled; UE (RNDIS host) runs on USB1.
 */
#include <string.h>
#include "usb_cherry.h"
#include "usb_osal.h"
#include "pwr.h"
#include "common_utils.h"
#include "stm32n6xx_hal.h"
#include "tx_api.h"
#include "usbh_cdc_ecm.h"
#include "usbh_cdc_ncm.h"
#include "usbh_rndis.h"

/* osal bootstrap (ThreadX-specific, not declared in usb_osal.h). */
extern void usb_osal_init(uint8_t *mem, uint32_t mem_size);
extern int usbh_dwc2_is_port_gone(uint8_t busid);

/* Backing store for the osal's global byte pool (see usb_osal_threadx.c). */
TX_BYTE_POOL usb_byte_pool;

/*
 * Class-lifecycle hooks: CherryUSB host classes call usbh_<class>_run/_stop
 * from their connect/disconnect paths and expect the application to wire a
 * consumer (rx thread, netif, ...). usbh_rndis_run/stop are implemented by
 * the 'ur' netif (usb_rndis_netif.c); CDC-ECM stays dormant until a consumer
 * returns, so it gets a weak no-op to keep the link clean.
 */
__WEAK void usbh_cdc_ecm_run(struct usbh_cdc_ecm *cdc_ecm_class)
{
    (void)cdc_ecm_class;
}

__WEAK void usbh_cdc_ecm_stop(struct usbh_cdc_ecm *cdc_ecm_class)
{
    (void)cdc_ecm_class;
}

/* NCM run/stop are provided by usb_ncm_netif.c when NETIF_USB_NCM_IS_ENABLE.
 * Keep weak stubs so the host class links even if the netif is compiled out. */
__WEAK void usbh_cdc_ncm_run(struct usbh_cdc_ncm *cdc_ncm_class)
{
    (void)cdc_ncm_class;
}

__WEAK void usbh_cdc_ncm_stop(struct usbh_cdc_ncm *cdc_ncm_class)
{
    (void)cdc_ncm_class;
}

__WEAK void usbh_cdc_ncm_eth_input(uint8_t *buf, uint32_t buflen)
{
    (void)buf;
    (void)buflen;
}

/* ThreadX byte pool backing every CherryUSB allocation (threads, semaphores,
 * mutexes, queues). 32 KB in PSRAM replaces the former 96 KB cached + 20 KB
 * uncached USBX pools. Created once and never destroyed: the osal reaper
 * thread has to outlive any usbh deinit/init cycle. */
#define USB_CHERRY_OSAL_POOL_SIZE (32 * 1024)

static ALIGN_32 IN_PSRAM uint8_t usb_cherry_osal_pool[USB_CHERRY_OSAL_POOL_SIZE];
static uint8_t usb_cherry_osal_inited;
static uint8_t usb_cherry_host_inited;
static volatile uint8_t usb_cherry_dev_connected;
static volatile uint8_t usb_cherry_dev_configured;

#ifndef USB_HOST_VERBOSE
#define USB_HOST_VERBOSE 0
#endif

#if USB_HOST_VERBOSE
static const char *usb_cherry_event_name(uint8_t event)
{
    switch (event) {
        case USBH_EVENT_DEVICE_RESET: return "reset";
        case USBH_EVENT_DEVICE_CONNECTED: return "connected";
        case USBH_EVENT_DEVICE_DISCONNECTED: return "disconnected";
        case USBH_EVENT_DEVICE_CONFIGURED: return "configured";
        case USBH_EVENT_DEVICE_WAKEUP: return "wakeup";
        case USBH_EVENT_DEVICE_SUSPEND: return "suspend";
        case USBH_EVENT_DEVICE_RESUME: return "resume";
        case USBH_EVENT_INTERFACE_UNSUPPORTED: return "intf-unsupported";
        case USBH_EVENT_INTERFACE_START: return "intf-start";
        case USBH_EVENT_INTERFACE_STOP: return "intf-stop";
        case USBH_EVENT_INIT: return "init";
        case USBH_EVENT_DEINIT: return "deinit";
        default: return "unknown";
    }
}
#endif

static void usb_cherry_default_event_handler(uint8_t busid, uint8_t hub_index,
                                             uint8_t hub_port, uint8_t intf,
                                             uint8_t event)
{
#if USB_HOST_VERBOSE
    printf("[USB] bus%u hub%u port%u intf%u: %s\r\n",
           busid, hub_index, hub_port, intf, usb_cherry_event_name(event));
#else
    (void)busid;
    (void)hub_index;
    (void)hub_port;
    (void)intf;
    (void)event;
#endif
}

static usbh_event_handler_t usb_cherry_dispatch_event;

/* Single trampoline: logs everything, forwards to the app callback. */
static void usb_cherry_event_handler(uint8_t busid, uint8_t hub_index,
                                     uint8_t hub_port, uint8_t intf,
                                     uint8_t event)
{
    if (event == USBH_EVENT_DEVICE_CONNECTED) {
        usb_cherry_dev_connected = 1;
    } else if (event == USBH_EVENT_DEVICE_CONFIGURED) {
        usb_cherry_dev_connected = 1;
        usb_cherry_dev_configured = 1;
    } else if (event == USBH_EVENT_DEVICE_DISCONNECTED || event == USBH_EVENT_DEINIT) {
        usb_cherry_dev_connected = 0;
        usb_cherry_dev_configured = 0;
    }
    usb_cherry_default_event_handler(busid, hub_index, hub_port, intf, event);
    if (usb_cherry_dispatch_event) {
        usb_cherry_dispatch_event(busid, hub_index, hub_port, intf, event);
    }
}

int usb_cherry_osal_ensure(void)
{
    if (!usb_cherry_osal_inited) {
        usb_osal_init(usb_cherry_osal_pool, sizeof(usb_cherry_osal_pool));
        usb_cherry_osal_inited = 1;
    }
    return 0;
}

int usb_cherry_host_init(usbh_event_handler_t event_cb)
{
    /* Always refresh the app callback so switching ur <-> un can rebind
     * without tearing the host stack down when it is already up. */
    usb_cherry_dispatch_event = event_cb;
    if (usb_cherry_host_inited) {
        if (usb_cherry_host_is_port_gone()) {
            return usb_cherry_host_soft_reset();
        }
        return 0;
    }

    usb_cherry_osal_ensure();

    /* Power rail settle: after hot deinit the modem often needs >500ms or
     * the first AT/NCM submits time out (-14) and `up` fails (-5). */
    pwr_manager_acquire(pwr_manager_get_handle(PWR_USB_NAME));
    osDelay(1200);
    int ret = usbh_initialize(0, (uintptr_t)USB1_OTG_HS_BASE, usb_cherry_event_handler);
    if (ret != 0) {
        printf("[USB] host init failed: %d\r\n", ret);
        pwr_manager_release(pwr_manager_get_handle(PWR_USB_NAME));
        usb_cherry_dispatch_event = NULL;
        return ret;
    }
    usb_cherry_host_inited = 1;
    return 0;
}

int usb_cherry_host_deinit(void)
{
    if (!usb_cherry_host_inited) {
        return 0;
    }
    usb_cherry_dev_connected = 0;
    usb_cherry_dev_configured = 0;
    usbh_deinitialize(0);
    usb_cherry_dispatch_event = NULL;
    pwr_manager_release(pwr_manager_get_handle(PWR_USB_NAME));
    /* Let the modem fully drop before the next acquire/init. */
    osDelay(800);
    usb_cherry_host_inited = 0;
    return 0;
}

int usb_cherry_host_soft_reset(void)
{
    if (!usb_cherry_host_inited) {
        return -1;
    }
    usbh_event_handler_t saved_cb = usb_cherry_dispatch_event;
    usb_cherry_dispatch_event = NULL;
    usb_cherry_dev_connected = 0;
    usb_cherry_dev_configured = 0;
    usbh_deinitialize(0);
    /* Wait briefly for a cold-booting / re-enumerating modem PHY to settle
     * while keeping PWR_USB (VBUS) asserted. */
    osDelay(600);
    usb_cherry_dispatch_event = saved_cb;
    int ret = usbh_initialize(0, (uintptr_t)USB1_OTG_HS_BASE, usb_cherry_event_handler);
    if (ret != 0) {
        printf("[USB] host soft reset re-init failed: %d\r\n", ret);
        pwr_manager_release(pwr_manager_get_handle(PWR_USB_NAME));
        usb_cherry_dispatch_event = NULL;
        usb_cherry_host_inited = 0;
        return ret;
    }
    return 0;
}

int usb_cherry_host_is_inited(void)
{
    return usb_cherry_host_inited;
}

int usb_cherry_host_is_port_gone(void)
{
    if (!usb_cherry_host_inited) {
        return 0;
    }
    return usbh_dwc2_is_port_gone(0);
}

int usb_cherry_host_is_device_connected(void)
{
    return usb_cherry_host_inited ? (int)usb_cherry_dev_connected : 0;
}

int usb_cherry_host_is_device_configured(void)
{
    return usb_cherry_host_inited ? (int)usb_cherry_dev_configured : 0;
}
