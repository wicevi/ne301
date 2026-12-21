#include <ctype.h>
#include <stdlib.h>
#include <strings.h>
#include "ms_modem.h"
#include "ms_modem_at.h"
#include "ms_modem_at_cmd.h"
#include "common_utils.h"
#include "cmsis_os2.h"
#include "Log/debug.h"
#include "Hal/mem.h"
#include "usart.h"
#include "pwr.h"
#include "usbh_quectel_at.h"
#include "usb_errno.h"

static volatile modem_transport_t modem_transport = MODEM_TRANSPORT_NONE;
static osThreadId_t modem_usb_rx_task_handle = NULL;
static volatile uint8_t modem_usb_rx_stop = 0;
static modem_event_cb_t s_modem_event_cb = NULL;

/// @brief UART related configuration
#define MODULE_DEAL_MAX_TIME_MS         (10)        // Maximum processing time for module
#define MODEM_NET_RECV_BUF_SIZE         (1536)      // Receive buffer size
#define MODEM_NET_RECV_BUF_NUM          (16)        // Number of receive buffers
#define MODEM_NET_RECV_QUEUE_NUM        (128)       // Number of receive queues
#define MODEM_NET_SEND_BUF_SIZE         (1536)      // Send buffer size
#define MODEM_NET_SEND_BUF_NUM          (0)         // Number of send buffers
/// @brief MODEM UART baud rate list
static const uint32_t modem_baud_rate_list[] = {115200, 230400, 460800, 921600};
/// @brief Send completion semaphore
static SemaphoreHandle_t u7_send_semphr = NULL;
/// @brief Receive buffer
static uint8_t modem_rbufs[MODEM_NET_RECV_BUF_NUM][MODEM_NET_RECV_BUF_SIZE] ALIGN_32 UNCACHED = {0};
/// @brief Receive buffer start pointer
#define MODEM_NET_RECV_BUF_START_PTR                &modem_rbufs[0][0]
/// @brief Receive buffer end pointer
#define MODEM_NET_RECV_BUF_END_PTR                  (&modem_rbufs[MODEM_NET_RECV_BUF_NUM - 1][MODEM_NET_RECV_BUF_SIZE - 1])
/// @brief Receive buffer max pointer
#define MODEM_NET_RECV_BUF_MAX_LOAD_PTR             (&modem_rbufs[MODEM_NET_RECV_BUF_NUM - 1][0])
/// @brief Receive buffer max length
#define MODEM_NET_RECV_BUF_MAX_LOAD_LEN             (MODEM_NET_RECV_BUF_SIZE * (MODEM_NET_RECV_BUF_NUM - 1))
/// @brief Receive buffer load length
static volatile uint32_t modem_rbuf_load_len UNCACHED = 0, modem_now_baudrate = 0;
/// @brief Receive data struct
typedef struct 
{
    uint8_t *buf;
    int len;
} ms_modem_rdata_t;
/// @brief Receive queue
static QueueHandle_t u7_recv_queue = NULL;
/// @brief Receive pointer lock
static SemaphoreHandle_t recv_mutex = NULL;
/// @brief Send lock
static SemaphoreHandle_t send_mutex = NULL;
/// @brief PPP receive callback function
static modem_net_ppp_callback_t ppp_recv_callback = NULL;
/// @brief Task handle
osThreadId_t modem_rx_task_handle = NULL, modem_tx_task_handle = NULL;
/// @brief Task stack size
static uint8_t modem_rx_tread_stack[MODEM_RX_TASK_STACK_SIZE] ALIGN_32 IN_PSRAM = {0};
/// @brief Task attributes
const osThreadAttr_t modemRxTask_attributes = {
    .name = "modemRxTask",
    .priority = MODEM_RX_TASK_PRIORITY,
    .stack_mem = modem_rx_tread_stack,
    .stack_size = sizeof(modem_rx_tread_stack),
};
/// @brief MODEM state
volatile modem_state_t modem_state = MODEM_STATE_UNINIT;
/// @brief MODEM AT handle
modem_at_handle_t modem_at_handle = {0};
/// @brief MODEM configuration parameters
modem_config_t g_modem_config = {0};

/// @brief Send completion interrupt function
void HAL_UART7_TxCpltCallback(UART_HandleTypeDef *huart)
{
    xSemaphoreGiveFromISR(u7_send_semphr, NULL);
}

static ms_modem_rdata_t isr_rdata UNCACHED = {0};
static uint8_t *isr_new_rbuf UNCACHED = NULL, *isr_old_rbuf UNCACHED = NULL;
void HAL_UART7_RxEventCallback(UART_HandleTypeDef *huart, uint16_t Size)
{
    if (huart->RxEventType == HAL_UART_RXEVENT_HT) return;

    isr_old_rbuf = huart->pRxBuffPtr;
    isr_new_rbuf = isr_old_rbuf + Size;
    if (isr_new_rbuf > MODEM_NET_RECV_BUF_MAX_LOAD_PTR) isr_new_rbuf = MODEM_NET_RECV_BUF_START_PTR;
    if (modem_rbuf_load_len < MODEM_NET_RECV_BUF_MAX_LOAD_LEN) {
        if (HAL_UARTEx_ReceiveToIdle_DMA(&huart7, isr_new_rbuf, MODEM_NET_RECV_BUF_SIZE) != HAL_OK) {
            isr_rdata.buf = isr_new_rbuf;
            isr_rdata.len = -1;
            xQueueSendFromISR(u7_recv_queue, &isr_rdata, NULL);
        } else modem_rbuf_load_len += Size;
    } else {
        printf("modem rbuf overflow\r\n");
        isr_rdata.buf = isr_new_rbuf;
        isr_rdata.len = -1;
        xQueueSendFromISR(u7_recv_queue, &isr_rdata, NULL);
    }
    isr_rdata.buf = isr_old_rbuf;
    isr_rdata.len = Size;
    xQueueSendFromISR(u7_recv_queue, &isr_rdata, NULL);
}

/// @brief Error interrupt function
void HAL_UART7_ErrorCallback(UART_HandleTypeDef *huart)
{
    isr_rdata.buf = huart->pRxBuffPtr;
    isr_rdata.len = -1;
    xQueueSendToFrontFromISR(u7_recv_queue, &isr_rdata, NULL);
}

void HAL_UART7_ReInit(uint32_t baudrate)
{
    if (huart7.gState != HAL_UART_STATE_RESET) {
        HAL_UART_Abort_IT(&huart7);
        HAL_UART_DeInit(&huart7);
    }
    MX_UART7_Init(baudrate);
    xSemaphoreTake(recv_mutex, portMAX_DELAY);
    modem_rbuf_load_len = 0;
    modem_now_baudrate = baudrate;
    xSemaphoreGive(recv_mutex);
}

int HAL_UART7_GPIO_IsReady(void)
{
    int ret = 0;
    GPIO_InitTypeDef GPIO_InitStruct = {0};

    __HAL_RCC_GPIOA_CLK_ENABLE();
    __HAL_RCC_GPIOG_CLK_ENABLE();
    /**UART7 GPIO Configuration
    PA15(JTDI)     ------> UART7_TX
    PG11     ------> UART7_RX
    */
    GPIO_InitStruct.Pin = GPIO_PIN_15;
    GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = GPIO_PULLDOWN;
    HAL_GPIO_Init(GPIOA, &GPIO_InitStruct);

    GPIO_InitStruct.Pin = GPIO_PIN_11;
    GPIO_InitStruct.Mode = GPIO_MODE_INPUT;
    GPIO_InitStruct.Pull = GPIO_PULLDOWN;
    HAL_GPIO_Init(GPIOG, &GPIO_InitStruct);

    osDelay(10);
    if (HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_15) == GPIO_PIN_SET || HAL_GPIO_ReadPin(GPIOG, GPIO_PIN_11) == GPIO_PIN_SET) {
        osDelay(10);
        if (HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_15) == GPIO_PIN_SET || HAL_GPIO_ReadPin(GPIOG, GPIO_PIN_11) == GPIO_PIN_SET) {
            ret = 1;
        }
    }
    HAL_GPIO_DeInit(GPIOA, GPIO_PIN_15);
    HAL_GPIO_DeInit(GPIOG, GPIO_PIN_11);
    return ret;
}

/// @brief Send data to MODEM
/// @param p_data Data
/// @param len Length
/// @param timeout Timeout duration
/// @return 0: Send timeout, -1: Send failed, length: Actual bytes sent
static int modem_net_uart_send(const uint8_t *p_data, uint16_t len, uint32_t timeout)
{
    int recode = 0;
    uint32_t start_tick = 0, now_tick = 0, diff_tick = 0;

    if (xSemaphoreTake(send_mutex, timeout) == pdFALSE) return 0;
    xSemaphoreTake(u7_send_semphr, 0);
    start_tick = HAL_GetTick();
    SCB_CleanDCache_by_Addr((uint32_t*)p_data, len);
    recode = HAL_UART_Transmit_DMA(&huart7, p_data, len);
    if (recode == HAL_OK) {
        if (xSemaphoreTake(u7_send_semphr, pdMS_TO_TICKS(timeout)) != pdPASS) {
            HAL_UART_AbortTransmit_IT(&huart7);
            xSemaphoreGive(send_mutex);
            MODEM_LOGE("U7 send timeout.");
            return -1;
        } else {
            do {
                now_tick = HAL_GetTick();
                diff_tick = (now_tick >= start_tick) ? (now_tick - start_tick) : (0xFFFFFFFFUL - start_tick + now_tick);
                if (diff_tick > timeout) {
                    HAL_UART_AbortTransmit_IT(&huart7);
                    xSemaphoreGive(send_mutex);
                    MODEM_LOGE("U7 state timeout.");
                    return -1;
                }
                osDelay(1);
            } while (huart7.gState != HAL_UART_STATE_READY);
        }
    } else {
        xSemaphoreGive(send_mutex);
        MODEM_LOGE("U7 send failed(err = %d)!", recode);
        return -1;
    }
    xSemaphoreGive(send_mutex);
    return len;
}

int modem_net_ppp_send(uint8_t *p_data, uint16_t len, uint32_t timeout)
{
    // MODEM_LOGD("PPP SEND: %d bytes.", len);
    return modem_net_uart_send(p_data, len, timeout);
}

static int modem_check_baud_rate(uint32_t baudrate, uint8_t is_need_ate0, uint32_t timeout_ms) 
{
    int ret = MODEM_OK;
    uint8_t is_ate1 = 0;

    HAL_UART7_ReInit(baudrate);
    ret = HAL_UARTEx_ReceiveToIdle_DMA(&huart7, MODEM_NET_RECV_BUF_START_PTR, MODEM_NET_RECV_BUF_SIZE);
    if (ret != HAL_OK) return MODEM_ERR_UART_FAILED;
    ret = modem_at_test(&modem_at_handle, (is_need_ate0 ? &is_ate1 : NULL), timeout_ms);
    if (ret == MODEM_OK) {
        if (is_ate1 || is_need_ate0) {
            ret = modem_at_cmd_exec(&modem_at_handle, &at_cmd_ate0);
            if (ret != MODEM_OK) ret = modem_at_test(&modem_at_handle, NULL, timeout_ms);
            if (ret == MODEM_OK) modem_at_set_echo_filter(&modem_at_handle, 1);
        }
    }
    return ret;
}

static int modem_get_baud_rate(void)
{
    int ret = MODEM_OK;

    for (int i = 0; i < sizeof(modem_baud_rate_list) / sizeof(modem_baud_rate_list[0]); i++) {
        ret = modem_check_baud_rate(modem_baud_rate_list[i], 1, 500);
        if (ret == MODEM_OK) return (int)modem_baud_rate_list[i];
    }
    
    return MODEM_ERR_UNKNOW;
}

static int modem_set_baud_rate(uint32_t baudrate)
{
    char at_cmd[32] = {0};

    snprintf(at_cmd, sizeof(at_cmd), "AT+IPR=%lu\r\n", baudrate);
    return modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 500);
}

static int modem_check_and_set_baud_rate(uint32_t baudrate)
{
    int ret = MODEM_OK;
    
    // First detect target baud rate
    ret = modem_check_baud_rate(baudrate, 1, 1000);
    if (ret == MODEM_OK) return ret;
    
    ret = modem_get_baud_rate();
    if (ret < 0) return ret;
    MODEM_LOGD("Current Modem Baudrate: %d.", ret);
    if (ret != baudrate) {
        MODEM_LOGD("Set Modem Baudrate to %lu.", baudrate);
        ret = modem_set_baud_rate(baudrate);
        if (ret != MODEM_OK) return ret;
        osDelay(500);
        ret = modem_check_baud_rate(baudrate, 0, 500);
        if (ret == MODEM_OK) modem_at_cmd_wait_ok(&modem_at_handle, "AT&W\r\n", 500);   // Save config
    } else ret = MODEM_OK;

    return ret;
}

/// @brief Task to process data received from MODEM
/// @param argument Task parameter
void modem_rx_task(void *argument)
{
#define MAX_ERROR_TIMES 50
    int recode = MODEM_OK, error_times = 0;
    ms_modem_rdata_t rdata = {0};

    while (1) {
        if (xQueueReceive(u7_recv_queue, &rdata, portMAX_DELAY) == pdPASS) {
            if (rdata.len > 0) {
                // MODEM_LOGD("U7_RECV: %d + %d / %lu.", rdata.len, rdata.align, modem_rbuf_load_len);
                xSemaphoreTake(recv_mutex, portMAX_DELAY);
                if (ppp_recv_callback != NULL) {
                    recode = ppp_recv_callback(rdata.buf, rdata.len);
                } else {
                    recode = modem_at_rx_deal_handler(&modem_at_handle, rdata.buf, rdata.len, MODULE_DEAL_MAX_TIME_MS);
                }
                if (modem_rbuf_load_len >= (rdata.len/* + rdata.align*/)) modem_rbuf_load_len -= (rdata.len/* + rdata.align*/);
                else modem_rbuf_load_len = 0;
                xSemaphoreGive(recv_mutex);
                if (recode != MODEM_OK) MODEM_LOGE("U7_RECV: %d, RECODE: %d.", rdata.len, recode);
                error_times = 0;
            } else if (huart7.ErrorCode != HAL_UART_ERROR_NONE) {
                // MODEM_LOGE("U7 ERROR, ErrorCode = 0x%lx.", huart7.ErrorCode);
                if (modem_rbuf_load_len >= MODEM_NET_RECV_BUF_MAX_LOAD_LEN) {
                    xQueueSend(u7_recv_queue, &rdata, MODULE_DEAL_MAX_TIME_MS);
                } else {
                    if (error_times < MAX_ERROR_TIMES) {
                        error_times++;
                        if (huart7.RxState != HAL_UART_STATE_READY || huart7.ReceptionType != HAL_UART_RECEPTION_STANDARD) {
                             recode = HAL_UART_AbortReceive_IT(&huart7);
                            if (recode != HAL_OK) MODEM_LOGE("U7 Stop Recv failed(recode = %d)!", recode);
                        }
                        recode = HAL_UARTEx_ReceiveToIdle_DMA(&huart7, rdata.buf, MODEM_NET_RECV_BUF_SIZE);
                        if (recode != HAL_OK) {
                            xQueueSendToFront(u7_recv_queue, &rdata, MODULE_DEAL_MAX_TIME_MS);
                        }
                    } else {
                        MODEM_LOGE("U7 ERROR too many times, reinit modem.");
                        while (xQueueReceive(u7_recv_queue, &rdata, 0) == pdPASS);
                        HAL_UART7_ReInit(modem_now_baudrate);
                        recode = HAL_UARTEx_ReceiveToIdle_DMA(&huart7, MODEM_NET_RECV_BUF_START_PTR, MODEM_NET_RECV_BUF_SIZE);
                        if (recode != HAL_OK) {
                            rdata.buf = MODEM_NET_RECV_BUF_START_PTR;
                            rdata.len = -1;
                            xQueueSendToFront(u7_recv_queue, &rdata, MODULE_DEAL_MAX_TIME_MS);
                            // MODEM_LOGE("U7 Start Recv failed(recode = %d)!", recode);
                        }
                        error_times = 0;
                    }
                }
            }
        }
    }
}

