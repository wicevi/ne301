/**
 * @file    iperf3_client.c
 * @brief   Lightweight iperf3 TCP client CLI (upload & reverse -R, -P 1..4).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <inttypes.h>
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/errno.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "Log/debug.h"
#include "iperf_test.h"
#include "mem.h"

#define IPERF3_DEFAULT_PORT        5201
#define IPERF3_DEFAULT_BUFSZ       (16 * 1024)
#define IPERF3_DEFAULT_WINDOW      (256 * 1024)
#define IPERF3_DEFAULT_TIME_SEC    10
#define IPERF3_DEFAULT_INTERVAL    1
#define IPERF3_MAX_PARALLEL        4
#define IPERF3_COOKIE_SIZE         37
#define IPERF3_JSON_MAX            1536
#define IPERF3_IO_WAIT_MS          2000
#define IPERF3_CTRL_TIMEOUT_MS     10000
#define IPERF3_HOST_MAX            128

/* Standard iperf3 control-channel state codes (signed 8-bit on wire). */
#define IPERF3_TEST_START          1
#define IPERF3_TEST_RUNNING        2
#define IPERF3_TEST_END            4
#define IPERF3_PARAM_EXCHANGE      9
#define IPERF3_CREATE_STREAMS      10
#define IPERF3_EXCHANGE_RESULTS    13
#define IPERF3_DISPLAY_RESULTS     14
#define IPERF3_DONE                16
#define IPERF3_CLIENT_TERMINATE    254
#define IPERF3_SERVER_TERMINATE    255

typedef struct {
    char host[IPERF3_HOST_MAX];
    int port;
    int time_sec;
    int interval_sec;
    int blksize;
    int window;
    int parallel;
    uint8_t reverse;
} iperf3_arg_t;

/* 0 = idle, 1 = running, 2 = stop requested */
static volatile uint8_t g_iperf3_status = 0;

static int iperf3_recvn(int fd, void *buf, size_t len, uint32_t timeout_ms)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    uint32_t t0 = sys_now();

    while (got < len) {
        if (g_iperf3_status == 2) {
            return -2;
        }
        uint32_t elapsed = sys_now() - t0;
        if (elapsed >= timeout_ms) {
            return -3;
        }
        uint32_t rem = timeout_ms - elapsed;
        if (rem > 500U) {
            rem = 500U;
        }
        fd_set rfds;
        struct timeval tv;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = (long)(rem / 1000U);
        tv.tv_usec = (long)((rem % 1000U) * 1000U);
        int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
        if (sr < 0) {
            return -1;
        }
        if (sr == 0) {
            continue;
        }
        int r = recv(fd, p + got, len - got, 0);
        if (r <= 0) {
            return (r == 0) ? 0 : -1;
        }
        got += (size_t)r;
    }
    return (int)got;
}

static int iperf3_sendall(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;

    while (sent < len) {
        if (g_iperf3_status == 2) {
            return -2;
        }
        int r = send(fd, p + sent, len - sent, 0);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                osDelay(2);
                continue;
            }
            return -1;
        }
        if (r == 0) {
            return -1;
        }
        sent += (size_t)r;
    }
    return (int)sent;
}

static void iperf3_make_cookie(char cookie[IPERF3_COOKIE_SIZE])
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    uint32_t seed = sys_now() ^ 0x5A3C96A5U;

    for (int i = 0; i < IPERF3_COOKIE_SIZE - 1; i++) {
        seed = seed * 1664525U + 1013904223U;
        cookie[i] = alphabet[(seed >> 24) & 31U];
    }
    cookie[IPERF3_COOKIE_SIZE - 1] = '\0';
}

static int iperf3_send_json(int fd, const char *json)
{
    uint32_t len = (uint32_t)strlen(json);
    uint32_t nlen = htonl(len);

    if (iperf3_sendall(fd, &nlen, sizeof(nlen)) < 0) {
        return -1;
    }
    if (iperf3_sendall(fd, json, len) < 0) {
        return -1;
    }
    return 0;
}

