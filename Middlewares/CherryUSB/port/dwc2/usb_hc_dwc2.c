/*
 * Copyright (c) 2022, sakumisu
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "usbh_core.h"
#include "usbh_hub.h"
#include "usb_dwc2_reg.h"
#include "usb_dwc2_param.h"
#include "stm32n6xx_hal.h"

#define USB_OTG_GLB     ((DWC2_GlobalTypeDef *)(bus->hcd.reg_base))
#define USB_OTG_PCGCCTL *(__IO uint32_t *)((uint32_t)bus->hcd.reg_base + USB_OTG_PCGCCTL_BASE)
#define USB_OTG_HPRT    *(__IO uint32_t *)((uint32_t)bus->hcd.reg_base + USB_OTG_HOST_PORT_BASE)
#define USB_OTG_HOST    ((DWC2_HostTypeDef *)(bus->hcd.reg_base + USB_OTG_HOST_BASE))
#define USB_OTG_HC(i)   ((DWC2_HostChannelTypeDef *)(bus->hcd.reg_base + USB_OTG_HOST_CHANNEL_BASE + ((i)*USB_OTG_HOST_CHANNEL_SIZE)))

struct dwc2_chan {
    uint8_t ep0_state;
    uint16_t num_packets;
    uint32_t xferlen;
    uint8_t chidx;
    bool inuse;
    /* Timeout/kill skipped HCCHAR-halt during disconnect; recycle after
     * soft reclaim / port reset. */
    bool hw_zombie;
    bool do_ssplit;
    bool do_csplit;
    uint8_t ep_is_in; /* shadow EPDIR for IRQ dispatch */
    uint8_t ep_type;  /* USB_ENDPOINT_TYPE_* — skip HFNUM for bulk */
    uint32_t hcchar_shadow; /* write-only HCCHAR shadow */
    uint8_t hub_addr;
    uint8_t hub_port;
    uint16_t ssplit_frame;
    usb_osal_sem_t waitsem;
    struct usbh_urb *urb;
    uint32_t iso_frame_idx;
};

struct dwc2_hcd {
    volatile bool port_csc;
    volatile bool port_pec;
    volatile bool port_occ;
    /* Disconnect/quiesce freeze: skip further host-channel programming until
     * reset_port / recover clears it. (Not an AHB lockup — scheduling/IRQ.) */
    volatile bool port_gone;
    struct dwc2_hw_params hw_params;
    struct dwc2_user_params user_params;
    struct dwc2_chan chan_pool[16];
} g_dwc2_hcd[CONFIG_USBHOST_MAX_BUS];

static inline int dwc2_host_channels_safe(struct usbh_bus *bus)
{
    if (bus == NULL) {
        return 0;
    }
    return g_dwc2_hcd[bus->hcd.hcd_id].port_gone ? 0 : 1;
}

/** Freeze host: mask NVIC, wake waiters, zero USB MMIO. Safe on a dead PHY. */
static void dwc2_bus_quiesce_no_mmio(struct usbh_bus *bus)
{
    size_t flags;
    uint8_t nchan;
    uint8_t i;

    if (bus == NULL) {
        return;
    }
    g_dwc2_hcd[bus->hcd.hcd_id].port_gone = true;
    /* Must set CSC BEFORE waking the hub so hub sees C_CONNECTION on wakeup. */
    g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
    /* CPU-local — never touches the USB peripheral. */
    HAL_NVIC_DisableIRQ(USB1_OTG_HS_IRQn);

    nchan = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;
    flags = usb_osal_enter_critical_section();
    for (i = 0; i < nchan; i++) {
        struct dwc2_chan *ch = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[i];
        struct usbh_urb *u = ch->urb;
        if (u != NULL) {
            u->errorcode = -USB_ERR_NOTCONN;
            ch->urb = NULL;
            u->hcpriv = NULL;
            if (u->timeout) {
                usb_osal_sem_give(ch->waitsem);
            } else {
                ch->inuse = false;
            }
        } else {
            ch->inuse = false;
        }
        ch->hw_zombie = false;
    }
    usb_osal_leave_critical_section(flags);

    bus->hcd.roothub.int_buffer[0] = (1 << 1);
    usbh_hub_thread_wakeup(&bus->hcd.roothub);
}

#define DWC2_EP0_STATE_SETUP     0
#define DWC2_EP0_STATE_INDATA    1
#define DWC2_EP0_STATE_OUTDATA   2
#define DWC2_EP0_STATE_INSTATUS  3
#define DWC2_EP0_STATE_OUTSTATUS 4

static inline int dwc2_reset(struct usbh_bus *bus)
{
    volatile uint32_t count = 0U;

    /* Wait for AHB master IDLE state. */
    do {
        if (++count > 200000U) {
            return -1;
        }
    } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_AHBIDL) == 0U);

    /* Core Soft Reset */
    count = 0U;
    USB_OTG_GLB->GRSTCTL |= USB_OTG_GRSTCTL_CSRST;

    if (g_dwc2_hcd[bus->hcd.hcd_id].hw_params.snpsid < 0x4F54420AU) {
        do {
            if (++count > 200000U) {
                USB_LOG_ERR("DWC2 reset timeout\r\n");
                return -1;
            }
        } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_CSRST) == USB_OTG_GRSTCTL_CSRST);
    } else {
        do {
            if (++count > 200000U) {
                USB_LOG_ERR("DWC2 reset timeout\r\n");
                return -1;
            }
        } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_CSRSTDONE) != USB_OTG_GRSTCTL_CSRSTDONE);

        USB_OTG_GLB->GRSTCTL &= ~USB_OTG_GRSTCTL_CSRST;
        USB_OTG_GLB->GRSTCTL |= USB_OTG_GRSTCTL_CSRSTDONE;
    }

    return 0;
}

static inline int dwc2_core_init(struct usbh_bus *bus)
{
    int ret;
    uint32_t regval;

    if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_type == DWC2_PHY_TYPE_PARAM_FS) {
        /* Select FS Embedded PHY */
        USB_OTG_GLB->GUSBCFG |= USB_OTG_GUSBCFG_PHYSEL;
    } else {
        regval = USB_OTG_GLB->GUSBCFG;
        regval &= ~USB_OTG_GUSBCFG_PHYSEL;
        /* disable external vbus source */
        regval &= ~(USB_OTG_GUSBCFG_ULPIEVBUSD | USB_OTG_GUSBCFG_ULPIEVBUSI);
        /* disable ULPI FS/LS */
        regval &= ~(USB_OTG_GUSBCFG_ULPIFSLS | USB_OTG_GUSBCFG_ULPICSM);

        switch (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_type) {
            case DWC2_PHY_TYPE_PARAM_ULPI:
                regval |= USB_OTG_GUSBCFG_ULPI_UTMI_SEL;
                regval &= ~USB_OTG_GUSBCFG_PHYIF16;
                regval &= ~USB_OTG_GUSBCFG_DDR_SEL;

                break;
            case DWC2_PHY_TYPE_PARAM_UTMI:
                regval &= ~USB_OTG_GUSBCFG_ULPI_UTMI_SEL;
                regval &= ~USB_OTG_GUSBCFG_PHYIF16;

                if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_utmi_width == 16) {
                    regval |= USB_OTG_GUSBCFG_PHYIF16;
                }
                break;

            default:
                break;
        }
        USB_OTG_GLB->GUSBCFG = regval;
    }

    /* Reset after a PHY select */
    ret = dwc2_reset(bus);
    return ret;
}

static inline void dwc2_set_mode(struct usbh_bus *bus, uint8_t mode)
{
    USB_OTG_GLB->GUSBCFG &= ~(USB_OTG_GUSBCFG_FHMOD | USB_OTG_GUSBCFG_FDMOD);

    if (mode == USB_OTG_MODE_HOST) {
        USB_OTG_GLB->GUSBCFG |= USB_OTG_GUSBCFG_FHMOD;
    } else if (mode == USB_OTG_MODE_DEVICE) {
        USB_OTG_GLB->GUSBCFG |= USB_OTG_GUSBCFG_FDMOD;
    }

    /* Mode switch must not spin forever if PHY/clock is wedged. */
    for (uint32_t i = 0; i < 100U; i++) {
        if ((USB_OTG_GLB->GINTSTS & 0x1U) == USB_OTG_MODE_HOST) {
            return;
        }
        usb_osal_msleep(10);
    }
    USB_LOG_ERR("dwc2_set_mode: host mode timeout\r\n");
}

static inline int dwc2_flush_rxfifo(struct usbh_bus *bus)
{
    volatile uint32_t count = 0U;

    /* Wait for AHB master IDLE state. */
    do {
        if (++count > 200000U) {
            return -1;
        }
    } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_AHBIDL) == 0U);

    count = 0;
    USB_OTG_GLB->GRSTCTL = USB_OTG_GRSTCTL_RXFFLSH;

    do {
        if (++count > 200000U) {
            return -1;
        }
    } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_RXFFLSH) == USB_OTG_GRSTCTL_RXFFLSH);

    return 0;
}

static inline int dwc2_flush_txfifo(struct usbh_bus *bus, uint32_t num)
{
    volatile uint32_t count = 0U;

    /* Wait for AHB master IDLE state. */
    do {
        if (++count > 200000U) {
            return -1;
        }
    } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_AHBIDL) == 0U);

    count = 0;
    USB_OTG_GLB->GRSTCTL = (USB_OTG_GRSTCTL_TXFFLSH | (num << 6));

    do {
        if (++count > 200000U) {
            return -1;
        }
    } while ((USB_OTG_GLB->GRSTCTL & USB_OTG_GRSTCTL_TXFFLSH) == USB_OTG_GRSTCTL_TXFFLSH);

    return 0;
}

static inline void dwc2_drivebus(struct usbh_bus *bus, uint8_t state)
{
    __IO uint32_t hprt0 = 0U;

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }
    hprt0 = USB_OTG_HPRT;

    hprt0 &= ~(USB_OTG_HPRT_PENA | USB_OTG_HPRT_PCDET |
               USB_OTG_HPRT_PENCHNG | USB_OTG_HPRT_POCCHNG);

    if (((hprt0 & USB_OTG_HPRT_PPWR) == 0U) && (state == 1U)) {
        USB_OTG_HPRT = (USB_OTG_HPRT_PPWR | hprt0);
    }
    if (((hprt0 & USB_OTG_HPRT_PPWR) == USB_OTG_HPRT_PPWR) && (state == 0U)) {
        USB_OTG_HPRT = ((~USB_OTG_HPRT_PPWR) & hprt0);
    }
}

