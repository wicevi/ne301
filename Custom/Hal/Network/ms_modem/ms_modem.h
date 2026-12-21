#ifndef __MS_MODEM_H__
#define __MS_MODEM_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "ms_modem_at.h"

#define MODEM_RX_TASK_STACK_SIZE        (4096)                      // Task stack
/* Must stay BELOW wdg (osPriorityRealtime): USB AT submit completion holds
 * paths that previously left LAST_DIE=319 while WDG/CLI went silent — a
 * Realtime5 modem_rx can starve the watchdog dump entirely. */
#define MODEM_RX_TASK_PRIORITY          (osPriorityHigh)
#define MODEM_TX_TASK_STACK_SIZE        (4096)                      // Task stack
#define MODEM_TX_TASK_PRIORITY          (osPriorityRealtime4)       // Task priority
#define MODEM_POWER_OFF_DELAY_MS        (200)                       // Module power-off stabilization delay
#define MODEM_POWER_ON_DELAY_MS         (800)                      // Module power-on stabilization delay
#define MODEM_GPIO_READY_TIMEOUT_MS     (3000)                      // Module power-on GPIO ready timeout
#define MODEM_UART_SEND_MAX_TIME_MS     (1000)                      // Maximum wait time for sending data 1s
#define MODEM_UART_BAUDRATE             (921600U)                   // UART baud rate
#define MODEM_IS_ENABLE_NETWORK_READY   (1)                         // Enable network ready check
#define MODEM_IS_CHECK_NETWORK_TYPE     (0)                         // Enable network type check
#define MODEM_RF_VALUE_INVALID          (-32768)                    // Sentinel for unavailable RSRP/RSRQ/SINR

/// @brief MODEM state
typedef enum 
{
    MODEM_STATE_UNINIT = 0,
    MODEM_STATE_INIT,
    MODEM_STATE_PPP,
    MODEM_STATE_LINK_LOST,
    MODEM_STATE_MAX,
} modem_state_t;

/// @brief MODEM AT transport medium
typedef enum {
    MODEM_TRANSPORT_NONE = 0,
    MODEM_TRANSPORT_UART7,
    MODEM_TRANSPORT_USB_AT,
} modem_transport_t;

/// @brief Quectel/standard USB networking mode (AT+QCFG="usbnet")
typedef enum {
    MODEM_USBNET_UNKNOWN = 0,
    MODEM_USBNET_ECM = 1,
    MODEM_USBNET_MBIM = 2,
    MODEM_USBNET_RNDIS = 3,
    MODEM_USBNET_NCM = 5,
} modem_usbnet_mode_t;

/// @brief Modem asynchronous transport events
typedef enum {
    MODEM_EVENT_USB_CONNECTED = 1,
    MODEM_EVENT_USB_DISCONNECTED = 2,
} modem_event_t;

typedef void (*modem_event_cb_t)(modem_event_t event);

/// @brief MODEM OPERATOR
typedef enum {
    MODEM_OPERATOR_AUTO = 0,
    MODEM_OPERATOR_CHINA_MOBILE,
    MODEM_OPERATOR_CHINA_UNICOM,
    MODEM_OPERATOR_CHINA_TELECOM,
    MODEM_OPERATOR_AMERICAN_VERIZON,
    MODEM_OPERATOR_UNKNOWN,
} modem_operator_t;