static int iperf3_recv_json_discard(int fd, uint32_t timeout_ms)
{
    uint32_t nlen = 0;
    uint8_t sink[256];

    if (iperf3_recvn(fd, &nlen, sizeof(nlen), timeout_ms) != (int)sizeof(nlen)) {
        return -1;
    }
    uint32_t rem = ntohl(nlen);
    if (rem > 64U * 1024U) {
        return -1;
    }
    while (rem > 0) {
        size_t chunk = (rem > sizeof(sink)) ? sizeof(sink) : (size_t)rem;
        if (iperf3_recvn(fd, sink, chunk, timeout_ms) != (int)chunk) {
            return -1;
        }
        rem -= (uint32_t)chunk;
    }
    return 0;
}

static int iperf3_resolve_host(const char *host, int port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);

    ip4_addr_t ip4;
    if (ip4addr_aton(host, &ip4)) {
        out->sin_addr.s_addr = ip4.addr;
        return 0;
    }

    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || res == NULL) {
        return -1;
    }
    struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
    out->sin_addr = sin->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static void iperf3_tune_socket(int fd, int window, int timeout_ms)
{
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    if (window > 0) {
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &window, sizeof(window));
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof(window));
    }
    if (timeout_ms > 0) {
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout_ms, sizeof(timeout_ms));
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
    }
}