static inline uint8_t usbh_get_port_speed(struct usbh_bus *bus, const uint8_t port)
{
    __IO uint32_t hprt0 = 0U;
    uint8_t speed;

    (void)port;
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return USB_SPEED_UNKNOWN;
    }

    hprt0 = USB_OTG_HPRT;

    speed = (hprt0 & USB_OTG_HPRT_PSPD) >> 17;

    if (speed == HPRT0_PRTSPD_HIGH_SPEED) {
        return USB_SPEED_HIGH;
    } else if (speed == HPRT0_PRTSPD_FULL_SPEED) {
        return USB_SPEED_FULL;
    } else if (speed == HPRT0_PRTSPD_LOW_SPEED) {
        return USB_SPEED_LOW;
    } else {
        return USB_SPEED_UNKNOWN;
    }
}

static inline void dwc2_chan_char_init(struct usbh_bus *bus,
                                       uint8_t ch_num,
                                       uint8_t dev_addr,
                                       uint8_t ep_addr,
                                       uint8_t ep_type,
                                       uint16_t ep_mps,
                                       uint8_t ep_mult,
                                       uint8_t speed)
{
    uint32_t regval;

    /* Program the HCCHAR register */
    regval = (((uint32_t)ep_mps << USB_OTG_HCCHAR_MPSIZ_Pos) & USB_OTG_HCCHAR_MPSIZ) |
             ((((uint32_t)ep_addr & 0x7FU) << USB_OTG_HCCHAR_EPNUM_Pos) & USB_OTG_HCCHAR_EPNUM) |
             (((uint32_t)ep_type << USB_OTG_HCCHAR_EPTYP_Pos) & USB_OTG_HCCHAR_EPTYP) |
             (((uint32_t)ep_mult << USB_OTG_HCCHAR_MC_Pos) & USB_OTG_HCCHAR_MC) |
             (((uint32_t)dev_addr << USB_OTG_HCCHAR_DAD_Pos) & USB_OTG_HCCHAR_DAD);

    if ((ep_addr & 0x80U) == 0x80U) {
        regval |= USB_OTG_HCCHAR_EPDIR;
    }

    /* LS device plugged to HUB */
    if ((speed == USB_SPEED_LOW) && (usbh_get_port_speed(bus, 0) != USB_SPEED_LOW)) {
        regval |= USB_OTG_HCCHAR_LSDEV;
    }

    if (ep_type == USB_ENDPOINT_TYPE_INTERRUPT) {
        regval |= USB_OTG_HCCHAR_ODDFRM;
    }

    g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num].ep_is_in =
        ((ep_addr & 0x80U) == 0x80U) ? 1U : 0U;
    g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num].ep_type = ep_type;
    g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num].hcchar_shadow = regval;
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }
    USB_OTG_HC((uint32_t)ch_num)->HCCHAR = regval;
}

static inline void dwc2_chan_splt_init(struct usbh_bus *bus, uint8_t ch_num)
{
    struct dwc2_chan *chan;
    uint32_t hcsplt;

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];

    if (chan->do_ssplit) {
        hcsplt = USB_OTG_HCSPLT_SPLITEN;
        hcsplt |= (chan->hub_addr << USB_OTG_HCSPLT_HUBADDR_Pos);
        hcsplt |= chan->hub_port;

        if (chan->do_csplit) {
            hcsplt |= USB_OTG_HCSPLT_COMPLSPLT;
        } else {
            hcsplt &= ~USB_OTG_HCSPLT_COMPLSPLT;
        }

        USB_OTG_HC((uint32_t)ch_num)->HCSPLT = hcsplt;
    } else {
        USB_OTG_HC((uint32_t)ch_num)->HCSPLT = 0U;
    }
}

/** Thread-context gate: software port_gone only (DISCINT handled in IRQ). */
static int dwc2_preflight_hc(struct usbh_bus *bus)
{
    if (bus == NULL || g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return -1;
    }
    return 0;
}

static void dwc2_chan_init(struct usbh_bus *bus,
                           uint8_t ch_num,
                           uint8_t dev_addr,
                           uint8_t ep_addr,
                           uint8_t ep_type,
                           uint16_t ep_mps,
                           uint8_t ep_mult,
                           uint8_t speed)
{
    if (dwc2_preflight_hc(bus) < 0) {
        return;
    }

    USB_OTG_HC((uint32_t)ch_num)->HCINTMSK = 0U;

    /* Clear old interrupt conditions for this host channel. */
    if (dwc2_preflight_hc(bus) < 0) {
        return;
    }
    USB_OTG_HC((uint32_t)ch_num)->HCINT = 0xFFFFFFFFU;

    /* Enable the top level host channel interrupt. */
    if (dwc2_preflight_hc(bus) < 0) {
        return;
    }
    USB_OTG_HOST->HAINTMSK |= 1UL << (ch_num & 0xFU);

    dwc2_chan_char_init(bus, ch_num, dev_addr, ep_addr, ep_type, ep_mps, ep_mult, speed);
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }
    dwc2_chan_splt_init(bus, ch_num);
}

static inline void dwc2_chan_transfer(struct usbh_bus *bus, uint8_t ch_num, uint8_t ep_addr, uint8_t *buf, uint32_t size, uint16_t num_packets, uint8_t pid)
{
    struct dwc2_chan *chan;
    uint32_t tmpreg;

    (void)ep_addr;
    if (dwc2_preflight_hc(bus) < 0) {
        return;
    }

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];

    /*
     * Do NOT TX_DISABLE across HCCHAR. ThreadX critical sections mask ALL
     * IRQs including DISCINT; mid-iperf jiggle then wedges on HCCHAR RMW
     * with no ISR able to set port_gone (silent IWDG, empty LAST_DIE).
     * Use hcchar_shadow write-only; bulk skips HFNUM entirely.
     */
    USB_OTG_HC(ch_num)->HCTSIZ = (size & USB_OTG_HCTSIZ_XFRSIZ) |
                                 (((uint32_t)num_packets << 19) & USB_OTG_HCTSIZ_PKTCNT) |
                                 (((uint32_t)pid << 29) & USB_OTG_HCTSIZ_DPID);
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    USB_OTG_HC(ch_num)->HCDMA = (uint32_t)buf;
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    /* NE301 patch #10: unmask XFRC (bulk/iso IN can finish without CHH). */
    USB_OTG_HC((uint32_t)ch_num)->HCINTMSK = USB_OTG_HCINTMSK_CHHM | USB_OTG_HCINTMSK_XFRCM;
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    tmpreg = chan->hcchar_shadow;
    if (chan->ep_type == USB_ENDPOINT_TYPE_INTERRUPT ||
        chan->ep_type == USB_ENDPOINT_TYPE_ISOCHRONOUS) {
        uint8_t is_oddframe = (((uint32_t)USB_OTG_HOST->HFNUM & 0x01U) != 0U) ? 0U : 1U;
        tmpreg &= ~USB_OTG_HCCHAR_ODDFRM;
        tmpreg |= (uint32_t)is_oddframe << 29;
    }
    tmpreg &= ~USB_OTG_HCCHAR_CHDIS;
    tmpreg |= USB_OTG_HCCHAR_CHENA;
    chan->hcchar_shadow = tmpreg;

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }
    USB_OTG_HC(ch_num)->HCCHAR = tmpreg;
}

static inline void dwc2_chan_enable_csplit(struct usbh_bus *bus, uint8_t ch_num, bool enable)
{
    if (enable) {
        USB_OTG_HC((uint32_t)ch_num)->HCSPLT |= USB_OTG_HCSPLT_COMPLSPLT;
    } else {
        USB_OTG_HC((uint32_t)ch_num)->HCSPLT &= ~USB_OTG_HCSPLT_COMPLSPLT;
    }
}

static void dwc2_chan_soft_disable(struct usbh_bus *bus, uint8_t ch_num)
{
    struct dwc2_chan *chan;
    uint32_t value;

    if (!dwc2_host_channels_safe(bus)) {
        return;
    }

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];
    USB_OTG_HC(ch_num)->HCINTMSK = 0;
    /* Shadow write — never read HCCHAR (dying PHY AHB wedge). */
    value = chan->hcchar_shadow | USB_OTG_HCCHAR_CHDIS | USB_OTG_HCCHAR_CHENA;
    chan->hcchar_shadow = value;
    USB_OTG_HC(ch_num)->HCCHAR = value;
}

static void dwc2_halt(struct usbh_bus *bus, uint8_t ch_num)
{
    struct dwc2_chan *chan;
    uint32_t value;

    if (!dwc2_host_channels_safe(bus)) {
        return;
    }

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];
    USB_OTG_HC(ch_num)->HCINTMSK = 0;
    value = chan->hcchar_shadow | USB_OTG_HCCHAR_CHDIS | USB_OTG_HCCHAR_CHENA;
    chan->hcchar_shadow = value;
    USB_OTG_HC(ch_num)->HCCHAR = value;
}

static int usbh_reset_port(struct usbh_bus *bus, const uint8_t port);

/** Software-only reclaim: never touch HCCHAR (use after flaky enable). */
void usbh_dwc2_reclaim_channels_soft(struct usbh_bus *bus)
{
    uint8_t nchan;
    uint8_t i;

    if (bus == NULL) {
        return;
    }
    nchan = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;
    for (i = 0; i < nchan; i++) {
        struct dwc2_chan *ch = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[i];
        struct usbh_urb *u;
        size_t flags;

        flags = usb_osal_enter_critical_section();
        u = ch->urb;
        if (u != NULL) {
            u->errorcode = -USB_ERR_NOTCONN;
            ch->urb = NULL;
            u->hcpriv = NULL;
            if (u->timeout) {
                usb_osal_sem_give(ch->waitsem);
            }
        }
        ch->inuse = false;
        ch->hw_zombie = false;
        usb_osal_leave_critical_section(flags);
    }
    /* Do NOT EnableIRQ while port_gone; IRQ returns via reset_port/usb_hc_init/PENA. */
}

void usbh_dwc2_force_port_gone(struct usbh_bus *bus)
{
    if (bus == NULL) {
        return;
    }
    g_dwc2_hcd[bus->hcd.hcd_id].port_gone = true;
    HAL_NVIC_DisableIRQ(USB1_OTG_HS_IRQn);
}

/** Soft-gone from submit/timeout: freeze + ask hub to release + recover. */
void usbh_dwc2_force_port_gone_and_notify(struct usbh_bus *bus)
{
    if (bus == NULL) {
        return;
    }
    usbh_dwc2_force_port_gone(bus);
    /* Without this wake, child stays "connected", submits return NOTCONN,
     * and en=0 blocks PCDET until full deinit (v118). */
    g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
    bus->hcd.roothub.int_buffer[0] = (1 << 1);
    usbh_hub_thread_wakeup(&bus->hcd.roothub);
}

