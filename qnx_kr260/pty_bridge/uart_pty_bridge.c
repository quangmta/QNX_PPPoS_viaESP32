/*
 * uart_pty_bridge.c
 *
 * -a selects direct SPI MMIO. -u selects /dev/fifo_spi (IRQ) or legacy UART.
 * Both transports use the same raw PTY and PPP profile.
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
#ifdef __QNXNTO__
#define _QNX_SOURCE 1
#endif
#include "pl_spi.h"
#include <sys/mman.h>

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

#ifdef __QNXNTO__
#include <sys/pathmgr.h>
#endif

#define DEFAULT_SYMLINK_PATH "/dev/ppp_uart"
#define IO_BUF_SIZE          1024
#define ZERO_READ_SLEEP_NS   1000000L /* 1 ms backoff if custom read() returns 0 */

typedef struct {
    int bus_fd;
    volatile uint32_t *spi;
    int pty_fd;
    const char *bus_path;
    const char *symlink_path;
    bool spi_device;
    bool using_procmgr_symlink;
    bool verbose_hex;
    int stats_interval_sec;
    volatile sig_atomic_t running;
    volatile sig_atomic_t rx_done;
    volatile sig_atomic_t tx_done;
    uint64_t bus_rx_bytes;
    uint64_t bus_tx_bytes;
    uint64_t bus_rx_errs;
    uint64_t bus_tx_errs;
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

static void dump_hex(const char *dir, const uint8_t *buf, ssize_t len)
{
    ssize_t show = (len > 32) ? 32 : len;
    flockfile(stderr);
    fprintf(stderr, "[%s %zd B]", dir, len);
    for (ssize_t i = 0; i < show; i++) {
        fprintf(stderr, " %02x", buf[i]);
    }
    if (len > show) {
        fprintf(stderr, " ...");
    }
    fprintf(stderr, "\n");
    funlockfile(stderr);
}

static int write_all(volatile uint32_t *spi, int fd, const uint8_t *buf, size_t len, volatile sig_atomic_t *running)
{
    size_t offset = 0;
    while (offset < len && *running) {
        ssize_t n = spi ? pl_send(spi, buf + offset, len - offset)
                        : write(fd, buf + offset, len - offset);
        if (n > 0) {
            offset += (size_t)n;
        } else if (n == 0) {
            sleep_brief(ZERO_READ_SLEEP_NS);
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                sleep_brief(ZERO_READ_SLEEP_NS);
                continue;
            }
            return -1;
        }
    }
    return (offset == len) ? 0 : -1;
}

static void *bus_to_pty_thread(void *arg)
{
    bridge_ctx_t *ctx = (bridge_ctx_t *)arg;
    uint8_t buf[IO_BUF_SIZE];
    _Static_assert(IO_BUF_SIZE >= SLOT_MAX, "SPI payload too large");

    while (ctx->running) {
        ssize_t n = ctx->spi ? pl_receive(ctx->spi, buf)
                             : read(ctx->bus_fd, buf, sizeof(buf));
        if (ctx->spi && n < 0) {
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->bus_rx_errs++;
            pthread_mutex_unlock(&ctx->stats_lock);
            continue;
        }
        if (n > 0) {
            if (ctx->verbose_hex) {
                dump_hex((ctx->spi || ctx->spi_device) ? "SPI->PTY" : "UART->PTY", buf, n);
            }
            if (write_all(NULL, ctx->pty_fd, buf, (size_t)n, &ctx->running) != 0) {
                if (!ctx->running) {
                    break;
                }
                if (errno == EIO) {
                    /* No reader attached on PTY slave yet; wait briefly */
                    sleep_brief(10 * ZERO_READ_SLEEP_NS);
                    continue;
                }
                fprintf(stderr, "bus_to_pty: write(pty) failed: %s\n", strerror(errno));
                pthread_mutex_lock(&ctx->stats_lock);
                ctx->bus_rx_errs++;
                pthread_mutex_unlock(&ctx->stats_lock);
                sleep_brief(5 * ZERO_READ_SLEEP_NS);
                continue;
            }
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->bus_rx_bytes += (uint64_t)n;
            pthread_mutex_unlock(&ctx->stats_lock);
        } else if (n == 0) {
            /* Custom PL UART drivers may return 0 when RX FIFO is empty */
            sleep_brief(ZERO_READ_SLEEP_NS);
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                sleep_brief(ZERO_READ_SLEEP_NS);
                continue;
            }
            fprintf(stderr, "bus_to_pty: read(device) failed: %s\n", strerror(errno));
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->bus_rx_errs++;
            pthread_mutex_unlock(&ctx->stats_lock);
            sleep_brief(20 * ZERO_READ_SLEEP_NS);
        }
    }
    ctx->rx_done = 1;
    return NULL;
}