static void iperf3_client_task(void *args)
{
    iperf3_arg_t *arg = (iperf3_arg_t *)args;
    int ctrl_fd = -1;
    int data_fds[IPERF3_MAX_PARALLEL];
    uint64_t stream_bytes[IPERF3_MAX_PARALLEL];
    uint8_t *io_buf = NULL;
    char *json_buf = NULL;
    char cookie[IPERF3_COOKIE_SIZE];
    struct sockaddr_in srv_addr;
    uint8_t nstreams = 0;
    uint32_t run_ms_total = 0;
    int i;

    for (i = 0; i < IPERF3_MAX_PARALLEL; i++) {
        data_fds[i] = -1;
        stream_bytes[i] = 0;
    }

    if (arg == NULL) {
        g_iperf3_status = 0;
        vTaskDelete(NULL);
        return;
    }

    LOG_SIMPLE("Start iperf3 client: %s:%d (%s, P=%d, t=%ds, i=%ds, l=%d, w=%d)",
               arg->host, arg->port, arg->reverse ? "reverse/RX" : "upload/TX",
               arg->parallel, arg->time_sec, arg->interval_sec, arg->blksize, arg->window);

    io_buf = (uint8_t *)hal_mem_alloc((uint32_t)arg->blksize, MEM_LARGE);
    json_buf = (char *)hal_mem_alloc(IPERF3_JSON_MAX, MEM_LARGE);
    if (io_buf == NULL || json_buf == NULL) {
        LOG_SIMPLE("iperf3: malloc buf failed");
        goto cleanup;
    }
    for (i = 0; i < arg->blksize; i++) {
        io_buf[i] = (uint8_t)('0' + (i % 10));
    }

    if (iperf3_resolve_host(arg->host, arg->port, &srv_addr) != 0) {
        LOG_SIMPLE("iperf3: resolve host '%s' failed", arg->host);
        goto cleanup;
    }

    ctrl_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (ctrl_fd < 0) {
        LOG_SIMPLE("iperf3: ctrl socket failed (errno=%d)", errno);
        goto cleanup;
    }
    iperf3_tune_socket(ctrl_fd, 0, IPERF3_IO_WAIT_MS);

    if (connect(ctrl_fd, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) < 0) {
        LOG_SIMPLE("iperf3: ctrl connect failed (errno=%d)", errno);
        goto cleanup;
    }

    iperf3_make_cookie(cookie);
    if (iperf3_sendall(ctrl_fd, cookie, IPERF3_COOKIE_SIZE) != IPERF3_COOKIE_SIZE) {
        LOG_SIMPLE("iperf3: cookie send failed");
        goto cleanup;
    }
    LOG_SIMPLE("iperf3: connected, waiting server...");

    while (1) {
        uint8_t state = 0;
        int rr = iperf3_recvn(ctrl_fd, &state, 1, IPERF3_CTRL_TIMEOUT_MS);
        if (rr == -2) {
            uint8_t term = IPERF3_CLIENT_TERMINATE;
            (void)send(ctrl_fd, &term, 1, 0);
            LOG_SIMPLE("iperf3: client terminate");
            break;
        }
        if (rr == -3) {
            LOG_SIMPLE("iperf3: ctrl timeout waiting state");
            break;
        }
        if (rr <= 0) {
            LOG_SIMPLE("iperf3: ctrl recv failed");
            break;
        }

        if (state == IPERF3_PARAM_EXCHANGE) {
            if (arg->reverse) {
                snprintf(json_buf, IPERF3_JSON_MAX,
                         "{\"tcp\":true,\"omit\":0,\"time\":%d,\"parallel\":%d,"
                         "\"len\":%d,\"window\":%d,\"reverse\":true,"
                         "\"client_version\":\"3.16\",\"nodelay\":true}",
                         arg->time_sec, arg->parallel, arg->blksize, arg->window);
            } else {
                snprintf(json_buf, IPERF3_JSON_MAX,
                         "{\"tcp\":true,\"omit\":0,\"time\":%d,\"parallel\":%d,"
                         "\"len\":%d,\"window\":%d,"
                         "\"client_version\":\"3.16\",\"nodelay\":true}",
                         arg->time_sec, arg->parallel, arg->blksize, arg->window);
            }
            if (iperf3_send_json(ctrl_fd, json_buf) != 0) {
                LOG_SIMPLE("iperf3: PARAM_EXCHANGE send failed");
                break;
            }
        } else if (state == IPERF3_CREATE_STREAMS) {
            int ok = 1;
            nstreams = (uint8_t)arg->parallel;
            for (i = 0; i < (int)nstreams; i++) {
                int dfd = socket(AF_INET, SOCK_STREAM, 0);
                if (dfd < 0) {
                    LOG_SIMPLE("iperf3: data socket failed");
                    ok = 0;
                    break;
                }
                iperf3_tune_socket(dfd, arg->window, IPERF3_IO_WAIT_MS);
                if (connect(dfd, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) < 0) {
                    LOG_SIMPLE("iperf3: data connect failed (errno=%d)", errno);
                    close(dfd);
                    ok = 0;
                    break;
                }
                if (iperf3_sendall(dfd, cookie, IPERF3_COOKIE_SIZE) != IPERF3_COOKIE_SIZE) {
                    LOG_SIMPLE("iperf3: data cookie failed");
                    close(dfd);
                    ok = 0;
                    break;
                }
                data_fds[i] = dfd;
            }
            if (!ok) {
                break;
            }
            LOG_SIMPLE("iperf3: data streams ready (P=%u)", (unsigned)nstreams);
        } else if (state == IPERF3_TEST_START) {
            /* Server prepares data phase, followed by TEST_RUNNING. */
        } else if (state == IPERF3_TEST_RUNNING) {
            uint32_t start_ms = sys_now();
            uint32_t last_ms = start_ms;
            uint32_t interval_ms = (uint32_t)arg->interval_sec * 1000U;
            uint32_t total_ms = (uint32_t)arg->time_sec * 1000U;
            uint64_t interval_bytes = 0;
            uint64_t total_bytes = 0;
            uint32_t delay_cnt = 0;
            const char *dir = arg->reverse ? "Recv" : "Send";
            int aborted = 0;

            LOG_SIMPLE("iperf3: TEST_RUNNING");
            while (1) {
                uint32_t now = sys_now();
                if (g_iperf3_status == 2 || (now - start_ms) >= total_ms) {
                    break;
                }

                fd_set rfds, wfds;
                struct timeval tv;
                int maxfd = ctrl_fd;
                FD_ZERO(&rfds);
                FD_ZERO(&wfds);
                FD_SET(ctrl_fd, &rfds);
                for (i = 0; i < (int)nstreams; i++) {
                    if (data_fds[i] >= 0) {
                        if (arg->reverse) {
                            FD_SET(data_fds[i], &rfds);
                        } else {
                            FD_SET(data_fds[i], &wfds);
                        }
                        if (data_fds[i] > maxfd) {
                            maxfd = data_fds[i];
                        }
                    }
                }
                tv.tv_sec = 0;
                tv.tv_usec = 100000; /* 100 ms tick for clean -t/-i/-x responsiveness */
                int sr = select(maxfd + 1, &rfds, arg->reverse ? NULL : &wfds, NULL, &tv);
                if (sr < 0) {
                    LOG_SIMPLE("iperf3: select failed (errno=%d)", errno);
                    aborted = 1;
                    break;
                }
                if (sr == 0) {
                    delay_cnt++;
                } else {
                    if (FD_ISSET(ctrl_fd, &rfds)) {
                        uint8_t next_st = 0;
                        int cr = recv(ctrl_fd, &next_st, 1, 0);
                        if (cr <= 0) {
                            LOG_SIMPLE("iperf3: ctrl closed during run");
                            aborted = 1;
                            break;
                        }
                        if (next_st == IPERF3_SERVER_TERMINATE || next_st == IPERF3_TEST_END) {
                            break;
                        }
                    }
                    for (i = 0; i < (int)nstreams; i++) {
                        int dfd = data_fds[i];
                        if (dfd < 0) {
                            continue;
                        }
                        if (arg->reverse) {
                            if (FD_ISSET(dfd, &rfds)) {
                                int n = recv(dfd, io_buf, (size_t)arg->blksize, 0);
                                if (n > 0) {
                                    stream_bytes[i] += (uint64_t)n;
                                    interval_bytes += (uint64_t)n;
                                    total_bytes += (uint64_t)n;
                                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                                    delay_cnt++;
                                } else {
                                    LOG_SIMPLE("iperf3: data recv failed (errno=%d)", errno);
                                    aborted = 1;
                                    break;
                                }
                            }
                        } else {
                            if (FD_ISSET(dfd, &wfds)) {
                                int n = send(dfd, io_buf, (size_t)arg->blksize, MSG_DONTWAIT);
                                if (n > 0) {
                                    stream_bytes[i] += (uint64_t)n;
                                    interval_bytes += (uint64_t)n;
                                    total_bytes += (uint64_t)n;
                                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                                    delay_cnt++;
                                } else {
                                    LOG_SIMPLE("iperf3: data send failed (errno=%d)", errno);
                                    aborted = 1;
                                    break;
                                }
                            }
                        }
                    }
                    if (aborted) {
                        break;
                    }
                }

                now = sys_now();
                uint32_t diff = now - last_ms;
                if (diff >= interval_ms) {
                    if (interval_bytes > 0) {
                        float mbps = ((float)interval_bytes * 8.0f) / ((float)diff * 1000.0f);
                        LOG_SIMPLE("[%u]iperf3 %s = %.4f Mbps (P=%u delay=%lu)!",
                                   (unsigned)now, dir, mbps, (unsigned)nstreams,
                                   (unsigned long)delay_cnt);
                    } else {
                        LOG_SIMPLE("[%u]iperf3 %s = 0 Mbps (P=%u delay=%lu)!",
                                   (unsigned)now, dir, (unsigned)nstreams,
                                   (unsigned long)delay_cnt);
                    }
                    interval_bytes = 0;
                    delay_cnt = 0;
                    last_ms = now;
                }
            }

            run_ms_total = sys_now() - start_ms;
            if (run_ms_total == 0) {
                run_ms_total = 1;
            }
            {
                float avg_mbps = ((float)total_bytes * 8.0f) / ((float)run_ms_total * 1000.0f);
                LOG_SIMPLE("iperf3 avg %s = %.4f Mbps (bytes=%lu, %lu ms)",
                           dir, avg_mbps, (unsigned long)total_bytes, (unsigned long)run_ms_total);
            }

            if (aborted) {
                break;
            }
            uint8_t end_cmd = (g_iperf3_status == 2) ? IPERF3_CLIENT_TERMINATE : IPERF3_TEST_END;
            (void)iperf3_sendall(ctrl_fd, &end_cmd, 1);
            if (g_iperf3_status == 2) {
                break;
            }
        } else if (state == IPERF3_EXCHANGE_RESULTS) {
            float dur_s = (float)run_ms_total / 1000.0f;
            int off = snprintf(json_buf, IPERF3_JSON_MAX,
                               "{\"cpu_util_total\":0,\"cpu_util_user\":0,"
                               "\"cpu_util_system\":0,\"sender_has_retransmits\":0,"
                               "\"streams\":[");
            for (i = 0; i < (int)nstreams && off > 0 && off < (IPERF3_JSON_MAX - 160); i++) {
                off += snprintf(json_buf + off, (size_t)(IPERF3_JSON_MAX - off),
                                "%s{\"id\":%d,\"bytes\":%lu,\"retransmits\":0,"
                                "\"jitter\":0,\"errors\":0,\"packets\":0,"
                                "\"start_time\":0,\"end_time\":%.3f}",
                                (i > 0) ? "," : "", i + 1,
                                (unsigned long)stream_bytes[i], dur_s);
            }
            if (off > 0 && off < (IPERF3_JSON_MAX - 4)) {
                snprintf(json_buf + off, (size_t)(IPERF3_JSON_MAX - off), "]}");
            }
            if (iperf3_send_json(ctrl_fd, json_buf) != 0) {
                LOG_SIMPLE("iperf3: results send failed");
                break;
            }
            if (iperf3_recv_json_discard(ctrl_fd, IPERF3_CTRL_TIMEOUT_MS) != 0) {
                LOG_SIMPLE("iperf3: results recv failed");
                break;
            }
        } else if (state == IPERF3_DISPLAY_RESULTS) {
            uint8_t done_cmd = IPERF3_DONE;
            (void)iperf3_sendall(ctrl_fd, &done_cmd, 1);
            LOG_SIMPLE("iperf3: done");
            break;
        } else if (state == IPERF3_SERVER_TERMINATE) {
            LOG_SIMPLE("iperf3: server terminated (prev session?)");
            break;
        } else if (state == IPERF3_CLIENT_TERMINATE) {
            LOG_SIMPLE("iperf3: client terminate");
            break;
        } else {
            LOG_SIMPLE("iperf3: unexpected state %u", (unsigned)state);
            break;
        }
    }

cleanup:
    for (i = 0; i < IPERF3_MAX_PARALLEL; i++) {
        if (data_fds[i] >= 0) {
            close(data_fds[i]);
            data_fds[i] = -1;
        }
    }
    if (ctrl_fd >= 0) {
        close(ctrl_fd);
    }
    if (io_buf != NULL) {
        hal_mem_free(io_buf);
    }
    if (json_buf != NULL) {
        hal_mem_free(json_buf);
    }
    hal_mem_free(arg);
    g_iperf3_status = 0;
    LOG_SIMPLE("iperf3 client stopped.");
    vTaskDelete(NULL);
}