/**
 * Intentional HPRT probe — only safe from quiescent contexts (e.g. host
 * re-init), never immediately after iperf jiggle disconnect.
 */
void usbh_dwc2_recover_after_gone(struct usbh_bus *bus)
{
    (void)bus;
    /* Disabled: reset_port/HPRT right after soft-gone caused IWDG on v120. */
}

int usbh_dwc2_port_gone(struct usbh_bus *bus)
{
    if (bus == NULL) {
        return 1;
    }
    return g_dwc2_hcd[bus->hcd.hcd_id].port_gone ? 1 : 0;
}

int usbh_dwc2_is_port_gone(uint8_t busid)
{
    if (busid >= CONFIG_USBHOST_MAX_BUS) {
        return 0;
    }
    return g_dwc2_hcd[busid].port_gone ? 1 : 0;
}

static int usbh_reset_port(struct usbh_bus *bus, const uint8_t port)
{
    __IO uint32_t hprt0 = 0U;
    volatile uint32_t timeout = 0;

    (void)port;
    /* Intentional probe after disconnect: arm IRQ and allow HPRT again.
     * Drop zombies — port reset re-inits host channels in hardware. */
    {
        uint8_t zi;
        uint8_t zn = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;
        for (zi = 0; zi < zn; zi++) {
            g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[zi].hw_zombie = false;
            if (g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[zi].urb == NULL) {
                g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[zi].inuse = false;
            }
        }
    }
    g_dwc2_hcd[bus->hcd.hcd_id].port_gone = false;
    HAL_NVIC_EnableIRQ(USB1_OTG_HS_IRQn);

    hprt0 = USB_OTG_HPRT;

    hprt0 &= ~(USB_OTG_HPRT_PENA | USB_OTG_HPRT_PCDET |
               USB_OTG_HPRT_PENCHNG | USB_OTG_HPRT_POCCHNG);

    USB_OTG_HPRT = (USB_OTG_HPRT_PRST | hprt0);
    usb_osal_msleep(100U);
    USB_OTG_HPRT = ((~USB_OTG_HPRT_PRST) & hprt0);
    usb_osal_msleep(10U);

    while (!(USB_OTG_HPRT & USB_OTG_HPRT_PENA)) {
        if (!(USB_OTG_HPRT & USB_OTG_HPRT_PCSTS)) {
            return -USB_ERR_NOTCONN; /* Port not connected */
        }
        timeout++;
        if (timeout > 10) {
            USB_LOG_ERR("Reset port timeout\r\n");
            return -USB_ERR_TIMEOUT;
        }
        usb_osal_msleep(10U);
    }
    return 0;
}

/**
  * @brief  dwc2_get_glb_intstatus: return the global USB interrupt status
  * @retval status
  */
static inline uint32_t dwc2_get_glb_intstatus(struct usbh_bus *bus)
{
    uint32_t tmpreg;

    tmpreg = USB_OTG_GLB->GINTSTS;
    tmpreg &= USB_OTG_GLB->GINTMSK;

    return tmpreg;
}

static inline uint16_t dwc2_get_full_frame_num(struct usbh_bus *bus)
{
    uint16_t frame = usbh_get_frame_number(bus);

    /* USB_OTG_HFNUM_FRNUM_Msk is 0xFFFF but max frame num is 0x3FFF */
    return ((frame & 0x3FFF) >> 3);
}

/**
 * dwc2_calc_frame_interval() - Calculates the correct frame Interval value for
 * the HFIR register according to PHY type and speed
 *
 * NOTE: The caller can modify the value of the HFIR register only after the
 * Port Enable bit of the Host Port Control and Status register (HPRT.EnaPort)
 * has been set
 */
uint32_t dwc2_calc_frame_interval(struct usbh_bus *bus)
{
    uint32_t usbcfg;
    uint32_t hprt0;
    int clock = 60; /* default value */

    usbcfg = USB_OTG_GLB->GUSBCFG;
    hprt0 = USB_OTG_HPRT;

    if (!(usbcfg & USB_OTG_GUSBCFG_PHYSEL) && (usbcfg & USB_OTG_GUSBCFG_ULPI_UTMI_SEL) &&
        !(usbcfg & USB_OTG_GUSBCFG_PHYIF16))
        clock = 60;
    if ((usbcfg & USB_OTG_GUSBCFG_PHYSEL) && g_dwc2_hcd[bus->hcd.hcd_id].hw_params.fs_phy_type ==
                                                 GHWCFG2_FS_PHY_TYPE_SHARED_ULPI)
        clock = 48;
    if (!(usbcfg & USB_OTG_GUSBCFG_PHYLPCS) && !(usbcfg & USB_OTG_GUSBCFG_PHYSEL) &&
        !(usbcfg & USB_OTG_GUSBCFG_ULPI_UTMI_SEL) && (usbcfg & USB_OTG_GUSBCFG_PHYIF16))
        clock = 30;
    if (!(usbcfg & USB_OTG_GUSBCFG_PHYLPCS) && !(usbcfg & USB_OTG_GUSBCFG_PHYSEL) &&
        !(usbcfg & USB_OTG_GUSBCFG_ULPI_UTMI_SEL) && !(usbcfg & USB_OTG_GUSBCFG_PHYIF16))
        clock = 60;
    if ((usbcfg & USB_OTG_GUSBCFG_PHYLPCS) && !(usbcfg & USB_OTG_GUSBCFG_PHYSEL) &&
        !(usbcfg & USB_OTG_GUSBCFG_ULPI_UTMI_SEL) && (usbcfg & USB_OTG_GUSBCFG_PHYIF16))
        clock = 48;
    if ((usbcfg & USB_OTG_GUSBCFG_PHYSEL) && !(usbcfg & USB_OTG_GUSBCFG_PHYIF16) &&
        g_dwc2_hcd[bus->hcd.hcd_id].hw_params.fs_phy_type == GHWCFG2_FS_PHY_TYPE_SHARED_UTMI)
        clock = 48;
    if ((usbcfg & USB_OTG_GUSBCFG_PHYSEL) &&
        g_dwc2_hcd[bus->hcd.hcd_id].hw_params.fs_phy_type == GHWCFG2_FS_PHY_TYPE_DEDICATED)
        clock = 48;

    if ((hprt0 & USB_OTG_HPRT_PSPD) >> USB_OTG_HPRT_PSPD_Pos == HPRT0_PRTSPD_HIGH_SPEED)
        /* High speed case */
        return 125 * clock - 1;

    /* FS/LS case */
    return 1000 * clock - 1;
}

static int dwc2_chan_alloc(struct usbh_bus *bus)
{
    size_t flags;
    int chidx;

    flags = usb_osal_enter_critical_section();
    for (chidx = 0; chidx < g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels; chidx++) {
        struct dwc2_chan *ch = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];
        /* Zombies stay inuse — never hand out a still-CHENA channel. */
        if (!ch->inuse && !ch->hw_zombie) {
            ch->inuse = true;
            ch->hw_zombie = false;
            usb_osal_leave_critical_section(flags);

            ch->do_ssplit = 0;
            ch->do_csplit = 0;
            return chidx;
        }
    }
    usb_osal_leave_critical_section(flags);
    return -1;
}

static void dwc2_chan_free(struct dwc2_chan *chan)
{
    size_t flags;

    flags = usb_osal_enter_critical_section();
    if (chan->hw_zombie) {
        /* HW may still be armed — keep inuse so alloc skips this index. */
        if (chan->urb) {
            chan->urb->hcpriv = NULL;
            chan->urb = NULL;
        }
        usb_osal_leave_critical_section(flags);
        return;
    }
    if (chan->urb) {
        chan->urb->hcpriv = NULL;
        chan->urb = NULL;
    }
    chan->inuse = false;
    usb_osal_leave_critical_section(flags);
}

static void dwc2_chan_mark_zombie(struct dwc2_chan *chan)
{
    if (chan == NULL) {
        return;
    }
    chan->hw_zombie = true;
    chan->inuse = true;
    chan->urb = NULL;
}

static uint8_t dwc2_count_zombies(struct usbh_bus *bus)
{
    uint8_t n = 0;
    uint8_t i;
    uint8_t nchan = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;

    for (i = 0; i < nchan; i++) {
        if (g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[i].hw_zombie) {
            n++;
        }
    }
    return n;
}

static uint16_t dwc2_calculate_packet_num(uint32_t input_size, uint8_t ep_addr, uint16_t ep_mps, uint32_t *output_size)
{
    uint16_t num_packets;

    num_packets = (uint16_t)((input_size + ep_mps - 1U) / ep_mps);

    if (num_packets > 0x3FF) {
        num_packets = 0x3FF; // pktcnt 10bits
    }

    if (input_size == 0) {
        num_packets = 1;
    }

    if (ep_addr & 0x80) {
        input_size = num_packets * ep_mps;
    } else {
        input_size = MIN(0x3FF * ep_mps, input_size);
    }

    *output_size = input_size;
    return num_packets;
}

