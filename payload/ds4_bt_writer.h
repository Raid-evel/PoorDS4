/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DualShock 4 rumble, part 2: the writer.
 *
 * The DualShock 4 stays paired with the console. While a PS5 game runs,
 * libScePad accepts vibration for it and the pad does not move (tried from
 * the reader and from inside the game on 13.42). This file writes the pad's
 * own output report 0x11 on the console's Bluetooth link to it: one thread,
 * fed by ds4_bt_writer_feed().
 *
 * CREDIT. How to reach the console's Bluetooth chip from a payload was
 * learned from AnyPad PS5 by elmonomalvad0 (GPL-3.0-or-later): the chip is a
 * USB device that can be opened beside the system's driver through its ugen
 * node with FreeBSD's USB_FS_* ioctls, without detaching anything; which of
 * its endpoints carries ACL data; and that packets written there go out on
 * the system's own links. No AnyPad file is compiled in: this is separate
 * code for the one thing needed here. The report layout is the one
 * documented on psdevwiki ("DS4-BT").
 *
 * What was observed on a PS5 on 13.42 (chip /dev/ugen0.2, MediaTek
 * 0e8d:3603, DualShock 4 054c:09cc), December 2026:
 *  - On this chip the bulk OUT named first in the descriptor (0x01) takes
 *    HCI commands: an ACL packet written there would run as a command. ACL
 *    goes to the OUT numbered like the ACL IN (0x02 with 0x82). When there
 *    is no such endpoint, nothing is written at all.
 *  - The report sent as DATA (header 0xA2) on the interrupt channel 0x41
 *    turns the motors but costs the pad's speaker its sound. Sent as
 *    SET_REPORT (header 0x52) on the control channel 0x40, with the CRC
 *    still seeded with 0xA2, it turns the motors and the speaker keeps
 *    playing. That is the only shape written here.
 *  - Flags 0x03 are motors and light bar only. 0xF3 also carries volumes,
 *    against the console's own: the speaker crackled.
 *  - The chip's ACL IN is read only to learn which link is the pad's: at
 *    the start, and again after the pad's input stopped and came back.
 *    Reading it on a timer takes input from the system's own reads; once,
 *    after hours, the console stopped receiving every pad until restarted.
 *
 * Threads. The main thread never waits for the writer: a feed takes a mutex
 * for a few instructions and sends one byte to a non-blocking loopback
 * socket. Logging and notifications stay on the main thread: the writer
 * leaves its lines in a small queue for ds4_bt_writer_tick().
 *
 * Not proven: other firmwares, other chips, other pads, two pads at once.
 */
#ifndef POORDS4_DS4_BT_WRITER_H
#define POORDS4_DS4_BT_WRITER_H

#include <stdint.h>
#include <string.h>

#define BTW_FRAME_LEN   87      /* 4 ACL + 4 L2CAP + 1 HID header + 78 report */
#define BTW_ACL_MAX     1100
#define BTW_FLAGS       0x03u   /* motors and light bar */
#define BTW_HOLD_MS     400     /* a value not refreshed for this long is dropped */
#define BTW_PERIOD_MS   16      /* a report at most this often while rumbling */
#define BTW_BURST_MS    4       /* spacing of the start-up burst */

/* ---- the frame: pure, also run on the host ---- */

/* CRC-32 (IEEE, reflected), carried on from crc. */
static uint32_t
btw_crc(uint32_t crc, const uint8_t *p, int n)
{
    while (n-- > 0) {
        crc ^= *p++;
        for (int k = 0; k < 8; ++k)
            crc = (crc & 1u) ? UINT32_C(0xEDB88320) ^ (crc >> 1) : crc >> 1;
    }
    return crc;
}

/* The whole ACL packet for one output report: the pad's report 0x11 as a
 * SET_REPORT (0x52) on its control channel 0x0040, CRC seeded with 0xA2. */