static void iperf3_help(void)
{
    LOG_SIMPLE("Usage: iperf3 -c host [-p port] [-t sec] [-i sec] [-l bytes] [-w bytes] [-P n] [-R] [-x]");
    LOG_SIMPLE("  iperf3 -c 192.168.10.100 -p 5201 -t 15 -i 5 -P 4");
    LOG_SIMPLE("  iperf3 -c 192.168.10.100 -p 5201 -t 15 -i 5 -R -P 4 -w 262144");
}

int iperf3_test_cmd_deal(int argc, char *argv[])
{
    iperf3_arg_t *arg = NULL;
    uint8_t is_exit = 0;
    uint8_t has_host = 0;

    if (argc < 2) {
        iperf3_help();
        return -1;
    }

    arg = (iperf3_arg_t *)hal_mem_alloc(sizeof(iperf3_arg_t), MEM_ANY);
    if (arg == NULL) {
        LOG_SIMPLE("iperf3: oom");
        return -1;
    }
    memset(arg, 0, sizeof(*arg));
    arg->port = IPERF3_DEFAULT_PORT;
    arg->time_sec = IPERF3_DEFAULT_TIME_SEC;
    arg->interval_sec = IPERF3_DEFAULT_INTERVAL;
    arg->blksize = IPERF3_DEFAULT_BUFSZ;
    arg->window = IPERF3_DEFAULT_WINDOW;
    arg->parallel = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            iperf3_help();
            hal_mem_free(arg);
            return 0;
        } else if (strcmp(argv[i], "-x") == 0 || strcmp(argv[i], "--exit") == 0) {
            is_exit = 1;
        } else if (strcmp(argv[i], "-R") == 0 || strcmp(argv[i], "--reverse") == 0) {
            arg->reverse = 1;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--client") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            if (strcmp(argv[i + 1], "-x") == 0 || strcmp(argv[i + 1], "--exit") == 0) {
                is_exit = 1;
            } else {
                snprintf(arg->host, sizeof(arg->host), "%s", argv[i + 1]);
                has_host = 1;
            }
            i++;
        } else if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--time") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->time_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--interval") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->interval_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--len") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->blksize = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--window") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->window = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-P") == 0 || strcmp(argv[i], "--parallel") == 0) {
            if (i + 1 >= argc) {
                LOG_SIMPLE("iperf3: miss args");
                hal_mem_free(arg);
                return -1;
            }
            arg->parallel = atoi(argv[++i]);
        } else {
            LOG_SIMPLE("iperf3: unknown %s", argv[i]);
            iperf3_help();
            hal_mem_free(arg);
            return -1;
        }
    }

    if (is_exit) {
        hal_mem_free(arg);
        if (g_iperf3_status == 0) {
            LOG_SIMPLE("iperf3 already stopped");
            return -2;
        }
        g_iperf3_status = 2;
        return 0;
    }

    if (!has_host) {
        iperf3_help();
        hal_mem_free(arg);
        return -1;
    }

    if (arg->port <= 0 || arg->port > 65535) arg->port = IPERF3_DEFAULT_PORT;
    if (arg->time_sec < 1) arg->time_sec = 1;
    if (arg->interval_sec < 1) arg->interval_sec = 1;
    if (arg->blksize < 1024) arg->blksize = 1024;
    if (arg->blksize > 32 * 1024) arg->blksize = 32 * 1024;
    if (arg->window < 4096) arg->window = 4096;
    if (arg->parallel < 1) arg->parallel = 1;
    if (arg->parallel > IPERF3_MAX_PARALLEL) arg->parallel = IPERF3_MAX_PARALLEL;

    if (g_iperf3_status != 0) {
        LOG_SIMPLE("iperf3 already running");
        hal_mem_free(arg);
        return -2;
    }

    g_iperf3_status = 1;
    {
        sys_thread_t th = sys_thread_new("iperf3_client", iperf3_client_task, arg, 2048, 50);
        if (th.thread_handle == NULL) {
            g_iperf3_status = 0;
            hal_mem_free(arg);
            LOG_SIMPLE("iperf3: create task failed");
            return -1;
        }
    }
    return 0;
}

static debug_cmd_reg_t iperf3_cmd_table[] = {
    {"iperf3", "Iperf3 client.", iperf3_test_cmd_deal},
};

static void iperf3_cmd_register(void)
{
    debug_cmdline_register(iperf3_cmd_table, sizeof(iperf3_cmd_table) / sizeof(iperf3_cmd_table[0]));
}

void iperf_test_register(void)
{
    driver_cmd_register_callback("iperf3", iperf3_cmd_register);
}
