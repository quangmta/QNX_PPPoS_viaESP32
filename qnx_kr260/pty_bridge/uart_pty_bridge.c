/*
 * uart_pty_bridge.c
 *
 * Pure POSIX read()/write() bridge between a custom QNX 8.0 PL UART device
 * (e.g. /dev/pl_uart0) and a POSIX pseudo-terminal (PTY) slave so that QNX's
 * FreeBSD-ported `ppp` utility can operate on the custom UART even when the
 * PL UART driver does not implement termios (tcgetattr/tcsetattr), devctl,
 * or select()/ionotify().
 *
 * Architecture:
 *   QNX `ppp` <-> /dev/ppp_uart (symlink to /dev/ttypX) <-> [PTY master]
 *             <-> uart_pty_bridge (2 pthreads: read/write) <-> /dev/pl_uart0
 *             <-> ESP32 (PPPoS Client)
 *
 * Build (QNX 8.0 AArch64 target):
 *   make
 *
 * Build (Linux host test build):
 *   make linux
 */

#define _XOPEN_SOURCE 700

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "ppp_trace.h"

#ifdef __QNXNTO__
#include <sys/pathmgr.h>
#endif

#define DEFAULT_SYMLINK_PATH "/dev/ppp_uart"
#define IO_BUF_SIZE          1024
#define ZERO_READ_SLEEP_NS   1000000L /* 1 ms backoff if custom read() returns 0 */

/* Workers append under stats_lock. Main swaps batches before printing so
 * logging cannot hold up a UART read while stderr is blocked. */
typedef struct {
    uint8_t data[32768];
    struct { size_t len; bool rx; } reads[256];
    size_t count, used, dropped;
} trace_batch_t;

static trace_batch_t batches[2];

typedef struct {
    int uart_fd;
    int pty_fd;
    const char *uart_path;
    const char *symlink_path;
    bool using_procmgr_symlink;
    bool verbose_hex;
    trace_batch_t *capture;
    ppp_trace_t rx_trace, tx_trace;
    size_t uart_chunk;
    int stats_interval_sec;
    volatile sig_atomic_t running;
    volatile sig_atomic_t rx_done;
    volatile sig_atomic_t tx_done;
    uint64_t uart_rx_bytes;
    uint64_t uart_tx_bytes;
    uint64_t uart_rx_errs;
    uint64_t uart_tx_errs;
    uint64_t uart_read_calls;
    uint64_t uart_empty_reads;
    uint64_t uart_write_calls;
    uint64_t uart_write_stalls;
    pthread_mutex_t stats_lock;
} bridge_ctx_t;

static bridge_ctx_t *g_ctx = NULL;

static void signal_handler(int signo)
{
    (void)signo;
    if (g_ctx != NULL) {
        g_ctx->running = 0;
    }
}

static void wakeup_handler(int signo)
{
    (void)signo;
}

static void sleep_brief(long nsec)
{
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = nsec;
    nanosleep(&ts, NULL);
}

static void capture_read_locked(bridge_ctx_t *ctx, bool rx, const uint8_t *buf, size_t len)
{
    trace_batch_t *b = ctx->capture;
    if (b->dropped || b->count == sizeof(b->reads) / sizeof(b->reads[0]) ||
        len > sizeof(b->data) - b->used) {
        b->dropped++;
        return;
    }
    b->reads[b->count].rx = rx;
    b->reads[b->count++].len = len;
    memcpy(b->data + b->used, buf, len);
    b->used += len;
}

static void flush_trace(bridge_ctx_t *ctx)
{
    pthread_mutex_lock(&ctx->stats_lock);
    trace_batch_t *b = ctx->capture;
    ctx->capture = (b == &batches[0]) ? &batches[1] : &batches[0];
    pthread_mutex_unlock(&ctx->stats_lock);

    size_t offset = 0;
    for (size_t i = 0; i < b->count; ++i) {
        bool rx = b->reads[i].rx;
        trace_read(stderr, rx ? "UART->PTY" : "PTY->UART",
                   rx ? &ctx->rx_trace : &ctx->tx_trace,
                   b->data + offset, b->reads[i].len);
        offset += b->reads[i].len;
    }
    if (b->dropped) {
        fprintf(stderr, "[trace] skipped %zu reads in log only, resync at next PPP flag\n",
                b->dropped);
        ctx->rx_trace = ctx->tx_trace = (ppp_trace_t){0};
    }
    b->count = b->used = b->dropped = 0;
}