static void
btw_frame(uint8_t pkt[BTW_FRAME_LEN], unsigned handle, uint8_t strong, uint8_t weak, uint8_t blue)
{
    static const uint8_t seed = 0xA2;
    uint8_t *rep = pkt + 9;
    uint32_t crc;
    memset(pkt, 0, BTW_FRAME_LEN);
    pkt[0] = (uint8_t)handle;                   /* ACL: handle, first packet (0x2000) */
    pkt[1] = (uint8_t)(((handle >> 8) & 0x0Fu) | 0x20u);
    pkt[2] = 83;                                /* ACL length: L2CAP header + 79 */
    pkt[4] = 79;                                /* L2CAP length: HID header + report */
    pkt[6] = 0x40;                              /* L2CAP channel: the pad's HID control */
    pkt[8] = 0x52;                              /* HID SET_REPORT, output */
    rep[0] = 0x11;
    rep[1] = 0xC8;
    rep[2] = 0x20;
    rep[3] = BTW_FLAGS;
    rep[4] = 0x04;
    rep[6] = weak;                              /* small motor, on the right */
    rep[7] = strong;                            /* large motor, on the left */
    rep[10] = blue;                             /* light bar: red and green stay 0 */
    crc = ~btw_crc(btw_crc(UINT32_C(0xFFFFFFFF), &seed, 1), rep, 74);
    rep[74] = (uint8_t)crc;
    rep[75] = (uint8_t)(crc >> 8);
    rep[76] = (uint8_t)(crc >> 16);
    rep[77] = (uint8_t)(crc >> 24);
}

/* One ACL packet read from the chip. An input report of a DualShock 4 (HID
 * DATA input 0xA1, report 0x11 or 0x01) shows which link is the pad's:
 * returns its handle, or -1. */
static int
btw_acl_pad_handle(const uint8_t *p, int n)
{
    unsigned head;
    if (n < 10)
        return -1;
    head = (unsigned)p[0] | (unsigned)p[1] << 8;
    if (((head >> 12) & 3u) == 1u)              /* the rest of a split packet */
        return -1;
    if (p[8] != 0xA1 || (p[9] != 0x11 && p[9] != 0x01))
        return -1;
    return (int)(head & 0x0FFFu);
}

/* Which two endpoints of the chip to use, from its configuration
 * descriptor: the ACL IN (first bulk IN) of the first HCI function
 * (interface class e0/01/01, alternate 0, with an interrupt IN and both
 * bulks), and the OUT numbered like it. Returns 0 when there is no such
 * pair: then nothing must be written. */
static int
btw_pick_endpoints(const uint8_t *cfg, int len, uint8_t *ep_in, uint8_t *ep_out)
{
    uint8_t ev = 0, in = 0, out = 0, other[8];
    int off = 0, n_other = 0, functions = 0, inside = 0;
    for (;;) {
        const uint8_t *d = cfg + off;
        int more = off + 2 <= len && d[0] >= 2 && off + d[0] <= len;
        if (!more || (d[1] == 0x04 && d[0] >= 9)) {
            /* an interface ends here: was it a whole HCI function? */
            if (inside && ev && in && out) {
                *ep_in = in;
                if ((out & 0x0Fu) == (in & 0x0Fu)) {
                    *ep_out = out;
                    return 1;
                }
                for (int i = 0; i < n_other; ++i)
                    if (!(other[i] & 0x80u) && (other[i] & 0x0Fu) == (in & 0x0Fu)) {
                        *ep_out = other[i];
                        return 1;
                    }
                return 0;
            }
            if (!more)
                return 0;
            inside = d[5] == 0xE0 && d[6] == 0x01 && d[7] == 0x01 && d[3] == 0 && functions < 4;
            if (inside)
                functions++;
            ev = in = out = 0;
            n_other = 0;
        } else if (d[1] == 0x05 && d[0] >= 7 && inside) {
            uint8_t addr = d[2], kind = d[3] & 3u;
            if (kind == 3 && (addr & 0x80u) && !ev)
                ev = addr;
            else if (kind == 2 && (addr & 0x80u) && !in)
                in = addr;
            else if (kind == 2 && !(addr & 0x80u) && !out)
                out = addr;
            else if (n_other < 8)
                other[n_other++] = addr;
        }
        off += d[0];
    }
}

#if defined(__PROSPERO__) && POORDS4_DS4_RUMBLE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#define BTW_READS   4                   /* ACL reads kept pending while the pad is looked for */
#define BTW_X_OUT   BTW_READS
#define BTW_XFERS   (BTW_READS + 1)