static void modem_copy_trimmed(char *dst, size_t dst_size, const char *src, uint8_t strip_quotes)
{
    const char *start;
    size_t len;

    if (dst == NULL || dst_size == 0) return;
    dst[0] = '\0';
    if (src == NULL) return;

    start = src;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n') {
        start++;
    }
    len = strlen(start);
    while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t' ||
                       start[len - 1] == '\r' || start[len - 1] == '\n')) {
        len--;
    }
    if (strip_quotes && len >= 2 && start[0] == '"' && start[len - 1] == '"') {
        start++;
        len -= 2;
    }
    if (len >= dst_size) {
        len = dst_size - 1;
    }
    if (len > 0) {
        memcpy(dst, start, len);
    }
    dst[len] = '\0';
}

static void modem_strip_prefix_copy(char *dst, size_t dst_size, const char *line, const char *prefix)
{
    const char *p = line;
    size_t plen;

    if (dst == NULL || dst_size == 0) return;
    dst[0] = '\0';
    if (line == NULL) return;

    while (*p == ' ' || *p == '\t') p++;
    if (prefix != NULL) {
        plen = strlen(prefix);
        if (strncmp(p, prefix, plen) == 0) {
            p += plen;
        }
    }
    modem_copy_trimmed(dst, dst_size, p, 1);
}

static int modem_split_csv(char *str, char *fields[], int max_fields)
{
    int count = 0;
    char *p = str;

    if (str == NULL || fields == NULL || max_fields <= 0) return 0;

    while (count < max_fields) {
        char *start = p;
        char *end;
        uint8_t in_quotes = 0;

        while (*p != '\0') {
            if (*p == '"') {
                in_quotes = !in_quotes;
            } else if (*p == ',' && !in_quotes) {
                break;
            }
            p++;
        }

        end = p;
        if (*p == ',') {
            *p = '\0';
            p++;
        }

        while (start < end && (*start == ' ' || *start == '\t')) start++;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
            end--;
        }
        if ((end - start) >= 2 && start[0] == '"' && end[-1] == '"') {
            start++;
            end--;
        }
        *end = '\0';
        fields[count++] = start;

        if (*p == '\0' && end == p) {
            break;
        }
        if (end < p && *p == '\0') {
            /* Trailing comma yielded a final empty field */
            if (count < max_fields) {
                fields[count++] = p;
            }
            break;
        }
    }
    return count;
}

static uint8_t modem_parse_int_field(const char *s, int32_t *out)
{
    char *endptr = NULL;
    long val;

    if (s == NULL || out == NULL || s[0] == '\0' || strcmp(s, "-") == 0) {
        return 0;
    }
    val = strtol(s, &endptr, 10);
    if (endptr == s || *endptr != '\0') {
        return 0;
    }
    *out = (int32_t)val;
    return 1;
}

static uint8_t modem_rsp_has_ok(char **rsp_bufs, int count)
{
    if (rsp_bufs == NULL || count <= 0) return 0;
    for (int i = count - 1; i >= 0; i--) {
        if (rsp_bufs[i] != NULL && strstr(rsp_bufs[i], "OK") != NULL) {
            return 1;
        }
    }
    return 0;
}

static const char *modem_find_data_line(char **rsp_bufs, int count, const char *prefix)
{
    if (rsp_bufs == NULL || count <= 0) return NULL;
    for (int i = 0; i < count; i++) {
        if (rsp_bufs[i] == NULL || rsp_bufs[i][0] == '\0') continue;
        if (strcmp(rsp_bufs[i], "OK") == 0 || strcmp(rsp_bufs[i], "ERROR") == 0 ||
            strncmp(rsp_bufs[i], "+CME ERROR:", 11) == 0 || strncmp(rsp_bufs[i], "+CMS ERROR:", 11) == 0) {
            continue;
        }
        if (prefix == NULL || strstr(rsp_bufs[i], prefix) != NULL) {
            return rsp_bufs[i];
        }
    }
    return NULL;
}

static void modem_format_lte_bw(const char *field, char *out, size_t out_size)
{
    int32_t code = -1;
    static const char *const bw_table[] = {
        "1.4 MHz", "3 MHz", "5 MHz", "10 MHz", "15 MHz", "20 MHz"
    };
    if (!modem_parse_int_field(field, &code) || code < 0) return;
    if (code < (int32_t)(sizeof(bw_table) / sizeof(bw_table[0]))) {
        snprintf(out, out_size, "%s", bw_table[code]);
    } else if (code == 10 || code == 15 || code == 20) {
        snprintf(out, out_size, "%ld MHz", (long)code);
    }
}

static void modem_format_nr_bw(const char *field, char *out, size_t out_size)
{
    int32_t code = -1;
    static const uint16_t nr_bw_mhz[] = {
        5, 10, 15, 20, 25, 30, 40, 50, 60, 70, 80, 90, 100, 200, 400
    };
    if (!modem_parse_int_field(field, &code) || code < 0) return;
    if (code < (int32_t)(sizeof(nr_bw_mhz) / sizeof(nr_bw_mhz[0]))) {
        snprintf(out, out_size, "%u MHz", (unsigned)nr_bw_mhz[code]);
    } else if (code >= 20 && code <= 400) {
        snprintf(out, out_size, "%ld MHz", (long)code);
    }
}

static const char *modem_act_to_network_type(int act)
{
    switch (act) {
        case 0: return "GSM";
        case 1: return "GSM Compact";
        case 2: return "UTRAN (3G)";
        case 3: return "EDGE";
        case 4: return "HSDPA";
        case 5: return "HSUPA";
        case 6: return "HSPA";
        case 7: return "LTE";
        case 10: return "LTE (5GCN)";
        case 11: return "NR5G-SA";
        case 12: return "NG-RAN";
        case 13: return "NR5G-NSA";
        default: return NULL;
    }
}

int modem_device_init_uart(void)
{
    int ret = MODEM_OK;
    uint32_t timeout_ms = 0;
    if (modem_state == MODEM_STATE_INIT || modem_state == MODEM_STATE_PPP) {
        return MODEM_ERR_INVALID_STATE;
    }
    if (modem_state == MODEM_STATE_LINK_LOST) {
        modem_device_deinit();
    }
    
    SCB_InvalidateDCache_by_Addr(MODEM_NET_RECV_BUF_START_PTR, MODEM_NET_RECV_BUF_SIZE * MODEM_NET_RECV_BUF_NUM);
    pwr_manager_release(pwr_manager_get_handle(PWR_CAT1_NAME));
    osDelay(MODEM_POWER_OFF_DELAY_MS);
    pwr_manager_acquire(pwr_manager_get_handle(PWR_CAT1_NAME));
    osDelay(MODEM_POWER_ON_DELAY_MS);

    do {
        osDelay(100);
        timeout_ms += 100;
        if (HAL_UART7_GPIO_IsReady() == 1) break;
    } while (timeout_ms < MODEM_GPIO_READY_TIMEOUT_MS);

    if (HAL_UART7_GPIO_IsReady() == 0) {
        MODEM_LOGE("UART7 GPIO not ready!");
        pwr_manager_release(pwr_manager_get_handle(PWR_CAT1_NAME));
        return MODEM_ERR_HW_NOT_CNT;
    }

    ret = modem_at_init(&modem_at_handle, modem_net_uart_send);
    if (ret != MODEM_OK) goto modem_device_init_failed;

    u7_recv_queue = xQueueCreate(MODEM_NET_RECV_QUEUE_NUM, sizeof(ms_modem_rdata_t));
    if (u7_recv_queue == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_failed;
    }

    u7_send_semphr = xSemaphoreCreateBinary();
    if (u7_send_semphr == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_failed;
    }

    recv_mutex = xSemaphoreCreateMutex();
    if (recv_mutex == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_failed;
    }

    send_mutex = xSemaphoreCreateMutex();
    if (send_mutex == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_failed;
    }

    modem_rx_task_handle = osThreadNew(modem_rx_task, NULL, &modemRxTask_attributes);
    if (modem_rx_task_handle == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_failed;
    }

    // CHECK AND SET BAUD RATE
    ret = modem_check_and_set_baud_rate(MODEM_UART_BAUDRATE);
    if (ret != MODEM_OK) goto modem_device_init_failed;

    modem_transport = MODEM_TRANSPORT_UART7;
    modem_state = MODEM_STATE_INIT;
modem_device_init_failed:
    if (ret != MODEM_OK) {
        MODEM_LOGE("modem UART init failed(ret = %d)!", ret);
        modem_device_deinit();
    }
    return ret;
}

int modem_device_init(void)
{
    /* USB cellular AT port takes priority over UART7 when enumerated. */
    if (usbh_quectel_at_is_ready()) {
        int ret = modem_device_init_usb(1500);
        if (ret == MODEM_OK) {
            return MODEM_OK;
        }
        MODEM_LOGE("USB AT init failed(ret = %d), falling back to UART7", ret);
    }
    return modem_device_init_uart();
}

int modem_device_deinit(void)
{
    modem_transport_t was = modem_transport;

    if (modem_state == MODEM_STATE_PPP) {
        modem_device_exit_ppp(1);
    }

    modem_usb_rx_stop = 1;
    modem_state = MODEM_STATE_UNINIT;
    modem_transport = MODEM_TRANSPORT_NONE;

    if (modem_usb_rx_task_handle != NULL) {
        uint32_t waited = 0;
        while (modem_usb_rx_task_handle != NULL && waited < 400) {
            osDelay(10);
            waited += 10;
        }
        if (modem_usb_rx_task_handle != NULL) {
            osThreadTerminate(modem_usb_rx_task_handle);
            modem_usb_rx_task_handle = NULL;
        }
    }

    if (recv_mutex != NULL) xSemaphoreTake(recv_mutex, pdMS_TO_TICKS(1000));
    if (send_mutex != NULL) xSemaphoreTake(send_mutex, pdMS_TO_TICKS(1000));

    if (was == MODEM_TRANSPORT_UART7) {
        pwr_manager_release(pwr_manager_get_handle(PWR_CAT1_NAME));
    }

    if (modem_rx_task_handle != NULL) {
        osThreadTerminate(modem_rx_task_handle);
        modem_rx_task_handle = NULL;
    }

    if (was == MODEM_TRANSPORT_UART7) {
        HAL_UART_AbortReceive_IT(&huart7);
        HAL_UART_AbortTransmit_IT(&huart7);
        HAL_UART_DeInit(&huart7);
    }

    modem_at_deinit(&modem_at_handle);

    if (u7_send_semphr != NULL) {
        vSemaphoreDelete(u7_send_semphr);
        u7_send_semphr = NULL;
    }
    if (u7_recv_queue != NULL) {
        vQueueDelete(u7_recv_queue);
        u7_recv_queue = NULL;
    }
    if (recv_mutex != NULL) {
        vSemaphoreDelete(recv_mutex);
        recv_mutex = NULL;
    }
    if (send_mutex != NULL) {
        vSemaphoreDelete(send_mutex);
        send_mutex = NULL;
    }

    return MODEM_OK;
}

static void modem_device_free_rsp_bufs(char **rsp_bufs, size_t num)
{
    if (rsp_bufs == NULL) return;
    for (int i = 0; i < num; i++) {
        if (rsp_bufs[i] != NULL) hal_mem_free(rsp_bufs[i]);
    }
    hal_mem_free(rsp_bufs);
}

static char **modem_device_malloc_rsp_bufs(size_t num)
{
    char **rsp_bufs = NULL;

    if (num == 0) return NULL;
    rsp_bufs = (char **)hal_mem_alloc_large(num * sizeof(char *));
    if (rsp_bufs == NULL) return NULL;

    for (size_t i = 0; i < num; i++) {
        rsp_bufs[i] = (char *)hal_mem_alloc_large(MODEM_AT_RSP_LEN_MAXIMUM);
        if (rsp_bufs[i] == NULL) {
            modem_device_free_rsp_bufs(rsp_bufs, i);
            return NULL;
        }
        memset(rsp_bufs[i], 0, MODEM_AT_RSP_LEN_MAXIMUM);
    }

    return rsp_bufs;
}

int modem_device_wait_sim_ready(uint32_t timeout_ms)
{
    char **rsp_bufs = NULL;
    char cmd_buf[MODEM_AT_CMD_LEN_MAXIMUM] = {0};
    int ret = MODEM_OK;
    uint32_t start_time = 0, end_time = 0, diff_time = 0, no_sim_times = 0;

    start_time = osKernelGetTickCount();
    rsp_bufs = modem_device_malloc_rsp_bufs(2);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;
    do {
        end_time = osKernelGetTickCount();
        diff_time = (end_time >= start_time) ? (end_time - start_time) : (UINT32_MAX - start_time + end_time);

        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CPIN?\r\n", rsp_bufs, 2, 500);
        if (ret == MODEM_ERR_HW_NOT_CNT) {
            modem_device_free_rsp_bufs(rsp_bufs, 2);
            return MODEM_ERR_HW_NOT_CNT;
        }
        if (ret == 2) {
            if (strstr(rsp_bufs[0], "READY") != NULL) {
                modem_device_free_rsp_bufs(rsp_bufs, 2);
                return MODEM_OK;
            } else if (strstr(rsp_bufs[0], "SIM PIN") != NULL) {
                snprintf(cmd_buf, sizeof(cmd_buf), "AT+CPIN=%s\r\n", g_modem_config.pin);
                ret = modem_at_cmd_wait_ok(&modem_at_handle, cmd_buf, 5000);
                if (ret != MODEM_OK) {
                    modem_device_free_rsp_bufs(rsp_bufs, 2);
                    return ret;
                }
            } else if (strstr(rsp_bufs[0], "SIM PUK") != NULL) {
                snprintf(cmd_buf, sizeof(cmd_buf), "AT+CPIN=\"%s\",\"%s\"\r\n", g_modem_config.puk, g_modem_config.pin);
                ret = modem_at_cmd_wait_ok(&modem_at_handle, cmd_buf, 5000);
                if (ret != MODEM_OK) {
                    modem_device_free_rsp_bufs(rsp_bufs, 2);
                    return ret;
                }
            }
        } else if (ret == 1 && strstr(rsp_bufs[0], "+CME ERROR: 10") != NULL && (++no_sim_times > 10)) {
            modem_device_free_rsp_bufs(rsp_bufs, 2);
            return MODEM_ERR_INVALID_STATE;
        }
        osDelay(100);
    } while (diff_time < timeout_ms);

    modem_device_free_rsp_bufs(rsp_bufs, 2);
    return MODEM_ERR_TIMEOUT;
}