static void dwc2_control_urb_init(struct usbh_bus *bus, uint8_t chidx, struct usbh_urb *urb, struct usb_setup_packet *setup, uint8_t *buffer, uint32_t buflen)
{
    struct dwc2_chan *chan;
    uint32_t datalen;
    uint8_t data_pid;

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];

    /* split buflen with ep mps */
    if (chan->do_ssplit && (chan->ep0_state == DWC2_EP0_STATE_INDATA || chan->ep0_state == DWC2_EP0_STATE_OUTDATA)) {
        if (buflen > USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize)) {
            datalen = USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize);
        } else {
            datalen = buflen;
        }

        if (urb->data_toggle == 0) {
            data_pid = HC_PID_DATA0;
        } else {
            data_pid = HC_PID_DATA1;
        }
    } else {
        datalen = buflen; // buflen = setup->wLength
        data_pid = HC_PID_DATA1;
    }

    if (chan->ep0_state == DWC2_EP0_STATE_SETUP) /* fill setup */
    {
        chan->num_packets = dwc2_calculate_packet_num(8, 0x00, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
        dwc2_chan_init(bus,
                       chidx,
                       urb->hport->dev_addr,
                       0x00,
                       USB_ENDPOINT_TYPE_CONTROL,
                       USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                       1,
                       urb->hport->speed);
        dwc2_chan_transfer(bus, chidx, 0x00, (uint8_t *)setup, chan->xferlen, chan->num_packets, HC_PID_SETUP);
    } else if (chan->ep0_state == DWC2_EP0_STATE_INDATA) /* fill in data */
    {
        chan->num_packets = dwc2_calculate_packet_num(datalen, 0x80, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
        dwc2_chan_init(bus,
                       chidx,
                       urb->hport->dev_addr,
                       0x80,
                       USB_ENDPOINT_TYPE_CONTROL,
                       USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                       1,
                       urb->hport->speed);
        dwc2_chan_transfer(bus, chidx, 0x80, buffer, chan->xferlen, chan->num_packets, data_pid);
    } else if (chan->ep0_state == DWC2_EP0_STATE_OUTDATA) /* fill out data */
    {
        chan->num_packets = dwc2_calculate_packet_num(datalen, 0x00, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
        dwc2_chan_init(bus,
                       chidx,
                       urb->hport->dev_addr,
                       0x00,
                       USB_ENDPOINT_TYPE_CONTROL,
                       USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                       1,
                       urb->hport->speed);
        dwc2_chan_transfer(bus, chidx, 0x00, buffer, chan->xferlen, chan->num_packets, data_pid);
    } else if (chan->ep0_state == DWC2_EP0_STATE_INSTATUS) /* fill in status */
    {
        chan->num_packets = dwc2_calculate_packet_num(0, 0x80, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
        dwc2_chan_init(bus,
                       chidx,
                       urb->hport->dev_addr,
                       0x80,
                       USB_ENDPOINT_TYPE_CONTROL,
                       USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                       1,
                       urb->hport->speed);
        dwc2_chan_transfer(bus, chidx, 0x80, NULL, chan->xferlen, chan->num_packets, HC_PID_DATA1);
    } else if (chan->ep0_state == DWC2_EP0_STATE_OUTSTATUS) /* fill out status */
    {
        chan->num_packets = dwc2_calculate_packet_num(0, 0x00, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
        dwc2_chan_init(bus,
                       chidx,
                       urb->hport->dev_addr,
                       0x00,
                       USB_ENDPOINT_TYPE_CONTROL,
                       USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                       1,
                       urb->hport->speed);
        dwc2_chan_transfer(bus, chidx, 0x00, NULL, chan->xferlen, chan->num_packets, HC_PID_DATA1);
    }
}

static void dwc2_bulk_intr_urb_init(struct usbh_bus *bus, uint8_t chidx, struct usbh_urb *urb, uint8_t *buffer, uint32_t buflen)
{
    struct dwc2_chan *chan;
    uint32_t datalen;

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];

    if (chan->do_ssplit) {
        if (buflen > USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize)) {
            datalen = USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize);
        } else {
            datalen = buflen;
        }
    } else {
        datalen = buflen;
    }

    chan->num_packets = dwc2_calculate_packet_num(datalen, urb->ep->bEndpointAddress, USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize), &chan->xferlen);
    dwc2_chan_init(bus,
                   chidx,
                   urb->hport->dev_addr,
                   urb->ep->bEndpointAddress,
                   USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes),
                   USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize),
                   USB_GET_MULT(urb->ep->wMaxPacketSize) + 1,
                   urb->hport->speed);
    dwc2_chan_transfer(bus, chidx, urb->ep->bEndpointAddress, buffer, chan->xferlen, chan->num_packets, urb->data_toggle == 0 ? HC_PID_DATA0 : HC_PID_DATA1);
}

/* NE301 local patch #9: upstream never implemented dwc2 host ISO (this
 * helper was #if 0'd, submit/IRQ paths were empty). This implementation
 * covers non-split ISO IN (host UVC streaming) in buffer-DMA mode:
 *  - one URB carries urb->num_of_iso_packets service intervals; for
 *    high-bandwidth endpoints each interval delivers `mult` back-to-back
 *    packets, all packed contiguously by the DMA into one buffer.
 *  - per-packet boundaries are NOT reported by the hardware (only the
 *    total byte count at completion); the class layer reconstructs them
 *    from the MPS stride.
 *  - the class layer resubmits from the completion callback (IRQ context)
 *    so the channel is re-armed inside the same (micro)frame and the
 *    periodic stream stays gapless.
 */
static void dwc2_iso_urb_init(struct usbh_bus *bus, uint8_t chidx, struct usbh_urb *urb)
{
    struct dwc2_chan *chan;
    uint16_t mps;
    uint8_t mult;
    uint32_t pkts;

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];

    mps = USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize);
    mult = USB_GET_MULT(urb->ep->wMaxPacketSize) + 1;

    pkts = (urb->num_of_iso_packets > 0 ? urb->num_of_iso_packets : 1) * mult;

    /* keep whole service intervals, never exceed the caller buffer */
    while (pkts > mult && pkts * mps > urb->transfer_buffer_length) {
        pkts -= mult;
    }

    chan->num_packets = (uint16_t)pkts;
    chan->xferlen = pkts * mps;

    dwc2_chan_init(bus, chidx, urb->hport->dev_addr, urb->ep->bEndpointAddress,
                   USB_ENDPOINT_TYPE_ISOCHRONOUS, mps, mult, urb->hport->speed);

    /* For high-bandwidth ISO IN the DPID field encodes the packet count
     * per (micro)frame minus 1 (DATA0=1, DATA1=2, DATA2=3 packets). */
    dwc2_chan_transfer(bus, chidx, urb->ep->bEndpointAddress,
                       urb->transfer_buffer, chan->xferlen, chan->num_packets, mult - 1);
}

__WEAK void usb_hc_low_level_init(struct usbh_bus *bus)
{
    (void)bus;
}

__WEAK void usb_hc_low_level_deinit(struct usbh_bus *bus)
{
    (void)bus;
}

int usb_hc_init(struct usbh_bus *bus)
{
    int ret;

    memset(&g_dwc2_hcd[bus->hcd.hcd_id], 0, sizeof(struct dwc2_hcd));

    usb_hc_low_level_init(bus);

    USB_LOG_INFO("========== dwc2 hcd params ==========\r\n");
    USB_LOG_INFO("CID:%08x\r\n", (unsigned int)USB_OTG_GLB->CID);
    USB_LOG_INFO("GSNPSID:%08x\r\n", (unsigned int)USB_OTG_GLB->GSNPSID);
    USB_LOG_INFO("GHWCFG1:%08x\r\n", (unsigned int)USB_OTG_GLB->GHWCFG1);
    USB_LOG_INFO("GHWCFG2:%08x\r\n", (unsigned int)USB_OTG_GLB->GHWCFG2);
    USB_LOG_INFO("GHWCFG3:%08x\r\n", (unsigned int)USB_OTG_GLB->GHWCFG3);
    USB_LOG_INFO("GHWCFG4:%08x\r\n", (unsigned int)USB_OTG_GLB->GHWCFG4);

    dwc2_get_hwparams(bus->hcd.reg_base, &g_dwc2_hcd[bus->hcd.hcd_id].hw_params);
    dwc2_get_user_params(bus->hcd.reg_base, &g_dwc2_hcd[bus->hcd.hcd_id].user_params);

    if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_utmi_width == 0) {
        g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_utmi_width = 8;
    }
    if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.total_fifo_size == 0) {
        g_dwc2_hcd[bus->hcd.hcd_id].user_params.total_fifo_size = g_dwc2_hcd[bus->hcd.hcd_id].hw_params.total_fifo_size;
    }

    for (uint8_t chidx = 0; chidx < g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels; chidx++) {
        g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem = usb_osal_sem_create(0);
        if (g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem == NULL) {
            USB_LOG_ERR("dwc2: chan %u waitsem create failed\r\n", chidx);
            while (chidx > 0) {
                chidx--;
                usb_osal_sem_delete(g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem);
                g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem = NULL;
            }
            return -USB_ERR_NOMEM;
        }
    }

    USB_LOG_INFO("dwc2 has %d channels and dfifo depth(32-bit words) is %d\r\n",
                 (int)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels,
                 (int)g_dwc2_hcd[bus->hcd.hcd_id].user_params.total_fifo_size);

    USB_ASSERT_MSG(g_dwc2_hcd[bus->hcd.hcd_id].hw_params.arch == GHWCFG2_INT_DMA_ARCH, "This dwc2 version does not support dma mode, so stop working");
    USB_ASSERT_MSG((g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size +
                    g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_nperio_tx_fifo_size +
                    g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_perio_tx_fifo_size) <=
                       g_dwc2_hcd[bus->hcd.hcd_id].user_params.total_fifo_size,
                   "Your fifo config is overflow, please check");

    USB_OTG_GLB->GAHBCFG &= ~USB_OTG_GAHBCFG_GINT;

    /* This is vendor register */
    USB_OTG_GLB->GCCFG = g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_gccfg;

    if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_type != DWC2_PHY_TYPE_PARAM_FS) {
        USB_ASSERT_MSG(g_dwc2_hcd[bus->hcd.hcd_id].hw_params.hs_phy_type != 0, "This dwc2 version does not support hs, so stop working");
    }

    ret = dwc2_core_init(bus);

    /* Force Host Mode*/
    dwc2_set_mode(bus, USB_OTG_MODE_HOST);

    USB_ASSERT_MSG((USB_OTG_GLB->GRXFSIZ & 0xffff) >= g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size,
                   "host_rx_fifo_size cannot be larger than power_on_value %u", (unsigned int)(USB_OTG_GLB->GRXFSIZ & 0xffff));
    USB_ASSERT_MSG(((USB_OTG_GLB->DIEPTXF0_HNPTXFSIZ >> 16) & 0xffff) >= g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_nperio_tx_fifo_size,
                   "host_nperio_tx_fifo_size cannot be larger than power_on_value %u", (unsigned int)((USB_OTG_GLB->DIEPTXF0_HNPTXFSIZ >> 16) & 0xffff));
    USB_ASSERT_MSG(((USB_OTG_GLB->HPTXFSIZ >> 16) & 0xffff) >= g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_perio_tx_fifo_size,
                   "host_perio_tx_fifo_size cannot be larger than power_on_value %u", (unsigned int)((USB_OTG_GLB->HPTXFSIZ >> 16) & 0xffff));

    /* B-peripheral session valid override enable */
    USB_OTG_GLB->GOTGCTL &= ~USB_OTG_GOTGCTL_BVALOEN;
    USB_OTG_GLB->GOTGCTL &= ~USB_OTG_GOTGCTL_BVALOVAL;

    USB_OTG_GLB->GUSBCFG |= USB_OTG_GUSBCFG_TOCAL;

    /* Restart the Phy Clock */
    USB_OTG_PCGCCTL = 0U;

    /* Set default Max speed support */
    USB_OTG_HOST->HCFG &= ~USB_OTG_HCFG_FSLSS;

    USB_OTG_HOST->HCFG &= ~USB_OTG_HCFG_FSLSPCS;
    if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_type == DWC2_PHY_TYPE_PARAM_FS) {
        bus->hcd.roothub.speed = USB_SPEED_FULL;
        USB_OTG_HOST->HCFG |= USB_OTG_HCFG_FSLSPCLKSEL_48_MHZ;
    } else {
        bus->hcd.roothub.speed = USB_SPEED_HIGH;
        USB_OTG_HOST->HCFG |= USB_OTG_HCFG_FSLSPCLKSEL_30_60_MHZ;
    }

    if (g_dwc2_hcd[bus->hcd.hcd_id].hw_params.snpsid > 0x4F54292AU) {
        USB_OTG_HOST->HFIR |= USB_OTG_HFIR_RELOAD_CTRL;
    }

    /* Clear all pending HC Interrupts */
    for (uint8_t i = 0U; i < g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels; i++) {
        USB_OTG_HC(i)->HCINT = 0xFFFFFFFFU;
        USB_OTG_HC(i)->HCINTMSK = 0U;
    }

    /* Disable all interrupts. */
    USB_OTG_GLB->GINTMSK = 0U;

    /* Clear any pending interrupts */
    USB_OTG_GLB->GINTSTS = 0xFFFFFFFFU;

    /* set FIFO size */
    USB_OTG_GLB->GRXFSIZ = g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size;
    USB_OTG_GLB->DIEPTXF0_HNPTXFSIZ = (uint32_t)(((g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_nperio_tx_fifo_size << 16) & USB_OTG_NPTXFD) |
                                                 g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size);
    USB_OTG_GLB->HPTXFSIZ = (uint32_t)(((g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_perio_tx_fifo_size << 16) & USB_OTG_HPTXFSIZ_PTXFD) |
                                       (g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size + g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_nperio_tx_fifo_size));

    ret = dwc2_flush_txfifo(bus, 0x10U);
    ret = dwc2_flush_rxfifo(bus);

    USB_OTG_GLB->GAHBCFG &= ~USB_OTG_GAHBCFG_HBSTLEN;
    USB_OTG_GLB->GAHBCFG |= USB_OTG_GAHBCFG_HBSTLEN_4;
    USB_OTG_GLB->GAHBCFG |= USB_OTG_GAHBCFG_DMAEN;

    /* Enable interrupts matching to the Host mode ONLY */
    USB_OTG_GLB->GINTMSK |= (USB_OTG_GINTMSK_PRTIM | USB_OTG_GINTMSK_HCIM |
                             USB_OTG_GINTSTS_DISCINT);

    dwc2_drivebus(bus, 1);
    usb_osal_msleep(200);

    USB_OTG_GLB->GAHBCFG |= USB_OTG_GAHBCFG_GINT;

    return ret;
}