static int write_all(bridge_ctx_t *ctx, int fd, const uint8_t *buf, size_t len)
{
    const bool uart = fd == ctx->uart_fd;
    size_t offset = 0;
    while (offset < len && ctx->running) {
        size_t request = len - offset;
        if (uart && request > ctx->uart_chunk) request = ctx->uart_chunk;
        errno = 0;
        ssize_t n = write(fd, buf + offset, request);
        const int err = errno;
        if (uart) {
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->uart_write_calls++;
            if (n > 0 && (size_t)n <= request) ctx->uart_tx_bytes += (uint64_t)n;
            if (n == 0 || (n < 0 && (err == EAGAIN || err == EWOULDBLOCK)))
                ctx->uart_write_stalls++;
            pthread_mutex_unlock(&ctx->stats_lock);
        }
        if ((n > 0 && (size_t)n > request) ||
            (n < 0 && err != EINTR && err != EAGAIN && err != EWOULDBLOCK)) {
            if (uart && ctx->running) {
                fprintf(stderr, "pty_to_uart: write(uart) failed: device=%s request=%zu "
                        "accepted=%zu/%zu ret=%zd errno=%d (%s)\n",
                        ctx->uart_path, request, offset, len, n, err,
                        n > 0 ? "invalid byte count" : (err ? strerror(err) : "errno not set"));
            }
            errno = n < 0 && err ? err : EIO;
            return -1;
        }
        if (n > 0) {
            offset += (size_t)n;
        } else if (n == 0 || err != EINTR) {
            sleep_brief(ZERO_READ_SLEEP_NS);
        }
    }
    return (offset == len) ? 0 : -1;
}

static void *uart_to_pty_thread(void *arg)
{
    bridge_ctx_t *ctx = (bridge_ctx_t *)arg;
    uint8_t buf[IO_BUF_SIZE];

    if (ctx->verbose_hex)
        fprintf(stderr, "uart_to_pty: reading %s (max=%zu B)\n", ctx->uart_path, ctx->uart_chunk);
    while (ctx->running) {
        pthread_mutex_lock(&ctx->stats_lock);
        ctx->uart_read_calls++;
        pthread_mutex_unlock(&ctx->stats_lock);
        errno = 0;
        ssize_t n = read(ctx->uart_fd, buf, ctx->uart_chunk);
        const int err = errno;
        pthread_mutex_lock(&ctx->stats_lock);
        if (n > 0 && (size_t)n <= ctx->uart_chunk) {
            ctx->uart_rx_bytes += (uint64_t)n;
            if (ctx->verbose_hex) capture_read_locked(ctx, true, buf, (size_t)n);
        }
        if (n == 0 || (n < 0 && (err == EAGAIN || err == EWOULDBLOCK)))
            ctx->uart_empty_reads++;
        pthread_mutex_unlock(&ctx->stats_lock);
        if (n > 0 && (size_t)n > ctx->uart_chunk) {
            fprintf(stderr, "uart_to_pty: invalid read count %zd for %zu B\n", n, ctx->uart_chunk);
            ctx->running = 0;
            break;
        }
        if (n > 0) {
            if (write_all(ctx, ctx->pty_fd, buf, (size_t)n) != 0) {
                if (!ctx->running) {
                    break;
                }
                if (errno == EIO) {
                    /* No reader attached on PTY slave yet; wait briefly */
                    sleep_brief(10 * ZERO_READ_SLEEP_NS);
                    continue;
                }
                fprintf(stderr, "uart_to_pty: write(pty) failed: %s\n", strerror(errno));
                pthread_mutex_lock(&ctx->stats_lock);
                ctx->uart_rx_errs++;
                pthread_mutex_unlock(&ctx->stats_lock);
                sleep_brief(5 * ZERO_READ_SLEEP_NS);
                continue;
            }
        } else if (n == 0) {
            /* Custom PL UART drivers may return 0 when RX FIFO is empty */
            sleep_brief(ZERO_READ_SLEEP_NS);
        } else {
            if (err == EINTR) {
                continue;
            }
            if (err == EAGAIN || err == EWOULDBLOCK) {
                sleep_brief(ZERO_READ_SLEEP_NS);
                continue;
            }
            fprintf(stderr, "uart_to_pty: read(uart) failed: ret=%zd errno=%d (%s)\n",
                    n, err, err ? strerror(err) : "errno not set");
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->uart_rx_errs++;
            pthread_mutex_unlock(&ctx->stats_lock);
            sleep_brief(20 * ZERO_READ_SLEEP_NS);
        }
    }
    ctx->rx_done = 1;
    return NULL;
}