static struct {
    int open, handle;
    unsigned long written, failed;
    /* the only fields two threads touch outside the lock */
    _Atomic int ready;                  /* ds4_bt_writer_feed() takes values */
    _Atomic int quit, done;
    _Atomic long pad_call, pad_change;  /* what the main thread tells about the pad's input */
    _Atomic unsigned long long pad_ts;
    int started;
    /* the mailbox: written by the main thread, emptied by the writer */
    pthread_mutex_t lock;
    uint8_t mb_strong, mb_weak;
    unsigned mb_n;
    /* lines of the writer for the main thread to put out (same lock) */
    struct { char log[160], screen[80]; } msg[8];
    _Atomic int msg_n;
    int wake;                           /* a loopback UDP socket that sends to itself */
    struct sockaddr_in wake_to;
} g_btw = {.handle = -1, .lock = PTHREAD_MUTEX_INITIALIZER, .wake = -1};

static struct {
    int fd, dead, n_reads, reads_on, deliver, seen, out_done;
    uint8_t ep_in, ep_out;
    struct usb_fs_endpoint ep[BTW_XFERS];
    void *bufp[BTW_XFERS];
    uint32_t lenp[BTW_XFERS];
    uint8_t buf[BTW_XFERS][BTW_ACL_MAX];
    uint8_t busy[BTW_XFERS];
} g_btw_chip = {.fd = -1};

static long
btw_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Writer thread: a log line and a notification (either may be empty), put
 * out by the main thread at its next tick. */