int usb_hc_deinit(struct usbh_bus *bus)
{
    uint8_t nchan = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;
    uint8_t gone = g_dwc2_hcd[bus->hcd.hcd_id].port_gone ? 1U : 0U;

    HAL_NVIC_DisableIRQ(USB1_OTG_HS_IRQn);

    if (!gone) {
        USB_OTG_GLB->GAHBCFG &= ~USB_OTG_GAHBCFG_GINT;
        dwc2_flush_txfifo(bus, 0x10U);
        dwc2_flush_rxfifo(bus);
        for (uint8_t chidx = 0; chidx < nchan; chidx++) {
            dwc2_halt(bus, chidx);
        }
        USB_OTG_GLB->GINTMSK = 0U;
        USB_OTG_HOST->HAINT = 0xFFFFFFFFU;
        USB_OTG_GLB->GINTSTS = 0xFFFFFFFFU;
        dwc2_drivebus(bus, 0);
        usb_osal_msleep(200);
    }

    for (uint8_t chidx = 0; chidx < nchan; chidx++) {
        if (g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem != NULL) {
            usb_osal_sem_delete(g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem);
            g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx].waitsem = NULL;
        }
    }

    /* Drop soft-gone so wdg dump / next init do not see a stale freeze. */
    g_dwc2_hcd[bus->hcd.hcd_id].port_gone = false;
    g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 0;
    g_dwc2_hcd[bus->hcd.hcd_id].port_pec = 0;
    g_dwc2_hcd[bus->hcd.hcd_id].port_occ = 0;
    NVIC_ClearPendingIRQ(USB1_OTG_HS_IRQn);

    usb_hc_low_level_deinit(bus);
    return 0;
}

uint16_t usbh_get_frame_number(struct usbh_bus *bus)
{
    return (USB_OTG_HOST->HFNUM & USB_OTG_HFNUM_FRNUM);
}

int usbh_roothub_control(struct usbh_bus *bus, struct usb_setup_packet *setup, uint8_t *buf)
{
    __IO uint32_t hprt0;
    uint8_t nports;
    uint8_t port;
    uint32_t status;

    nports = CONFIG_USBHOST_MAX_RHPORTS;
    port = setup->wIndex;
    if (setup->bmRequestType & USB_REQUEST_RECIPIENT_DEVICE) {
        switch (setup->bRequest) {
            case HUB_REQUEST_CLEAR_FEATURE:
                switch (setup->wValue) {
                    case HUB_FEATURE_HUB_C_LOCALPOWER:
                        break;
                    case HUB_FEATURE_HUB_C_OVERCURRENT:
                        break;
                    default:
                        return -USB_ERR_NOTSUPP;
                }
                break;
            case HUB_REQUEST_SET_FEATURE:
                switch (setup->wValue) {
                    case HUB_FEATURE_HUB_C_LOCALPOWER:
                        break;
                    case HUB_FEATURE_HUB_C_OVERCURRENT:
                        break;
                    default:
                        return -USB_ERR_NOTSUPP;
                }
                break;
            case HUB_REQUEST_GET_DESCRIPTOR:
                break;
            case HUB_REQUEST_GET_STATUS:
                memset(buf, 0, 4);
                break;
            default:
                break;
        }
    } else if (setup->bmRequestType & USB_REQUEST_RECIPIENT_OTHER) {
        switch (setup->bRequest) {
            case HUB_REQUEST_CLEAR_FEATURE:
                if (!port || port > nports) {
                    return -USB_ERR_INVAL;
                }

                switch (setup->wValue) {
                    case HUB_PORT_FEATURE_ENABLE:
                        if (!g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
                            USB_OTG_HPRT &= ~USB_OTG_HPRT_PENA;
                        }
                        break;
                    case HUB_PORT_FEATURE_SUSPEND:
                    case HUB_PORT_FEATURE_C_SUSPEND:
                        break;
                    case HUB_PORT_FEATURE_POWER:
                        dwc2_drivebus(bus, 0);
                        break;
                    case HUB_PORT_FEATURE_C_CONNECTION:
                        g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 0;
                        break;
                    case HUB_PORT_FEATURE_C_ENABLE:
                        g_dwc2_hcd[bus->hcd.hcd_id].port_pec = 0;
                        break;
                    case HUB_PORT_FEATURE_C_OVER_CURREN:
                        g_dwc2_hcd[bus->hcd.hcd_id].port_occ = 0;
                        break;
                    case HUB_PORT_FEATURE_C_RESET:
                        break;
                    default:
                        return -USB_ERR_NOTSUPP;
                }
                break;
            case HUB_REQUEST_SET_FEATURE:
                if (!port || port > nports) {
                    return -USB_ERR_INVAL;
                }

                switch (setup->wValue) {
                    case HUB_PORT_FEATURE_SUSPEND:
                        break;
                    case HUB_PORT_FEATURE_POWER:
                        dwc2_drivebus(bus, 1);
                        break;
                    case HUB_PORT_FEATURE_RESET:
                        return usbh_reset_port(bus, port);

                    default:
                        return -USB_ERR_NOTSUPP;
                }
                break;
            case HUB_REQUEST_GET_STATUS:
                if (!port || port > nports) {
                    return -USB_ERR_INVAL;
                }

                status = 0;
                if (g_dwc2_hcd[bus->hcd.hcd_id].port_csc) {
                    status |= (1 << HUB_PORT_FEATURE_C_CONNECTION);
                }
                if (g_dwc2_hcd[bus->hcd.hcd_id].port_pec) {
                    status |= (1 << HUB_PORT_FEATURE_C_ENABLE);
                }
                if (g_dwc2_hcd[bus->hcd.hcd_id].port_occ) {
                    status |= (1 << HUB_PORT_FEATURE_C_OVER_CURREN);
                }

                /* While gone: software-only — HPRT load can AHB-wedge. */
                if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
                    status |= (1 << HUB_PORT_FEATURE_POWER);
                    memcpy(buf, &status, 4);
                    return 0;
                }

                hprt0 = USB_OTG_HPRT;

                if (hprt0 & USB_OTG_HPRT_PCSTS) {
                    status |= (1 << HUB_PORT_FEATURE_CONNECTION);
                }
                if (hprt0 & USB_OTG_HPRT_PENA) {
                    status |= (1 << HUB_PORT_FEATURE_ENABLE);
                    if (usbh_get_port_speed(bus, port) == USB_SPEED_LOW) {
                        status |= (1 << HUB_PORT_FEATURE_LOWSPEED);
                    } else if (usbh_get_port_speed(bus, port) == USB_SPEED_HIGH) {
                        status |= (1 << HUB_PORT_FEATURE_HIGHSPEED);
                    }
                }
                if (hprt0 & USB_OTG_HPRT_POCA) {
                    status |= (1 << HUB_PORT_FEATURE_OVERCURRENT);
                }
                if (hprt0 & USB_OTG_HPRT_PRST) {
                    status |= (1 << HUB_PORT_FEATURE_RESET);
                }
                if (hprt0 & USB_OTG_HPRT_PPWR) {
                    status |= (1 << HUB_PORT_FEATURE_POWER);
                }

                memcpy(buf, &status, 4);
                break;
            default:
                break;
        }
    }
    return 0;
}