modem_operator_t modem_device_get_operator(void)
{
    char **rsp_bufs = NULL;
    char *value_ptr = NULL;
    char *value_ptr2 = NULL;
    char plmn_str[8] = {0};
    char operator_str[32] = {0};
    int ret = MODEM_OK;
    modem_operator_t op = MODEM_OPERATOR_UNKNOWN;
    size_t len = 0;

    /* 0. If user has set a manual PLMN, determine operator directly from it */
    if (g_modem_config.plmn[0] != '\0') {
        len = strlen(g_modem_config.plmn);
        if (len >= 5 && len <= 6) {
            if (len == 6) {
                if (strncmp(g_modem_config.plmn, "310004", 6) == 0 ||
                    strncmp(g_modem_config.plmn, "311480", 6) == 0 ||
                    strncmp(g_modem_config.plmn, "311270", 6) == 0 ||
                    strncmp(g_modem_config.plmn, "311271", 6) == 0 ||
                    strncmp(g_modem_config.plmn, "311272", 6) == 0) {
                    return MODEM_OPERATOR_AMERICAN_VERIZON;
                }
            }
            if (strncmp(g_modem_config.plmn, "46000", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46002", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46007", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46008", 5) == 0) {
                return MODEM_OPERATOR_CHINA_MOBILE;
            }
            if (strncmp(g_modem_config.plmn, "46001", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46006", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46009", 5) == 0) {
                return MODEM_OPERATOR_CHINA_UNICOM;
            }
            if (strncmp(g_modem_config.plmn, "46003", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46005", 5) == 0 ||
                strncmp(g_modem_config.plmn, "46011", 5) == 0) {
                return MODEM_OPERATOR_CHINA_TELECOM;
            }
        }
        /* PLMN set but unrecognized — still return UNKNOWN so caller falls through */
        return MODEM_OPERATOR_UNKNOWN;
    }

    /* 1. Prefer AT+CIMI to read IMSI and use the first 5/6 digits (MCC+MNC) to determine the operator */
    rsp_bufs = modem_device_malloc_rsp_bufs(2);
    if (rsp_bufs != NULL) {
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CIMI\r\n", rsp_bufs, 2, 2000);
        if (ret == 2 && strstr(rsp_bufs[1], "OK") != NULL) {
            len = strlen(rsp_bufs[0]);
            if (len >= 5) {
                /* First try to match the first 6 digits for Verizon and other 3‑digit MNCs (for example 311480, 310004) */
                if (len >= 6) {
                    memcpy(plmn_str, rsp_bufs[0], 6);
                    plmn_str[6] = '\0';
                    if (strncmp(plmn_str, "310004", 6) == 0 ||
                        strncmp(plmn_str, "311480", 6) == 0 ||
                        strncmp(plmn_str, "311270", 6) == 0 ||
                        strncmp(plmn_str, "311271", 6) == 0 ||
                        strncmp(plmn_str, "311272", 6) == 0) {
                        op = MODEM_OPERATOR_AMERICAN_VERIZON;
                    }
                }

                /* If the operator is still unknown, use the first 5 digits to match Chinese operators by MCC+MNC (for example 46000, 46002) */
                if (op == MODEM_OPERATOR_UNKNOWN) {
                    memcpy(plmn_str, rsp_bufs[0], 5);
                    plmn_str[5] = '\0';
                    if (strncmp(plmn_str, "46000", 5) == 0 ||
                        strncmp(plmn_str, "46002", 5) == 0 ||
                        strncmp(plmn_str, "46007", 5) == 0 ||
                        strncmp(plmn_str, "46008", 5) == 0) {
                        op = MODEM_OPERATOR_CHINA_MOBILE;
                    } else if (strncmp(plmn_str, "46001", 5) == 0 ||
                               strncmp(plmn_str, "46006", 5) == 0 ||
                               strncmp(plmn_str, "46009", 5) == 0) {
                        op = MODEM_OPERATOR_CHINA_UNICOM;
                    } else if (strncmp(plmn_str, "46003", 5) == 0 ||
                               strncmp(plmn_str, "46005", 5) == 0 ||
                               strncmp(plmn_str, "46011", 5) == 0) {
                        op = MODEM_OPERATOR_CHINA_TELECOM;
                    }
                }

                if (op != MODEM_OPERATOR_UNKNOWN) {
                    modem_device_free_rsp_bufs(rsp_bufs, 2);
                    return op;
                }
            }
        }
        modem_device_free_rsp_bufs(rsp_bufs, 2);
        rsp_bufs = NULL;
    }

    /* 2. Fallback to AT+COPS? and determine the operator by PLMN or operator name */
    rsp_bufs = modem_device_malloc_rsp_bufs(2);
    if (rsp_bufs == NULL) return MODEM_OPERATOR_UNKNOWN;

    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+COPS?\r\n", rsp_bufs, 2, 5000);
    if (ret != 2 || strstr(rsp_bufs[1], "OK") == NULL) {
        modem_device_free_rsp_bufs(rsp_bufs, 2);
        return MODEM_OPERATOR_UNKNOWN;
    }

    value_ptr = strstr(rsp_bufs[0], ",\"");
    if (value_ptr == NULL) {
        modem_device_free_rsp_bufs(rsp_bufs, 2);
        return MODEM_OPERATOR_UNKNOWN;
    }
    value_ptr2 = strstr(value_ptr + 2, "\",");
    if (value_ptr2 == NULL) {
        modem_device_free_rsp_bufs(rsp_bufs, 2);
        return MODEM_OPERATOR_UNKNOWN;
    }

    len = (size_t)((uint32_t)value_ptr2 - (uint32_t)value_ptr - 2);
    if (len >= sizeof(operator_str)) len = sizeof(operator_str) - 1;
    memcpy(operator_str, value_ptr + 2, len);
    operator_str[len] = '\0';

    modem_device_free_rsp_bufs(rsp_bufs, 2);

    /* 2.1 If the PLMN is numeric (for example "46000", "311480"), map it again by MCC/MNC using string comparison */
    if (len >= 5 && len <= 6) {
        if (len == 6) {
            /* First check whether it is Verizon or other operators that use a 3‑digit MNC */
            if (strncmp(operator_str, "310004", 6) == 0 ||
                strncmp(operator_str, "311480", 6) == 0 ||
                strncmp(operator_str, "311270", 6) == 0 ||
                strncmp(operator_str, "311271", 6) == 0 ||
                strncmp(operator_str, "311272", 6) == 0) {
                return MODEM_OPERATOR_AMERICAN_VERIZON;
            }
        }

        /* Match the first 5 digits against the known Chinese operator list */
        if (strncmp(operator_str, "46000", 5) == 0 ||
            strncmp(operator_str, "46002", 5) == 0 ||
            strncmp(operator_str, "46007", 5) == 0 ||
            strncmp(operator_str, "46008", 5) == 0) {
            return MODEM_OPERATOR_CHINA_MOBILE;
        }
        if (strncmp(operator_str, "46001", 5) == 0 ||
            strncmp(operator_str, "46006", 5) == 0 ||
            strncmp(operator_str, "46009", 5) == 0) {
            return MODEM_OPERATOR_CHINA_UNICOM;
        }
        if (strncmp(operator_str, "46003", 5) == 0 ||
            strncmp(operator_str, "46005", 5) == 0 ||
            strncmp(operator_str, "46011", 5) == 0) {
            return MODEM_OPERATOR_CHINA_TELECOM;
        }

        /* If it has 6 digits but the first 5 digits do not match any Chinese operator, fall back to check Verizon again */
        if (len == 6 &&
            (strncmp(operator_str, "310004", 6) == 0 ||
             strncmp(operator_str, "311480", 6) == 0 ||
             strncmp(operator_str, "311270", 6) == 0 ||
             strncmp(operator_str, "311271", 6) == 0 ||
             strncmp(operator_str, "311272", 6) == 0)) {
            return MODEM_OPERATOR_AMERICAN_VERIZON;
        }
    }

    /* 2.2 Match by operator name (long or short name returned by COPS mode 0) */
    if (strstr(operator_str, "China Mobile") != NULL || strstr(operator_str, "CMCC") != NULL ||
        strstr(operator_str, "CHN-CMCC") != NULL || strstr(operator_str, "CHN-MOBILE") != NULL) {
        return MODEM_OPERATOR_CHINA_MOBILE;
    }
    if (strstr(operator_str, "China Unicom") != NULL || strstr(operator_str, "UNICOM") != NULL ||
        strstr(operator_str, "CHN-UNICOM") != NULL || strstr(operator_str, "CHN-CU") != NULL) {
        return MODEM_OPERATOR_CHINA_UNICOM;
    }
    if (strstr(operator_str, "China Telecom") != NULL || strstr(operator_str, "CTCC") != NULL ||
        strstr(operator_str, "CHN-CT") != NULL || strstr(operator_str, "CHN-TELECOM") != NULL) {
        return MODEM_OPERATOR_CHINA_TELECOM;
    }
    if (strstr(operator_str, "Verizon") != NULL) {
        return MODEM_OPERATOR_AMERICAN_VERIZON;
    }

    return MODEM_OPERATOR_UNKNOWN;
}

static int modem_query_reg_cmd(const char *set_cmd, const char *qry_cmd, const char *prefix,
                               int *stat, char *tac, size_t tac_sz, char *ci, size_t ci_sz, int *act)
{
    int ret, result = 0;
    char **rsp_bufs = NULL;
    const char *line = NULL;
    char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
    char *colon = NULL;
    char *fields[8] = {0};
    int nf = 0;
    int32_t v = 0;

    if ((tac != NULL || ci != NULL || act != NULL) && set_cmd != NULL) {
        (void)modem_at_cmd_wait_ok(&modem_at_handle, set_cmd, 400);
    }

    rsp_bufs = modem_device_malloc_rsp_bufs(4);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;

    ret = modem_at_cmd_wait_rsp(&modem_at_handle, qry_cmd, rsp_bufs, 4, 500);
    if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
        modem_device_free_rsp_bufs(rsp_bufs, 4);
        return (ret < 0) ? ret : MODEM_ERR_FAILED;
    }

    line = modem_find_data_line(rsp_bufs, ret, prefix);
    if (line != NULL) {
        colon = strchr(line, ':');
        if (colon != NULL) {
            modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
            nf = modem_split_csv(line_copy, fields, 8);
            if (nf >= 2 && modem_parse_int_field(fields[1], &v)) {
                if (stat != NULL) *stat = (int)v;
                result++;
            }
            if (nf >= 3 && tac != NULL && tac_sz > 0 && fields[2][0] != '\0') {
                modem_copy_trimmed(tac, tac_sz, fields[2], 1);
                result++;
            }
            if (nf >= 4 && ci != NULL && ci_sz > 0 && fields[3][0] != '\0') {
                modem_copy_trimmed(ci, ci_sz, fields[3], 1);
                result++;
            }
            if (nf >= 5 && act != NULL && modem_parse_int_field(fields[4], &v)) {
                *act = (int)v;
                result++;
            }
        }
    }

    modem_device_free_rsp_bufs(rsp_bufs, 4);
    return result;
}

static int modem_device_get_network_status_ex(int *stat, char *tac, size_t tac_sz, char *ci, size_t ci_sz, int *act)
{
    static const struct {
        const char *set_cmd;
        const char *qry_cmd;
        const char *prefix;
    } reg_cmds[] = {
        {"AT+C5GREG=2\r\n", "AT+C5GREG?\r\n", "+C5GREG:"}, /* 5G NR-SA */
        {"AT+CEREG=2\r\n",  "AT+CEREG?\r\n",  "+CEREG:"},  /* 4G LTE / EN-DC */
        {"AT+CGREG=2\r\n",  "AT+CGREG?\r\n",  "+CGREG:"},  /* 2G/3G PS */
        {"AT+CREG=2\r\n",   "AT+CREG?\r\n",   "+CREG:"},   /* 2G/3G CS fallback */
    };
    int best_res = 0;
    int best_stat = -1;
    int best_act = -1;
    char best_tac[32] = {0};
    char best_ci[32] = {0};

    for (size_t i = 0; i < sizeof(reg_cmds) / sizeof(reg_cmds[0]); i++) {
        int cur_stat = -1;
        int cur_act = -1;
        char cur_tac[32] = {0};
        char cur_ci[32] = {0};
        int r = modem_query_reg_cmd(reg_cmds[i].set_cmd, reg_cmds[i].qry_cmd, reg_cmds[i].prefix,
                                    &cur_stat,
                                    tac ? cur_tac : NULL, sizeof(cur_tac),
                                    ci ? cur_ci : NULL, sizeof(cur_ci),
                                    act ? &cur_act : NULL);
        if (r == MODEM_ERR_HW_NOT_CNT) {
            return r;
        }
        if (r >= 1) {
            if (cur_stat == 1 || cur_stat == 5) {
                if (stat) *stat = cur_stat;
                if (tac && tac_sz > 0 && cur_tac[0] != '\0') modem_copy_trimmed(tac, tac_sz, cur_tac, 0);
                if (ci && ci_sz > 0 && cur_ci[0] != '\0') modem_copy_trimmed(ci, ci_sz, cur_ci, 0);
                if (act && cur_act >= 0) *act = cur_act;
                return r;
            }
            if (best_res == 0 || (best_stat == 0 && cur_stat == 2)) {
                best_res = r;
                best_stat = cur_stat;
                best_act = cur_act;
                strncpy(best_tac, cur_tac, sizeof(best_tac) - 1);
                strncpy(best_ci, cur_ci, sizeof(best_ci) - 1);
            }
        }
    }

    if (best_res >= 1) {
        if (stat) *stat = best_stat;
        if (tac && tac_sz > 0 && best_tac[0] != '\0') modem_copy_trimmed(tac, tac_sz, best_tac, 0);
        if (ci && ci_sz > 0 && best_ci[0] != '\0') modem_copy_trimmed(ci, ci_sz, best_ci, 0);
        if (act && best_act >= 0) *act = best_act;
    }
    return best_res;
}

int modem_device_get_network_status(int *stat, char *tac, char *ci, int *act)
{
    return modem_device_get_network_status_ex(stat, tac, tac ? 32 : 0, ci, ci ? 32 : 0, act);
}

static int modem_device_activate_network(void)
{
    int ret = MODEM_OK, context_id = 1;
    char at_cmd[MODEM_AT_CMD_LEN_MAXIMUM] = {0};
#if MODEM_IS_CHECK_NETWORK_TYPE
    char **rsp_bufs = NULL;
    char *value_ptr = NULL;
#endif
    modem_operator_t operator = MODEM_OPERATOR_UNKNOWN;

    // Configure Modem Network (treat invalid/unknown as AUTO so we auto-detect)
    if (g_modem_config.isp_selected >= MODEM_OPERATOR_UNKNOWN) {
        operator = MODEM_OPERATOR_AUTO;
    } else {
        operator = (modem_operator_t)g_modem_config.isp_selected;
    }
    if (operator == MODEM_OPERATOR_AUTO) operator = modem_device_get_operator();

    if (operator == MODEM_OPERATOR_AMERICAN_VERIZON) {
        if (g_modem_config.apn_context_id != 1) {
            // Deactivate PDP context
            modem_at_cmd_wait_ok(&modem_at_handle, "AT+QIDEACT=1\r\n", 3000);
            // Clear PDP context
            ret = modem_at_cmd_wait_ok(&modem_at_handle, "AT+QICSGP=1,3,\"\",\"\",\"\",0\r\n", 500);
            if (ret != MODEM_OK) MODEM_LOGE("Unset Default PDP context 1 failed(ret = %d)!", ret);
        }
        g_modem_config.ppp_context_id = 3;
        context_id = 3;
    } else if (g_modem_config.ppp_context_id > 0) {
        context_id = g_modem_config.ppp_context_id;
    } else {
        context_id = 1;
    }

    // unset default PDP context
    if (g_modem_config.apn_context_id > 0 && g_modem_config.apn_context_id != context_id) {
        // Deactivate PDP context
        snprintf(at_cmd, sizeof(at_cmd), "AT+QIDEACT=%d\r\n", g_modem_config.apn_context_id);
        modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 3000);
        // Clear PDP context
        snprintf(at_cmd, sizeof(at_cmd), "AT+QICSGP=%d,3,\"\",\"\",\"\",0\r\n", g_modem_config.apn_context_id);
        ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 500);
        if (ret != MODEM_OK) MODEM_LOGE("Unset Default PDP context %d failed(ret = %d)!", g_modem_config.apn_context_id, ret);
    }

    // Deactivate PDP context
    snprintf(at_cmd, sizeof(at_cmd), "AT+QIDEACT=%d\r\n", context_id);
    modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 3000);
    // Default PDP context
    snprintf(at_cmd, sizeof(at_cmd), "AT+QICSGP=%d,3,\"%s\",\"%s\",\"%s\",%d\r\n", context_id, g_modem_config.apn, g_modem_config.user, g_modem_config.passwd, g_modem_config.authentication);
    ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 500);
    if (ret != MODEM_OK) return ret;
    g_modem_config.apn_context_id = context_id;

    // Send pre-AT commands
    for (int i = 0; i < sizeof(g_modem_config.ppp_pre_at_cmds) / sizeof(g_modem_config.ppp_pre_at_cmds[0]); i++) {
        if (g_modem_config.ppp_pre_at_cmds[i][0] != 0) {
            ret = modem_at_cmd_wait_ok(&modem_at_handle, g_modem_config.ppp_pre_at_cmds[i], 3000);
            if (ret != MODEM_OK) MODEM_LOGE("Send Pre-AT command %d: %s failed(ret = %d)!", i, g_modem_config.ppp_pre_at_cmds[i], ret);
        }
    }

    // Activate Modem Network
#if MODEM_IS_CHECK_NETWORK_TYPE
    rsp_bufs = modem_device_malloc_rsp_bufs(2);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+COPS?\r\n", rsp_bufs, 2, 5000);
    if (ret == 2 && strstr(rsp_bufs[1], "OK") != NULL) {
        if (strstr(rsp_bufs[0], "+COPS:") != NULL) {
            value_ptr = strstr(rsp_bufs[0], "\",");
            if (value_ptr != NULL) {
                value_ptr += 2;
                MODEM_LOGD("Network type: %c.", *value_ptr);
                if (*value_ptr != '1' && *value_ptr != '7') {
                    // Not 4G network, need to activate network
#endif
                    snprintf(at_cmd, sizeof(at_cmd), "AT+CGACT=1,%d\r\n", context_id);
                    ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 10000);
                    if (ret != MODEM_OK) MODEM_LOGE("Activate Network failed(ret = %d)!", ret);
#if MODEM_IS_CHECK_NETWORK_TYPE
                }
            }
        }
    } else if (ret >= 0) ret = MODEM_ERR_FAILED;
    modem_device_free_rsp_bufs(rsp_bufs, 2);