static void *pty_to_uart_thread(void *arg)
{
    bridge_ctx_t *ctx = (bridge_ctx_t *)arg;
    uint8_t buf[IO_BUF_SIZE];

    while (ctx->running) {
        ssize_t n = read(ctx->pty_fd, buf, sizeof(buf));
        if (n > 0) {
            if (ctx->verbose_hex) {
                pthread_mutex_lock(&ctx->stats_lock);
                capture_read_locked(ctx, false, buf, (size_t)n);
                pthread_mutex_unlock(&ctx->stats_lock);
            }
            if (write_all(ctx, ctx->uart_fd, buf, (size_t)n) != 0) {
                if (!ctx->running) {
                    break;
                }
                pthread_mutex_lock(&ctx->stats_lock);
                ctx->uart_tx_errs++;
                pthread_mutex_unlock(&ctx->stats_lock);
                sleep_brief(20 * ZERO_READ_SLEEP_NS);
                continue;
            }
        } else if (n == 0) {
            sleep_brief(5 * ZERO_READ_SLEEP_NS);
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                sleep_brief(ZERO_READ_SLEEP_NS);
                continue;
            }
            if (errno == EIO) {
                /* ppp closed/reopened slave side; keep master alive and wait */
                sleep_brief(20 * ZERO_READ_SLEEP_NS);
                continue;
            }
            fprintf(stderr, "pty_to_uart: read(pty) failed: %s\n", strerror(errno));
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->uart_tx_errs++;
            pthread_mutex_unlock(&ctx->stats_lock);
            sleep_brief(20 * ZERO_READ_SLEEP_NS);
        }
    }
    ctx->tx_done = 1;
    return NULL;
}

static int configure_pty_slave_raw(const char *slave_path)
{
    int sfd = open(slave_path, O_RDWR | O_NOCTTY);
    if (sfd < 0) {
        fprintf(stderr, "open(%s) failed: %s\n", slave_path, strerror(errno));
        return -1;
    }

    struct termios tio;
    if (tcgetattr(sfd, &tio) == 0) {
        /* Configure raw 8N1 mode so PPP binary frames pass unmodified */
        tio.c_iflag &= (tcflag_t)~(IGNBRK | BRKINT | PARMRK | ISTRIP |
                                   INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
        tio.c_oflag &= (tcflag_t)~OPOST;
        tio.c_lflag &= (tcflag_t)~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        tio.c_cflag &= (tcflag_t)~(CSIZE | PARENB);
        tio.c_cflag |= (tcflag_t)(CS8 | CREAD | CLOCAL);
        tio.c_cc[VMIN] = 1;
        tio.c_cc[VTIME] = 0;
        if (tcsetattr(sfd, TCSANOW, &tio) != 0) {
            fprintf(stderr, "warning: tcsetattr(%s) failed: %s\n",
                    slave_path, strerror(errno));
        }
    } else {
        fprintf(stderr, "warning: tcgetattr(%s) failed: %s\n",
                slave_path, strerror(errno));
    }

    close(sfd);
    return 0;
}

static void print_stats(bridge_ctx_t *ctx)
{
    pthread_mutex_lock(&ctx->stats_lock);
    uint64_t rx = ctx->uart_rx_bytes;
    uint64_t tx = ctx->uart_tx_bytes;
    uint64_t rx_err = ctx->uart_rx_errs;
    uint64_t tx_err = ctx->uart_tx_errs;
    uint64_t reads = ctx->uart_read_calls, empty = ctx->uart_empty_reads;
    uint64_t writes = ctx->uart_write_calls, stalls = ctx->uart_write_stalls;
    pthread_mutex_unlock(&ctx->stats_lock);

    fprintf(stdout,
            "[stats] uart_rx=%llu B (err=%llu) | uart_tx=%llu B (err=%llu)"
            " | reads=%llu empty=%llu writes=%llu stalls=%llu\n",
            (unsigned long long)rx, (unsigned long long)rx_err,
            (unsigned long long)tx, (unsigned long long)tx_err,
            (unsigned long long)reads, (unsigned long long)empty,
            (unsigned long long)writes, (unsigned long long)stalls);
    fflush(stdout);
}

static void remove_link(bridge_ctx_t *ctx)
{
    if (ctx->symlink_path == NULL || ctx->symlink_path[0] == '\0') {
        return;
    }
#ifdef __QNXNTO__
    if (ctx->using_procmgr_symlink) {
        pathmgr_unlink(ctx->symlink_path);
        ctx->using_procmgr_symlink = false;
        return;
    }
#endif
    unlink(ctx->symlink_path);
}

static int create_link(bridge_ctx_t *ctx, const char *slave_path)
{
    if (ctx->symlink_path == NULL || ctx->symlink_path[0] == '\0') {
        return 0;
    }

#ifdef __QNXNTO__
    /* Remove any stale procmgr symlink first (lstat() would follow it to /dev/ttypX) */
    pathmgr_unlink(ctx->symlink_path);
#endif

    struct stat st;
    if (lstat(ctx->symlink_path, &st) == 0) {
        if (!S_ISLNK(st.st_mode)) {
            fprintf(stderr, "Error: '%s' exists and is not a symlink.\n",
                    ctx->symlink_path);
            return -1;
        }
        unlink(ctx->symlink_path);
    }

    if (symlink(slave_path, ctx->symlink_path) == 0) {
        ctx->using_procmgr_symlink = false;
        return 0;
    }

#ifdef __QNXNTO__
    if (errno == ENOSYS) {
        /* /dev on QNX is a procmgr namespace (not a filesystem); use procmgr symlink */
        if (pathmgr_symlink(slave_path, ctx->symlink_path) == 0) {
            ctx->using_procmgr_symlink = true;
            return 0;
        }
        fprintf(stderr, "Error: pathmgr_symlink(%s -> %s) failed: %s\n",
                ctx->symlink_path, slave_path, strerror(errno));
        return -1;
    }
#endif

    fprintf(stderr, "Error: symlink(%s -> %s) failed: %s\n",
            ctx->symlink_path, slave_path, strerror(errno));
    return -1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -u <uart_device> [-l <symlink_path>] [-s <stats_sec>] [-b <bytes>] [-v] [-h]\n"
            "\n"
            "Options:\n"
            "  -u <uart_device>   Path to custom PL UART device (e.g. /dev/pl_uart0)\n"
            "  -l <symlink_path>  Symlink pointing to PTY slave (default: %s)\n"
            "  -s <stats_sec>     Print byte counters every N seconds (default: 0=exit only)\n"
            "  -b <bytes>         Max UART read/write size (1..1024, default 1024)\n"
            "  -v                 Deferred hex (64 B/read) and PPP frame/FCS diagnostics\n"
            "  -h                 Show this help\n",
            prog, DEFAULT_SYMLINK_PATH);
}