int usbh_submit_urb(struct usbh_urb *urb)
{
    struct dwc2_chan *chan;
    struct usbh_bus *bus;
    size_t flags;
    int ret = 0;
    int chidx;

    if (!urb || !urb->hport || !urb->ep || !urb->hport->bus) {
        return -USB_ERR_INVAL;
    }

    /* dma addr must be aligned 4 bytes */
    USB_ASSERT_MSG(!((uintptr_t)urb->setup % 4) && !((uintptr_t)urb->transfer_buffer % 4),
                   "urb->setup or urb->transfer_buffer is not aligned 4 bytes");

#ifdef CONFIG_USB_DCACHE_ENABLE
    USB_ASSERT_MSG(!((uintptr_t)urb->setup % CONFIG_USB_ALIGN_SIZE) &&
                       !((uintptr_t)urb->transfer_buffer % CONFIG_USB_ALIGN_SIZE),
                   "urb->setup or urb->transfer_buffer is not aligned %d", CONFIG_USB_ALIGN_SIZE);
#endif
    bus = urb->hport->bus;

    /* Never read HPRT here — mid-iperf jiggle wedges AHB on that load
     * before DISCINT can set port_gone (silent IWDG, no LAST_DIE crumb). */
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone || !urb->hport->connected) {
        return -USB_ERR_NOTCONN;
    }

    /* BUSY means "URB still armed on a channel". After DISCINT/kill the
     * waiter may have run (or been skipped) while errorcode stayed BUSY and
     * hcpriv was cleared — treating that as a hard BUSY made un_tx spin
     * forever (prio == hub) until IWDG. Clear the stale flag and continue. */
    if (urb->errorcode == -USB_ERR_BUSY) {
        if (urb->hcpriv != NULL) {
            return -USB_ERR_BUSY;
        }
        urb->errorcode = 0;
    }

    if (urb->ep->bEndpointAddress & 0x80) {
        /* Check if pipe rx fifo is overflow */
        if (USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize) > (g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_rx_fifo_size * 4)) {
            return -USB_ERR_RANGE;
        }
    } else {
        /* Check if intr and iso pipe tx fifo is overflow */
        if (((USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_ISOCHRONOUS) ||
             (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_INTERRUPT)) &&
            USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize) > (g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_perio_tx_fifo_size * 4)) {
            return -USB_ERR_RANGE;
        } else {
            /* Check if control and bulk pipe tx fifo is overflow */
            if (USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize) > (g_dwc2_hcd[bus->hcd.hcd_id].user_params.host_nperio_tx_fifo_size * 4)) {
                return -USB_ERR_RANGE;
            }
        }
    }

    chidx = dwc2_chan_alloc(bus);
    if (chidx == -1) {
        return -USB_ERR_NOMEM;
    }

    /* NE301 local patch #11: the per-channel waitsem is shared by every URB
     * that lands on this channel and nothing drains a token nobody took. A
     * stale token (a URB signalled twice: kill racing completion, a re-entered
     * IRQ handler) makes the next sync URB on this channel wake BEFORE it
     * completes and return -USB_ERR_BUSY while the hardware is still
     * transferring. The current URB is not armed yet, so any token here is
     * stale by definition. */
    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];
    while (usb_osal_sem_take(chan->waitsem, 0) == 0) {
    }

    flags = usb_osal_enter_critical_section();

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[chidx];
    chan->chidx = chidx;
    chan->urb = urb;
    chan->do_ssplit = 0;

    /* Do not read HPRT for split detect — use software topology only. */
    if (urb->hport->speed != USB_SPEED_HIGH &&
        urb->hport->parent != NULL &&
        urb->hport->parent->is_roothub) {
        /* FS/LS behind root: treat root as HS (NE301 host is HS-only). */
        chan->do_ssplit = 1;
        chan->do_csplit = 0;
        chan->hub_port = urb->hport->port;
        chan->hub_addr = urb->hport->parent->hub_addr;
    }

    urb->hcpriv = chan;
    urb->errorcode = -USB_ERR_BUSY;
    urb->actual_length = 0;

    usb_osal_leave_critical_section(flags);

    if (urb->setup) {
        usb_dcache_clean((uintptr_t)urb->setup, USB_ALIGN_UP(sizeof(struct usb_setup_packet), CONFIG_USB_ALIGN_SIZE));
    }

    if (urb->transfer_buffer) {
        if ((urb->setup && urb->setup->bmRequestType & 0x80) || (urb->ep->bEndpointAddress & 0x80)) {
            usb_dcache_invalidate((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->transfer_buffer_length, CONFIG_USB_ALIGN_SIZE));
        } else {
            usb_dcache_clean((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->transfer_buffer_length, CONFIG_USB_ALIGN_SIZE));
        }
    }

    switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
        case USB_ENDPOINT_TYPE_CONTROL:
            chan->ep0_state = DWC2_EP0_STATE_SETUP;
            dwc2_control_urb_init(bus, chidx, urb, urb->setup, urb->transfer_buffer, urb->transfer_buffer_length);
            break;
        case USB_ENDPOINT_TYPE_BULK:
        case USB_ENDPOINT_TYPE_INTERRUPT:
            dwc2_bulk_intr_urb_init(bus, chidx, urb, urb->transfer_buffer, urb->transfer_buffer_length);
            break;
        case USB_ENDPOINT_TYPE_ISOCHRONOUS:
            if (chan->do_ssplit) {
                /* split ISO (FS/LS device behind a HS hub) is not implemented */
                USB_LOG_ERR("dwc2 iso: split transfers are not supported\r\n");
                urb->errorcode = -USB_ERR_INVAL;
                urb->timeout = 0;
                dwc2_chan_free(chan);
                if (urb->complete) {
                    urb->complete(urb->arg, urb->errorcode);
                }
                return urb->errorcode;
            }
            dwc2_iso_urb_init(bus, chidx, urb);
            break;
        default:
            break;
    }

    if (urb->timeout > 0) {
        ret = usb_osal_sem_take(chan->waitsem, urb->timeout);
        if (ret < 0) {
            goto errout_timeout;
        }
        urb->timeout = 0;
        ret = urb->errorcode;
        dwc2_chan_free(chan);
        if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            ret = -USB_ERR_NOTCONN;
        }
    }
    return ret;
errout_timeout:
    /*
     * Two cases:
     * 1) Healthy idle timeout (Quectel AT bulkin polls every 200ms with no
     *    data) — MUST CHDIS+free. v107 marked these zombie → burned all 16
     *    channels in ~3s at init → quiesce → IWDG (LAST_DIE=117).
     * 2) Dying PHY / disconnect — never HCCHAR; mark zombie.
     */
    bool in_flight;
    flags = usb_osal_enter_critical_section();
    urb->timeout = 0;
    in_flight = (urb->hcpriv != NULL);
    if (in_flight) {
        urb->hcpriv = NULL;
        chan->urb = NULL;
    }
    usb_osal_leave_critical_section(flags);

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone || !urb->hport->connected ||
        dwc2_preflight_hc(bus) < 0) {
        flags = usb_osal_enter_critical_section();
        urb->errorcode = -USB_ERR_SHUTDOWN;
        dwc2_chan_mark_zombie(chan);
        usb_osal_leave_critical_section(flags);
        if (!urb->hport->connected) {
            usbh_dwc2_force_port_gone_and_notify(bus);
        }
    } else {
        /* Healthy idle timeout: halt the active channel using write-only
         * hcchar_shadow (never reads HCCHAR) and wait briefly for DWC2 to
         * drop CHENA before returning the channel to the pool; otherwise the
         * next URB allocated to this index reprograms a still-enabled channel
         * and stalls indefinitely. */
        if (in_flight) {
            USB_OTG_HC(chan->chidx)->HCINTMSK = 0U;
            USB_OTG_HC(chan->chidx)->HCINT = 0xFFFFFFFFU;
            dwc2_halt(bus, chan->chidx);
            usb_osal_msleep(2);
            if (!g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
                USB_OTG_HC(chan->chidx)->HCINT = 0xFFFFFFFFU;
            }
        }
        flags = usb_osal_enter_critical_section();
        if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            urb->errorcode = -USB_ERR_SHUTDOWN;
            dwc2_chan_mark_zombie(chan);
        } else {
            urb->errorcode = -USB_ERR_TIMEOUT;
            chan->hw_zombie = false;
            chan->urb = NULL;
            chan->inuse = false;
        }
        usb_osal_leave_critical_section(flags);
    }

    {
        uint8_t nchan = (uint8_t)g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels;
        uint8_t nz = dwc2_count_zombies(bus);
        if (nz >= nchan && !g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            dwc2_bus_quiesce_no_mmio(bus);
        }
    }

    if (urb->complete) {
        urb->complete(urb->arg, urb->errorcode);
    }
    return ret;
}

int usbh_kill_urb(struct usbh_urb *urb)
{
    struct dwc2_chan *chan;
    struct usbh_bus *bus;
    size_t flags;
    uint8_t chidx;
    uint8_t wake_waiter;
    void (*complete)(void *arg, int nbytes);
    void *complete_arg;
    int complete_code;

    if (!urb || !urb->hport || !urb->hport->bus) {
        return -USB_ERR_INVAL;
    }

    bus = urb->hport->bus;

    flags = usb_osal_enter_critical_section();

    chan = (struct dwc2_chan *)urb->hcpriv;
    if (chan == NULL) {
        /* Already detached (DISCINT): do not leave a sticky BUSY that makes
         * the next submit return -6 forever. */
        if (urb->errorcode == -USB_ERR_BUSY) {
            urb->errorcode = -USB_ERR_SHUTDOWN;
        }
        usb_osal_leave_critical_section(flags);
        return -USB_ERR_INVAL;
    }

    chidx = chan->chidx;
    (void)chidx;
    urb->errorcode = -USB_ERR_SHUTDOWN;
    complete = urb->complete;
    complete_arg = urb->arg;
    complete_code = urb->errorcode;
    wake_waiter = (urb->timeout != 0) ? 1U : 0U;

    /* Detach BEFORE halt so a late CHH IRQ cannot double-complete / double
     * sem_give while we still hold the critical section. */
    chan->urb = NULL;
    urb->hcpriv = NULL;

    usb_osal_leave_critical_section(flags);

    /* NEVER dwc2_halt() on kill — HCCHAR on a disconnecting modem wedges AHB.
     * Mark zombie; submitter's chan_free (or soft reclaim) will not reuse. */
    flags = usb_osal_enter_critical_section();
    dwc2_chan_mark_zombie(chan);
    if (wake_waiter) {
        usb_osal_sem_give(chan->waitsem);
    }
    usb_osal_leave_critical_section(flags);

    if (complete) {
        complete(complete_arg, complete_code);
    }

    return 0;
}

static inline void dwc2_urb_waitup(struct usbh_urb *urb)
{
    struct dwc2_chan *chan;

    chan = (struct dwc2_chan *)urb->hcpriv;

    if (urb->timeout) {
        /* NE301 local patch #11: the submitter releases the channel only
         * after waking, so without this a re-entered IRQ handler (the core
         * raising its own CHH right after the XFRC-without-CHH early
         * completion, or any late interrupt) still found chan->urb == urb
         * and completed the SAME URB a second time: actual_length doubled
         * (RNDIS "Error rndis packet message offset:98 remain:98") and the
         * second sem_give left a stale token that made the next URB on this
         * channel return -USB_ERR_BUSY. Detach first; the handlers drop
         * completions for a detached channel, usbh_kill_urb() ignores it. */
        chan->urb = NULL;
        urb->hcpriv = NULL;
        usb_osal_sem_give(chan->waitsem);
    } else {
        dwc2_chan_free(chan);
    }

    if (urb->complete) {
        if (urb->errorcode < 0) {
            urb->complete(urb->arg, urb->errorcode);
        } else {
            urb->complete(urb->arg, urb->actual_length);
        }
    }
}

