#include "scp_relay.h"

#if CONFIG_BRIDGE_SCP_RELAY_PORT
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/ip4_addr.h"
#include "pppos_bridge.h"

static const char *TAG = "scp_relay";
static QueueHandle_t updates;
static _Atomic(const char *) state = "waiting for Wi-Fi and PPP";

const char *scp_relay_state(void)
{
    return state;
}

static void socket_error(const char *operation, int err)
{
    ESP_LOGE(TAG, "%s: errno=%d (%s)", operation, err, strerror(err));
}

typedef struct {
    uint32_t wifi, local, peer;
} link_t;

typedef struct {
    unsigned char bytes[CONFIG_LWIP_TCP_MSS];
    size_t offset, len;
    bool eof;
} pending_t;

/* A successful send() means lwIP buffered the bytes, not that the UART
 * transmitted them. Pace only Wi-Fi -> PPP. Allow 20% for framing, TCP,
 * other traffic and scheduling, with at most two MSS of idle credit. */
#define UPLOAD_BPS ((CONFIG_BRIDGE_UART_BAUDRATE / 10U) * 4U / 5U)
#define BURST_BYTES (2U * CONFIG_LWIP_TCP_MSS)

typedef struct {
    TickType_t last;
    uint32_t credit;
    bool congested;
} upload_pacer_t;

static bool upload_ready(upload_pacer_t *p, size_t pending)
{
    TickType_t now = xTaskGetTickCount();
    TickType_t ticks = now - p->last;
    p->last = now;
    /* Credit is in bytes times tick rate, so partial ticks don't accumulate
     * rounding errors. Unsigned subtraction also handles tick wraparound. */
    uint64_t credit = p->credit + (uint64_t)ticks * UPLOAD_BPS;
    uint32_t cap = BURST_BYTES * configTICK_RATE_HZ;
    p->credit = credit > cap ? cap : (uint32_t)credit;
    pppos_status_t status;
    pppos_bridge_get_status(&status);
    if (status.tx_queued_bytes >= CONFIG_BRIDGE_PPP_TX_STREAM_SIZE / 4) {
        p->congested = true;
    } else if (status.tx_queued_bytes <= CONFIG_BRIDGE_PPP_TX_STREAM_SIZE / 8) {
        p->congested = false;
    }
    if (p->congested) p->credit = 0;
    size_t need = pending ? pending : CONFIG_LWIP_TCP_MSS;
    return p->credit >= need * configTICK_RATE_HZ;
}

/* One session, one task. Never read a second chunk until the opposite TCP
 * socket accepts the first. The Wi-Fi receive window can then close naturally.
 * Keep the reverse direction active even when one send buffer is full. */
static void relay_session(int client, int peer)
{
    static pending_t buf[2];
    const int fd[] = {client, peer};
    int nfds = (client > peer ? client : peer) + 1;
    TickType_t activity = xTaskGetTickCount();
    upload_pacer_t pace = { .last = activity, .credit = BURST_BYTES * configTICK_RATE_HZ };
    for (int i = 0; i < 2; ++i) {
        buf[i].offset = buf[i].len = 0;
        buf[i].eof = false;
    }

    while (!uxQueueMessagesWaiting(updates) && !(buf[0].eof && buf[1].eof)) {
        bool pause_upload = !buf[0].eof && !upload_ready(&pace, buf[0].len);
        if (pause_upload && buf[1].eof) {
            vTaskDelay(1);
            if (xTaskGetTickCount() - activity >= pdMS_TO_TICKS(120000)) return;
            continue;
        }
        fd_set rd, wr;
        FD_ZERO(&rd);
        FD_ZERO(&wr);
        for (int i = 0; i < 2; ++i) {
            if (buf[i].eof || (i == 0 && pause_upload)) continue;
            if (buf[i].len) FD_SET(fd[1-i], &wr);
            else FD_SET(fd[i], &rd);
        }
        /* While uploading is paused, still forward all reverse traffic. */
        struct timeval tv = {0, pause_upload ? 1000000 / configTICK_RATE_HZ : 250000};
        int ready = select(nfds, &rd, &wr, NULL, &tv);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || xTaskGetTickCount() - activity >= pdMS_TO_TICKS(120000)) return;
        if (!ready) continue;
        for (int i = 0; i < 2; ++i) {
            pending_t *p = &buf[i];
            if (p->eof || (i == 0 && pause_upload)) continue;
            int src = fd[i], dst = fd[1-i];
            if (!p->len && FD_ISSET(src, &rd)) {
                int n = recv(src, p->bytes, sizeof(p->bytes), 0);
                if (n < 0 && (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)) continue;
                if (n < 0) return;
                if (!n) {
                    p->eof = true;
                    shutdown(dst, SHUT_WR);
                    continue;
                }
                p->offset = 0;
                p->len = (size_t)n;
            } else if (!p->len || !FD_ISSET(dst, &wr)) {
                continue;
            }
            int n = send(dst, p->bytes + p->offset, p->len, 0);
            if (n < 0 && (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR)) continue;
            if (n <= 0) return;
            if (i == 0) pace.credit -= (uint32_t)n * configTICK_RATE_HZ;
            p->offset += (size_t)n;
            p->len -= (size_t)n;
            activity = xTaskGetTickCount();
        }
    }
}

static int bound_socket(uint32_t ip, uint16_t port)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(port),
                                .sin_addr.s_addr = ip };
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        socket_error(port ? "SoftAP socket" : "PPP socket", errno);
        return -1;
    }
    int yes = 1;
    if (port && setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0)
        socket_error("SO_REUSEADDR", errno);
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        socket_error(port ? "SoftAP fcntl" : "PPP fcntl", errno);
        close(fd);
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        socket_error(port ? "SoftAP bind" : "PPP bind", errno);
        close(fd);
        return -1;
    }
    return fd;
}