static void btw_post(const char *screen, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void
btw_post(const char *screen, const char *format, ...)
{
    va_list ap;
    pthread_mutex_lock(&g_btw.lock);
    if (g_btw.msg_n < (int)(sizeof g_btw.msg / sizeof g_btw.msg[0])) {
        int i = g_btw.msg_n;
        va_start(ap, format);
        vsnprintf(g_btw.msg[i].log, sizeof g_btw.msg[i].log, format, ap);
        va_end(ap);
        snprintf(g_btw.msg[i].screen, sizeof g_btw.msg[i].screen, "%s", screen ? screen : "");
        g_btw.msg_n = i + 1;
    }
    pthread_mutex_unlock(&g_btw.lock);
}

/* Main thread, often: writes what the writer left. */
static void
ds4_bt_writer_tick(void)
{
    char line[160], screen[80];
    while (g_btw.msg_n > 0) {
        pthread_mutex_lock(&g_btw.lock);
        memcpy(line, g_btw.msg[0].log, sizeof line);
        memcpy(screen, g_btw.msg[0].screen, sizeof screen);
        memmove(&g_btw.msg[0], &g_btw.msg[1], sizeof g_btw.msg - sizeof g_btw.msg[0]);
        g_btw.msg_n = g_btw.msg_n - 1;
        pthread_mutex_unlock(&g_btw.lock);
        if (line[0])
            poords4_log("[PoorDS4] DS4 RUMBLE %s\n", line);
        if (screen[0])
            game_bridge_notify(screen);
    }
}

/* ---- the chip ---- */

static int
btw_chip_start(int x, int length)
{
    struct usb_fs_start st;
    g_btw_chip.lenp[x] = (uint32_t)length;
    g_btw_chip.ep[x].nFrames = 1;
    g_btw_chip.ep[x].aFrames = 0;
    g_btw_chip.ep[x].status = 0;
    memset(&st, 0, sizeof st);
    st.ep_index = (uint8_t)x;
    if (ioctl(g_btw_chip.fd, USB_FS_START, &st) != 0) {
        int e = errno;
        if (e == ENXIO || e == ENODEV || e == EIO || e == EBADF)
            g_btw_chip.dead = 1;
        return 0;
    }
    g_btw_chip.busy[x] = 1;
    return 1;
}

static void
btw_chip_halt(int x)
{
    struct usb_fs_stop st;
    memset(&st, 0, sizeof st);
    st.ep_index = (uint8_t)x;
    (void)ioctl(g_btw_chip.fd, USB_FS_STOP, &st);
}

/* Collects the transfers that finished. A read that finished holds whole ACL
 * packets; they are looked at only while the pad is being looked for. */
static int
btw_chip_reap(void)
{
    struct usb_fs_complete done;
    int any = 0;
    for (;;) {
        unsigned x;
        memset(&done, 0, sizeof done);
        if (ioctl(g_btw_chip.fd, USB_FS_COMPLETE, &done) != 0)
            break;
        any = 1;
        x = done.ep_index;
        if (x >= BTW_XFERS)
            continue;
        g_btw_chip.busy[x] = 0;
        if (x == BTW_X_OUT) {
            if (!g_btw_chip.ep[x].status)
                g_btw_chip.out_done = 1;
            continue;
        }
        if (g_btw_chip.deliver && g_btw_chip.ep[x].status == 0 && g_btw_chip.ep[x].aFrames) {
            const uint8_t *p = g_btw_chip.buf[x];
            int n = (int)g_btw_chip.lenp[x], off = 0;
            if (n > BTW_ACL_MAX)
                n = BTW_ACL_MAX;
            while (off + 4 <= n) {
                int total = 4 + (int)((unsigned)p[off + 2] | (unsigned)p[off + 3] << 8);
                int handle;
                if (off + total > n)
                    break;
                handle = btw_acl_pad_handle(p + off, total);
                if (handle >= 0) {
                    g_btw.handle = handle;
                    g_btw_chip.seen = 1;
                }
                off += total;
            }
        }
    }
    return any;
}

static void
btw_chip_close(void)
{
    struct usb_fs_uninit un;
    if (g_btw_chip.fd < 0)
        return;
    for (int i = 0; i < BTW_XFERS; ++i)
        if (g_btw_chip.busy[i]) {
            btw_chip_halt(i);
            g_btw_chip.busy[i] = 0;
        }
    memset(&un, 0, sizeof un);
    (void)ioctl(g_btw_chip.fd, USB_FS_UNINIT, &un);
    close(g_btw_chip.fd);
    g_btw_chip.fd = -1;
}

/* Opens the chip beside the system's driver: the first node that has an HCI
 * function with a safe ACL OUT. Nothing is detached, no command is sent, no
 * credentials are changed and no read is started here. */
static int
btw_chip_open(void)
{
    static const char *const nodes[] = {"/dev/ugen0.2", "/dev/ugen0.3", "/dev/ugen1.2", "/dev/ugen0.1"};
    struct usb_fs_init init;
    struct usb_fs_open op;

    btw_chip_close();
    memset(&g_btw_chip, 0, sizeof g_btw_chip);
    g_btw_chip.fd = -1;
    for (unsigned k = 0; k < sizeof nodes / sizeof nodes[0] && g_btw_chip.fd < 0; ++k) {
        struct usb_gen_descriptor gd;
        uint8_t cfg[512];
        int fd = open(nodes[k], O_RDWR), n = 0;
        if (fd < 0)
            continue;
        memset(&gd, 0, sizeof gd);
        gd.ugd_data = cfg;
        gd.ugd_maxlen = sizeof cfg;
        gd.ugd_config_index = 0xFF;             /* the current configuration */
        if (ioctl(fd, USB_GET_FULL_DESC, &gd) == 0)
            n = gd.ugd_actlen < (int)sizeof cfg ? gd.ugd_actlen : (int)sizeof cfg;
        g_btw_chip.ep_in = g_btw_chip.ep_out = 0;
        if (btw_pick_endpoints(cfg, n, &g_btw_chip.ep_in, &g_btw_chip.ep_out)) {
            g_btw_chip.fd = fd;
            break;
        }
        close(fd);
    }
    if (g_btw_chip.fd < 0)
        return 0;
    for (int i = 0; i < BTW_XFERS; ++i) {
        g_btw_chip.bufp[i] = g_btw_chip.buf[i];
        g_btw_chip.lenp[i] = BTW_ACL_MAX;
        g_btw_chip.ep[i].ppBuffer = &g_btw_chip.bufp[i];
        g_btw_chip.ep[i].pLength = &g_btw_chip.lenp[i];
        g_btw_chip.ep[i].nFrames = 1;
        g_btw_chip.ep[i].flags = USB_FS_FLAG_SINGLE_SHORT_OK;
    }
    /* A bulk OUT transfer that is a multiple of the packet size must end
     * with a zero-length packet. */
    g_btw_chip.ep[BTW_X_OUT].flags = USB_FS_FLAG_FORCE_SHORT;
    memset(&init, 0, sizeof init);
    init.pEndpoints = g_btw_chip.ep;
    init.ep_index_max = BTW_XFERS;
    if (ioctl(g_btw_chip.fd, USB_FS_INIT, &init) != 0) {
        btw_chip_close();
        return 0;
    }
    for (int k = 0; k < BTW_XFERS; ++k) {       /* the OUT first, then the reads */
        int i = k ? k - 1 : BTW_X_OUT;
        memset(&op, 0, sizeof op);
        op.ep_index = (uint8_t)i;
        op.ep_no = i == BTW_X_OUT ? g_btw_chip.ep_out : g_btw_chip.ep_in;
        op.max_bufsize = BTW_ACL_MAX;
        op.max_frames = 1;
        if (ioctl(g_btw_chip.fd, USB_FS_OPEN, &op) != 0)
            break;
        if (i < BTW_READS)
            g_btw_chip.n_reads++;
    }
    if (!g_btw_chip.n_reads) {                  /* no OUT, or not one read */
        btw_chip_close();
        return 0;
    }
    return 1;
}

/* Keeps the reads pending and waits up to ms for a DualShock 4 input report.
 * 1: seen; 0: not yet; -1: the chip is gone. */
static int
btw_chip_pump(int ms)
{
    long deadline = btw_now() + ms;
    for (;;) {
        int any;
        if (g_btw_chip.dead)
            return -1;
        if (g_btw_chip.reads_on)
            for (int i = 0; i < g_btw_chip.n_reads; ++i)
                if (!g_btw_chip.busy[i])
                    (void)btw_chip_start(i, BTW_ACL_MAX);
        any = btw_chip_reap();
        if (g_btw_chip.seen)
            return 1;
        if (any)
            continue;
        if (btw_now() >= deadline)
            return 0;
        usleep(1000);
    }
}

/* on: packets are read (and taken from the system's own reads) from the next
 * pump on. off: the pending reads are stopped and whatever they held is
 * dropped: from then on every incoming packet is the system's. */
static void
btw_chip_reads(int on)
{
    g_btw_chip.reads_on = on;
    g_btw_chip.seen = 0;
    if (on) {
        g_btw_chip.deliver = 1;
        return;
    }
    g_btw_chip.deliver = 0;
    for (int i = 0; i < BTW_READS; ++i)
        if (g_btw_chip.busy[i])
            btw_chip_halt(i);
    (void)btw_chip_reap();
    (void)btw_chip_reap();
}

/* Writes one ACL packet. Returns 1 when the transfer was started. */
static int
btw_chip_write(const uint8_t *pkt, int len)
{
    long deadline = btw_now() + 500;
    while (g_btw_chip.busy[BTW_X_OUT]) {
        (void)btw_chip_reap();
        if (!g_btw_chip.busy[BTW_X_OUT])
            break;
        if (btw_now() >= deadline)
            return 0;
        usleep(500);
    }
    memcpy(g_btw_chip.buf[BTW_X_OUT], pkt, (size_t)len);
    return btw_chip_start(BTW_X_OUT, len);
}

/* ---- the writer ---- */

static void
btw_close(void)
{
    if (g_btw.open)
        btw_chip_close();
    g_btw.open = 0;
    g_btw.handle = -1;
    g_btw.ready = 0;
}

/* Reads the chip until one input report of a DualShock 4 shows which link is
 * its own, or ms go by. Returns 1 if seen. */
static int
btw_find_pad(int ms)
{
    long until = btw_now() + ms;
    int found = 0;
    if (!g_btw.open)
        return 0;
    btw_chip_reads(1);
    while (!found && btw_now() < until) {
        int r = btw_chip_pump(10);
        if (r < 0) {
            btw_close();
            return 0;
        }
        found = r > 0;
    }
    btw_chip_reads(0);
    if (!found && g_btw.handle >= 0) {
        g_btw.handle = -1;
        g_btw.ready = 0;
    }
    return found;
}

static int
btw_write(uint8_t strong, uint8_t weak, uint8_t blue)
{
    uint8_t pkt[BTW_FRAME_LEN];
    if (!g_btw.open || g_btw.handle < 0)
        return 0;
    btw_frame(pkt, (unsigned)g_btw.handle, strong, weak, blue);
    if (btw_chip_write(pkt, BTW_FRAME_LEN)) {
        g_btw.written++;
        return 1;
    }
    g_btw.failed++;
    return 0;
}

/* Waits for a value from the main thread, ms at most. */
static void
btw_wait(int ms)
{
    struct pollfd p = {g_btw.wake, POLLIN, 0};
    char sink[16];
    if (poll(&p, 1, ms) > 0)
        while (recv(g_btw.wake, sink, sizeof sink, 0) > 0) { }
}

static void
btw_wake(void)
{
    if (g_btw.wake >= 0)
        (void)sendto(g_btw.wake, "", 1, 0, (struct sockaddr *)&g_btw.wake_to, sizeof g_btw.wake_to);
}

static int
btw_wake_open(void)
{
    socklen_t len = sizeof g_btw.wake_to;
    g_btw.wake = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&g_btw.wake_to, 0, sizeof g_btw.wake_to);
    g_btw.wake_to.sin_family = AF_INET;
    g_btw.wake_to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);     /* any free port */
    if (g_btw.wake >= 0 &&
        (bind(g_btw.wake, (struct sockaddr *)&g_btw.wake_to, sizeof g_btw.wake_to) != 0 ||
         getsockname(g_btw.wake, (struct sockaddr *)&g_btw.wake_to, &len) != 0 ||
         fcntl(g_btw.wake, F_SETFL, fcntl(g_btw.wake, F_GETFL, 0) | O_NONBLOCK) != 0)) {
        close(g_btw.wake);
        g_btw.wake = -1;
    }
    return g_btw.wake >= 0;
}