#endif

    return ret;
}

#if MODEM_IS_ENABLE_NETWORK_READY
int modem_device_wait_network_ready(uint32_t timeout_ms)
{
    int ret = MODEM_OK, net_status = 0;
    uint32_t start_time = 0, end_time = 0, diff_time = 0;

    start_time = osKernelGetTickCount();
    // Wait for SIM ready
    ret = modem_device_wait_sim_ready(timeout_ms);
    if (ret != MODEM_OK) return ret;
    // Wait for Network ready (supports 5G SA + 4G LTE + 2G/3G)
    do {
        if (modem_state == MODEM_STATE_LINK_LOST || modem_state == MODEM_STATE_UNINIT) {
            return MODEM_ERR_HW_NOT_CNT;
        }
        osDelay(100);
        ret = modem_device_get_network_status(&net_status, NULL, NULL, NULL);
        if (ret == MODEM_ERR_HW_NOT_CNT) return ret;
        if (ret >= 1 && (net_status == 1 || net_status == 5)) return MODEM_OK;
        end_time = osKernelGetTickCount();
        diff_time = (end_time >= start_time) ? (end_time - start_time) : (UINT32_MAX - start_time + end_time);
    } while (diff_time < timeout_ms);
    
    return MODEM_ERR_TIMEOUT;
}
#endif

int modem_device_get_usbnet_mode(modem_usbnet_mode_t *mode)
{
    int ret;
    char **rsp_bufs = NULL;
    const char *line;
    const char *comma;

    if (mode == NULL) return MODEM_ERR_INVALID_ARG;
    *mode = MODEM_USBNET_UNKNOWN;
    if (!modem_device_is_at_ready()) return MODEM_ERR_INVALID_STATE;

    rsp_bufs = modem_device_malloc_rsp_bufs(4);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QCFG=\"usbnet\"\r\n", rsp_bufs, 4, 500);
    if (ret >= 1 && modem_rsp_has_ok(rsp_bufs, ret)) {
        line = modem_find_data_line(rsp_bufs, ret, "+QCFG:");
        if (line != NULL) {
            comma = strchr(line, ',');
            if (comma != NULL) {
                *mode = (modem_usbnet_mode_t)atoi(comma + 1);
                modem_device_free_rsp_bufs(rsp_bufs, 4);
                return MODEM_OK;
            }
        }
    }
    modem_device_free_rsp_bufs(rsp_bufs, 4);
    return MODEM_ERR_FAILED;
}

int modem_device_set_usbnet_mode(modem_usbnet_mode_t mode, uint8_t reboot_if_changed)
{
    modem_usbnet_mode_t cur = MODEM_USBNET_UNKNOWN;
    char cmd[64];
    int ret;

    if (!modem_device_is_at_ready()) return MODEM_ERR_INVALID_STATE;
    if (modem_device_get_usbnet_mode(&cur) == MODEM_OK && cur == mode) {
        return MODEM_OK;
    }

    snprintf(cmd, sizeof(cmd), "AT+QCFG=\"usbnet\",%d\r\n", (int)mode);
    ret = modem_at_cmd_wait_ok(&modem_at_handle, cmd, 1000);
    if (ret == MODEM_OK && reboot_if_changed) {
        (void)modem_at_cmd_wait_ok(&modem_at_handle, "AT+CFUN=1,1\r\n", 1500);
    }
    return ret;
}

int modem_device_check_and_enable_ecm(void)
{
    return modem_device_set_usbnet_mode(MODEM_USBNET_ECM, 0);
}

int modem_device_check_and_enable_rndis(void)
{
    return modem_device_set_usbnet_mode(MODEM_USBNET_RNDIS, 0);
}

int modem_device_check_and_enable_ncm(void)
{
    return modem_device_set_usbnet_mode(MODEM_USBNET_NCM, 0);
}

typedef enum {
    MODEM_NETDEVCTL_FMT_UNKNOWN = 0,
    MODEM_NETDEVCTL_FMT_CID_OP_URC, /* +QNETDEVCTL: (1-8),(0-3),(0,1) — e.g. RG155UC, RG500U, RM500U */
    MODEM_NETDEVCTL_FMT_OP_CID_URC, /* +QNETDEVCTL: (0,1,3),(1-7),(0,1) — e.g. EC200U, EG915U, EC25, RM520N */
} modem_netdevctl_fmt_t;

static int modem_netdevctl_detect_fmt(modem_netdevctl_fmt_t *out_fmt)
{
    char **rsp_bufs;
    const char *line;
    int ret;

    if (out_fmt == NULL) return MODEM_ERR_INVALID_ARG;
    *out_fmt = MODEM_NETDEVCTL_FMT_UNKNOWN;

    if (!modem_device_is_at_ready()) {
        return (modem_state == MODEM_STATE_LINK_LOST) ? MODEM_ERR_HW_NOT_CNT : MODEM_ERR_INVALID_STATE;
    }

    rsp_bufs = modem_device_malloc_rsp_bufs(4);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;

    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QNETDEVCTL=?\r\n", rsp_bufs, 4, 1000);
    if (ret == MODEM_ERR_HW_NOT_CNT) {
        modem_device_free_rsp_bufs(rsp_bufs, 4);
        return ret;
    }
    if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
        modem_device_free_rsp_bufs(rsp_bufs, 4);
        return MODEM_ERR_NOT_SUPPORT;
    }

    line = modem_find_data_line(rsp_bufs, ret, "+QNETDEVCTL:");
    if (line != NULL) {
        const char *p = strchr(line, '(');
        if (p != NULL) {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '1') {
                *out_fmt = MODEM_NETDEVCTL_FMT_CID_OP_URC;
            } else if (*p == '0') {
                *out_fmt = MODEM_NETDEVCTL_FMT_OP_CID_URC;
            }
        }
    }

    modem_device_free_rsp_bufs(rsp_bufs, 4);
    return (*out_fmt != MODEM_NETDEVCTL_FMT_UNKNOWN) ? MODEM_OK : MODEM_ERR_NOT_SUPPORT;
}

static int modem_netdevctl_query_internal(int cid, modem_netdevctl_fmt_t fmt, int *out_op, int *out_connected)
{
    char **rsp_bufs;
    int ret;
    int found = 0;
    int op = -1;
    int connected = 0;

    if (cid < 1 || cid > 16) cid = 1;
    rsp_bufs = modem_device_malloc_rsp_bufs(12);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;

    ret = modem_at_cmd_wait_final(&modem_at_handle, "AT+QNETDEVCTL?\r\n", rsp_bufs, 12, 1500);
    if (ret == MODEM_ERR_HW_NOT_CNT) {
        modem_device_free_rsp_bufs(rsp_bufs, 12);
        return ret;
    }
    if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
        modem_device_free_rsp_bufs(rsp_bufs, 12);
        return MODEM_ERR_FAILED;
    }

    for (int i = 0; i < ret; i++) {
        const char *colon;
        char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
        char *f[6] = {0};
        int nf;
        int32_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;

        if (rsp_bufs[i] == NULL || strstr(rsp_bufs[i], "+QNETDEVCTL:") == NULL) {
            continue;
        }
        colon = strchr(rsp_bufs[i], ':');
        if (colon == NULL) continue;
        modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
        nf = modem_split_csv(line_copy, f, 6);
        if (nf < 2) continue;
        if (!modem_parse_int_field(f[0], &v0) || !modem_parse_int_field(f[1], &v1)) continue;
        if (nf >= 3) (void)modem_parse_int_field(f[2], &v2);
        if (nf >= 4) (void)modem_parse_int_field(f[3], &v3);

        if (fmt == MODEM_NETDEVCTL_FMT_CID_OP_URC) {
            /* Format: +QNETDEVCTL: <cid>,<op>,<state_or_urc> */
            if ((int)v0 == cid) {
                op = (int)v1;
                connected = (nf >= 3 && v2 != 0) ? 1 : 0;
                found = 1;
                break;
            }
        } else {
            /* Format: +QNETDEVCTL: <op>,<cid>,<urc>[,<state>] */
            if ((int)v1 == cid || !found) {
                op = (int)v0;
                if (nf >= 4) {
                    connected = (v3 != 0) ? 1 : 0;
                } else {
                    connected = (op == 1 || op == 3) ? 1 : 0;
                }
                found = 1;
                if ((int)v1 == cid) break;
            }
        }
    }

    modem_device_free_rsp_bufs(rsp_bufs, 12);
    if (!found) {
        op = 0;
        connected = 0;
    }
    if (out_op != NULL) *out_op = op;
    if (out_connected != NULL) *out_connected = connected;
    return MODEM_OK;
}

int modem_device_get_netdev_autodial(int cid, int *autodial_enabled, int *connected)
{
    modem_netdevctl_fmt_t fmt = MODEM_NETDEVCTL_FMT_UNKNOWN;
    int op = 0;
    int conn = 0;
    int ret;

    if (cid < 1 || cid > 16) cid = 1;
    ret = modem_netdevctl_detect_fmt(&fmt);
    if (ret != MODEM_OK) return ret;

    ret = modem_netdevctl_query_internal(cid, fmt, &op, &conn);
    if (ret != MODEM_OK) return ret;

    if (autodial_enabled != NULL) *autodial_enabled = (op == 3) ? 1 : 0;
    if (connected != NULL) *connected = conn;
    return MODEM_OK;
}

int modem_device_ensure_netdev_autodial(int cid)
{
    modem_netdevctl_fmt_t fmt = MODEM_NETDEVCTL_FMT_UNKNOWN;
    char cmd[48];
    int op = 0;
    int conn = 0;
    int ret;

    if (cid < 1 || cid > 16) cid = 1;
    ret = modem_netdevctl_detect_fmt(&fmt);
    if (ret != MODEM_OK) {
        return ret;
    }

    ret = modem_netdevctl_query_internal(cid, fmt, &op, &conn);
    if (ret != MODEM_OK) {
        return ret;
    }

    if (op == 3) {
        MODEM_LOGD("QNETDEVCTL cid=%d auto-dial already enabled (state=%d, fmt=%d)", cid, conn, (int)fmt);
        return MODEM_OK;
    }

    if (fmt == MODEM_NETDEVCTL_FMT_CID_OP_URC) {
        snprintf(cmd, sizeof(cmd), "AT+QNETDEVCTL=%d,3,1\r\n", cid);
    } else {
        snprintf(cmd, sizeof(cmd), "AT+QNETDEVCTL=3,%d,1\r\n", cid);
    }
    printf("[modem] QNETDEVCTL cid=%d (op=%d, state=%d) -> enabling auto-dial: %s", cid, op, conn, cmd);
    ret = modem_at_cmd_wait_ok(&modem_at_handle, cmd, 5000);
    if (ret != MODEM_OK) {
        MODEM_LOGE("Enable QNETDEVCTL auto-dial failed (ret=%d)!", ret);
    }
    return ret;
}

void usbh_quectel_at_run(void *priv)
{
    (void)priv;
    if (s_modem_event_cb != NULL) {
        s_modem_event_cb(MODEM_EVENT_USB_CONNECTED);
    }
}

void usbh_quectel_at_stop(void *priv)
{
    (void)priv;
    if (modem_transport == MODEM_TRANSPORT_USB_AT && modem_state == MODEM_STATE_INIT) {
        modem_state = MODEM_STATE_LINK_LOST;
        printf("[modem] USB AT port disconnected -> LINK_LOST\r\n");
    }
    if (s_modem_event_cb != NULL) {
        s_modem_event_cb(MODEM_EVENT_USB_DISCONNECTED);
    }
}

static int modem_net_usb_send(const uint8_t *p_data, uint16_t len, uint32_t timeout)
{
    int ret;

    if (modem_state == MODEM_STATE_LINK_LOST || !usbh_quectel_at_is_ready()) {
        return MODEM_ERR_HW_NOT_CNT;
    }
    if (send_mutex == NULL || xSemaphoreTake(send_mutex, pdMS_TO_TICKS(timeout)) == pdFALSE) {
        return 0;
    }
    ret = usbh_quectel_at_write(p_data, len, timeout);
    xSemaphoreGive(send_mutex);
    if (ret < 0) {
        MODEM_LOGE("USB AT send failed(err = %d)!", ret);
        if (ret == -USB_ERR_NOTCONN || ret == -USB_ERR_NODEV || ret == -USB_ERR_SHUTDOWN) {
            if (modem_state == MODEM_STATE_INIT) {
                modem_state = MODEM_STATE_LINK_LOST;
            }
            return MODEM_ERR_HW_NOT_CNT;
        }
        return -1;
    }
    return ret;
}

static void modem_usb_rx_task(void *argument)
{
    uint8_t buf[512];
    (void)argument;

    while (!modem_usb_rx_stop && modem_state != MODEM_STATE_UNINIT) {
        if (!usbh_quectel_at_is_ready()) {
            if (modem_state == MODEM_STATE_INIT) {
                modem_state = MODEM_STATE_LINK_LOST;
            }
            osDelay(100);
            continue;
        }
        int n = usbh_quectel_at_read(buf, sizeof(buf), 200);
        if (modem_usb_rx_stop || modem_state == MODEM_STATE_UNINIT) {
            break;
        }
        if (n > 0) {
            if (recv_mutex != NULL && xSemaphoreTake(recv_mutex, pdMS_TO_TICKS(500)) == pdPASS) {
                if (ppp_recv_callback != NULL) {
                    (void)ppp_recv_callback(buf, (uint16_t)n);
                } else {
                    (void)modem_at_rx_deal_handler(&modem_at_handle, buf, (uint16_t)n, MODULE_DEAL_MAX_TIME_MS);
                }
                xSemaphoreGive(recv_mutex);
            }
        } else if (n < 0) {
            /* NOTCONN/SHUTDOWN return immediately from submit — without a
             * backoff this task would busy-loop and starve wdg. */
            if (n == -USB_ERR_NOTCONN || n == -USB_ERR_NODEV ||
                n == -USB_ERR_SHUTDOWN) {
                if (modem_state == MODEM_STATE_INIT) {
                    modem_state = MODEM_STATE_LINK_LOST;
                }
                osDelay(200);
            } else if (n != -USB_ERR_TIMEOUT) {
                osDelay(20);
            }
        } else {
            /* n==0: NAK/empty mapped to 0 — must yield. */
            osDelay(10);
        }
    }
    modem_usb_rx_task_handle = NULL;
    osThreadExit();
}