static bool connect_ssh(int fd, uint32_t peer)
{
    struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(22),
                               .sin_addr.s_addr = peer };
    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) return true;
    if (errno != EINPROGRESS) {
        socket_error("connect KR260:22", errno);
        return false;
    }
    for (int i = 0; i < 40 && !uxQueueMessagesWaiting(updates); ++i) {
        struct timeval tv = {0, 250000};
        fd_set wr, ex;
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(fd, &wr);
        FD_SET(fd, &ex);
        int ready = select(fd + 1, NULL, &wr, &ex, &tv);
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        int err = 0;
        socklen_t len = sizeof(err);
        if (ready < 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) {
            socket_error("check connect KR260:22", errno);
            return false;
        }
        if (err || !FD_ISSET(fd, &wr)) {
            socket_error("connect KR260:22", err ? err : ECONNABORTED);
            return false;
        }
        return true;
    }
    if (!uxQueueMessagesWaiting(updates)) socket_error("connect KR260:22", ETIMEDOUT);
    return false;
}

static void relay_task(void *arg)
{
    (void)arg;
    link_t link = {0};
    for (;;) {
        /* Retry failed listeners with the last valid addresses. A new
         * link event interrupts the delay, including a real disconnect. */
        bool active = link.wifi && link.local && link.peer;
        state = active ? "retrying listener" : "waiting for Wi-Fi and PPP";
        link_t next;
        if (xQueueReceive(updates, &next, active ? pdMS_TO_TICKS(2000) : portMAX_DELAY) == pdTRUE)
            link = next;
        if (!link.wifi || !link.local || !link.peer) continue;
        state = "starting";
        int listener = bound_socket(link.wifi, CONFIG_BRIDGE_SCP_RELAY_PORT);
        if (listener < 0) continue;
        if (listen(listener, 1) < 0) {
            socket_error("SoftAP listen", errno);
            close(listener);
            continue;
        }
        state = "listening";
        ESP_LOGI(TAG, "SoftAP SCP relay ready: TCP %d -> KR260:22", CONFIG_BRIDGE_SCP_RELAY_PORT);
        ip4_addr_t ap = { .addr = link.wifi };
        char addr[16];
        ESP_LOGI(TAG, "SCP upload: scp -P %d <file> qnxuser@%s:/tmp/ (limit %u B/s)",
                 CONFIG_BRIDGE_SCP_RELAY_PORT, ip4addr_ntoa_r(&ap, addr, sizeof(addr)),
                 (unsigned)UPLOAD_BPS);
        while (!uxQueueMessagesWaiting(updates)) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(listener, &rd);
            struct timeval tv = {0, 250000};
            int n = select(listener + 1, &rd, NULL, NULL, &tv);
            if (n < 0 && errno != EINTR) {
                socket_error("SoftAP listener select", errno);
                break;
            }
            if (n <= 0 || uxQueueMessagesWaiting(updates)) continue;
            int client = accept(listener, NULL, NULL);
            if (client < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                    errno == ECONNABORTED) continue;
                socket_error("SoftAP accept", errno);
                break;
            }
            state = "connecting to KR260:22";
            ESP_LOGI(TAG, "Accepted client on TCP %d, connecting to KR260:22",
                     CONFIG_BRIDGE_SCP_RELAY_PORT);
            if (fcntl(client, F_SETFL, O_NONBLOCK) < 0) {
                socket_error("client fcntl", errno);
                close(client);
                state = "listening";
                continue;
            }
            int upstream = bound_socket(link.local, 0);
            if (upstream >= 0 && connect_ssh(upstream, link.peer)) {
                state = "connected";
                pppos_status_t before, after;
                pppos_bridge_get_status(&before);
                ESP_LOGI(TAG, "SCP relay connected, upload pacing active");
                relay_session(client, upstream);
                pppos_bridge_get_status(&after);
                ESP_LOGI(TAG, "Relay ended: link_update=%d, TX_drop_delta=%lu B",
                         uxQueueMessagesWaiting(updates) != 0,
                         (unsigned long)(after.tx_drop_bytes - before.tx_drop_bytes));
            } else {
                ESP_LOGW(TAG, "Could not connect to KR260 SSH");
            }
            if (upstream >= 0) close(upstream);
            close(client);
            state = "listening";
        }
        close(listener);
    }
}

void scp_relay_update(uint32_t wifi_ip, uint32_t ppp_ip, uint32_t peer_ip)
{
    const link_t link = {wifi_ip, ppp_ip, peer_ip};
    if (!updates) {
        if (!wifi_ip || !ppp_ip || !peer_ip) return;
        if (CONFIG_BRIDGE_SCP_RELAY_PORT == CONFIG_BRIDGE_FWD_SSH_EXT_PORT ||
            CONFIG_BRIDGE_SCP_RELAY_PORT == CONFIG_BRIDGE_FWD_HTTP_EXT_PORT
#if CONFIG_BRIDGE_FWD_ENABLE_EXTRA_PORT
            || CONFIG_BRIDGE_SCP_RELAY_PORT == CONFIG_BRIDGE_FWD_EXTRA_EXT_PORT
#endif
        ) {
            state = "port conflict";
            ESP_LOGE(TAG, "SCP relay disabled: port already mapped");
            return;
        }
        updates = xQueueCreate(1, sizeof(link_t));
        if (!updates || xTaskCreate(relay_task, "scp_relay", 4096, NULL, 6, NULL) != pdPASS) {
            if (updates) vQueueDelete(updates);
            updates = NULL;
            state = "out of memory";
            ESP_LOGE(TAG, "Insufficient memory for SCP relay");
            return;
        }
    }
    xQueueOverwrite(updates, &link);
}
#endif
