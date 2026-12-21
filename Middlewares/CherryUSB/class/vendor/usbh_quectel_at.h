/*
 * USB Cellular Modem AT Port host driver (vendor bulk serial, option-style).
 * Supports known Quectel 4G/5G/RedCap VID/PID + AT interface mappings directly,
 * and falls back to auto-probing vendor 0xFF bulk-serial candidate interfaces
 * for new/unlisted modules (e.g. UNISOC-8360 RTOS 2c7c:1000).
 */
#ifndef USBH_QUECTEL_AT_H
#define USBH_QUECTEL_AT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USBH_QUECTEL_AT_DEVNAME "/dev/quectel_at"

bool usbh_quectel_at_is_ready(void);
/* For unlisted VID/PIDs with multiple vendor bulk-serial interfaces, probes
 * each candidate with "AT\r\n" and locks onto the first one replying "OK".
 * No-op (returns 0) if a known/selected AT interface is already active. */
int usbh_quectel_at_auto_select(void);
bool usbh_quectel_at_get_vid_pid(uint16_t *vid, uint16_t *pid);
uint8_t usbh_quectel_at_get_intf(void);
int usbh_quectel_at_write(const uint8_t *data, uint32_t len, uint32_t timeout_ms);
/* Blocking bulk-IN; returns bytes read (>0), 0 on empty/NAK, <0 on error. */
int usbh_quectel_at_read(uint8_t *buf, uint32_t buflen, uint32_t timeout_ms);

void usbh_quectel_at_run(void *priv);
void usbh_quectel_at_stop(void *priv);

#ifdef __cplusplus
}
#endif

#endif /* USBH_QUECTEL_AT_H */