int modem_device_init_usb(uint32_t ready_timeout_ms)
{
    int ret = MODEM_OK;
    uint32_t waited = 0;
    uint8_t is_ate1 = 0;

    if (modem_state == MODEM_STATE_INIT &&
        modem_transport == MODEM_TRANSPORT_USB_AT &&
        usbh_quectel_at_is_ready()) {
        return MODEM_OK;
    }
    if (modem_state == MODEM_STATE_LINK_LOST ||
        (modem_state == MODEM_STATE_INIT && modem_transport == MODEM_TRANSPORT_USB_AT)) {
        modem_device_deinit();
    } else if (modem_state >= MODEM_STATE_INIT) {
        return MODEM_ERR_INVALID_STATE;
    }

    if (ready_timeout_ms == 0) ready_timeout_ms = 15000;
    while (!usbh_quectel_at_is_ready()) {
        if (waited >= ready_timeout_ms) {
            MODEM_LOGE("USB AT port not ready (/dev/quectel_at)");
            return MODEM_ERR_HW_NOT_CNT;
        }
        osDelay(50);
        waited += 50;
    }

    if (usbh_quectel_at_auto_select() != 0) {
        MODEM_LOGE("USB AT auto-select failed (no candidate answered OK)");
        return MODEM_ERR_HW_NOT_CNT;
    }

    ret = modem_at_init(&modem_at_handle, modem_net_usb_send);
    if (ret != MODEM_OK) goto modem_device_init_usb_failed;

    recv_mutex = xSemaphoreCreateMutex();
    if (recv_mutex == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_usb_failed;
    }
    send_mutex = xSemaphoreCreateMutex();
    if (send_mutex == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_usb_failed;
    }

    modem_usb_rx_stop = 0;
    modem_transport = MODEM_TRANSPORT_USB_AT;
    modem_state = MODEM_STATE_INIT;

    static const osThreadAttr_t usb_rx_attr = {
        .name = "modemUsbRx",
        .priority = MODEM_RX_TASK_PRIORITY,
        .stack_size = 4096,
    };
    modem_usb_rx_task_handle = osThreadNew(modem_usb_rx_task, NULL, &usb_rx_attr);
    if (modem_usb_rx_task_handle == NULL) {
        ret = MODEM_ERR_MEM;
        goto modem_device_init_usb_failed;
    }

    /* After USB re-enum the AT bulk pipe often needs a couple of tries. */
    {
        int attempt;
        ret = MODEM_ERR_FAILED;
        for (attempt = 0; attempt < 3; attempt++) {
            if (!usbh_quectel_at_is_ready()) {
                ret = MODEM_ERR_HW_NOT_CNT;
                break;
            }
            if (attempt > 0) {
                osDelay(400);
            }
            ret = modem_at_test(&modem_at_handle, &is_ate1, 1500);
            if (ret == MODEM_OK) {
                break;
            }
            MODEM_LOGE("USB AT test failed(ret = %d) try %d/3", ret, attempt + 1);
        }
        if (ret != MODEM_OK) {
            goto modem_device_init_usb_failed;
        }
    }
    /* Always enable echo filtering BEFORE sending ATE0, and use stop-on-final
     * wait (works whether modem booted with ATE1 or ATE0), then drain pipe. */
    (void)is_ate1;
    modem_at_set_echo_filter(&modem_at_handle, 1);
    {
        char sync_rsp[4][MODEM_AT_RSP_LEN_MAXIMUM];
        char *sync_ptrs[4] = { sync_rsp[0], sync_rsp[1], sync_rsp[2], sync_rsp[3] };
        (void)modem_at_cmd_wait_rsp(&modem_at_handle, "ATE0\r\n", sync_ptrs, 4, 1000);
        osDelay(150);
        (void)modem_at_cmd_wait_rsp(&modem_at_handle, "AT\r\n", sync_ptrs, 4, 500);
    }
    {
        uint16_t vid = 0, pid = 0;
        (void)usbh_quectel_at_get_vid_pid(&vid, &pid);
        printf("[modem] USB AT ready (VID=%04x PID=%04x intf=%u)\r\n",
               vid, pid, (unsigned)usbh_quectel_at_get_intf());
    }
    return MODEM_OK;

modem_device_init_usb_failed:
    modem_device_deinit();
    return ret;
}

static void modem_parse_qeng_servingcell(char **rsp_bufs, int count, modem_info_t *info)
{
    int32_t v = 0;

    for (int i = 0; i < count; i++) {
        const char *p;
        char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
        char *f[20] = {0};
        int nf;

        if (rsp_bufs[i] == NULL) continue;
        p = strstr(rsp_bufs[i], "+QENG:");
        if (p == NULL) continue;

        modem_copy_trimmed(line_copy, sizeof(line_copy), p + 6, 0);
        nf = modem_split_csv(line_copy, f, 20);
        if (nf < 3) continue;

        if (strcmp(f[0], "servingcell") == 0) {
            if (strcmp(f[2], "LTE") == 0 && nf >= 15) {
                if (strcmp(f[3], "FDD") == 0 || strcmp(f[3], "TDD") == 0) {
                    modem_copy_trimmed(info->duplex_mode, sizeof(info->duplex_mode), f[3], 0);
                } else if (strcmp(f[3], "0") == 0) {
                    snprintf(info->duplex_mode, sizeof(info->duplex_mode), "FDD");
                } else if (strcmp(f[3], "1") == 0) {
                    snprintf(info->duplex_mode, sizeof(info->duplex_mode), "TDD");
                }
                if (strcmp(info->network_type, "-") == 0) {
                    if (strcmp(info->duplex_mode, "-") != 0) {
                        snprintf(info->network_type, sizeof(info->network_type), "%s LTE", info->duplex_mode);
                    } else {
                        snprintf(info->network_type, sizeof(info->network_type), "LTE");
                    }
                }
                if (strcmp(info->cell_id, "-") == 0 && f[6][0] != '\0' && strcmp(f[6], "-") != 0) {
                    modem_copy_trimmed(info->cell_id, sizeof(info->cell_id), f[6], 0);
                }
                if (modem_parse_int_field(f[7], &v) && v >= 0) info->pci = v;
                if (info->arfcn < 0 && modem_parse_int_field(f[8], &v) && v >= 0) info->arfcn = v;
                if (strcmp(info->band, "-") == 0 && f[9][0] != '\0' && strcmp(f[9], "-") != 0) {
                    snprintf(info->band, sizeof(info->band), "LTE BAND %s", f[9]);
                }
                if (nf > 11) modem_format_lte_bw(f[11], info->bandwidth, sizeof(info->bandwidth));
                if (nf > 12 && strcmp(info->lac, "-") == 0 && f[12][0] != '\0' && strcmp(f[12], "-") != 0) {
                    modem_copy_trimmed(info->lac, sizeof(info->lac), f[12], 0);
                }
                if (nf > 13 && modem_parse_int_field(f[13], &v) && v >= -160 && v <= -20) info->rsrp = v;
                if (nf > 14 && modem_parse_int_field(f[14], &v) && v >= -45 && v <= 10) info->rsrq = v;
                if (nf > 15 && modem_parse_int_field(f[15], &v) && v >= -140 && v <= -10) {
                    if (info->rssi == -113) info->rssi = v;
                }
                if (nf > 16 && modem_parse_int_field(f[16], &v)) {
                    if (v >= 41 && v <= 250) v = (v / 5) - 20;
                    if (v >= -30 && v <= 50) info->sinr = v;
                }
            } else if ((strcmp(f[2], "NR5G-SA") == 0 || strcmp(f[2], "NR5G") == 0) && nf >= 13) {
                if (strcmp(f[3], "FDD") == 0 || strcmp(f[3], "TDD") == 0) {
                    modem_copy_trimmed(info->duplex_mode, sizeof(info->duplex_mode), f[3], 0);
                }
                if (strcmp(info->network_type, "-") == 0) {
                    snprintf(info->network_type, sizeof(info->network_type), "NR5G-SA");
                }
                if (strcmp(info->cell_id, "-") == 0 && f[6][0] != '\0' && strcmp(f[6], "-") != 0) {
                    modem_copy_trimmed(info->cell_id, sizeof(info->cell_id), f[6], 0);
                }
                if (modem_parse_int_field(f[7], &v) && v >= 0) info->pci = v;
                if (strcmp(info->lac, "-") == 0 && f[8][0] != '\0' && strcmp(f[8], "-") != 0) {
                    modem_copy_trimmed(info->lac, sizeof(info->lac), f[8], 0);
                }
                if (info->arfcn < 0 && modem_parse_int_field(f[9], &v) && v >= 0) info->arfcn = v;
                if (strcmp(info->band, "-") == 0 && f[10][0] != '\0' && strcmp(f[10], "-") != 0) {
                    snprintf(info->band, sizeof(info->band), "NR5G BAND %s", f[10]);
                }
                modem_format_nr_bw(f[11], info->bandwidth, sizeof(info->bandwidth));
                if (modem_parse_int_field(f[12], &v) && v >= -160 && v <= -20) {
                    info->rsrp = v;
                    if (nf > 13 && modem_parse_int_field(f[13], &v) && v >= -45 && v <= 10) info->rsrq = v;
                    if (nf > 14 && modem_parse_int_field(f[14], &v) && v >= -30 && v <= 50) info->sinr = v;
                }
            }
        } else if (strcmp(f[0], "LTE") == 0 && nf >= 14) {
            /* NR5G-NSA LTE anchor line */
            if (strcmp(f[1], "FDD") == 0 || strcmp(f[1], "TDD") == 0) {
                modem_copy_trimmed(info->duplex_mode, sizeof(info->duplex_mode), f[1], 0);
            }
            if (strcmp(info->cell_id, "-") == 0 && f[4][0] != '\0' && strcmp(f[4], "-") != 0) {
                modem_copy_trimmed(info->cell_id, sizeof(info->cell_id), f[4], 0);
            }
            if (info->pci < 0 && modem_parse_int_field(f[5], &v) && v >= 0) info->pci = v;
            if (info->arfcn < 0 && modem_parse_int_field(f[6], &v) && v >= 0) info->arfcn = v;
            if (strcmp(info->band, "-") == 0 && f[7][0] != '\0' && strcmp(f[7], "-") != 0) {
                snprintf(info->band, sizeof(info->band), "LTE BAND %s", f[7]);
            }
            if (strcmp(info->bandwidth, "-") == 0) modem_format_lte_bw(f[9], info->bandwidth, sizeof(info->bandwidth));
            if (strcmp(info->lac, "-") == 0 && f[10][0] != '\0' && strcmp(f[10], "-") != 0) {
                modem_copy_trimmed(info->lac, sizeof(info->lac), f[10], 0);
            }
            if (info->rsrp == MODEM_RF_VALUE_INVALID && modem_parse_int_field(f[11], &v) && v >= -160 && v <= -20) info->rsrp = v;
            if (info->rsrq == MODEM_RF_VALUE_INVALID && modem_parse_int_field(f[12], &v) && v >= -45 && v <= 10) info->rsrq = v;
            if (info->rssi == -113 && modem_parse_int_field(f[13], &v) && v >= -140 && v <= -10) info->rssi = v;
            if (nf > 14 && info->sinr == MODEM_RF_VALUE_INVALID && modem_parse_int_field(f[14], &v)) {
                if (v >= 41 && v <= 250) v = (v / 5) - 20;
                if (v >= -30 && v <= 50) info->sinr = v;
            }
        } else if (strcmp(f[0], "NR5G-NSA") == 0 && nf >= 9) {
            /* NR5G-NSA secondary NR carrier line */
            snprintf(info->network_type, sizeof(info->network_type), "NR5G-NSA");
            if (modem_parse_int_field(f[3], &v) && v >= 0) info->pci = v;
            if (modem_parse_int_field(f[4], &v) && v >= -160 && v <= -20) info->rsrp = v;
            if (modem_parse_int_field(f[5], &v) && v >= -30 && v <= 50) info->sinr = v;
            if (modem_parse_int_field(f[6], &v) && v >= -45 && v <= 10) info->rsrq = v;
            if (modem_parse_int_field(f[7], &v) && v >= 0) info->arfcn = v;
            if (f[8][0] != '\0' && strcmp(f[8], "-") != 0) {
                snprintf(info->band, sizeof(info->band), "NR5G BAND %s", f[8]);
            }
            if (nf > 9) modem_format_nr_bw(f[9], info->bandwidth, sizeof(info->bandwidth));
        }
    }
}

static void modem_parse_qcsq(const char *line, modem_info_t *info)
{
    const char *p = strstr(line, "+QCSQ:");
    char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
    char *f[8] = {0};
    int nf;
    int32_t v = 0;

    if (p == NULL) return;
    modem_copy_trimmed(line_copy, sizeof(line_copy), p + 6, 0);
    nf = modem_split_csv(line_copy, f, 8);
    if (nf < 2) return;

    if (strcmp(f[0], "NR5G-SA") == 0 || strcmp(f[0], "NR5G") == 0) {
        if (info->rsrp == MODEM_RF_VALUE_INVALID && nf >= 2 && modem_parse_int_field(f[1], &v) && v >= -160 && v <= -20) {
            info->rsrp = v;
        }
        if (info->rsrp != MODEM_RF_VALUE_INVALID) {
            if (info->sinr == MODEM_RF_VALUE_INVALID && nf >= 3 && modem_parse_int_field(f[2], &v) && v >= -30 && v <= 50) {
                info->sinr = v;
            }
            if (info->rsrq == MODEM_RF_VALUE_INVALID && nf >= 4 && modem_parse_int_field(f[3], &v) && v >= -45 && v <= 10) {
                info->rsrq = v;
            }
        }
        if (info->rssi == -113 && nf >= 5 && modem_parse_int_field(f[4], &v) && v >= -140 && v <= -10) {
            info->rssi = v;
        }
    } else if (strcmp(f[0], "LTE") == 0 || strcmp(f[0], "eMTC") == 0 || strcmp(f[0], "NBIoT") == 0) {
        if (info->rssi == -113 && nf >= 2 && modem_parse_int_field(f[1], &v) && v >= -140 && v <= -10) {
            info->rssi = v;
        }
        if (info->rsrp == MODEM_RF_VALUE_INVALID && nf >= 3 && modem_parse_int_field(f[2], &v) && v >= -160 && v <= -20) {
            info->rsrp = v;
        }
        if (info->sinr == MODEM_RF_VALUE_INVALID && nf >= 4 && modem_parse_int_field(f[3], &v)) {
            if (v >= 41 && v <= 250) v = (v / 5) - 20;
            if (v >= -30 && v <= 50) info->sinr = v;
        }
        if (info->rsrq == MODEM_RF_VALUE_INVALID && nf >= 5 && modem_parse_int_field(f[4], &v) && v >= -45 && v <= 10) {
            info->rsrq = v;
        }
    } else if (strcmp(f[0], "WCDMA") == 0 || strcmp(f[0], "GSM") == 0) {
        if (info->rssi == -113 && nf >= 2 && modem_parse_int_field(f[1], &v) && v >= -140 && v <= -10) {
            info->rssi = v;
        }
    }
}