int main(int argc, char *argv[])
{
    bridge_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.uart_fd = -1;
    ctx.uart_chunk = IO_BUF_SIZE;
    ctx.pty_fd = -1;
    ctx.symlink_path = DEFAULT_SYMLINK_PATH;
    ctx.running = 1;
    pthread_mutex_init(&ctx.stats_lock, NULL);

    int opt;
    while ((opt = getopt(argc, argv, "u:l:s:b:vh")) != -1) {
        switch (opt) {
        case 'u':
            ctx.uart_path = optarg;
            break;
        case 'b': {
            char *end;
            long bytes = strtol(optarg, &end, 10);
            if (*end || bytes < 1 || bytes > IO_BUF_SIZE) {
                usage(argv[0]);
                return 1;
            }
            ctx.uart_chunk = (size_t)bytes;
            break;
        }
        case 'l':
            ctx.symlink_path = optarg;
            break;
        case 's':
            ctx.stats_interval_sec = atoi(optarg);
            if (ctx.stats_interval_sec < 0) {
                ctx.stats_interval_sec = 0;
            }
            break;
        case 'v':
            ctx.verbose_hex = true;
            ctx.capture = &batches[0];
            break;
        case 'h':
        default:
            usage(argv[0]);
            return (opt == 'h') ? 0 : 1;
        }
    }

    if (ctx.uart_path == NULL) {
        fprintf(stderr, "Error: -u <uart_device> is required.\n\n");
        usage(argv[0]);
        return 1;
    }

    /* Open custom PL UART strictly with POSIX flags; do NOT call termios on it */
    ctx.uart_fd = open(ctx.uart_path, O_RDWR | O_NOCTTY);
    if (ctx.uart_fd < 0) {
        fprintf(stderr, "Error: failed to open UART device '%s': %s\n",
                ctx.uart_path, strerror(errno));
        return 1;
    }

    /* Allocate PTY master/slave pair */
    ctx.pty_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (ctx.pty_fd < 0) {
        fprintf(stderr, "Error: posix_openpt() failed: %s\n", strerror(errno));
        close(ctx.uart_fd);
        return 1;
    }

    if (grantpt(ctx.pty_fd) != 0 || unlockpt(ctx.pty_fd) != 0) {
        fprintf(stderr, "Error: grantpt()/unlockpt() failed: %s\n", strerror(errno));
        close(ctx.pty_fd);
        close(ctx.uart_fd);
        return 1;
    }

    const char *slave_path = ptsname(ctx.pty_fd);
    if (slave_path == NULL) {
        fprintf(stderr, "Error: ptsname() failed: %s\n", strerror(errno));
        close(ctx.pty_fd);
        close(ctx.uart_fd);
        return 1;
    }

    if (configure_pty_slave_raw(slave_path) != 0) {
        close(ctx.pty_fd);
        close(ctx.uart_fd);
        return 1;
    }

    /* Replace stale symlink if present (falls back to pathmgr_symlink on QNX /dev) */
    if (create_link(&ctx, slave_path) != 0) {
        close(ctx.pty_fd);
        close(ctx.uart_fd);
        return 1;
    }

    fprintf(stdout, "uart_pty_bridge ready:\n");
    fprintf(stdout, "  PL UART   : %s\n", ctx.uart_path);
    fprintf(stdout, "  PTY slave : %s\n", slave_path);
    fprintf(stdout, "  Symlink   : %s%s\n", ctx.symlink_path,
            ctx.using_procmgr_symlink ? " (procmgr symlink)" : "");
    fflush(stdout);

    g_ctx = &ctx;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sigaction sa_wake;
    memset(&sa_wake, 0, sizeof(sa_wake));
    sa_wake.sa_handler = wakeup_handler;
    sigemptyset(&sa_wake.sa_mask);
    sigaction(SIGUSR1, &sa_wake, NULL);

    signal(SIGPIPE, SIG_IGN);

    pthread_t th_rx, th_tx;
    bool rx_started = false;
    bool tx_started = false;

    if (pthread_create(&th_rx, NULL, uart_to_pty_thread, &ctx) == 0) {
        rx_started = true;
        if (pthread_create(&th_tx, NULL, pty_to_uart_thread, &ctx) == 0) {
            tx_started = true;
        }
    }

    if (!rx_started || !tx_started) {
        fprintf(stderr, "Error: failed to create bridge threads\n");
        ctx.running = 0;
        if (rx_started) {
            for (int i = 0; i < 20 && !ctx.rx_done; i++) {
                pthread_kill(th_rx, SIGUSR1);
                sleep_brief(50 * ZERO_READ_SLEEP_NS);
            }
            if (ctx.rx_done) {
                pthread_join(th_rx, NULL);
            }
        }
        remove_link(&ctx);
        close(ctx.pty_fd);
        close(ctx.uart_fd);
        if (!rx_started || ctx.rx_done) {
            pthread_mutex_destroy(&ctx.stats_lock);
        }
        return 1;
    }

    int elapsed = 0;
    while (ctx.running) {
        if (ctx.verbose_hex) {
            for (int i = 0; i < 20 && ctx.running; ++i) {
                sleep_brief(50000000L);
                flush_trace(&ctx);
            }
        } else {
            sleep(1);
        }
        if (ctx.stats_interval_sec > 0) {
            elapsed++;
            if (elapsed >= ctx.stats_interval_sec) {
                print_stats(&ctx);
                elapsed = 0;
            }
        }
    }

    /* Interrupt threads blocked inside read() via SIGUSR1 (bounded wait for uninterruptible drivers) */
    for (int i = 0; i < 20 && (!ctx.rx_done || !ctx.tx_done); i++) {
        if (!ctx.rx_done) {
            pthread_kill(th_rx, SIGUSR1);
        }
        if (!ctx.tx_done) {
            pthread_kill(th_tx, SIGUSR1);
        }
        sleep_brief(50 * ZERO_READ_SLEEP_NS);
    }

    remove_link(&ctx);

    if (ctx.rx_done) {
        pthread_join(th_rx, NULL);
    }
    if (ctx.tx_done) {
        pthread_join(th_tx, NULL);
    }

    close(ctx.uart_fd);
    close(ctx.pty_fd);

    if (ctx.verbose_hex) flush_trace(&ctx);
    print_stats(&ctx);
    if (ctx.rx_done && ctx.tx_done) {
        pthread_mutex_destroy(&ctx.stats_lock);
        fprintf(stdout, "uart_pty_bridge stopped cleanly.\n");
    } else {
        fprintf(stderr, "warning: worker thread(s) still blocked in driver I/O (rx_done=%d tx_done=%d); exiting without destroying mutex.\n",
                (int)ctx.rx_done, (int)ctx.tx_done);
    }
    fflush(stdout);
    return 0;
}
