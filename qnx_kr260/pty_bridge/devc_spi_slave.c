/*
 * QNX SDP 8 resource manager for fpga/spi_ppp_slave.v.
 * Only this process maps the PL when the PTY bridge uses --spi-dev.
 * A single dispatch thread serializes MMIO, client requests and IRQ pulses.
 */
#define _QNX_SOURCE 1
#define RESMGR_OCB_T iofunc_ocb_t
#define RESMGR_HANDLE_T iofunc_attr_t
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "spi_stream.h"

enum { IRQ_PULSE = _PULSE_CODE_MINAVAIL, STOP_PULSE };
typedef struct {
    rcvid_t id;
    size_t count;
} request_t;

static spi_stream_t stream;
static request_t reader, writer;
static uint8_t tx[SLOT_MAX];
static int iid = -1, coid = -1;
static bool stopping, failed;
static sigset_t stop_set;
static unsigned long long interrupts;

static void update_mask(void)
{
    spi_arm(&stream, reader.id != 0, writer.id != 0);
}

static void cancel_pending(int error)
{
    if (reader.id) MsgError(reader.id, error);
    if (writer.id) MsgError(writer.id, error);
    reader.id = writer.id = 0;
    update_mask();
}

static int on_open(resmgr_context_t *ctp, io_open_t *msg, iofunc_attr_t *attr, void *extra)
{
    /* Two independent readers would split the PPP byte stream. */
    if (attr->count) return EBUSY;
    return iofunc_open_default(ctp, msg, attr, extra);
}

static int on_close(resmgr_context_t *ctp, void *reserved, iofunc_ocb_t *ocb)
{
    cancel_pending(EBADF);
    stream.pos = stream.end = 0;
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static int on_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int nonblock = 0;
    int rc = iofunc_read_verify(ctp, msg, ocb, &nonblock);
    if (rc != EOK) return rc;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t count = _IO_READ_GET_NBYTES(msg);
    if (!count) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return EOK;
    }
    if (reader.id) return EBUSY;
    size_t n = spi_peek(&stream, count);
    if (n) {
        SETIOV(ctp->iov, stream.rx + stream.pos, n);
        stream.pos += n;
        _IO_SET_READ_NBYTES(ctp, n);
        return _RESMGR_NPARTS(1);
    }
    if (nonblock) return EAGAIN;
    reader = (request_t){ ctp->rcvid, count };
    update_mask();
    return _RESMGR_NOREPLY;
}

static int on_write(resmgr_context_t *ctp, io_write_t *msg, iofunc_ocb_t *ocb)
{
    int nonblock = 0;
    int rc = iofunc_write_verify(ctp, msg, ocb, &nonblock);
    if (rc != EOK) return rc;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t n = _IO_WRITE_GET_NBYTES(msg);
    if (!n) {
        _IO_SET_WRITE_NBYTES(ctp, 0);
        return EOK;
    }
    if (writer.id) return EBUSY;
    /* Short writes are intentional. The PTY bridge retries the suffix. */
    if (n > SLOT_MAX) n = SLOT_MAX;
    ssize_t got = resmgr_msgget(ctp, tx, n, sizeof(msg->i));
    if (got < 0) return errno;
    if ((size_t)got != n) return EBADMSG;
    int sent = pl_send(stream.regs, tx, n);
    if (sent > 0) {
        _IO_SET_WRITE_NBYTES(ctp, sent);
        return EOK;
    }
    if (nonblock) return EAGAIN;
    writer = (request_t){ ctp->rcvid, n };
    update_mask();
    return _RESMGR_NOREPLY;
}

static int on_unblock(resmgr_context_t *ctp, io_pulse_t *msg, iofunc_ocb_t *ocb)
{
    int rc = iofunc_unblock_default(ctp, msg, ocb);
    if (rc != _RESMGR_DEFAULT) return rc;
    struct _msg_info info;
    if (MsgInfo(ctp->rcvid, &info) == 0 && (info.flags & _NTO_MI_UNBLOCK_REQ)) {
        request_t *req = reader.id == ctp->rcvid ? &reader : &writer;
        if (req->id && req->id == ctp->rcvid) {
            MsgError(req->id, -1);
            req->id = 0;
            update_mask();
        }
    }
    return _RESMGR_NOREPLY;
}

static int on_pulse(message_context_t *ctp, int code, unsigned flags, void *arg)
{
    (void)ctp; (void)flags; (void)arg;
    if (code == STOP_PULSE) {
        stopping = true;
        return 0;
    }
    ++interrupts;
    if (reader.id) {
        size_t n = spi_peek(&stream, reader.count);
        if (n) {
            if (MsgReply(reader.id, (int)n, stream.rx + stream.pos, n) == 0)
                stream.pos += n;
            reader.id = 0;
        }
    }
    if (writer.id) {
        int n = pl_send(stream.regs, tx, writer.count);
        if (n > 0) {
            MsgReply(writer.id, n, NULL, 0);
            writer.id = 0;
        }
    }
    update_mask();
    if (InterruptUnmask(PL_SPI_IRQ, iid) == -1) {
        perror("InterruptUnmask");
        failed = stopping = true;
    }
    return 0;
}