static void *
btw_thread(void *unused)
{
    int tested = 0, was_active = 0, lost = 0;
    uint8_t strong = 0, weak = 0;
    long t_value = 0, t_check = 0, t_open = 0, t_wrote = 0;
    (void)unused;

    while (!g_btw.quit) {
        uint8_t m_strong, m_weak;
        unsigned m_n;
        int want_look;
        long now = btw_now();
        int active = (strong || weak) && now - t_value < BTW_HOLD_MS;

        btw_wait(active ? 8 : 200);
        pthread_mutex_lock(&g_btw.lock);
        m_n = g_btw.mb_n;
        m_strong = g_btw.mb_strong;
        m_weak = g_btw.mb_weak;
        g_btw.mb_n = 0;
        pthread_mutex_unlock(&g_btw.lock);
        if (m_n) {
            strong = m_strong;
            weak = m_weak;
            t_value = btw_now();
        }
        now = btw_now();

        if (!g_btw.open && now >= t_open) {
            t_open = now + 5000;
            if (!btw_chip_open())
                continue;
            g_btw.open = 1;
            t_check = 0;
        }
        if (!g_btw.open)
            continue;

        active = (strong || weak) && now - t_value < BTW_HOLD_MS;
        /* The link is not looked at on a timer (see the head of this file):
         * only while it is not known, and again after the main thread saw
         * the pad's input stop for 3 s and come back, since the link may
         * have a new handle then. While the main thread says the pad sends
         * nothing, nothing is read: the reads would be taken from another
         * pad. Never in the middle of a rumble. */
        {
            long call = g_btw.pad_call, change = g_btw.pad_change;
            int informed = call && now - call < 2000;
            int alive = informed && now - change < 1000;
            if (informed && now - change >= 3000 && g_btw.handle >= 0)
                lost = 1;
            want_look = g_btw.handle < 0 ? (informed ? alive : 1) : (lost && alive);
        }
        if (!active && now >= t_check && want_look) {
            int seen = btw_find_pad(400);
            t_check = btw_now() + 3000;
            if (seen && lost) {
                lost = 0;
                btw_post(NULL, "pad back on link 0x%03x", (unsigned)g_btw.handle);
            }
            if (seen && !tested) {
                /* Half a second of both motors at 200, then six zeros: the
                 * user feels that the writer works, and it is the check
                 * that the chip takes our packets. */
                long until = btw_now() + 500;
                tested = 1;
                while (btw_now() < until) {
                    (void)btw_write(200, 200, 0);
                    usleep(BTW_BURST_MS * 1000);
                }
                for (int i = 0; i < 6; ++i) {
                    (void)btw_write(0, 0, 0);
                    usleep(BTW_BURST_MS * 1000);
                }
                (void)btw_chip_reap();
                if (!g_btw.written || !g_btw_chip.out_done) {
                    btw_post("PoorDS4: DualShock 4 rumble is not available",
                             "writer stopped: the chip did not take the start-up reports "
                             "(written=%lu failed=%lu)", g_btw.written, g_btw.failed);
                    break;
                }
                btw_post("PoorDS4: DualShock 4 rumble ready",
                         "writer ready link=0x%03x acl_in=0x%02x acl_out=0x%02x start_reports=%lu failed=%lu",
                         (unsigned)g_btw.handle, g_btw_chip.ep_in, g_btw_chip.ep_out,
                         g_btw.written, g_btw.failed);
            }
            if (g_btw.open && g_btw.handle >= 0 && tested)
                g_btw.ready = 1;
            continue;
        }

        if (active) {
            if (!was_active || now - t_wrote >= BTW_PERIOD_MS) {
                int ok = btw_write(strong, weak, 0x40);
                t_wrote = now;
                if (!ok && g_btw.failed > 50 && g_btw.failed % 50 == 0) {
                    btw_post(NULL, "writes failing (failed=%lu): reopening the chip", g_btw.failed);
                    btw_close();
                    t_open = now + 2000;
                }
            }
            was_active = 1;
        } else if (was_active) {
            (void)btw_write(0, 0, 0x40);
            usleep(BTW_PERIOD_MS * 1000);
            was_active = 0;
            strong = weak = 0;
        }
    }
    g_btw.ready = 0;
    if (was_active)                             /* never leave a motor turning */
        (void)btw_write(0, 0, 0x40);
    btw_post(NULL, "writer stopped written=%lu failed=%lu", g_btw.written, g_btw.failed);
    btw_close();
    g_btw.done = 1;
    return NULL;
}