static void dwc2_inchan_irq_handler(struct usbh_bus *bus, uint8_t ch_num)
{
    uint32_t chan_intstatus;
    struct dwc2_chan *chan;
    struct usbh_urb *urb;

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];
    urb = chan->urb;

    /* Detached/zombie channel: NEVER touch HCINT (disconnect AHB wedge). */
    if (urb == NULL) {
        return;
    }

    chan_intstatus = USB_OTG_HC(ch_num)->HCINT;

    /* Bus errors during disconnect/glitch: stop all further USB MMIO. */
    if (chan_intstatus & (USB_OTG_HCINT_TXERR | USB_OTG_HCINT_BBERR |
                          USB_OTG_HCINT_FRMOR | USB_OTG_HCINT_DTERR)) {
        dwc2_bus_quiesce_no_mmio(bus);
        return;
    }

    /* NE301 local patch #10: transfer completed (XFRC) while the channel
     * is still ENABLED and will NOT raise CHH (seen on bulk and iso IN).
     * Use ep_is_in + urb attrs — never HCCHAR (jiggle mid-XFRC AHB hang). */
    if ((chan_intstatus & USB_OTG_HCINT_XFRC) &&
        !(chan_intstatus & USB_OTG_HCINT_CHH) &&
        chan->ep_is_in &&
        USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) != USB_ENDPOINT_TYPE_CONTROL) {
        uint32_t count = chan->xferlen - (USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_XFRSIZ);
        uint8_t data_toggle = ((USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_DPID) >> USB_OTG_HCTSIZ_DPID_Pos);

        urb->actual_length += count;
        urb->transfer_buffer_length -= count;

        if (data_toggle == HC_PID_DATA0) {
            urb->data_toggle = 0;
        } else {
            urb->data_toggle = 1;
        }

        usb_dcache_invalidate((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->actual_length, CONFIG_USB_ALIGN_SIZE));
        urb->errorcode = 0;

        /* NE301 local patch #11: the core can finish its own halt (CHH) between
         * our HCINT read and dwc2_halt(), which then early-returns on a
         * disabled channel WITHOUT masking or clearing anything. XFRC|CHH stayed
         * pending and unmasked, the IRQ re-entered before the submitter could
         * release the channel, and the SAME URB was completed twice. Close this
         * channel's interrupt source here; dwc2_chan_init() re-opens it. */
        USB_OTG_HC(ch_num)->HCINTMSK = 0U;
        USB_OTG_HC(ch_num)->HCINT = chan_intstatus;

        /* Do NOT dwc2_halt() from ISR — HCCHAR RMW during disconnect
         * silent-hangs the AHB. Mask+ack+waitup; submitter/reclaim frees. */
        dwc2_urb_waitup(urb);
        return;
    }

    if (chan_intstatus & USB_OTG_HCINT_CHH) {
        USB_OTG_HC(ch_num)->HCINT = chan_intstatus;
        if (chan_intstatus & USB_OTG_HCINT_XFRC) {
            uint32_t count = chan->xferlen - (USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_XFRSIZ); /* how many size has received */
            uint8_t data_toggle = ((USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_DPID) >> USB_OTG_HCTSIZ_DPID_Pos);

            urb->actual_length += count;
            urb->transfer_buffer_length -= count;

            if (data_toggle == HC_PID_DATA0) {
                urb->data_toggle = 0;
            } else {
                urb->data_toggle = 1;
            }

            if (chan->do_csplit) {
                chan->do_csplit = 0;
                dwc2_chan_enable_csplit(bus, ch_num, false);
            }

            if (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_CONTROL) {
                if (chan->ep0_state == DWC2_EP0_STATE_INDATA) {
                    if (chan->do_ssplit && urb->transfer_buffer_length > 0 && (count == USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize))) {
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                    } else {
                        chan->ep0_state = DWC2_EP0_STATE_OUTSTATUS;
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer, urb->transfer_buffer_length);
                    }
                } else if (chan->ep0_state == DWC2_EP0_STATE_INSTATUS) {
                    chan->ep0_state = DWC2_EP0_STATE_SETUP;
                    urb->errorcode = 0;
                    dwc2_urb_waitup(urb);
                }
            } else if (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_ISOCHRONOUS) {
                /* single-shot URB: the accumulator above already holds the
                 * received byte count (xferlen - remaining XFRSIZ) */
                usb_dcache_invalidate((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->actual_length, CONFIG_USB_ALIGN_SIZE));
                urb->errorcode = 0;
                dwc2_urb_waitup(urb);
            } else {
                if (chan->do_ssplit && urb->transfer_buffer_length > 0 && (count == USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize))) {
                    dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                } else {
                    usb_dcache_invalidate((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->actual_length, CONFIG_USB_ALIGN_SIZE));
                    urb->errorcode = 0;
                    dwc2_urb_waitup(urb);
                }
            }
        } else if (chan_intstatus & USB_OTG_HCINT_AHBERR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_STALL) {
            urb->errorcode = -USB_ERR_STALL;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_NAK) {
            if (chan->do_ssplit) {
                /* restart ssplit transfer */
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        chan->do_csplit = 0;
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                        chan->do_csplit = 0;
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        chan->do_csplit = 0;
                        dwc2_chan_enable_csplit(bus, ch_num, false);
                        urb->errorcode = -USB_ERR_NAK;
                        dwc2_urb_waitup(urb);
                        break;

                    default:
                        break;
                }
            } else {
                urb->errorcode = -USB_ERR_NAK;
                dwc2_urb_waitup(urb);
            }
        } else if (chan_intstatus & USB_OTG_HCINT_ACK) {
            if (chan->do_ssplit) {
                /* start csplit transfer */
                chan->do_csplit = 1;
                chan->ssplit_frame = dwc2_get_full_frame_num(bus);
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;

                    default:
                        break;
                }
            }
        } else if (chan_intstatus & USB_OTG_HCINT_NYET) {
            if (chan->do_ssplit) {
                /* restart csplit transfer */
                chan->do_csplit = 1;
                chan->ssplit_frame = dwc2_get_full_frame_num(bus);
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;

                    default:
                        break;
                }
            } else {
                urb->errorcode = -USB_ERR_NAK;
                dwc2_urb_waitup(urb);
            }
        } else if (chan_intstatus & USB_OTG_HCINT_TXERR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_BBERR) {
            urb->errorcode = -USB_ERR_BABBLE;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_DTERR) {
            urb->errorcode = -USB_ERR_DT;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_FRMOR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        }
    }
}

static void dwc2_outchan_irq_handler(struct usbh_bus *bus, uint8_t ch_num)
{
    uint32_t chan_intstatus;
    struct dwc2_chan *chan;
    struct usbh_urb *urb;

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    chan = &g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[ch_num];
    urb = chan->urb;

    /* Detached/zombie: NEVER touch HCINT (same as IN). */
    if (urb == NULL) {
        return;
    }

    chan_intstatus = USB_OTG_HC(ch_num)->HCINT;

    if (chan_intstatus & (USB_OTG_HCINT_TXERR | USB_OTG_HCINT_BBERR |
                          USB_OTG_HCINT_FRMOR | USB_OTG_HCINT_DTERR)) {
        dwc2_bus_quiesce_no_mmio(bus);
        return;
    }

    if (chan_intstatus & USB_OTG_HCINT_CHH) {
        USB_OTG_HC(ch_num)->HCINT = chan_intstatus;
        if (chan_intstatus & USB_OTG_HCINT_XFRC) {
            uint32_t count = USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_XFRSIZ;                                          /* last packet size */
            uint32_t has_used_packets = chan->num_packets - ((USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_PKTCNT) >> 19); /* how many packets have used */
            uint32_t olen = (has_used_packets - 1) * USB_GET_MAXPACKETSIZE(urb->ep->wMaxPacketSize) + count;              /* the same with urb->actual_length += chan->xferlen; */
            uint8_t data_toggle = ((USB_OTG_HC(ch_num)->HCTSIZ & USB_OTG_HCTSIZ_DPID) >> USB_OTG_HCTSIZ_DPID_Pos);

            urb->actual_length += olen;

            if (chan->ep0_state == DWC2_EP0_STATE_OUTDATA || urb->setup == NULL) {
                if (urb->transfer_buffer_length > olen) {
                    urb->transfer_buffer_length -= olen;
                } else {
                    urb->transfer_buffer_length = 0;
                }
            }

            if (data_toggle == HC_PID_DATA0) {
                urb->data_toggle = 0;
            } else {
                urb->data_toggle = 1;
            }

            if (chan->do_csplit) {
                chan->do_csplit = 0;
                dwc2_chan_enable_csplit(bus, ch_num, false);
            }

            if (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_CONTROL) {
                if (chan->ep0_state == DWC2_EP0_STATE_SETUP) {
                    if (urb->setup->wLength) {
                        if (urb->setup->bmRequestType & 0x80) {
                            chan->ep0_state = DWC2_EP0_STATE_INDATA;
                        } else {
                            chan->ep0_state = DWC2_EP0_STATE_OUTDATA;
                        }
                    } else {
                        chan->ep0_state = DWC2_EP0_STATE_INSTATUS;
                    }
                    dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer, urb->transfer_buffer_length);
                } else if (chan->ep0_state == DWC2_EP0_STATE_OUTDATA) {
                    if (chan->do_ssplit && urb->transfer_buffer_length > 0) {
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                    } else {
                        chan->ep0_state = DWC2_EP0_STATE_INSTATUS;
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer, urb->transfer_buffer_length);
                    }
                } else if (chan->ep0_state == DWC2_EP0_STATE_OUTSTATUS) {
                    usb_dcache_invalidate((uintptr_t)urb->transfer_buffer, USB_ALIGN_UP(urb->actual_length - 8, CONFIG_USB_ALIGN_SIZE));
                    chan->ep0_state = DWC2_EP0_STATE_SETUP;
                    urb->errorcode = 0;
                    dwc2_urb_waitup(urb);
                }
            } else if (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes) == USB_ENDPOINT_TYPE_ISOCHRONOUS) {
                /* NE301 patch #9: ISO OUT completion mirrors ISO IN */
                urb->errorcode = 0;
                dwc2_urb_waitup(urb);
            } else {
                if (chan->do_ssplit && urb->transfer_buffer_length > 0) {
                    dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                } else {
                    urb->errorcode = 0;
                    dwc2_urb_waitup(urb);
                }
            }
        } else if (chan_intstatus & USB_OTG_HCINT_AHBERR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_STALL) {
            urb->errorcode = -USB_ERR_STALL;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_NAK) {
            if (chan->do_ssplit) {
                /* restart ssplit transfer */
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        chan->do_csplit = 0;
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                        chan->do_csplit = 0;
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        chan->do_csplit = 0;
                        dwc2_chan_enable_csplit(bus, ch_num, false);
                        urb->errorcode = -USB_ERR_NAK;
                        dwc2_urb_waitup(urb);
                        break;

                    default:
                        break;
                }
            } else {
                urb->errorcode = -USB_ERR_NAK;
                dwc2_urb_waitup(urb);
            }
        } else if (chan_intstatus & USB_OTG_HCINT_ACK) {
            if (chan->do_ssplit) {
                /* start csplit transfer */
                chan->do_csplit = 1;
                chan->ssplit_frame = dwc2_get_full_frame_num(bus);
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;

                    default:
                        break;
                }
            }
        } else if (chan_intstatus & USB_OTG_HCINT_NYET) {
            if (chan->do_ssplit) {
                /* restart csplit transfer */
                chan->do_csplit = 1;
                chan->ssplit_frame = dwc2_get_full_frame_num(bus);
                switch (USB_GET_ENDPOINT_TYPE(urb->ep->bmAttributes)) {
                    case USB_ENDPOINT_TYPE_CONTROL:
                        dwc2_control_urb_init(bus, ch_num, urb, urb->setup, urb->transfer_buffer + urb->actual_length - 8, urb->transfer_buffer_length);
                        break;
                    case USB_ENDPOINT_TYPE_BULK:
                    case USB_ENDPOINT_TYPE_INTERRUPT:
                        dwc2_bulk_intr_urb_init(bus, ch_num, urb, urb->transfer_buffer + urb->actual_length, urb->transfer_buffer_length);
                        break;

                    default:
                        break;
                }
            } else {
                urb->errorcode = -USB_ERR_NAK;
                dwc2_urb_waitup(urb);
            }
        } else if (chan_intstatus & USB_OTG_HCINT_TXERR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_BBERR) {
            urb->errorcode = -USB_ERR_BABBLE;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_DTERR) {
            urb->errorcode = -USB_ERR_DT;
            dwc2_urb_waitup(urb);
        } else if (chan_intstatus & USB_OTG_HCINT_FRMOR) {
            urb->errorcode = -USB_ERR_IO;
            dwc2_urb_waitup(urb);
        }
    }
}