/* Wake dispatch_block even if the signal arrives just before it is called. */
static void *stop_waiter(void *arg)
{
    (void)arg;
    int sig;
    if (sigwait(&stop_set, &sig) == 0)
        MsgSendPulse(coid, -1, STOP_PULSE, 0);
    return NULL;
}

static int run(void)
{
    resmgr_connect_funcs_t connect;
    resmgr_io_funcs_t io;
    resmgr_attr_t config = {0};
    iofunc_attr_t attr;
    struct sigevent event;
    pthread_t waiter;
    dispatch_t *dpp = dispatch_create();
    if (!dpp) return -1;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect, _RESMGR_IO_NFUNCS, &io);
    connect.open = on_open;
    io.read = on_read;
    io.write = on_write;
    io.unblock = on_unblock;
    io.close_ocb = on_close;
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);
    config.nparts_max = 1;
    config.msg_max_size = 4096;
    unsigned path_flags = 0;
#ifdef _RESMGR_FLAG_EXCLUSIVE
    path_flags = _RESMGR_FLAG_EXCLUSIVE;
#endif
    if (resmgr_attach(dpp, &config, PL_SPI_PATH, _FTYPE_ANY, path_flags,
                      &connect, &io, &attr) == -1) return -1;
    if (pulse_attach(dpp, 0, IRQ_PULSE, on_pulse, NULL) == -1 ||
        pulse_attach(dpp, 0, STOP_PULSE, on_pulse, NULL) == -1) return -1;
    coid = message_connect(dpp, MSG_FLAG_SIDE_CHANNEL);
    if (coid == -1) return -1;
    dispatch_context_t *ctx = dispatch_context_alloc(dpp);
    if (!ctx) return -1;
    SIGEV_PULSE_INIT(&event, coid, SIGEV_PULSE_PRIO_INHERIT, IRQ_PULSE, 0);
    iid = InterruptAttachEvent(PL_SPI_IRQ, &event,
                               _NTO_INTR_FLAGS_EXCLUSIVE | _NTO_INTR_FLAGS_NO_UNMASK);
    if (iid == -1) return -1;
    update_mask();
    if (InterruptUnmask(PL_SPI_IRQ, iid) == -1) return -1;
    int rc = pthread_create(&waiter, NULL, stop_waiter, NULL);
    if (rc) { errno = rc; return -1; }

    fprintf(stderr, "%s ready, AXI=0x%llX IRQ=%d\n", PL_SPI_PATH,
            (unsigned long long)PL_SPI_AXI_BASE, PL_SPI_IRQ);
    while (!stopping) {
        dispatch_context_t *next = dispatch_block(ctx);
        if (!next) {
            if (errno == EINTR) continue;
            return -1;
        }
        ctx = next;
        dispatch_handler(ctx);
    }
    return 0;
}

int main(void)
{
    if (access(PL_SPI_PATH, F_OK) == 0) {
        fprintf(stderr, "%s already exists\n", PL_SPI_PATH);
        return EXIT_FAILURE;
    }
    sigemptyset(&stop_set);
    sigaddset(&stop_set, SIGINT);
    sigaddset(&stop_set, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &stop_set, NULL)) return EXIT_FAILURE;
    void *map = mmap(NULL, PL_MAP_SIZE, PROT_READ | PROT_WRITE | PROT_NOCACHE,
                     MAP_SHARED | MAP_PHYS, NOFD, (off_t)PL_SPI_AXI_BASE);
    if (map == MAP_FAILED) {
        perror("mmap PL SPI");
        return EXIT_FAILURE;
    }
    stream.regs = map;
    if (stream.regs[0] != PL_ID || !(stream.regs[PL_STATUS / 4] & PL_IRQ_CAPABLE)) {
        fprintf(stderr, "Check PL_SPI_AXI_BASE and load the IRQ-capable SPI bitstream\n");
        munmap(map, PL_MAP_SIZE);
        return EXIT_FAILURE;
    }
    if (run() == -1) {
        perror("devc-spi-slave startup/dispatch");
        failed = true;
    }
    if (iid >= 0) {
        cancel_pending(EIO);
        InterruptDetach(iid);
        fprintf(stderr, "IRQ=%llu bad_slots=%llu PL_errors=%u\n", interrupts,
                (unsigned long long)stream.bad_slots, (unsigned)stream.regs[PL_ERRORS/4]);
    }
    munmap(map, PL_MAP_SIZE);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