int modem_device_get_info(modem_info_t *info, uint8_t is_update_all)
{
    char **rsp_bufs = NULL;
    const char *line = NULL;
    char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
    char *fields[8] = {0};
    int csq = 99, ber = 99, dBm = -113;
    int ret = MODEM_OK, net_status = -1, cops_act = -1, reg_act = -1;
    uint8_t need_static = is_update_all;

    if (info == NULL) return MODEM_ERR_INVALID_ARG;
    if (!modem_device_is_at_ready()) {
        return (modem_state == MODEM_STATE_LINK_LOST) ? MODEM_ERR_HW_NOT_CNT : MODEM_ERR_INVALID_STATE;
    }

    if (info->model_name[0] == '\0' || strcmp(info->model_name, "-") == 0 ||
        info->manufacturer[0] == '\0' || strcmp(info->manufacturer, "-") == 0) {
        need_static = 1;
    }

    rsp_bufs = modem_device_malloc_rsp_bufs(8);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;

    /* Set transport default if not already specialized by netif layer */
    if (info->transport[0] == '\0' || strcmp(info->transport, "-") == 0) {
        snprintf(info->transport, sizeof(info->transport), "%s",
                 (modem_transport == MODEM_TRANSPORT_USB_AT) ? "USB" : "UART");
    }

    if (need_static) {
        /* Manufacturer (AT+CGMI) */
        snprintf(info->manufacturer, sizeof(info->manufacturer), "-");
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CGMI\r\n", rsp_bufs, 4, 500);
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, NULL);
            if (line != NULL) {
                modem_strip_prefix_copy(info->manufacturer, sizeof(info->manufacturer), line, "+CGMI:");
            }
        }

        /* Model Name (AT+CGMM) */
        snprintf(info->model_name, sizeof(info->model_name), "-");
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CGMM\r\n", rsp_bufs, 4, 500);
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, NULL);
            if (line != NULL) {
                modem_strip_prefix_copy(info->model_name, sizeof(info->model_name), line, "+CGMM:");
            }
        } else {
            MODEM_LOGE("Get Model Name failed(ret = %d)!", ret);
        }

        /* IMEI (AT+GSN, fallback AT+CGSN) */
        snprintf(info->imei, sizeof(info->imei), "-");
        for (int imei_try = 0; imei_try < 2; imei_try++) {
            const char *imei_cmd = (imei_try == 0) ? "AT+GSN\r\n" : "AT+CGSN\r\n";
            ret = modem_at_cmd_wait_rsp(&modem_at_handle, imei_cmd, rsp_bufs, 4, 500);
            if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
                line = modem_find_data_line(rsp_bufs, ret, NULL);
                if (line != NULL) {
                    char cand[32] = {0};
                    if (strncmp(line, "+GSN:", 5) == 0) {
                        modem_strip_prefix_copy(cand, sizeof(cand), line, "+GSN:");
                    } else {
                        modem_strip_prefix_copy(cand, sizeof(cand), line, "+CGSN:");
                    }
                    size_t clen = strlen(cand);
                    int all_digits = (clen >= 14 && clen <= 17);
                    for (size_t k = 0; k < clen && all_digits; k++) {
                        if (cand[k] < '0' || cand[k] > '9') all_digits = 0;
                    }
                    if (all_digits) {
                        snprintf(info->imei, sizeof(info->imei), "%s", cand);
                        break;
                    }
                }
            }
        }
        if (strcmp(info->imei, "-") == 0) {
            MODEM_LOGE("Get IMEI failed(ret = %d)!", ret);
        }

        /* Firmware Version (AT+CGMR, fallback AT+QGMR) */
        snprintf(info->version, sizeof(info->version), "-");
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CGMR\r\n", rsp_bufs, 4, 500);
        if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
            ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QGMR\r\n", rsp_bufs, 4, 500);
        }
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, NULL);
            if (line != NULL) {
                if (strncmp(line, "+CGMR:", 6) == 0) {
                    modem_strip_prefix_copy(info->version, sizeof(info->version), line, "+CGMR:");
                } else if (strncmp(line, "+QGMR:", 6) == 0) {
                    modem_strip_prefix_copy(info->version, sizeof(info->version), line, "+QGMR:");
                } else if (strncmp(line, "Revision:", 9) == 0) {
                    modem_strip_prefix_copy(info->version, sizeof(info->version), line, "Revision:");
                } else {
                    modem_copy_trimmed(info->version, sizeof(info->version), line, 1);
                }
            }
        } else {
            MODEM_LOGE("Get Version failed(ret = %d)!", ret);
        }
    }

    /* Reset dynamic fields to clean defaults before querying */
    snprintf(info->sim_status, sizeof(info->sim_status), "Unknown");
    snprintf(info->imsi, sizeof(info->imsi), "-");
    snprintf(info->iccid, sizeof(info->iccid), "-");
    snprintf(info->plmn_id, sizeof(info->plmn_id), "-");
    snprintf(info->operator, sizeof(info->operator), "-");
    snprintf(info->network_type, sizeof(info->network_type), "-");
    snprintf(info->band, sizeof(info->band), "-");
    snprintf(info->duplex_mode, sizeof(info->duplex_mode), "-");
    snprintf(info->bandwidth, sizeof(info->bandwidth), "-");
    snprintf(info->lac, sizeof(info->lac), "-");
    snprintf(info->cell_id, sizeof(info->cell_id), "-");
    snprintf(info->registration_status, sizeof(info->registration_status), "Unknown");
    info->arfcn = -1;
    info->pci = -1;
    info->rsrp = MODEM_RF_VALUE_INVALID;
    info->rsrq = MODEM_RF_VALUE_INVALID;
    info->sinr = MODEM_RF_VALUE_INVALID;
    info->csq_value = 99;
    info->ber_value = 99;
    info->rssi = -113;
    info->csq_level = 0;

    /* SIM Status (AT+CPIN?) */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CPIN?\r\n", rsp_bufs, 4, 500);
    if (ret == MODEM_ERR_HW_NOT_CNT) {
        modem_device_free_rsp_bufs(rsp_bufs, 8);
        return MODEM_ERR_HW_NOT_CNT;
    }
    if (ret >= 1 && strstr(rsp_bufs[0], "+CME ERROR") != NULL) {
        int cme_err = 0;
        if (sscanf(rsp_bufs[0], "+CME ERROR: %d", &cme_err) == 1 && cme_err == 10) {
            snprintf(info->sim_status, sizeof(info->sim_status), "No SIM Card");
        } else {
            modem_copy_trimmed(info->sim_status, sizeof(info->sim_status), rsp_bufs[0], 0);
        }
    } else if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        line = modem_find_data_line(rsp_bufs, ret, "+CPIN:");
        if (line != NULL) {
            modem_strip_prefix_copy(info->sim_status, sizeof(info->sim_status), line, "+CPIN:");
        }
    }

    /* IMSI & ICCID when SIM is READY */
    if (strstr(info->sim_status, "READY") != NULL) {
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CIMI\r\n", rsp_bufs, 4, 2000);
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, NULL);
            if (line != NULL) {
                modem_strip_prefix_copy(info->imsi, sizeof(info->imsi), line, "+CIMI:");
            }
        } else {
            MODEM_LOGE("Get IMSI failed(ret = %d)!", ret);
        }
        if (strlen(info->imsi) >= 5) {
            memcpy(info->plmn_id, info->imsi, 5);
            info->plmn_id[5] = '\0';
        }

        /* ICCID: AT+QCCID -> fallback AT+CCID -> fallback AT+ICCID */
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QCCID\r\n", rsp_bufs, 4, 500);
        if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
            ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CCID\r\n", rsp_bufs, 4, 500);
        }
        if (ret <= 0 || !modem_rsp_has_ok(rsp_bufs, ret)) {
            ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+ICCID\r\n", rsp_bufs, 4, 500);
        }
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, NULL);
            if (line != NULL) {
                if (strstr(line, "+QCCID:") != NULL) {
                    modem_strip_prefix_copy(info->iccid, sizeof(info->iccid), strstr(line, "+QCCID:"), "+QCCID:");
                } else if (strstr(line, "+CCID:") != NULL) {
                    modem_strip_prefix_copy(info->iccid, sizeof(info->iccid), strstr(line, "+CCID:"), "+CCID:");
                } else if (strstr(line, "+ICCID:") != NULL) {
                    modem_strip_prefix_copy(info->iccid, sizeof(info->iccid), strstr(line, "+ICCID:"), "+ICCID:");
                } else {
                    modem_copy_trimmed(info->iccid, sizeof(info->iccid), line, 1);
                }
            }
        } else {
            MODEM_LOGE("Get ICCID failed(ret = %d)!", ret);
        }
    }

    /* Signal Quality (AT+CSQ) */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CSQ\r\n", rsp_bufs, 4, 500);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        line = modem_find_data_line(rsp_bufs, ret, "+CSQ:");
        if (line != NULL && sscanf(line, "+CSQ: %d,%d", &csq, &ber) == 2) {
            info->csq_value = csq;
            info->ber_value = ber;
            if (csq >= 0 && csq <= 31) {
                dBm = -113 + 2 * csq;
                info->rssi = dBm;
                if (dBm >= -53) info->csq_level = 5;
                else if (dBm >= -63) info->csq_level = 4;
                else if (dBm >= -73) info->csq_level = 3;
                else if (dBm >= -83) info->csq_level = 2;
                else if (dBm >= -93) info->csq_level = 1;
                else info->csq_level = 0;
            }
        }
    } else {
        MODEM_LOGE("Get CSQ failed(ret = %d)!", ret);
    }

    /* Operator (AT+COPS?) */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+COPS?\r\n", rsp_bufs, 4, 3000);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        line = modem_find_data_line(rsp_bufs, ret, "+COPS:");
        if (line != NULL) {
            const char *colon = strchr(line, ':');
            if (colon != NULL) {
                int nf;
                int32_t act_val = -1;
                modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
                nf = modem_split_csv(line_copy, fields, 8);
                if (nf >= 3 && fields[2][0] != '\0') {
                    modem_copy_trimmed(info->operator, sizeof(info->operator), fields[2], 1);
                }
                if (nf >= 4 && modem_parse_int_field(fields[3], &act_val)) {
                    cops_act = (int)act_val;
                }
            }
        }
    } else {
        MODEM_LOGE("Get Operator failed(ret = %d)!", ret);
    }

    /* Network Info: +QNWINFO: "<AcT>","<oper>","<band>",<channel> */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QNWINFO\r\n", rsp_bufs, 4, 1000);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        line = modem_find_data_line(rsp_bufs, ret, "+QNWINFO:");
        if (line != NULL) {
            const char *colon = strchr(line, ':');
            if (colon != NULL) {
                int nf;
                int32_t ch = -1;
                modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
                nf = modem_split_csv(line_copy, fields, 8);
                if (nf >= 1 && fields[0][0] != '\0' &&
                    strcmp(fields[0], "NONE") != 0 && strcmp(fields[0], "No Service") != 0) {
                    modem_copy_trimmed(info->network_type, sizeof(info->network_type), fields[0], 1);
                    if (strstr(fields[0], "FDD") != NULL) {
                        snprintf(info->duplex_mode, sizeof(info->duplex_mode), "FDD");
                    } else if (strstr(fields[0], "TDD") != NULL) {
                        snprintf(info->duplex_mode, sizeof(info->duplex_mode), "TDD");
                    }
                }
                if (nf >= 2 && strlen(fields[1]) >= 5 && strlen(fields[1]) <= 6) {
                    modem_copy_trimmed(info->plmn_id, sizeof(info->plmn_id), fields[1], 1);
                }
                if (nf >= 3 && fields[2][0] != '\0' &&
                    strcmp(fields[2], "NONE") != 0 && strcmp(fields[2], "No Service") != 0) {
                    modem_copy_trimmed(info->band, sizeof(info->band), fields[2], 1);
                }
                if (nf >= 4 && modem_parse_int_field(fields[3], &ch) && ch >= 0) {
                    info->arfcn = ch;
                }
            }
        }
    }

    /* Registration status, TAC/LAC, Cell ID (5G SA C5GREG -> 4G CEREG -> 2G/3G CGREG/CREG) */
    ret = modem_device_get_network_status_ex(&net_status,
                                             info->lac, sizeof(info->lac),
                                             info->cell_id, sizeof(info->cell_id),
                                             &reg_act);
    if (ret >= 1) {
        if (net_status == 0) snprintf(info->registration_status, sizeof(info->registration_status), "Not registered");
        else if (net_status == 1) snprintf(info->registration_status, sizeof(info->registration_status), "Registered (Home network)");
        else if (net_status == 2) snprintf(info->registration_status, sizeof(info->registration_status), "Searching");
        else if (net_status == 3) snprintf(info->registration_status, sizeof(info->registration_status), "Registration denied");
        else if (net_status == 4) snprintf(info->registration_status, sizeof(info->registration_status), "Unknown");
        else if (net_status == 5) snprintf(info->registration_status, sizeof(info->registration_status), "Registered (Roaming)");
        else snprintf(info->registration_status, sizeof(info->registration_status), "Unknown(%d)", net_status);
    } else {
        MODEM_LOGE("Get registration info failed(ret = %d)!", ret);
    }

    /* Detailed RF / Serving Cell info (Quectel 4G LTE / 5G SA / 5G NSA) */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QENG=\"servingcell\"\r\n", rsp_bufs, 6, 1000);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        modem_parse_qeng_servingcell(rsp_bufs, ret, info);
    }

    /* Fallback RF quality: Quectel AT+QCSQ */
    if (info->rsrp == MODEM_RF_VALUE_INVALID || info->sinr == MODEM_RF_VALUE_INVALID) {
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QCSQ\r\n", rsp_bufs, 4, 500);
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, "+QCSQ:");
            if (line != NULL) {
                modem_parse_qcsq(line, info);
            }
        }
    }

    /* Generic 3GPP fallback RF quality: AT+CESQ */
    if (info->rsrp == MODEM_RF_VALUE_INVALID) {
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CESQ\r\n", rsp_bufs, 4, 500);
        if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
            line = modem_find_data_line(rsp_bufs, ret, "+CESQ:");
            if (line != NULL) {
                int rxlev = 99, cesq_ber = 99, rscp = 255, ecno = 255, rsrq_idx = 255, rsrp_idx = 255;
                if (sscanf(line, "+CESQ: %d,%d,%d,%d,%d,%d",
                           &rxlev, &cesq_ber, &rscp, &ecno, &rsrq_idx, &rsrp_idx) == 6) {
                    if (rsrp_idx >= 0 && rsrp_idx <= 97) {
                        info->rsrp = -140 + rsrp_idx;
                    }
                    if (info->rsrq == MODEM_RF_VALUE_INVALID && rsrq_idx >= 0 && rsrq_idx <= 34) {
                        info->rsrq = (rsrq_idx - 39) / 2;
                    }
                }
            }
        }
    }

    /* Fallback network type from COPS / C5GREG / CEREG AcT if QNWINFO/QENG absent */
    if (strcmp(info->network_type, "-") == 0) {
        const char *act_str = modem_act_to_network_type(reg_act >= 0 ? reg_act : cops_act);
        if (act_str != NULL) {
            snprintf(info->network_type, sizeof(info->network_type), "%s", act_str);
        }
    }

    /* On 5G NR-SA, AT+CSQ often reports 99; derive signal bars from RSRP */
    if (info->csq_level == 0 && info->rsrp != MODEM_RF_VALUE_INVALID) {
        if (info->rsrp >= -85) info->csq_level = 5;
        else if (info->rsrp >= -95) info->csq_level = 4;
        else if (info->rsrp >= -105) info->csq_level = 3;
        else if (info->rsrp >= -115) info->csq_level = 2;
        else if (info->rsrp >= -125) info->csq_level = 1;
        else info->csq_level = 0;
    }

    modem_device_free_rsp_bufs(rsp_bufs, 8);
    return MODEM_OK;
}

int modem_device_restart_network(void)
{
    int ret = MODEM_OK;
    if (!modem_device_is_at_ready()) {
        return (modem_state == MODEM_STATE_LINK_LOST) ? MODEM_ERR_HW_NOT_CNT : MODEM_ERR_INVALID_STATE;
    }

    MODEM_LOGD("Restart Modem Network...");
    ret = modem_at_cmd_wait_ok(&modem_at_handle, "AT+CFUN=4\r\n", 3000);
    if (ret != MODEM_OK) return ret;

    ret = modem_at_cmd_wait_ok(&modem_at_handle, "AT+CFUN=1\r\n", 3000);
    if (ret != MODEM_OK) return ret;
    MODEM_LOGD("Modem Network Restarted.");

    return MODEM_OK;
}