/* Main thread, once, before any game is served. Returns 1 when the writer
 * runs. On 0 PoorDS4 goes on exactly as without rumble. */
static int
ds4_bt_writer_start(void)
{
    pthread_t thread;
    if (g_btw.started)
        return 1;
    g_btw.open = btw_chip_open();
    if (!g_btw.open || !btw_wake_open()) {
        poords4_log("[PoorDS4] DS4 RUMBLE writer not started chip_open=%d errno=%d\n",
                    g_btw.open, errno);
        btw_close();
        return 0;
    }
    g_btw.started = pthread_create(&thread, NULL, btw_thread, NULL) == 0;
    if (g_btw.started)
        (void)pthread_detach(thread);
    else
        btw_close();
    poords4_log("[PoorDS4] DS4 RUMBLE writer started=%d acl_in=0x%02x acl_out=0x%02x\n",
                g_btw.started, g_btw_chip.ep_in, g_btw_chip.ep_out);
    return g_btw.started;
}

/* Main thread. Returns 1 when the writer took the value. Never waits. */
static int
ds4_bt_writer_feed(uint8_t strong, uint8_t weak)
{
    if (!g_btw.ready)
        return 0;
    pthread_mutex_lock(&g_btw.lock);
    g_btw.mb_strong = strong;
    g_btw.mb_weak = weak;
    g_btw.mb_n++;
    pthread_mutex_unlock(&g_btw.lock);
    btw_wake();
    return 1;
}

/* Main thread, wherever it reads the pad: ok when the read worked and the
 * pad is connected, timestamp that of its last input. Never waits. */
static void
ds4_bt_writer_pad(int ok, uint64_t timestamp)
{
    long now = btw_now();
    if (ok && (unsigned long long)timestamp != g_btw.pad_ts) {
        g_btw.pad_ts = timestamp;
        g_btw.pad_change = now;
    }
    g_btw.pad_call = now;
}

/* Main thread, at the end. The writer writes the closing zero if a motor was
 * turning and closes the chip. */
static void
ds4_bt_writer_stop(void)
{
    if (!g_btw.started)
        return;
    g_btw.quit = 1;
    btw_wake();
    /* the thread is in a wait of 200 ms at most, or (only in the first
     * second of its life) in the start-up burst */
    for (int i = 0; i < 300 && !g_btw.done; ++i)
        usleep(10000);
    ds4_bt_writer_tick();
    if (g_btw.done)
        g_btw.started = 0;
}

#endif
#endif