static void *pty_to_bus_thread(void *arg)
{
    bridge_ctx_t *ctx = (bridge_ctx_t *)arg;
    uint8_t buf[IO_BUF_SIZE];

    while (ctx->running) {
        /* Do not turn a 1024-byte PTY read into 1018 and 6 byte SPI slots. */
        ssize_t n = read(ctx->pty_fd, buf, (ctx->spi || ctx->spi_device) ? SLOT_MAX : sizeof(buf));
        if (n > 0) {
            if (ctx->verbose_hex) {
                dump_hex((ctx->spi || ctx->spi_device) ? "PTY->SPI" : "PTY->UART", buf, n);
            }
            if (write_all(ctx->spi, ctx->bus_fd, buf, (size_t)n, &ctx->running) != 0) {
                if (!ctx->running) {
                    break;
                }
                fprintf(stderr, "pty_to_bus: write(device) failed: %s\n", strerror(errno));
                pthread_mutex_lock(&ctx->stats_lock);
                ctx->bus_tx_errs++;
                pthread_mutex_unlock(&ctx->stats_lock);
                sleep_brief(20 * ZERO_READ_SLEEP_NS);
                continue;
            }
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->bus_tx_bytes += (uint64_t)n;
            pthread_mutex_unlock(&ctx->stats_lock);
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
            fprintf(stderr, "pty_to_bus: read(pty) failed: %s\n", strerror(errno));
            pthread_mutex_lock(&ctx->stats_lock);
            ctx->bus_tx_errs++;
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
    uint64_t rx = ctx->bus_rx_bytes;
    uint64_t tx = ctx->bus_tx_bytes;
    uint64_t rx_err = ctx->bus_rx_errs;
    uint64_t tx_err = ctx->bus_tx_errs;
    pthread_mutex_unlock(&ctx->stats_lock);

    fprintf(stdout,
            "[stats] %s rx=%llu B (err=%llu) | tx=%llu B (err=%llu)",
            ctx->spi ? "SPI-MMIO" : (ctx->spi_device ? "SPI-IRQ" : "UART"),
            (unsigned long long)rx, (unsigned long long)rx_err,
            (unsigned long long)tx, (unsigned long long)tx_err);
    if (ctx->spi) fprintf(stdout, " PL_errors=%u", (unsigned)ctx->spi[PL_ERRORS / 4]);
    fputc('\n', stdout);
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
            "Usage: %s (-a | -u <bus_device>) [-l <symlink_path>] [-s <stats_sec>] [-v] [-h]\n"
            "\n"
            "Options:\n"
            "  -a                 SPI via PL_SPI_AXI_BASE in pl_spi.h\n"
            "  -u <bus_device>   Path to /dev/fifo_spi or a PL UART device\n"
            "  -l <symlink_path>  Symlink pointing to PTY slave (default: %s)\n"
            "  -s <stats_sec>     Print byte counters every N seconds (default: 0=exit only)\n"
            "  -v                 Verbose hex dump of first 32 bytes per read\n"
            "  -h                 Show this help\n",
            prog, DEFAULT_SYMLINK_PATH);
}

static int open_spi(bridge_ctx_t *ctx)
{
    const off_t base = (off_t)PL_SPI_AXI_BASE;
    fprintf(stderr, "PL SPI AXI base: 0x%llX\n", (unsigned long long)base);
#ifdef __QNXNTO__
    void *map = mmap(NULL, PL_MAP_SIZE, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                     MAP_SHARED | MAP_PHYS, NOFD, base);
#else
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("open /dev/mem");
        return -1;
    }
    void *map = mmap(NULL, PL_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
    close(fd);
#endif
    if (map == MAP_FAILED) {
        perror("mmap PL SPI");
        return -1;
    }
    ctx->spi = map;
    uint32_t id = ctx->spi[0];
    if (id != PL_ID) {
        fprintf(stderr, "Wrong PL SPI ID 0x%08x, expected 0x%08x\n", (unsigned)id, PL_ID);
        munmap(map, PL_MAP_SIZE);
        ctx->spi = NULL;
        return -1;
    }
    return 0;
}

static void close_transport(bridge_ctx_t *ctx)
{
    if (ctx->spi) munmap((void *)ctx->spi, PL_MAP_SIZE);
    else close(ctx->bus_fd);
}

int main(int argc, char *argv[])
{
    bridge_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.bus_fd = -1;
    ctx.pty_fd = -1;
    ctx.symlink_path = DEFAULT_SYMLINK_PATH;
    ctx.running = 1;
    pthread_mutex_init(&ctx.stats_lock, NULL);

    bool use_spi = false;
    int opt;
    while ((opt = getopt(argc, argv, "au:l:s:vh")) != -1) {
        switch (opt) {
        case 'a':
            use_spi = true;
            break;
        case 'u':
            ctx.bus_path = optarg;
            break;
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
            break;
        case 'h':
        default:
            usage(argv[0]);
            return (opt == 'h') ? 0 : 1;
        }
    }

    if (use_spi == (ctx.bus_path != NULL) || optind != argc) {
        usage(argv[0]);
        return 1;
    }
    if (use_spi) {
        if (access(PL_SPI_PATH, F_OK) == 0) {
            fprintf(stderr, "SPI driver present, use -u %s instead of -a\n", PL_SPI_PATH);
            return 1;
        }
        if (open_spi(&ctx) != 0) return 1;
    } else {
        ctx.spi_device = strcmp(ctx.bus_path, PL_SPI_PATH) == 0;
        ctx.bus_fd = open(ctx.bus_path, O_RDWR | O_NOCTTY);
        if (ctx.bus_fd < 0) {
            perror(ctx.bus_path);
            return 1;
        }
    }

    /* Allocate PTY master/slave pair */
    ctx.pty_fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (ctx.pty_fd < 0) {
        fprintf(stderr, "Error: posix_openpt() failed: %s\n", strerror(errno));
        close_transport(&ctx);
        return 1;
    }

    if (grantpt(ctx.pty_fd) != 0 || unlockpt(ctx.pty_fd) != 0) {
        fprintf(stderr, "Error: grantpt()/unlockpt() failed: %s\n", strerror(errno));
        close(ctx.pty_fd);
        close_transport(&ctx);
        return 1;
    }

    const char *slave_path = ptsname(ctx.pty_fd);
    if (slave_path == NULL) {
        fprintf(stderr, "Error: ptsname() failed: %s\n", strerror(errno));
        close(ctx.pty_fd);
        close_transport(&ctx);
        return 1;
    }

    if (configure_pty_slave_raw(slave_path) != 0) {
        close(ctx.pty_fd);
        close_transport(&ctx);
        return 1;
    }

    /* Replace stale symlink if present (falls back to pathmgr_symlink on QNX /dev) */
    if (create_link(&ctx, slave_path) != 0) {
        close(ctx.pty_fd);
        close_transport(&ctx);
        return 1;
    }

    fprintf(stdout, "uart_pty_bridge ready:\n");
    if (!use_spi) fprintf(stdout, "  PL %s: %s\n", ctx.spi_device ? "SPI-IRQ" : "UART", ctx.bus_path);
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

    if (pthread_create(&th_rx, NULL, bus_to_pty_thread, &ctx) == 0) {
        rx_started = true;
        if (pthread_create(&th_tx, NULL, pty_to_bus_thread, &ctx) == 0) {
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
        if (!rx_started || ctx.rx_done) {
            close_transport(&ctx);
            pthread_mutex_destroy(&ctx.stats_lock);
        }
        return 1;
    }

    int elapsed = 0;
    while (ctx.running) {
        sleep(1);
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

    close(ctx.pty_fd);

    print_stats(&ctx);
    if (ctx.rx_done && ctx.tx_done) {
        close_transport(&ctx);
        pthread_mutex_destroy(&ctx.stats_lock);
        fprintf(stdout, "uart_pty_bridge stopped cleanly.\n");
    } else {
        fprintf(stderr, "warning: worker thread(s) still blocked in driver I/O (rx_done=%d tx_done=%d); exiting without destroying mutex.\n",
                (int)ctx.rx_done, (int)ctx.tx_done);
    }
    fflush(stdout);
    return 0;
}
