#include "scp_relay.h"

#if CONFIG_BRIDGE_SCP_RELAY_PORT
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "scp_relay";
static QueueHandle_t updates;

typedef struct {
    uint32_t wifi, local, peer;
} link_t;

typedef struct {
    unsigned char bytes[CONFIG_LWIP_TCP_MSS];
    size_t offset, len;
    bool eof;
} pending_t;

/* One session, one task. Never read a second chunk until the opposite TCP
 * socket accepts the first. The Wi-Fi receive window can then close naturally.
 * Keep the reverse direction active even when one send buffer is full. */
static void relay_session(int client, int peer)
{
    static pending_t buf[2];
    const int fd[] = {client, peer};
    int nfds = (client > peer ? client : peer) + 1;
    TickType_t activity = xTaskGetTickCount();
    for (int i = 0; i < 2; ++i) {
        buf[i].offset = buf[i].len = 0;
        buf[i].eof = false;
    }

    while (!uxQueueMessagesWaiting(updates) && !(buf[0].eof && buf[1].eof)) {
        fd_set rd, wr;
        FD_ZERO(&rd);
        FD_ZERO(&wr);
        for (int i = 0; i < 2; ++i) {
            if (buf[i].eof) continue;
            if (buf[i].len) FD_SET(fd[1-i], &wr);
            else FD_SET(fd[i], &rd);
        }
        struct timeval tv = {0, 250000};
        int ready = select(nfds, &rd, &wr, NULL, &tv);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || xTaskGetTickCount() - activity >= pdMS_TO_TICKS(120000)) return;
        if (!ready) continue;
        for (int i = 0; i < 2; ++i) {
            pending_t *p = &buf[i];
            if (p->eof) continue;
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
    if (fd < 0) return -1;
    int yes = 1;
    if (port) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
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
    if (errno != EINPROGRESS) return false;
    for (int i = 0; i < 40 && !uxQueueMessagesWaiting(updates); ++i) {
        struct timeval tv = {0, 250000};
        fd_set wr, ex;
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(fd, &wr);
        FD_SET(fd, &ex);
        int ready = select(fd + 1, NULL, &wr, &ex, &tv);
        if (!ready) continue;
        int err = 0;
        socklen_t len = sizeof(err);
        return ready > 0 && FD_ISSET(fd, &wr) &&
               getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && !err;
    }
    return false;
}

static void relay_task(void *arg)
{
    (void)arg;
    link_t link;
    for (;;) {
        xQueueReceive(updates, &link, portMAX_DELAY);
        if (!link.wifi || !link.local || !link.peer) continue;
        int listener = bound_socket(link.wifi, CONFIG_BRIDGE_SCP_RELAY_PORT);
        if (listener < 0 || listen(listener, 1) < 0) {
            ESP_LOGE(TAG, "Cannot start SCP relay on %d", CONFIG_BRIDGE_SCP_RELAY_PORT);
            if (listener >= 0) close(listener);
            continue;
        }
        ESP_LOGI(TAG, "SoftAP SCP relay ready: TCP %d -> KR260:22", CONFIG_BRIDGE_SCP_RELAY_PORT);
        while (!uxQueueMessagesWaiting(updates)) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(listener, &rd);
            struct timeval tv = {0, 250000};
            int n = select(listener + 1, &rd, NULL, NULL, &tv);
            if (n < 0 && errno != EINTR) break;
            if (n <= 0 || uxQueueMessagesWaiting(updates)) continue;
            int client = accept(listener, NULL, NULL);
            if (client < 0) continue;
            int upstream = bound_socket(link.local, 0);
            if (upstream >= 0 && fcntl(client, F_SETFL, O_NONBLOCK) == 0 &&
                connect_ssh(upstream, link.peer)) {
                ESP_LOGI(TAG, "SCP relay connected");
                relay_session(client, upstream);
            } else {
                ESP_LOGW(TAG, "Could not connect to KR260 SSH");
            }
            if (upstream >= 0) close(upstream);
            close(client);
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
            ESP_LOGE(TAG, "SCP relay disabled: port already mapped");
            return;
        }
        updates = xQueueCreate(1, sizeof(link_t));
        if (!updates || xTaskCreate(relay_task, "scp_relay", 4096, NULL, 6, NULL) != pdPASS) {
            if (updates) vQueueDelete(updates);
            updates = NULL;
            ESP_LOGE(TAG, "Insufficient memory for SCP relay");
            return;
        }
    }
    xQueueOverwrite(updates, &link);
}
#endif
