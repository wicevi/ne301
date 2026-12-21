/*
 * Copyright (c) 2024, sakumisu
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * NE301: adapted to local CherryUSB host APIs (same era as usbh_cdc_ecm).
 */
#ifndef USBH_CDC_NCM_H
#define USBH_CDC_NCM_H

#include "usb_cdc.h"

struct usbh_cdc_ncm {
    struct usbh_hubport *hport;
    struct usb_endpoint_descriptor *bulkin;
    struct usb_endpoint_descriptor *bulkout;
    struct usb_endpoint_descriptor *intin;
    struct usbh_urb bulkout_urb;
    struct usbh_urb bulkin_urb;
    struct usbh_urb intin_urb;

    uint8_t ctrl_intf;
    uint8_t data_intf;
    uint8_t minor;

    struct cdc_ncm_ntb_parameters ntb_param;
    uint16_t bulkout_sequence;
    uint16_t max_segment_size;

    uint8_t mac[6];
    bool connect_status;
    uint32_t speed[2];

    void *user_data;
};

#ifdef __cplusplus
extern "C" {
#endif

int usbh_cdc_ncm_get_connect_status(struct usbh_cdc_ncm *cdc_ncm_class);

void usbh_cdc_ncm_run(struct usbh_cdc_ncm *cdc_ncm_class);
void usbh_cdc_ncm_stop(struct usbh_cdc_ncm *cdc_ncm_class);
void usbh_cdc_ncm_rx_fault(int err);

uint8_t *usbh_cdc_ncm_get_eth_txbuf(void);
uint32_t usbh_cdc_ncm_tx_ntb_max(void);
uint8_t usbh_cdc_ncm_tx_max_datagrams(void);
int usbh_cdc_ncm_eth_output(uint32_t buflen);
/** Pack up to @p count ethernet frames into one NTB16 and bulk-OUT once. */
int usbh_cdc_ncm_eth_output_multi(const uint8_t *const *frames, const uint16_t *lens, uint8_t count);
void usbh_cdc_ncm_eth_input(uint8_t *buf, uint32_t buflen);
void usbh_cdc_ncm_rx_thread(CONFIG_USB_OSAL_THREAD_SET_ARGV);

#ifdef __cplusplus
}
#endif

#endif /* USBH_CDC_NCM_H */