int modem_device_set_config(const modem_config_t *config)
{
    int ret = MODEM_OK;
    char at_cmd[MODEM_AT_CMD_LEN_MAXIMUM] = {0};
    uint8_t is_need_restart_network = 0;
    if (config == NULL) return MODEM_ERR_INVALID_ARG;
    if (!modem_device_is_at_ready()) {
        return (modem_state == MODEM_STATE_LINK_LOST) ? MODEM_ERR_HW_NOT_CNT : MODEM_ERR_INVALID_STATE;
    }

    if (config->apn[0] != 0 && strcmp(config->apn, g_modem_config.apn) != 0) {
        /* Deactivate PDP context (best-effort; non-Quectel modules may ignore QIDEACT) */
        (void)modem_at_cmd_wait_ok(&modem_at_handle, "AT+QIDEACT=1\r\n", 1500);
        /* Set standard 3GPP PDP context (try IPV4V6, fallback to IP) */
        snprintf(at_cmd, sizeof(at_cmd), "AT+CGDCONT=1,\"IPV4V6\",\"%s\"\r\n", config->apn);
        ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
        if (ret != MODEM_OK) {
            snprintf(at_cmd, sizeof(at_cmd), "AT+CGDCONT=1,\"IP\",\"%s\"\r\n", config->apn);
            ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
            if (ret != MODEM_OK) return ret;
        }
        MODEM_LOGD("Set Modem APN: %s => %s.", g_modem_config.apn, config->apn);
        strncpy(g_modem_config.apn, config->apn, sizeof(g_modem_config.apn) - 1);
        g_modem_config.apn[sizeof(g_modem_config.apn) - 1] = '\0';
        is_need_restart_network = 1;
    }

    if (strcmp(config->apn, g_modem_config.apn) != 0 ||
        strcmp(config->user, g_modem_config.user) != 0 ||
        strcmp(config->passwd, g_modem_config.passwd) != 0 ||
        config->authentication != g_modem_config.authentication) {
        (void)modem_at_cmd_wait_ok(&modem_at_handle, "AT+QIDEACT=1\r\n", 1500);
        snprintf(at_cmd, sizeof(at_cmd), "AT+QICSGP=1,3,\"%s\",\"%s\",\"%s\",%d\r\n",
                 config->apn, config->user, config->passwd, config->authentication);
        ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
        if (ret != MODEM_OK) {
            /* Standard 3GPP fallback: CGDCONT + CGAUTH */
            snprintf(at_cmd, sizeof(at_cmd), "AT+CGDCONT=1,\"IPV4V6\",\"%s\"\r\n", config->apn);
            ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
            if (ret != MODEM_OK) {
                snprintf(at_cmd, sizeof(at_cmd), "AT+CGDCONT=1,\"IP\",\"%s\"\r\n", config->apn);
                ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
            }
            if (ret == MODEM_OK && config->authentication > 0) {
                snprintf(at_cmd, sizeof(at_cmd), "AT+CGAUTH=1,%d,\"%s\",\"%s\"\r\n",
                         config->authentication, config->passwd, config->user);
                (void)modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 1000);
            }
            if (ret != MODEM_OK) return ret;
        }
        MODEM_LOGD("Set Modem PDP Auth: %s, %s, auth=%d.", config->apn, config->user, config->authentication);
        strncpy(g_modem_config.apn, config->apn, sizeof(g_modem_config.apn) - 1);
        g_modem_config.apn[sizeof(g_modem_config.apn) - 1] = '\0';
        strncpy(g_modem_config.user, config->user, sizeof(g_modem_config.user) - 1);
        g_modem_config.user[sizeof(g_modem_config.user) - 1] = '\0';
        strncpy(g_modem_config.passwd, config->passwd, sizeof(g_modem_config.passwd) - 1);
        g_modem_config.passwd[sizeof(g_modem_config.passwd) - 1] = '\0';
        g_modem_config.authentication = config->authentication;
        is_need_restart_network = 1;
    }

    if (strcmp(config->plmn, g_modem_config.plmn) != 0) {
        MODEM_LOGD("Set Modem PLMN: %s => %s.", g_modem_config.plmn, config->plmn);
        if (config->plmn[0] == 0) {
            ret = modem_at_cmd_wait_ok(&modem_at_handle, "AT+COPS=0\r\n", 5000);
            if (ret != MODEM_OK) return ret;
        } else {
            snprintf(at_cmd, sizeof(at_cmd), "AT+COPS=1,2,\"%s\"\r\n", config->plmn);
            ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 5000);
            if (ret != MODEM_OK) return ret;
        }
        strncpy(g_modem_config.plmn, config->plmn, sizeof(g_modem_config.plmn) - 1);
        g_modem_config.plmn[sizeof(g_modem_config.plmn) - 1] = '\0';
        is_need_restart_network = 1;
    }

    if (config->is_enable_roam != g_modem_config.is_enable_roam) {
        snprintf(at_cmd, sizeof(at_cmd), "AT+QCFG=\"roamservice\",%d,1\r\n", (config->is_enable_roam ? 2 : 1));
        ret = modem_at_cmd_wait_ok(&modem_at_handle, at_cmd, 500);
        if (ret == MODEM_OK) {
            MODEM_LOGD("Set Modem Roaming: %d => %d.", g_modem_config.is_enable_roam, config->is_enable_roam);
            is_need_restart_network = 1;
        } else {
            MODEM_LOGD("AT+QCFG=\"roamservice\" not supported on this module (ret=%d), skipping", ret);
        }
        g_modem_config.is_enable_roam = config->is_enable_roam;
    }

    if (is_need_restart_network) modem_device_restart_network();

    if (config->pin[0] != 0) {
        MODEM_LOGD("Set Modem PIN: %s => %s.", g_modem_config.pin, config->pin);
        strncpy(g_modem_config.pin, config->pin, sizeof(g_modem_config.pin) - 1);
        g_modem_config.pin[sizeof(g_modem_config.pin) - 1] = '\0';
    }
    
    if (config->puk[0] != 0) {
        MODEM_LOGD("Set Modem PUK: %s => %s.", g_modem_config.puk, config->puk);
        strncpy(g_modem_config.puk, config->puk, sizeof(g_modem_config.puk) - 1);
        g_modem_config.puk[sizeof(g_modem_config.puk) - 1] = '\0';
    }

    if (config->isp_selected != g_modem_config.isp_selected) {
        MODEM_LOGD("Set Modem ISP Selected: %d => %d.", g_modem_config.isp_selected, config->isp_selected);
        g_modem_config.isp_selected = config->isp_selected;
    }

    if (config->ppp_context_id != g_modem_config.ppp_context_id) {
        MODEM_LOGD("Set Modem PPP Context ID: %d => %d.", g_modem_config.ppp_context_id, config->ppp_context_id);
        g_modem_config.ppp_context_id = config->ppp_context_id;
    }
    memcpy(g_modem_config.ppp_pre_at_cmds, config->ppp_pre_at_cmds, sizeof(g_modem_config.ppp_pre_at_cmds));
    
    return MODEM_OK;
}