static void dwc2_port_irq_handler(struct usbh_bus *bus)
{
    __IO uint32_t hprt0, hprt0_dup, regval;

    /* Caller must ensure !port_gone — HPRT load wedges a dying PHY. */
    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }

    /* Handle Host Port Interrupts */
    hprt0 = USB_OTG_HPRT;
    hprt0_dup = USB_OTG_HPRT;

    hprt0_dup &= ~(USB_OTG_HPRT_PENA | USB_OTG_HPRT_PCDET |
                   USB_OTG_HPRT_PENCHNG | USB_OTG_HPRT_POCCHNG);

    /* Check whether Port Connect detected */
    if ((hprt0 & USB_OTG_HPRT_PCDET) == USB_OTG_HPRT_PCDET) {
        if ((hprt0 & USB_OTG_HPRT_PCSTS) == USB_OTG_HPRT_PCSTS) {
            /* Do NOT clear port_gone here; channel MMIO is only safe after PENA. */
            bus->hcd.roothub.int_buffer[0] = (1 << 1);
            usbh_hub_thread_wakeup(&bus->hcd.roothub);
        } else {
            /* Connect-change with PCSTS clear — freeze, no more channel MMIO. */
            dwc2_bus_quiesce_no_mmio(bus);
        }
        hprt0_dup |= USB_OTG_HPRT_PCDET;
        g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
    }

    /* Check whether Port Enable Changed */
    if ((hprt0 & USB_OTG_HPRT_PENCHNG) == USB_OTG_HPRT_PENCHNG) {
        hprt0_dup |= USB_OTG_HPRT_PENCHNG;
        g_dwc2_hcd[bus->hcd.hcd_id].port_pec = 1;

        if ((hprt0 & USB_OTG_HPRT_PENA) == USB_OTG_HPRT_PENA) {
            /* Port truly enabled — HCCHAR access is safe again. */
            g_dwc2_hcd[bus->hcd.hcd_id].port_gone = false;
            HAL_NVIC_EnableIRQ(USB1_OTG_HS_IRQn);
            regval = USB_OTG_HOST->HFIR;
            regval &= ~USB_OTG_HFIR_FRIVL;
            regval |= dwc2_calc_frame_interval(bus) & USB_OTG_HFIR_FRIVL;
            USB_OTG_HOST->HFIR = regval;

            if (g_dwc2_hcd[bus->hcd.hcd_id].user_params.phy_type == DWC2_PHY_TYPE_PARAM_FS) {
                if ((hprt0 & USB_OTG_HPRT_PSPD) == (HPRT0_PRTSPD_LOW_SPEED << 17)) {
                    if ((USB_OTG_HOST->HCFG & USB_OTG_HCFG_FSLSPCS) != USB_OTG_HCFG_FSLSPCLKSEL_6_MHZ) {
                        regval = USB_OTG_HOST->HCFG;
                        regval &= ~USB_OTG_HCFG_FSLSPCS;
                        regval |= USB_OTG_HCFG_FSLSPCLKSEL_6_MHZ;
                        USB_OTG_HOST->HCFG = regval;
                    }
                } else {
                    if ((USB_OTG_HOST->HCFG & USB_OTG_HCFG_FSLSPCS) != USB_OTG_HCFG_FSLSPCLKSEL_48_MHZ) {
                        regval = USB_OTG_HOST->HCFG;
                        regval &= ~USB_OTG_HCFG_FSLSPCS;
                        regval |= USB_OTG_HCFG_FSLSPCLKSEL_48_MHZ;
                        USB_OTG_HOST->HCFG = regval;
                    }
                }
            }
        } else {
            /* Enable lost — freeze; do not write HPRT on a dead PHY. */
            dwc2_bus_quiesce_no_mmio(bus);
            bus->hcd.roothub.int_buffer[0] = (1 << 1);
            usbh_hub_thread_wakeup(&bus->hcd.roothub);
            return;
        }
    }

    /* Check for an overcurrent */
    if ((hprt0 & USB_OTG_HPRT_POCCHNG) == USB_OTG_HPRT_POCCHNG) {
        hprt0_dup |= USB_OTG_HPRT_POCCHNG;
        g_dwc2_hcd[bus->hcd.hcd_id].port_occ = 1;
    }

    if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        return;
    }
    /* Clear Port Interrupts */
    USB_OTG_HPRT = hprt0_dup;
}

void USBH_IRQHandler(uint8_t busid)
{
    uint32_t gint_status, chan_int;
    struct usbh_bus *bus;
    uint8_t disc;

    bus = &g_usbhost_bus[busid];
    /* Raw DISCINT first — do not depend on GINTMSK filtering. */
    if ((USB_OTG_GLB->GINTSTS & USB_OTG_GINTSTS_DISCINT) != 0U) {
        USB_OTG_GLB->GINTSTS = USB_OTG_GINTSTS_DISCINT;
        /* quiesce already sets port_csc before waking the hub. */
        dwc2_bus_quiesce_no_mmio(bus);
        return;
    }

    gint_status = dwc2_get_glb_intstatus(bus);
    if ((USB_OTG_GLB->GINTSTS & 0x1U) != USB_OTG_MODE_HOST) {
        return;
    }
    if (gint_status == 0) {
        return;
    }

    disc = (gint_status & USB_OTG_GINTSTS_DISCINT) ? 1U : 0U;

    /* DISCINT: freeze immediately — no HPRT/HC MMIO on a dying PHY. */
    if (disc) {
        USB_OTG_GLB->GINTSTS = USB_OTG_GINTSTS_DISCINT;
        dwc2_bus_quiesce_no_mmio(bus);
        g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
        return;
    }

    /* While gone: NEVER read/write HPRT (AHB wedge). Soft-wake hub only.
     * PENA recovery happens on the next intentional reset_port (clears gone
     * then enables NVIC) — not by probing HPRT in this ISR. */
    if (gint_status & USB_OTG_GINTSTS_HPRTINT) {
        if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
            bus->hcd.roothub.int_buffer[0] = (1 << 1);
            usbh_hub_thread_wakeup(&bus->hcd.roothub);
            return;
        }
        dwc2_port_irq_handler(bus);
        if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            return;
        }
    } else if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
        /* Must W1C HCINT or NVIC re-entry storms after any EnableIRQ. */
        if (gint_status & USB_OTG_GINTSTS_HCINT) {
            USB_OTG_GLB->GINTSTS = USB_OTG_GINTSTS_HCINT;
        }
        return;
    }

    if (gint_status & USB_OTG_GINTSTS_HCINT) {
        /* DISCINT may race in between the top check and HAINT — freeze. */
        if ((USB_OTG_GLB->GINTSTS & USB_OTG_GINTSTS_DISCINT) != 0U) {
            USB_OTG_GLB->GINTSTS = USB_OTG_GINTSTS_DISCINT;
            dwc2_bus_quiesce_no_mmio(bus);
            g_dwc2_hcd[bus->hcd.hcd_id].port_csc = 1;
            return;
        }
        chan_int = (USB_OTG_HOST->HAINT & USB_OTG_HOST->HAINTMSK) & 0xFFFFU;
        for (uint8_t i = 0U; i < g_dwc2_hcd[bus->hcd.hcd_id].hw_params.host_channels; i++) {
            if ((chan_int & (1UL << (i & 0xFU))) == 0U) {
                continue;
            }
            if (g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
                break;
            }
            /* Use EPDIR shadow — never read HCCHAR in IRQ dispatch. */
            if (g_dwc2_hcd[bus->hcd.hcd_id].chan_pool[i].ep_is_in) {
                dwc2_inchan_irq_handler(bus, i);
            } else {
                dwc2_outchan_irq_handler(bus, i);
            }
        }
        if (!g_dwc2_hcd[bus->hcd.hcd_id].port_gone) {
            USB_OTG_GLB->GINTSTS = USB_OTG_GINTSTS_HCINT;
        }
    }
}