#pragma pack(push, 1)
/// @brief MODEM device status information (MUST stay layout-identical to cellular_info_t)
typedef struct {
    int csq_value;                       // Signal strength value (0~31, 99: no signal)
    int ber_value;                       // Bit error rate value
    int csq_level;                       // Signal strength level (0~5)
    int rssi;                            // Received Signal Strength Indicator (dBm)
    char model_name[64];                 // Device model name
    char imei[32];                       // Device IMEI
    char imsi[32];                       // SIM card IMSI
    char iccid[32];                      // SIM card ICCID
    char sim_status[32];                 // SIM card status
    char operator[32];                   // Current network operator name
    char version[64];                    // Firmware version
    char plmn_id[8];                     // Current network PLMN ID
    char cell_id[32];                    // Current cell ID
    char lac[32];                        // Location/Tracking Area Code (LAC/TAC)
    char network_type[32];               // Network access technology (e.g. "NR5G-SA", "FDD LTE")
    char registration_status[64];        // Network registration status
    char manufacturer[32];               // Module manufacturer (AT+CGMI)
    char band[32];                       // Operating frequency band (e.g. "NR5G BAND 78", "LTE BAND 3")
    char duplex_mode[8];                 // Duplex mode ("FDD", "TDD", "-")
    char bandwidth[16];                  // Channel bandwidth (e.g. "100 MHz", "20 MHz", "-")
    char transport[16];                  // Active transport ("USB (NCM)", "USB (RNDIS)", "UART (PPP)")
    int32_t arfcn;                       // Channel number (NR-ARFCN / EARFCN), -1 if unavailable
    int32_t pci;                         // Physical Cell ID, -1 if unavailable
    int32_t rsrp;                        // RSRP in dBm, MODEM_RF_VALUE_INVALID if unavailable
    int32_t rsrq;                        // RSRQ in dB, MODEM_RF_VALUE_INVALID if unavailable
    int32_t sinr;                        // SINR in dB, MODEM_RF_VALUE_INVALID if unavailable
} modem_info_t;
/// @brief MODEM configuration parameters (MUST stay layout-identical to cellular_config_t)
typedef struct {
    char apn[32];                       // APN (Access Point Name)
    char user[64];                      // APN username
    char passwd[64];                    // APN password
    uint8_t apn_context_id;             // APN context ID (read only) (0: Auto, others: specified)
    uint8_t authentication;             // APN authentication
    uint8_t is_enable_roam;             // Enable roaming
    uint8_t isp_selected;               // ISP selected (0: Auto, 1: China Mobile, 2: China Unicom, 3: China Telecom, 4: American Verizon)
    char plmn[8];                       // Manual PLMN code (MCC+MNC, 5-6 digits); empty = auto COPS=0
    char pin[32];                       // SIM PIN
    char puk[32];                       // SIM PUK
    uint8_t ppp_context_id;             // PPP context ID (0: Auto, others: specified)
    char ppp_pre_at_cmds[8][64];       // PPP pre-AT command list (8 commands, 64 characters each)
} modem_config_t;
#pragma pack(pop)

typedef int (*modem_net_ppp_callback_t)(uint8_t *p_data, uint16_t len);

/** Auto-adaptive init: prefers USB AT if present, otherwise falls back to UART7. */
int modem_device_init(void);
/** Explicit UART7 AT init (standard serial cellular modules). */
int modem_device_init_uart(void);
/** Explicit USB virtual serial AT init (USB host stack must already be up). */
int modem_device_init_usb(uint32_t ready_timeout_ms);
int modem_device_deinit(void);
int modem_device_get_info(modem_info_t *info, uint8_t is_update_all);
int modem_device_set_config(const modem_config_t *config);
int modem_device_get_config(modem_config_t *config);
int modem_device_restart_network(void);
#if MODEM_IS_ENABLE_NETWORK_READY
int modem_device_wait_network_ready(uint32_t timeout_ms);
#endif
int modem_device_wait_sim_ready(uint32_t timeout_ms);
int modem_device_into_ppp(modem_net_ppp_callback_t recv_callback);
int modem_device_exit_ppp(uint8_t is_focre);
int modem_net_ppp_send(uint8_t *p_data, uint16_t len, uint32_t timeout);
int modem_device_get_usbnet_mode(modem_usbnet_mode_t *mode);
int modem_device_set_usbnet_mode(modem_usbnet_mode_t mode, uint8_t reboot_if_changed);
int modem_device_check_and_enable_ecm(void);
int modem_device_check_and_enable_rndis(void);
int modem_device_check_and_enable_ncm(void);
int modem_device_get_netdev_autodial(int cid, int *autodial_enabled, int *connected);
int modem_device_ensure_netdev_autodial(int cid);
int modem_device_send_at(const char *at_cmd, char *resp_buf, size_t resp_buf_size, uint32_t timeout_ms);
modem_state_t modem_device_get_state(void);
modem_transport_t modem_device_get_transport(void);
uint8_t modem_device_is_usb_transport(void);
uint8_t modem_device_at_requires_disconnect(void);
uint8_t modem_device_is_at_ready(void);
void modem_device_set_event_cb(modem_event_cb_t cb);
modem_operator_t modem_device_get_operator(void);

void modem_device_register(void);

#ifdef __cplusplus
}
#endif

#endif /* __MS_MODEM_H__ */