int modem_device_get_config(modem_config_t *config)
{
    int index = 0, context_id = 0;
    char **rsp_bufs = NULL;
    char *value_ptr1 = NULL, *value_ptr2 = NULL;
    char cmd_str[64] = {0};
    int ret = MODEM_OK;
    if (config == NULL) return MODEM_ERR_INVALID_ARG;
    if (modem_state != MODEM_STATE_INIT && modem_state != MODEM_STATE_PPP) return MODEM_ERR_INVALID_STATE;
    if (modem_state == MODEM_STATE_PPP) {
        memcpy(config, &g_modem_config, sizeof(modem_config_t));
        return MODEM_OK;
    }

    memset(config, 0, sizeof(modem_config_t));
    rsp_bufs = modem_device_malloc_rsp_bufs(8);
    if (rsp_bufs == NULL) return MODEM_ERR_MEM;

    /* 1. Try Quectel AT+QICSGP=<cid> first (default CID 1): returns the canonical
     *    data APN + auth credentials without being confused by IMS/SOS contexts. */
    context_id = (g_modem_config.apn_context_id >= 1 && g_modem_config.apn_context_id <= 16)
                 ? g_modem_config.apn_context_id : 1;
    snprintf(cmd_str, sizeof(cmd_str), "AT+QICSGP=%d\r\n", context_id);
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, cmd_str, rsp_bufs, 4, 500);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        const char *qline = modem_find_data_line(rsp_bufs, ret, "+QICSGP:");
        if (qline != NULL) {
            char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
            char *f[8] = {0};
            const char *colon = strchr(qline, ':');
            if (colon != NULL) {
                int nf;
                modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
                nf = modem_split_csv(line_copy, f, 8);
                if (nf >= 2) {
                    modem_copy_trimmed(config->apn, sizeof(config->apn), f[1], 1);
                    strncpy(g_modem_config.apn, config->apn, sizeof(g_modem_config.apn) - 1);
                    g_modem_config.apn[sizeof(g_modem_config.apn) - 1] = '\0';
                }
                if (nf >= 3) {
                    modem_copy_trimmed(config->user, sizeof(config->user), f[2], 1);
                    strncpy(g_modem_config.user, config->user, sizeof(g_modem_config.user) - 1);
                    g_modem_config.user[sizeof(g_modem_config.user) - 1] = '\0';
                }
                if (nf >= 4) {
                    modem_copy_trimmed(config->passwd, sizeof(config->passwd), f[3], 1);
                    strncpy(g_modem_config.passwd, config->passwd, sizeof(g_modem_config.passwd) - 1);
                    g_modem_config.passwd[sizeof(g_modem_config.passwd) - 1] = '\0';
                }
                if (nf >= 5) {
                    config->authentication = (uint8_t)atoi(f[4]);
                    g_modem_config.authentication = config->authentication;
                }
                config->apn_context_id = (uint8_t)context_id;
                g_modem_config.apn_context_id = config->apn_context_id;
            }
        }
    }

    /* 2. Fallback to standard 3GPP AT+CGDCONT? when QICSGP is unsupported or empty.
     *    Prefer CID 1 and ignore dedicated IMS/SOS contexts unless nothing else exists. */
    if (config->apn[0] == '\0') {
        ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+CGDCONT?\r\n", rsp_bufs, 8, 500);
        if (ret < 1 && config->apn_context_id == 0) {
            modem_device_free_rsp_bufs(rsp_bufs, 8);
            return ret;
        }
        for (index = 0; index < ret; index++) {
            int row_cid = 0;
            if (strstr(rsp_bufs[index], "+CGDCONT:") == NULL) continue;
            value_ptr1 = NULL;
            do {
                value_ptr1 = strstr(rsp_bufs[index], ",\"IP\",\"");
                if (value_ptr1 != NULL) {
                    row_cid = *(value_ptr1 - 1) - '0';
                    if (*(value_ptr1 - 2) >= '0' && *(value_ptr1 - 2) <= '9') row_cid = (*(value_ptr1 - 2) - '0') * 10 + row_cid;
                    value_ptr1 += strlen(",\"IP\",\"");
                    break;
                }
                value_ptr1 = strstr(rsp_bufs[index], ",\"IPV4V6\",\"");
                if (value_ptr1 != NULL) {
                    row_cid = *(value_ptr1 - 1) - '0';
                    if (*(value_ptr1 - 2) >= '0' && *(value_ptr1 - 2) <= '9') row_cid = (*(value_ptr1 - 2) - '0') * 10 + row_cid;
                    value_ptr1 += strlen(",\"IPV4V6\",\"");
                    break;
                }
                value_ptr1 = strstr(rsp_bufs[index], ",\"IPV6\",\"");
                if (value_ptr1 != NULL) {
                    row_cid = *(value_ptr1 - 1) - '0';
                    if (*(value_ptr1 - 2) >= '0' && *(value_ptr1 - 2) <= '9') row_cid = (*(value_ptr1 - 2) - '0') * 10 + row_cid;
                    value_ptr1 += strlen(",\"IPV6\",\"");
                    break;
                }
                value_ptr1 = strstr(rsp_bufs[index], ",\"PPP\",\"");
                if (value_ptr1 != NULL) {
                    row_cid = *(value_ptr1 - 1) - '0';
                    if (*(value_ptr1 - 2) >= '0' && *(value_ptr1 - 2) <= '9') row_cid = (*(value_ptr1 - 2) - '0') * 10 + row_cid;
                    value_ptr1 += strlen(",\"PPP\",\"");
                    break;
                }
            } while (0);
            if (value_ptr1 != NULL) {
                char row_apn[sizeof(config->apn)] = {0};
                value_ptr2 = strchr(value_ptr1, '"');
                if (value_ptr2 != NULL && value_ptr2 > value_ptr1) {
                    size_t apn_len = (size_t)(value_ptr2 - value_ptr1);
                    if (apn_len >= sizeof(row_apn)) apn_len = sizeof(row_apn) - 1;
                    memcpy(row_apn, value_ptr1, apn_len);
                    row_apn[apn_len] = '\0';
                }
                /* Skip carrier-internal IMS/SOS APNs on auxiliary CIDs (e.g. CID 11 "ims"). */
                if (row_cid != 1 &&
                    (strcasecmp(row_apn, "ims") == 0 || strcasecmp(row_apn, "sos") == 0)) {
                    continue;
                }
                if (row_apn[0] != '\0') {
                    snprintf(config->apn, sizeof(config->apn), "%s", row_apn);
                    strncpy(g_modem_config.apn, config->apn, sizeof(g_modem_config.apn) - 1);
                    g_modem_config.apn[sizeof(g_modem_config.apn) - 1] = '\0';
                    config->apn_context_id = (uint8_t)row_cid;
                    g_modem_config.apn_context_id = config->apn_context_id;
                    break;
                }
            }
        }
    }

    if (config->apn_context_id == 0) {
        config->apn_context_id = 1;
        g_modem_config.apn_context_id = config->apn_context_id;
    }

    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+QCFG=\"roamservice\"\r\n", rsp_bufs, 4, 500);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret) && strstr(rsp_bufs[0], "+QCFG:") != NULL) {
        value_ptr1 = strstr(rsp_bufs[0], "\",");
        if (value_ptr1 != NULL) {
            int roam_val = atoi(value_ptr1 + 2);
            config->is_enable_roam = (roam_val == 2) ? 1u : 0u;
            g_modem_config.is_enable_roam = config->is_enable_roam;
        }
    } else {
        config->is_enable_roam = g_modem_config.is_enable_roam;
    }

    /* Read back manual PLMN lock state via standard 3GPP AT+COPS?
     * mode=0 (auto) -> plmn stays empty so Save won't accidentally force manual lock.
     * mode=1/4 (manual) -> read numeric PLMN (switching display format temporarily if needed). */
    ret = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+COPS?\r\n", rsp_bufs, 4, 500);
    if (ret > 0 && modem_rsp_has_ok(rsp_bufs, ret)) {
        const char *cops_line = modem_find_data_line(rsp_bufs, ret, "+COPS:");
        if (cops_line != NULL) {
            const char *colon = strchr(cops_line, ':');
            if (colon != NULL) {
                char line_copy[MODEM_AT_RSP_LEN_MAXIMUM];
                char *f[6] = {0};
                int nf;
                int32_t mode = 0, fmt = -1;
                modem_copy_trimmed(line_copy, sizeof(line_copy), colon + 1, 0);
                nf = modem_split_csv(line_copy, f, 6);
                if (nf >= 1 && modem_parse_int_field(f[0], &mode)) {
                    if (mode == 0) {
                        g_modem_config.plmn[0] = '\0';
                    } else if (mode == 1 || mode == 4) {
                        char locked_plmn[sizeof(g_modem_config.plmn)] = {0};
                        if (nf >= 3 && modem_parse_int_field(f[1], &fmt) && fmt == 2) {
                            modem_copy_trimmed(locked_plmn, sizeof(locked_plmn), f[2], 1);
                        } else {
                            if (modem_at_cmd_wait_ok(&modem_at_handle, "AT+COPS=3,2\r\n", 500) == MODEM_OK) {
                                int r2 = modem_at_cmd_wait_rsp(&modem_at_handle, "AT+COPS?\r\n", rsp_bufs, 4, 500);
                                if (r2 > 0 && modem_rsp_has_ok(rsp_bufs, r2)) {
                                    const char *c2 = modem_find_data_line(rsp_bufs, r2, "+COPS:");
                                    const char *col2 = c2 ? strchr(c2, ':') : NULL;
                                    if (col2 != NULL) {
                                        char lc2[MODEM_AT_RSP_LEN_MAXIMUM];
                                        char *f2[6] = {0};
                                        modem_copy_trimmed(lc2, sizeof(lc2), col2 + 1, 0);
                                        if (modem_split_csv(lc2, f2, 6) >= 3) {
                                            modem_copy_trimmed(locked_plmn, sizeof(locked_plmn), f2[2], 1);
                                        }
                                    }
                                }
                                (void)modem_at_cmd_wait_ok(&modem_at_handle, "AT+COPS=3,0\r\n", 500);
                            }
                        }
                        if (locked_plmn[0] != '\0') {
                            snprintf(g_modem_config.plmn, sizeof(g_modem_config.plmn), "%s", locked_plmn);
                            if (g_modem_config.isp_selected == MODEM_OPERATOR_AUTO) {
                                if (strcmp(locked_plmn, "46000") == 0 || strcmp(locked_plmn, "46002") == 0 ||
                                    strcmp(locked_plmn, "46004") == 0 || strcmp(locked_plmn, "46007") == 0 ||
                                    strcmp(locked_plmn, "46008") == 0) {
                                    g_modem_config.isp_selected = MODEM_OPERATOR_CHINA_MOBILE;
                                } else if (strcmp(locked_plmn, "46001") == 0 || strcmp(locked_plmn, "46006") == 0 ||
                                           strcmp(locked_plmn, "46009") == 0) {
                                    g_modem_config.isp_selected = MODEM_OPERATOR_CHINA_UNICOM;
                                } else if (strcmp(locked_plmn, "46003") == 0 || strcmp(locked_plmn, "46005") == 0 ||
                                           strcmp(locked_plmn, "46011") == 0) {
                                    g_modem_config.isp_selected = MODEM_OPERATOR_CHINA_TELECOM;
                                } else if (strcmp(locked_plmn, "311480") == 0) {
                                    g_modem_config.isp_selected = MODEM_OPERATOR_AMERICAN_VERIZON;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    memcpy(config->pin, g_modem_config.pin, sizeof(g_modem_config.pin));
    memcpy(config->puk, g_modem_config.puk, sizeof(g_modem_config.puk));
    config->isp_selected = g_modem_config.isp_selected;
    config->ppp_context_id = g_modem_config.ppp_context_id;
    memcpy(config->ppp_pre_at_cmds, g_modem_config.ppp_pre_at_cmds, sizeof(g_modem_config.ppp_pre_at_cmds));
    memcpy(config->plmn, g_modem_config.plmn, sizeof(g_modem_config.plmn));

    modem_device_free_rsp_bufs(rsp_bufs, 8);
    return MODEM_OK;
}

int modem_device_into_ppp(modem_net_ppp_callback_t recv_callback)
{
    int ret = MODEM_OK;
    char at_cmd[32] = {0};
    if (recv_callback == NULL) return MODEM_ERR_INVALID_ARG;
    if (modem_state != MODEM_STATE_INIT) return MODEM_ERR_INVALID_STATE;

    ret = modem_device_activate_network();
    if (ret != MODEM_OK) return ret;

    if (g_modem_config.ppp_context_id == 0) {
        ret = modem_at_cmd_wait_str(&modem_at_handle, "ATD*99#\r", "CONNECT|OK", 3000);
    } else {
        snprintf(at_cmd, sizeof(at_cmd), "ATD*99***%d#\r", g_modem_config.ppp_context_id);
        ret = modem_at_cmd_wait_str(&modem_at_handle, at_cmd, "CONNECT|OK", 3000);
    }
    if (ret == MODEM_OK) {
        xSemaphoreTake(recv_mutex, portMAX_DELAY);
        modem_state = MODEM_STATE_PPP;
        ppp_recv_callback = recv_callback;
        xSemaphoreGive(recv_mutex);
    }
    return ret;
}

int modem_device_exit_ppp(uint8_t is_focre)
{
    int ret = MODEM_OK;
    if (modem_state != MODEM_STATE_PPP) return MODEM_ERR_INVALID_STATE;

    xSemaphoreTake(recv_mutex, portMAX_DELAY);
    ppp_recv_callback = NULL;
    xSemaphoreGive(recv_mutex);
    if (is_focre) {
        osDelay(2000);
        ret = modem_at_cmd_wait_str(&modem_at_handle, "+++", "OK|NO CARRIER", 2000);
    }
    xSemaphoreTake(recv_mutex, portMAX_DELAY);
    modem_state = MODEM_STATE_INIT;
    xSemaphoreGive(recv_mutex);
    
    return ret;
}

modem_state_t modem_device_get_state(void)
{
    return modem_state;
}

modem_transport_t modem_device_get_transport(void)
{
    return modem_transport;
}

uint8_t modem_device_is_usb_transport(void)
{
    return (modem_transport == MODEM_TRANSPORT_USB_AT) ? 1u : 0u;
}

uint8_t modem_device_at_requires_disconnect(void)
{
    /* USB cellular modules run AT on a dedicated virtual serial port while
     * network data flows over NCM/RNDIS, so no disconnect is needed.
     * Standard UART modules share a single UART with PPP and must drop PPP. */
    if (modem_transport == MODEM_TRANSPORT_USB_AT) {
        return 0u;
    }
    return 1u;
}

uint8_t modem_device_is_at_ready(void)
{
    if (modem_state != MODEM_STATE_INIT) {
        return 0u;
    }
    if (modem_transport == MODEM_TRANSPORT_USB_AT) {
        return usbh_quectel_at_is_ready() ? 1u : 0u;
    }
    return (modem_transport == MODEM_TRANSPORT_UART7) ? 1u : 0u;
}

void modem_device_set_event_cb(modem_event_cb_t cb)
{
    s_modem_event_cb = cb;
}

static uint8_t modem_qping_async_done_cb(const char *line, uint16_t post_ok_count, void *user_data)
{
    (void)post_ok_count;
    (void)user_data;
    if (line == NULL || strncasecmp(line, "+QPING:", 7) != 0) {
        return 0;
    }
    /* Per-packet lines contain quoted IP ("8.8.8.8"); final summary line has no quotes
     * and >= 3 commas: +QPING: <finresult>,<sent>,<rcvd>,<lost>[,<min>,<max>,<avg>]. */
    if (strchr(line, '"') == NULL) {
        int commas = 0;
        for (const char *p = line; *p != '\0'; p++) {
            if (*p == ',') commas++;
        }
        if (commas >= 3) {
            return 1;
        }
    }
    return 0;
}

static uint8_t modem_prefix_async_done_cb(const char *line, uint16_t post_ok_count, void *user_data)
{
    const char *prefix = (const char *)user_data;
    (void)post_ok_count;
    if (line == NULL || prefix == NULL) return 0;
    return (strncasecmp(line, prefix, strlen(prefix)) == 0) ? 1u : 0u;
}

int modem_device_send_at(const char *at_cmd, char *resp_buf, size_t resp_buf_size, uint32_t timeout_ms)
{
    char cmd_buf[MODEM_AT_CMD_LEN_MAXIMUM];
    char **rsp_bufs = NULL;
    size_t cmd_len;
    int ret;
    size_t offset = 0;
    uint32_t post_ok_total_ms = 0;
    uint32_t first_async_ms = 350;
    uint32_t next_async_ms = 800;
    uint8_t post_ok_only_on_bare_ok = 1;
    at_async_done_cb_t done_cb = NULL;
    void *done_user_data = NULL;
    const char *trimmed_cmd;

    if (at_cmd == NULL || at_cmd[0] == '\0' || resp_buf == NULL || resp_buf_size == 0) {
        return MODEM_ERR_INVALID_ARG;
    }
    resp_buf[0] = '\0';

    if (!modem_device_is_at_ready()) {
        return (modem_state == MODEM_STATE_LINK_LOST ||
                (modem_transport == MODEM_TRANSPORT_USB_AT && !usbh_quectel_at_is_ready()))
                   ? MODEM_ERR_HW_NOT_CNT
                   : MODEM_ERR_INVALID_STATE;
    }

    trimmed_cmd = at_cmd;
    while (*trimmed_cmd == ' ' || *trimmed_cmd == '\t') trimmed_cmd++;

    cmd_len = strlen(trimmed_cmd);
    if (cmd_len == 0 || cmd_len >= sizeof(cmd_buf) - 3) {
        return MODEM_ERR_INVALID_SIZE;
    }
    memcpy(cmd_buf, trimmed_cmd, cmd_len);
    while (cmd_len > 0 && (cmd_buf[cmd_len - 1] == '\r' || cmd_buf[cmd_len - 1] == '\n')) {
        cmd_len--;
    }
    cmd_buf[cmd_len++] = '\r';
    cmd_buf[cmd_len++] = '\n';
    cmd_buf[cmd_len] = '\0';

    if (timeout_ms == 0) timeout_ms = 5000;
    post_ok_total_ms = timeout_ms;

    /* Detect two-phase async commands that respond OK immediately and emit results later. */
    if (strncasecmp(trimmed_cmd, "AT+QPING=", 9) == 0 && trimmed_cmd[9] != '?') {
        char args_copy[MODEM_AT_CMD_LEN_MAXIMUM];
        char *f[6] = {0};
        int nf;
        int32_t ping_to_s = 4;
        int32_t ping_num = 4;
        uint32_t calc_ms;

        modem_copy_trimmed(args_copy, sizeof(args_copy), trimmed_cmd + 9, 0);
        nf = modem_split_csv(args_copy, f, 6);
        if (nf >= 3 && modem_parse_int_field(f[2], &ping_to_s)) {
            if (ping_to_s < 1) ping_to_s = 1;
            if (ping_to_s > 10) ping_to_s = 10;
        }
        if (nf >= 4 && modem_parse_int_field(f[3], &ping_num)) {
            if (ping_num < 1) ping_num = 1;
            if (ping_num > 10) ping_num = 10;
        }
        calc_ms = (uint32_t)((ping_to_s * ping_num + 4) * 1000);
        if (calc_ms > 22000U) calc_ms = 22000U;
        post_ok_total_ms = (timeout_ms > calc_ms) ? timeout_ms : calc_ms;
        first_async_ms = (uint32_t)((ping_to_s + 2) * 1000);
        if (first_async_ms < 2500U) first_async_ms = 2500U;
        if (first_async_ms > 8000U) first_async_ms = 8000U;
        next_async_ms = first_async_ms;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_qping_async_done_cb;
    } else if (strncasecmp(trimmed_cmd, "AT+QIDNSGIP=", 12) == 0 && trimmed_cmd[12] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 600U;
        post_ok_only_on_bare_ok = 0;
    } else if (strncasecmp(trimmed_cmd, "AT+QNTP=", 8) == 0 && trimmed_cmd[8] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QNTP:";
    } else if (strncasecmp(trimmed_cmd, "AT+QHTTPGET", 11) == 0 && trimmed_cmd[11] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QHTTPGET:";
    } else if (strncasecmp(trimmed_cmd, "AT+QHTTPPOST", 12) == 0 && trimmed_cmd[12] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QHTTPPOST:";
    } else if (strncasecmp(trimmed_cmd, "AT+QIOPEN=", 10) == 0 && trimmed_cmd[10] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QIOPEN:";
    } else if (strncasecmp(trimmed_cmd, "AT+QMTOPEN=", 11) == 0 && trimmed_cmd[11] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QMTOPEN:";
    } else if (strncasecmp(trimmed_cmd, "AT+QMTCONN=", 11) == 0 && trimmed_cmd[11] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QMTCONN:";
    } else if (strncasecmp(trimmed_cmd, "AT+QCELLLOC", 11) == 0 && trimmed_cmd[11] != '?') {
        post_ok_total_ms = (timeout_ms > 10000U) ? timeout_ms : 10000U;
        first_async_ms = post_ok_total_ms;
        next_async_ms = 300U;
        post_ok_only_on_bare_ok = 0;
        done_cb = modem_prefix_async_done_cb;
        done_user_data = (void *)"+QCELLLOC:";
    }

    rsp_bufs = modem_device_malloc_rsp_bufs(MODEM_AT_RSP_MAX_LINE_NUM);
    if (rsp_bufs == NULL) {
        return MODEM_ERR_MEM;
    }

    ret = modem_at_cmd_wait_async(&modem_at_handle, cmd_buf, rsp_bufs, MODEM_AT_RSP_MAX_LINE_NUM,
                                  timeout_ms, post_ok_total_ms, first_async_ms, next_async_ms,
                                  post_ok_only_on_bare_ok, done_cb, done_user_data);
    if (ret < 0) {
        modem_device_free_rsp_bufs(rsp_bufs, MODEM_AT_RSP_MAX_LINE_NUM);
        return ret;
    }

    for (int i = 0; i < ret; i++) {
        if (rsp_bufs[i] == NULL || rsp_bufs[i][0] == '\0') continue;
        int n = snprintf(resp_buf + offset, resp_buf_size - offset, "%s%s",
                         (offset > 0) ? "\r\n" : "", rsp_bufs[i]);
        if (n < 0 || (size_t)n >= resp_buf_size - offset) {
            offset = resp_buf_size - 1;
            break;
        }
        offset += (size_t)n;
    }
    resp_buf[offset] = '\0';

    modem_device_free_rsp_bufs(rsp_bufs, MODEM_AT_RSP_MAX_LINE_NUM);
    return (ret > 0) ? MODEM_OK : MODEM_ERR_TIMEOUT;
}

static int modem_net_ppp_recv_callback(uint8_t *p_data, uint16_t len)
{
    LOG_SIMPLE("ppp_recv_callback: %d.\r\n", len);
    return MODEM_OK;
}

static int modem_cmd_deal_cmd(int argc, char* argv[])
{
    int ret = MODEM_OK, i = 0;
    uint32_t timeout = 2000;

    if (argc < 2) {
        LOG_SIMPLE("Usage: modem <init|init_usb|init_uart|deinit|status|info|autodial|into_ppp|exit_ppp|wait_sim_ready|restart_network|AT...>");
        return -1;
    }

    if (strcmp(argv[1], "init") == 0) {
        ret = modem_device_init();
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem init failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem init success (transport=%s)!",
                   modem_device_is_usb_transport() ? "USB" : "UART");
        return 0;
    } else if (strcmp(argv[1], "init_usb") == 0) {
        ret = modem_device_init_usb(5000);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem USB init failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem USB init success!");
        return 0;
    } else if (strcmp(argv[1], "init_uart") == 0) {
        ret = modem_device_init_uart();
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem UART init failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem UART init success!");
        return 0;
    } else if (strcmp(argv[1], "deinit") == 0) {
        ret = modem_device_deinit();
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem deinit failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem deinit success!");
        return 0;
    } else if (strcmp(argv[1], "status") == 0) {
        const char *st_str = "UNINIT";
        if (modem_state == MODEM_STATE_INIT) st_str = "INIT";
        else if (modem_state == MODEM_STATE_PPP) st_str = "PPP";
        else if (modem_state == MODEM_STATE_LINK_LOST) st_str = "LINK_LOST";
        const char *tr_str = (modem_transport == MODEM_TRANSPORT_USB_AT) ? "USB_AT" :
                             (modem_transport == MODEM_TRANSPORT_UART7)  ? "UART7"  : "NONE";
        LOG_SIMPLE("modem state=%s transport=%s at_ready=%u at_requires_disconnect=%u",
                   st_str, tr_str, (unsigned)modem_device_is_at_ready(),
                   (unsigned)modem_device_at_requires_disconnect());
        return 0;
    } else if (strcmp(argv[1], "info") == 0) {
        modem_info_t info;
        memset(&info, 0, sizeof(info));
        ret = modem_device_get_info(&info, 1);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem info failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("Manufacturer: %s | Model: %s | Version: %s", info.manufacturer, info.model_name, info.version);
        LOG_SIMPLE("Transport: %s | IMEI: %s | SIM: %s", info.transport, info.imei, info.sim_status);
        LOG_SIMPLE("IMSI: %s | ICCID: %s | PLMN: %s | Operator: %s", info.imsi, info.iccid, info.plmn_id, info.operator);
        LOG_SIMPLE("Net: %s | Band: %s | Duplex: %s | BW: %s | Reg: %s",
                   info.network_type, info.band, info.duplex_mode, info.bandwidth, info.registration_status);
        LOG_SIMPLE("LAC/TAC: %s | CellID: %s | ARFCN: %ld | PCI: %ld",
                   info.lac, info.cell_id, (long)info.arfcn, (long)info.pci);
        LOG_SIMPLE("CSQ: %d (lv=%d) | RSSI: %d dBm | RSRP: %ld | RSRQ: %ld | SINR: %ld",
                   info.csq_value, info.csq_level, info.rssi,
                   (long)info.rsrp, (long)info.rsrq, (long)info.sinr);
        return 0;
    } else if (strcmp(argv[1], "autodial") == 0) {
        int en = 0, conn = 0;
        if (argc >= 3 && strcmp(argv[2], "ensure") == 0) {
            ret = modem_device_ensure_netdev_autodial(1);
            LOG_SIMPLE("modem ensure autodial ret=%d", ret);
            return (ret == MODEM_OK) ? 0 : -1;
        }
        ret = modem_device_get_netdev_autodial(1, &en, &conn);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem get autodial failed(ret=%d)", ret);
            return -1;
        }
        LOG_SIMPLE("modem QNETDEVCTL cid=1 autodial=%d connected=%d", en, conn);
        return 0;
    } else if (strcmp(argv[1], "into_ppp") == 0) {
        ret = modem_device_into_ppp(modem_net_ppp_recv_callback);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem into ppp failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem into ppp success!");
        return 0;
    } else if (strcmp(argv[1], "exit_ppp") == 0) {
        ret = modem_device_exit_ppp(1);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem exit ppp failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem exit ppp success!");
        return 0;
    } else if (strcmp(argv[1], "wait_sim_ready") == 0) {
        ret = modem_device_wait_sim_ready(5000);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem wait sim ready failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem wait sim ready success!");
        return 0;
    } else if ((argv[1][0] == 'A' || argv[1][0] == 'a') &&
               (argv[1][1] == 'T' || argv[1][1] == 't')) {
        char resp_buf[1024] = {0};
        if (!modem_device_is_at_ready()) {
            LOG_SIMPLE("modem AT is not ready (state=%d, transport=%d)!", (int)modem_state, (int)modem_transport);
            return -1;
        }
        for (i = 2; i < argc - 1; i++) {
            if (strcmp(argv[i], "-t") == 0) {
                timeout = (uint32_t)atoi(argv[i + 1]);
                i++;
            }
        }
        ret = modem_device_send_at(argv[1], resp_buf, sizeof(resp_buf), timeout);
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem at failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("%s", resp_buf);
        return 0;
    } else if (strcmp(argv[1], "restart_network") == 0) {
        ret = modem_device_restart_network();
        if (ret != MODEM_OK) {
            LOG_SIMPLE("modem restart network failed(ret = %d)!", ret);
            return -1;
        }
        LOG_SIMPLE("modem restart network success!");
        return 0;
    }
    return -1;
}

debug_cmd_reg_t modem_cmd_table[] = {
    {"modem", "modem test", modem_cmd_deal_cmd},
};

void modem_device_register(void)
{
    debug_cmdline_register(modem_cmd_table, sizeof(modem_cmd_table) / sizeof(modem_cmd_table[0]));
}
