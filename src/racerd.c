/* racerd: makes RACERTECH USB DISP screens (34c7:2114) real monitors on Linux.
 * Runs as a root system service. Each USB screen that is plugged in gets an evdi virtual connector
 * carrying the screen's own EDID; the desktop renders into it, and changed 32x8 tiles are
 * JPEG-encoded and sent over USB. Screens can be plugged and unplugged at any time.
 * SIGTERM/SIGINT power the screens off. Protocol: docs/PROTOCOL.md */
#define _GNU_SOURCE /* accept4 */
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <evdi_lib.h>
#include <libusb-1.0/libusb.h>
#include "racer_enc.h"

#define VID 0x34C7
#define PID 0x2114
#define IFACE 0
#define EP_OUT 0x01
#define MAX_SCREENS 8
#define MAX_EVDI 32 /* /dev/dri/cardN indices scanned for evdi devices */
#define CONF_PATH "/etc/racerd.conf"
#define STATE_PATH "/var/lib/racerd/ports" /* see load_assignments() */
#define CONTROL_PATH "/run/racerd/control" /* see control_thread(); used by racerctl and the GNOME slider */
#ifndef RACERD_VERSION
#define RACERD_VERSION "dev"
#endif
#define OUT_CAP (8u << 20)
#define FRAME_NS 16666667L /* ~60 fps cap */

struct screen {
    char name[32]; /* USB port path, e.g. "1-11.1": stable across replugs */
    libusb_device *dev;
    libusb_device_handle *usb;
    pthread_t th;
    evdi_handle ev;
    int evdi_idx; /* index of our evdi device (valid while ev is open) */
    unsigned char edid[256];
    int edid_len;
    struct racer_enc *enc;
    uint8_t *fb, *outb[2]; /* encode into one while the sender thread pushes the other */
    int w, h, powered, waiting, dead, settling;
    /* Cursor: GNOME puts it on a cursor plane, and moving it alone causes no frame damage, so we get
     * it as evdi cursor events and draw it ourselves just for encoding (fb itself stays clean). */
    uint32_t *cur, *under; /* ARGB8888 image (premultiplied), saved pixels underneath */
    int cur_w, cur_h, cur_x, cur_y, cur_on, cur_dirty;
    struct timespec st_start; /* stats() */
    int st_frames, st_lo;
    double st_enc, st_usb;
    size_t st_bytes;
    /* sender thread: one frame in flight at a time */
    pthread_t tx_th;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int out_idx, tx_idx, tx_busy, tx_rc, tx_quit;
    int dev_q; /* quality table the screen currently has */
    int nl_seen; /* Night Light generation this screen's encoder has (see nightlight_poll) */
    int bright_pending;   /* brightness 0-100 to send between frames, -1 = none (see on_ddcci) */
    uint8_t ddc_reply[40]; /* DDC/CI reply for the host's next read */
    int ddc_reply_len;
    size_t tx_len;
    struct evdi_rect rects[16];
};

static struct screen *screens[MAX_SCREENS]; /* slots; owned by the main thread */
static int quality = 95, motion_quality = 60, verbose, night_light = 1;
static volatile sig_atomic_t stop;

/* Night Light: evdi connectors have no gamma table, so GNOME can't tint these screens itself.
 * The racerd-nightlight user service writes the current colour temperature to
 * /run/user/<uid>/racerd-nightlight; we turn it into a colour table the encoder applies. */
static pthread_mutex_t nl_mu = PTHREAD_MUTEX_INITIALIZER;
static int nl_gen, nl_kelvin = 6500; /* nl_gen bumps whenever the table changes */
static uint8_t nl_lut[3][256];

static int ctrl(struct screen *s, uint8_t type, uint8_t req, uint16_t val, unsigned char *buf, uint16_t len)
{
    return libusb_control_transfer(s->usb, type, req, val, IFACE, buf, len, 1000);
}

static void set_resolution(struct screen *s, int w, int h)
{
    unsigned char b[4] = {w & 0xFF, w >> 8, h & 0xFF, h >> 8};
    if (ctrl(s, 0x41, 0x81, 0, b, 4) != 4)
        fprintf(stderr, "screen %s: SetResolution %dx%d failed\n", s->name, w, h);
}

static int wait_idle(struct screen *s);

static void power_on(struct screen *s)
{
    wait_idle(s);
    unsigned char st[2] = {1, 1}, dqt[138];
    for (int i = 0; i < 50 && ctrl(s, 0xC1, 0x40, 0, st, 2) >= 1 && st[0]; i++)
        usleep(20000);
    racer_dqt_payload(dqt, quality);
    if (ctrl(s, 0x41, 0x83, 1, dqt, sizeof dqt) != sizeof dqt)
        fprintf(stderr, "screen %s: SetQuantTable failed\n", s->name);
    s->dev_q = quality;
    set_resolution(s, s->w, s->h);
    usleep(300000); /* a panel that's just waking up stalls the first bulk write */
    s->powered = 1;
    racer_enc_reset(s->enc); /* both screen buffers unknown: next two frames go out whole */
    printf("screen %s: on, %dx%d\n", s->name, s->w, s->h);
}

static void power_off(struct screen *s)
{
    if (!s->powered)
        return;
    wait_idle(s);
    set_resolution(s, 0, 0);
    s->powered = 0;
    printf("screen %s: off\n", s->name);
}

/* Visit the on-screen part of the cursor rectangle: draw=1 saves what's under it and blends the
 * cursor in, draw=0 puts the saved pixels back. */
static void cursor_pass(struct screen *s, int draw)
{
    if (!s->cur || !s->cur_on)
        return;
    for (int cy = 0; cy < s->cur_h; cy++) {
        int y = s->cur_y + cy;
        if (y < 0 || y >= s->h)
            continue;
        for (int cx = 0; cx < s->cur_w; cx++) {
            int x = s->cur_x + cx;
            if (x < 0 || x >= s->w)
                continue;
            uint32_t *dst = (uint32_t *)s->fb + (size_t)y * s->w + x, *sav = s->under + cy * s->cur_w + cx;
            if (!draw) {
                *dst = *sav;
                continue;
            }
            *sav = *dst;
            uint32_t c = s->cur[cy * s->cur_w + cx], a = c >> 24, d = *dst, out = 0;
            for (int sh = 0; sh < 24; sh += 8) /* premultiplied: out = src + dst * (1 - a) */
                out |= ((((c >> sh) & 0xFF) + ((d >> sh) & 0xFF) * (255 - a) / 255) & 0xFF) << sh;
            *dst = out;
        }
    }
}

static double ms_since(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (b.tv_sec - a->tv_sec) * 1e3 + (b.tv_nsec - a->tv_nsec) / 1e6;
}

/* Once a second while busy: frames sent, average encode and USB time, data rate. */
static void stats(struct screen *s, double enc_ms, size_t len, int q)
{
    if (!verbose)
        return;
    s->st_frames++, s->st_enc += enc_ms, s->st_bytes += len, s->st_lo += q < quality;
    double span = ms_since(&s->st_start);
    if (span < 1000)
        return;
    pthread_mutex_lock(&s->mu);
    double usb = s->st_usb;
    s->st_usb = 0;
    pthread_mutex_unlock(&s->mu);
    printf("screen %s: %4.1f fps, encode %5.1f ms, usb %5.1f ms per frame, %6.1f KB/frame, %5.1f MB/s, %3d%% at q%d\n",
           s->name, s->st_frames * 1000 / span, s->st_enc / s->st_frames, usb / s->st_frames,
           s->st_bytes / 1024.0 / s->st_frames, s->st_bytes / 1048576.0 / (span / 1000),
           s->st_lo * 100 / s->st_frames, motion_quality);
    s->st_frames = 0, s->st_lo = 0, s->st_enc = 0, s->st_bytes = 0;
    clock_gettime(CLOCK_MONOTONIC, &s->st_start);
}

/* Sender thread: pushes each handed-over frame with a blocking bulk write. The screen accepts data
 * only as fast as it decodes it, so this runs while the screen thread encodes the next frame. */
static void *sender(void *arg)
{
    struct screen *s = arg;
    pthread_mutex_lock(&s->mu);
    for (;;) {
        while (!s->tx_len && !s->tx_quit)
            pthread_cond_wait(&s->cv, &s->mu);
        if (s->tx_quit)
            break;
        uint8_t *buf = s->outb[s->tx_idx];
        size_t len = s->tx_len;
        pthread_mutex_unlock(&s->mu);
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        int done = 0, rc = libusb_bulk_transfer(s->usb, EP_OUT, buf, (int)len + 1, &done, 20000);
        if (rc)
            fprintf(stderr, "screen %s: bulk write: %s after %d/%zu bytes\n", s->name, libusb_error_name(rc),
                    done, len + 1);
        pthread_mutex_lock(&s->mu);
        s->st_usb += ms_since(&t0);
        s->tx_rc = rc, s->tx_len = 0, s->tx_busy = 0;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

/* Wait until no frame is in flight; returns (and clears) the last transfer's error. */
static int wait_idle(struct screen *s)
{
    pthread_mutex_lock(&s->mu);
    while (s->tx_busy)
        pthread_cond_wait(&s->cv, &s->mu);
    int rc = s->tx_rc;
    s->tx_rc = 0;
    pthread_mutex_unlock(&s->mu);
    return rc;
}

/* After a failed transfer: a half-received frame leaves the screen's decoder stuck, and only a
 * full power cycle recovers it. Returns 1 if the screen had to be recovered (or is gone). */
static int recover_if_failed(struct screen *s)
{
    int rc = wait_idle(s);
    if (!rc)
        return 0;
    if (rc == LIBUSB_ERROR_NO_DEVICE) {
        fprintf(stderr, "screen %s: USB device gone\n", s->name);
        s->dead = 1;
        return 1;
    }
    fprintf(stderr, "screen %s: power-cycling\n", s->name);
    libusb_clear_halt(s->usb, EP_OUT);
    power_off(s);
    usleep(200000);
    power_on(s);
    return 1;
}

/* Encode what's in s->fb against the screen's back buffer and hand it to the sender. The screen
 * shows a frame only once the next one arrives, so after anything is sent, `settling` keeps us
 * sending on the following ticks (even with no new damage) until both screen buffers match. */
/* Give this screen's encoder the current Night Light table if it changed. */
static void sync_nightlight(struct screen *s)
{
    pthread_mutex_lock(&nl_mu);
    if (s->nl_seen != nl_gen) {
        racer_enc_set_lut(s->enc, nl_kelvin < 6500 ? (const uint8_t(*)[256])nl_lut : NULL);
        s->nl_seen = nl_gen;
    }
    pthread_mutex_unlock(&nl_mu);
}

static int nightlight_changed(struct screen *s)
{
    pthread_mutex_lock(&nl_mu);
    int changed = s->nl_seen != nl_gen;
    pthread_mutex_unlock(&nl_mu);
    return changed;
}

static void push_frame(struct screen *s)
{
    sync_nightlight(s);
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!s->st_frames)
        s->st_start = t0;
    uint8_t *out = s->outb[s->out_idx];
    cursor_pass(s, 1);
    size_t len = racer_encode_frame(s->enc, s->fb, s->w * 4, 0, out, OUT_CAP - 1);
    cursor_pass(s, 0);
    s->cur_dirty = 0;
    s->settling = len > 0;
    if (!len)
        return;
    double enc_ms = ms_since(&t0);
    out[len] = 0; /* the driver always sends length + 1 bytes */
    if (recover_if_failed(s)) { /* previous frame failed: encoder was reset, drop this one */
        s->settling = 1;
        return;
    }
    int q = racer_enc_quality(s->enc);
    if (q != s->dev_q) { /* frame was encoded at the other quality: switch the screen's table first */
        uint8_t dqt[138];
        usleep(2000); /* ponytail: let the screen finish decoding the last frame; tested OK switching every frame */
        racer_dqt_payload(dqt, q);
        if (ctrl(s, 0x41, 0x83, 1, dqt, sizeof dqt) != sizeof dqt)
            fprintf(stderr, "screen %s: SetQuantTable q%d failed\n", s->name, q);
        s->dev_q = q;
    }
    pthread_mutex_lock(&s->mu);
    s->tx_idx = s->out_idx, s->tx_len = len, s->tx_busy = 1;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->mu);
    s->out_idx ^= 1;
    stats(s, enc_ms, len, q);
}

static void send_frame(struct screen *s)
{
    int n = 16;
    evdi_grab_pixels(s->ev, s->rects, &n);
    push_frame(s);
}

static void on_mode(struct evdi_mode m, void *user)
{
    struct screen *s = user;
    printf("screen %s: mode %dx%d@%d\n", s->name, m.width, m.height, m.refresh_rate);
    if (s->fb)
        evdi_unregister_buffer(s->ev, 1);
    free(s->fb);
    s->fb = NULL;
    if (s->enc)
        racer_enc_free(s->enc);
    s->enc = NULL;
    if (m.width <= 0 || m.height <= 0 || m.width % 32 || m.height % 8) {
        power_off(s);
        return;
    }
    s->w = m.width, s->h = m.height;
    s->fb = calloc((size_t)s->w * s->h, 4);
    s->enc = racer_enc_new(s->w, s->h, quality, motion_quality);
    s->nl_seen = -1; /* new encoder: give it the Night Light table on the next frame */
    struct evdi_buffer b = {1, s->fb, s->w, s->h, s->w * 4, s->rects, 16};
    evdi_register_buffer(s->ev, b);
    s->waiting = 0;
    power_on(s);
}

static void on_dpms(int mode, void *user)
{
    struct screen *s = user;
    if (mode == 0 && s->fb && !s->powered)
        power_on(s);
    else if (mode != 0)
        power_off(s);
}

static void on_update_ready(int buf, void *user)
{
    struct screen *s = user;
    (void)buf;
    s->waiting = 0;
    if (s->powered && s->fb)
        send_frame(s);
}

static void on_cursor_set(struct evdi_cursor_set c, void *user)
{
    struct screen *s = user;
    s->cur_on = c.enabled && c.buffer && c.width && c.height;
    if (s->cur_on) {
        if (!s->cur)
            printf("screen %s: cursor events on (%ux%u)\n", s->name, c.width, c.height);
        free(s->cur);
        free(s->under);
        s->cur_w = (int)c.width, s->cur_h = (int)c.height;
        s->cur = malloc((size_t)c.width * c.height * 4);
        s->under = malloc((size_t)c.width * c.height * 4);
        for (uint32_t y = 0; y < c.height; y++) /* buffer is freed by libevdi after this call */
            memcpy(s->cur + y * c.width, (uint8_t *)c.buffer + (size_t)y * c.stride, c.width * 4);
    }
    s->cur_dirty = 1;
}

static void on_cursor_move(struct evdi_cursor_move m, void *user)
{
    struct screen *s = user;
    s->cur_x = m.x, s->cur_y = m.y; /* top-left of the cursor image, as on a DRM cursor plane */
    s->cur_dirty = 1;
}

/* ---- brightness over DDC/CI ----
 * The screens' firmware has a backlight setting the official Windows driver exposes privately:
 * vendor request 0x48 reads it, 0x8C sets it, as a percentage 0-100. evdi gives each virtual
 * monitor an I2C bus and forwards DDC/CI traffic (address 0x37) to us, so we answer the standard
 * MCCS brightness control (VCP 0x10). ddcutil, desktop brightness sliders built on it, and KDE
 * then work on these screens like on any monitor. evdi waits only 50 ms for each answer, so a
 * new value is queued and sent between frames by the screen thread (as the Windows driver does). */
#define DDC_HOST 0x51    /* host address in DDC/CI packets */
#define DDC_DISPLAY 0x6E /* display address (0x37 << 1) */
static const char ddc_caps[] = "(prot(monitor)type(lcd)model(S700)cmds(01 02 03 F3)vcp(10)mccs_ver(2.1))";

/* Queue a display-to-host DDC/CI message: 0x6E, 0x80|length, payload, checksum. */
static void ddc_reply(struct screen *s, const uint8_t *payload, int n)
{
    uint8_t *r = s->ddc_reply, chk = 0x50; /* replies are checksummed with the 0x50 "virtual host" */
    r[0] = DDC_DISPLAY, r[1] = (uint8_t)(0x80 | n);
    memcpy(r + 2, payload, (size_t)n);
    for (int i = 0; i < n + 2; i++)
        chk ^= r[i];
    r[n + 2] = chk;
    s->ddc_reply_len = n + 3;
}

static int read_brightness(struct screen *s)
{
    unsigned char b = 0;
    return ctrl(s, 0xC1, 0x48, 0, &b, 1) == 1 ? b : -1;
}

static void on_ddcci(struct evdi_ddcci_data d, void *user)
{
    struct screen *s = user;
    if (d.flags & 0x0001) { /* I2C read: hand over the queued reply (or the "null message") */
        uint8_t buf[64] = {DDC_DISPLAY, 0x80, 0xBE};
        uint32_t len = d.buffer_length < sizeof buf ? d.buffer_length : sizeof buf;
        if (s->ddc_reply_len)
            memcpy(buf, s->ddc_reply, (size_t)s->ddc_reply_len < len ? (size_t)s->ddc_reply_len : len);
        s->ddc_reply_len = 0;
        evdi_ddcci_response(s->ev, buf, len, true);
        return;
    }
    const uint8_t *b = d.buffer;
    int n = (int)d.buffer_length, len = n >= 2 ? b[1] & 0x7F : 0;
    uint8_t chk = DDC_DISPLAY;
    for (int i = 0; i < 2 + len && i < n; i++)
        chk ^= b[i];
    if (n >= 3 + len && b[0] == DDC_HOST && (b[1] & 0x80) && chk == b[2 + len] && len >= 1) {
        const uint8_t *c = b + 2;
        if (c[0] == 0x01 && len >= 2) { /* Get VCP feature */
            int cur = c[1] == 0x10 ? read_brightness(s) : -1; /* live: the buttons change it too */
            uint8_t r[8] = {0x02, cur < 0, c[1], 0x00, 0, cur < 0 ? 0 : 100, 0, (uint8_t)(cur < 0 ? 0 : cur)};
            ddc_reply(s, r, 8);
        } else if (c[0] == 0x03 && len >= 4 && c[1] == 0x10) { /* Set VCP feature: brightness */
            int v = c[2] << 8 | c[3];
            __atomic_store_n(&s->bright_pending, v > 100 ? 100 : v, __ATOMIC_SEQ_CST);
        } else if (c[0] == 0xF3 && len >= 3) { /* capabilities, 32-byte fragments */
            int off = c[1] << 8 | c[2], rest = (int)sizeof ddc_caps - 1 - off, k = rest < 0 ? 0 : rest > 32 ? 32 : rest;
            uint8_t r[35] = {0xE3, c[1], c[2]};
            if (k)
                memcpy(r + 3, ddc_caps + off, (size_t)k);
            ddc_reply(s, r, 3 + k);
        }
    }
    evdi_ddcci_response(s->ev, b, d.buffer_length, true); /* evdi wants a same-sized answer to writes too */
}

/* Called by the screen thread: send a queued brightness between frames. */
static void apply_brightness(struct screen *s)
{
    int pending = __atomic_exchange_n(&s->bright_pending, -1, __ATOMIC_SEQ_CST);
    if (pending < 0)
        return;
    unsigned char v = (unsigned char)pending;
    wait_idle(s); /* never in the middle of a frame */
    if (ctrl(s, 0x41, 0x8C, 0, &v, 1) == 1)
        printf("screen %s: brightness %d%%\n", s->name, v);
    else
        fprintf(stderr, "screen %s: setting brightness failed\n", s->name);
}

static struct evdi_event_context evctx = {.dpms_handler = on_dpms, .mode_changed_handler = on_mode,
                                          .update_ready_handler = on_update_ready,
                                          .cursor_set_handler = on_cursor_set,
                                          .cursor_move_handler = on_cursor_move,
                                          .ddcci_data_handler = on_ddcci};

static void on_signal(int sig) { (void)sig; stop = 1; }

/* Each screen runs in its own thread, so a big update on one never delays the other. */
static void *screen_loop(void *arg)
{
    struct screen *s = arg;
    struct evdi_event_context ctx = evctx;
    ctx.user_data = s;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    while (!stop && !s->dead) {
        apply_brightness(s);
        if (s->powered && s->fb && !s->waiting) {
            if (evdi_request_update(s->ev, 1))
                send_frame(s);
            else
                s->waiting = 1; /* update_ready event will follow */
        } else if (s->powered && s->fb && (s->settling || s->cur_dirty || nightlight_changed(s))) {
            push_frame(s); /* no new damage: cursor moved, or flush the last picture */
        }
        next.tv_nsec += FRAME_NS;
        if (next.tv_nsec >= 1000000000L)
            next.tv_sec++, next.tv_nsec -= 1000000000L;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (next.tv_sec - now.tv_sec) * 1000 + (next.tv_nsec - now.tv_nsec) / 1000000;
        if (ms < 0) {
            ms = 0;
            next = now;
        }
        struct pollfd pfd = {evdi_get_event_ready(s->ev), POLLIN, 0};
        if (poll(&pfd, 1, (int)ms) > 0 && (pfd.revents & POLLIN))
            evdi_handle_events(s->ev, &ctx);
    }
    return NULL;
}

/* ---- screen lifecycle (main thread) ---- */

/* evdi devices this process has open. libevdi's evdi_check_device() still reports a device we
 * already use as AVAILABLE (its in-use check fails with EINVAL), so we track them ourselves. */
static unsigned char evdi_used[MAX_EVDI];

/* Stable identity: both screens report identical EDIDs (same serial), so the desktop tells them
 * apart only by connector name (DVI-I-1, DVI-I-2...), which comes from the evdi device. We remember
 * which USB port got which evdi device ("evdi.N", stable across boots unlike cardN) and give each
 * port the same one again, so replugging or rebooting never swaps the saved display layout. */
static struct {
    char port[32], dev[32];
} asg[MAX_EVDI];
static int nasg;
static const char *state_path = STATE_PATH;

static void load_assignments(void)
{
    FILE *f = fopen(state_path, "r");
    if (!f)
        return;
    char line[128];
    while (nasg < MAX_EVDI && fgets(line, sizeof line, f))
        if (line[0] != '#' && sscanf(line, "%31s %31s", asg[nasg].port, asg[nasg].dev) == 2)
            nasg++;
    fclose(f);
}

static void save_assignments(void)
{
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", state_path);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return (void)fprintf(stderr, "cannot write %s: %s\n", tmp, strerror(errno));
    fprintf(f, "# USB port -> evdi device, kept so each screen keeps its connector name\n");
    for (int i = 0; i < nasg; i++)
        fprintf(f, "%s %s\n", asg[i].port, asg[i].dev);
    fclose(f);
    rename(tmp, state_path);
}

/* "evdi.N" for an AVAILABLE evdi card index, or "" */
static void evdi_dev_name(int idx, char out[32])
{
    char link[64], target[256];
    out[0] = 0;
    snprintf(link, sizeof link, "/sys/class/drm/card%d/device", idx);
    ssize_t n = readlink(link, target, sizeof target - 1);
    if (n <= 0)
        return;
    target[n] = 0;
    const char *base = strrchr(target, '/');
    snprintf(out, 32, "%.31s", base ? base + 1 : target);
}

/* Card index of a free evdi device: named `want` (if given), not claimed by another port (if
 * `unclaimed`), else any free one. -1 if none. */
static int find_free_evdi(const char *want, const char *port, int unclaimed)
{
    for (int i = 0; i < MAX_EVDI; i++) {
        if (evdi_used[i] || evdi_check_device(i) != AVAILABLE)
            continue;
        char name[32];
        evdi_dev_name(i, name);
        if (want && strcmp(name, want))
            continue;
        int claimed = 0;
        for (int k = 0; k < nasg && unclaimed; k++)
            claimed |= !strcmp(asg[k].dev, name) && strcmp(asg[k].port, port);
        if (!claimed)
            return i;
    }
    return -1;
}

static int evdi_exists(const char *name)
{
    char path[64];
    snprintf(path, sizeof path, "/sys/devices/platform/%s", name);
    return !access(path, F_OK);
}

/* Open an evdi device for this screen's port, creating devices as needed (root only). */
static void open_free_evdi(struct screen *s)
{
    int k = 0;
    while (k < nasg && strcmp(asg[k].port, s->name))
        k++;
    int idx = -1;
    if (k < nasg) { /* remembered: after a reboot, create devices until it exists again */
        for (int tries = 0; !evdi_exists(asg[k].dev) && tries < 8 && evdi_add_device() > 0; tries++)
            ;
        idx = find_free_evdi(asg[k].dev, s->name, 0);
    }
    if (idx < 0 && (idx = find_free_evdi(NULL, s->name, 1)) < 0 && evdi_add_device() > 0)
        idx = find_free_evdi(NULL, s->name, 1);
    if (idx < 0)
        idx = find_free_evdi(NULL, s->name, 0); /* last resort: take another port's device */
    if (idx < 0 || !(s->ev = evdi_open(idx)))
        return;
    evdi_used[idx] = 1;
    s->evdi_idx = idx;

    char name[32];
    evdi_dev_name(idx, name);
    if (k < nasg && !strcmp(asg[k].dev, name))
        return; /* as remembered */
    for (int j = 0; j < nasg; j++) /* that device now belongs to this port only */
        if (!strcmp(asg[j].dev, name))
            asg[j] = asg[--nasg], j--;
    for (k = 0; k < nasg && strcmp(asg[k].port, s->name); k++)
        ;
    if (k == nasg && nasg < MAX_EVDI)
        nasg++;
    if (k < MAX_EVDI) {
        snprintf(asg[k].port, sizeof asg[k].port, "%s", s->name);
        snprintf(asg[k].dev, sizeof asg[k].dev, "%s", name);
        save_assignments();
    }
}

static void screen_stop(struct screen *s, int unplugged)
{
    s->dead = 1;
    if (s->th)
        pthread_join(s->th, NULL);
    if (!unplugged)
        power_off(s);
    if (s->outb[0]) {
        pthread_mutex_lock(&s->mu);
        s->tx_quit = 1;
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
        pthread_join(s->tx_th, NULL);
        pthread_mutex_destroy(&s->mu);
        pthread_cond_destroy(&s->cv);
    }
    if (s->ev) {
        evdi_disconnect(s->ev);
        evdi_close(s->ev); /* free again for the next screen that is plugged in */
        evdi_used[s->evdi_idx] = 0;
    }
    if (s->usb) {
        libusb_release_interface(s->usb, IFACE);
        libusb_close(s->usb);
    }
    libusb_unref_device(s->dev);
    printf("screen %s: %s\n", s->name, unplugged ? "unplugged" : "stopped");
    if (s->enc)
        racer_enc_free(s->enc);
    free(s->fb), free(s->outb[0]), free(s->outb[1]), free(s->cur), free(s->under);
    free(s);
}

static void screen_start(libusb_device *dev)
{
    int slot = 0;
    while (slot < MAX_SCREENS && screens[slot])
        slot++;
    if (slot == MAX_SCREENS) {
        fprintf(stderr, "too many screens, ignoring one\n");
        return;
    }
    struct screen *s = calloc(1, sizeof *s);
    s->bright_pending = -1;
    s->dev = libusb_ref_device(dev);
    uint8_t ports[8];
    int np = libusb_get_port_numbers(dev, ports, sizeof ports), n;
    n = snprintf(s->name, sizeof s->name, "%u-", libusb_get_bus_number(dev));
    for (int i = 0; i < np && n < (int)sizeof s->name - 4; i++)
        n += snprintf(s->name + n, sizeof s->name - n, i ? ".%u" : "%u", ports[i]);

    int rc = libusb_open(dev, &s->usb);
    if (!rc)
        rc = libusb_claim_interface(s->usb, IFACE);
    if (rc) {
        fprintf(stderr, "screen %s: cannot open: %s\n", s->name, libusb_error_name(rc));
        if (s->usb)
            libusb_close(s->usb), s->usb = NULL;
        libusb_unref_device(s->dev);
        free(s);
        return;
    }
    /* a freshly plugged screen can take a moment before it answers */
    uint16_t size = 0;
    for (int i = 0; i < 20 && ctrl(s, 0xC1, 0x41, 0, (unsigned char *)&size, 2) != 2; i++)
        usleep(100000);
    s->edid_len = size > 128 ? 256 : 128;
    if (ctrl(s, 0xC1, 0x41, 1, s->edid, 128) != 128 ||
        (s->edid_len > 128 && ctrl(s, 0xC1, 0x41, 2, s->edid + 128, 128) != 128)) {
        fprintf(stderr, "screen %s: cannot read EDID\n", s->name);
        libusb_release_interface(s->usb, IFACE);
        libusb_close(s->usb);
        libusb_unref_device(s->dev);
        free(s);
        return;
    }
    s->outb[0] = malloc(OUT_CAP);
    s->outb[1] = malloc(OUT_CAP);
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    pthread_create(&s->tx_th, NULL, sender, s);
    screens[slot] = s;
    open_free_evdi(s);
    if (!s->ev) {
        fprintf(stderr, "screen %s: no evdi device available (is the evdi module loaded?)\n", s->name);
        screens[slot] = NULL;
        screen_stop(s, 0);
        return;
    }
    evdi_connect2(s->ev, s->edid, (unsigned)s->edid_len, 1920 * 1080, 1920u * 1080u * 60u);
    evdi_enable_cursor_events(s->ev, true); /* we draw the cursor; see cursor_pass() */
    pthread_create(&s->th, NULL, screen_loop, s);
    char evname[32];
    evdi_dev_name(s->evdi_idx, evname);
    printf("screen %s: connected as %s (/dev/dri/card%d), waiting for the desktop to enable it\n", s->name, evname,
           s->evdi_idx);
}

/* Hotplug callbacks may not do I/O, so they only queue events for the main thread. */
#define QMAX 32
static struct {
    libusb_device *dev;
    int arrived;
} hpq[QMAX];
static int hpq_n;

static int LIBUSB_CALL on_hotplug(libusb_context *c, libusb_device *dev, libusb_hotplug_event ev, void *u)
{
    (void)c, (void)u;
    if (hpq_n < QMAX) {
        hpq[hpq_n].dev = libusb_ref_device(dev);
        hpq[hpq_n++].arrived = ev == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED;
    }
    return 0;
}

static pthread_mutex_t screens_mu = PTHREAD_MUTEX_INITIALIZER; /* screens[] vs the control socket */

static void handle_hotplug_queue(void)
{
    pthread_mutex_lock(&screens_mu);
    for (int i = 0; i < hpq_n; i++) {
        libusb_device *dev = hpq[i].dev;
        int slot = 0;
        while (slot < MAX_SCREENS && !(screens[slot] && screens[slot]->dev == dev))
            slot++;
        if (hpq[i].arrived && slot == MAX_SCREENS)
            screen_start(dev);
        else if (!hpq[i].arrived && slot < MAX_SCREENS) {
            struct screen *s = screens[slot];
            screens[slot] = NULL;
            screen_stop(s, 1);
        }
        libusb_unref_device(dev);
    }
    hpq_n = 0;
    pthread_mutex_unlock(&screens_mu);
}

/* ---- control socket: brightness for racerctl and the GNOME quick-settings slider ----
 * One text command per connection:
 *   list                      -> "<port> <brightness 0-100 or -1> <connector> <waiting|on|off>"
 *                                per screen, then "end"
 *   set <port|all> <0-100>    -> "ok <screens changed>" or "error <reason>"
 * Open to all local users (like the screen's own buttons); requests are short and bounded. */
static void connector_name(int card, char out[32])
{
    char dir[64], prefix[16];
    snprintf(dir, sizeof dir, "/sys/class/drm/card%d", card);
    snprintf(prefix, sizeof prefix, "card%d-", card);
    snprintf(out, 32, "?");
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d)))
        if (!strncmp(de->d_name, prefix, strlen(prefix))) {
            snprintf(out, 32, "%.31s", de->d_name + strlen(prefix));
            break;
        }
    closedir(d);
}

static void control_request(int fd, char *req)
{
    char reply[1024], target[40];
    int n = 0, val;
    req[strcspn(req, "\r\n")] = 0;
    pthread_mutex_lock(&screens_mu);
    if (!strcmp(req, "list")) {
        for (int i = 0; i < MAX_SCREENS && n < (int)sizeof reply - 80; i++)
            if (screens[i] && screens[i]->ev && !screens[i]->dead) {
                char conn[32];
                connector_name(screens[i]->evdi_idx, conn);
                /* waiting = connected, but the desktop hasn't committed a frame since (evdi reports the
                 * mode only then); GNOME doesn't redraw an unchanged screen, so the extension nudges it */
                const char *state = !screens[i]->fb ? "waiting" : screens[i]->powered ? "on" : "off";
                n += snprintf(reply + n, sizeof reply - n, "%s %d %s %s\n", screens[i]->name,
                              read_brightness(screens[i]), conn, state);
            }
        n += snprintf(reply + n, sizeof reply - n, "end\n");
    } else if (sscanf(req, "set %39s %d", target, &val) == 2 && val >= 0 && val <= 100) {
        int changed = 0;
        for (int i = 0; i < MAX_SCREENS; i++)
            if (screens[i] && !screens[i]->dead && (!strcmp(target, "all") || !strcmp(target, screens[i]->name))) {
                __atomic_store_n(&screens[i]->bright_pending, val, __ATOMIC_SEQ_CST);
                changed++;
            }
        if (changed)
            n = snprintf(reply, sizeof reply, "ok %d\n", changed);
        else
            n = snprintf(reply, sizeof reply, "error no screen '%s'\n", target);
    } else
        n = snprintf(reply, sizeof reply, "error usage: list | set <port|all> <0-100>\n");
    pthread_mutex_unlock(&screens_mu);
    if (write(fd, reply, (size_t)n) < 0) { /* client went away: nothing to do */
    }
}

static void *control_thread(void *arg)
{
    (void)arg;
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", CONTROL_PATH);
    mkdir("/run/racerd", 0755); /* systemd's RuntimeDirectory normally made it */
    unlink(CONTROL_PATH);
    if (ls < 0 || bind(ls, (struct sockaddr *)&addr, sizeof addr) || chmod(CONTROL_PATH, 0666) || listen(ls, 8)) {
        fprintf(stderr, "racerd: control socket %s: %s (brightness commands unavailable)\n", CONTROL_PATH,
                strerror(errno));
        return NULL;
    }
    while (!stop) {
        struct pollfd p = {ls, POLLIN, 0};
        if (poll(&p, 1, 500) <= 0)
            continue;
        int fd = accept4(ls, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        struct timeval tv = {1, 0}; /* a silent client can't hold the thread */
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        char req[128];
        ssize_t r = read(fd, req, sizeof req - 1);
        if (r > 0) {
            req[r] = 0;
            control_request(fd, req);
        }
        close(fd);
    }
    close(ls);
    unlink(CONTROL_PATH);
    return NULL;
}

/* /etc/racerd.conf: "key = value" lines, '#' comments. */
static void load_config(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[256], key[64];
    int val;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (isspace((unsigned char)*p))
            p++;
        if (*p == '#' || !*p)
            continue;
        if (sscanf(p, "%63[a-z_] = %d", key, &val) != 2) {
            fprintf(stderr, "%s: ignoring line: %s", path, p);
            continue;
        }
        if (!strcmp(key, "quality"))
            quality = val;
        else if (!strcmp(key, "motion_quality"))
            motion_quality = val;
        else if (!strcmp(key, "night_light"))
            night_light = val;
        else if (!strcmp(key, "stats"))
            verbose = val;
        else
            fprintf(stderr, "%s: unknown setting '%s'\n", path, key);
    }
    fclose(f);
}

/* Relative red/green/blue of a blackbody at `kelvin`, scaled so 6500 K = (1, 1, 1), like GNOME's
 * Night Light ramp. Tanner Helland's fit of the blackbody colours (good from 1000 K to 40000 K). */
static void blackbody(int kelvin, double rgb[3])
{
    double ref[3], t;
    for (int pass = 0; pass < 2; pass++) {
        double *c = pass ? rgb : ref;
        t = (pass ? kelvin : 6500) / 100.0;
        c[0] = t <= 66 ? 255 : 329.698727446 * pow(t - 60, -0.1332047592);
        c[1] = t <= 66 ? 99.4708025861 * log(t) - 161.1195681661 : 288.1221695283 * pow(t - 60, -0.0755148492);
        c[2] = t >= 66 ? 255 : t <= 19 ? 0 : 138.5177312231 * log(t - 10) - 305.0447927307;
    }
    for (int i = 0; i < 3; i++)
        rgb[i] = fmin(1.0, fmax(0.0, rgb[i] / ref[i]));
}

/* Newest racerd-nightlight file of any logged-in user (the active session writes last). */
static int read_nightlight(void)
{
    DIR *d = opendir("/run/user");
    if (!d)
        return 6500;
    struct dirent *de;
    time_t newest = 0;
    int kelvin = 6500;
    while ((de = readdir(d))) {
        char path[300];
        struct stat st;
        snprintf(path, sizeof path, "/run/user/%s/racerd-nightlight", de->d_name);
        if (de->d_name[0] == '.' || stat(path, &st) || st.st_mtime < newest)
            continue;
        FILE *f = fopen(path, "r");
        int k;
        if (f && fscanf(f, "%d", &k) == 1)
            newest = st.st_mtime, kelvin = k;
        if (f)
            fclose(f);
    }
    closedir(d);
    return kelvin;
}

static void nightlight_poll(void)
{
    int k = night_light ? read_nightlight() : 6500;
    k = k < 1000 ? 1000 : k > 6500 ? 6500 : (k + 25) / 50 * 50; /* 50 K steps: no full resend per tiny fade step */
    if (k == nl_kelvin)
        return;
    double f[3];
    blackbody(k, f);
    pthread_mutex_lock(&nl_mu);
    for (int c = 0; c < 3; c++)
        for (int v = 0; v < 256; v++)
            nl_lut[c][v] = (uint8_t)lround(v * f[c]);
    nl_kelvin = k;
    nl_gen++;
    pthread_mutex_unlock(&nl_mu);
    printf("racerd: night light %s (%d K: red %.2f, green %.2f, blue %.2f)\n", k < 6500 ? "on" : "off", k, f[0],
           f[1], f[2]);
}

int main(int argc, char **argv)
{
    const char *conf = CONF_PATH;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v"))
            verbose = 1;
        else if (!strcmp(argv[i], "-c") && i + 1 < argc)
            conf = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc)
            state_path = argv[++i];
        else if (!strcmp(argv[i], "--version"))
            return puts("racerd " RACERD_VERSION), 0;
        else {
            fprintf(stderr, "usage: racerd [-v] [-c config] [-s statefile] [--version]\n"
                            "  -v         print per-screen frame statistics every second\n"
                            "  -c config  settings file (default " CONF_PATH ")\n"
                            "  -s file    USB port -> evdi device assignments (default " STATE_PATH ")\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0); /* one line at a time into the journal */
    load_config(conf);
    load_assignments();
    if (quality < 10 || quality > 100)
        quality = 95;
    if (motion_quality < 10 || motion_quality > quality)
        motion_quality = quality < 60 ? quality : 60;
    printf("racerd " RACERD_VERSION ": JPEG quality %d, %d during big changes\n", quality, motion_quality);

    libusb_context *ctx;
    if (libusb_init(&ctx))
        return 1;
    if (!libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) {
        fprintf(stderr, "libusb has no hotplug support\n");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    libusb_hotplug_callback_handle hp;
    if (libusb_hotplug_register_callback(ctx, LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT,
                                         LIBUSB_HOTPLUG_ENUMERATE, VID, PID, LIBUSB_HOTPLUG_MATCH_ANY,
                                         on_hotplug, NULL, &hp)) {
        fprintf(stderr, "cannot register for USB hotplug events\n");
        return 1;
    }
    pthread_t ctl;
    pthread_create(&ctl, NULL, control_thread, NULL);
    printf("racerd: waiting for screens\n");
    while (!stop) {
        struct timeval tv = {0, 250000};
        libusb_handle_events_timeout_completed(ctx, &tv, NULL);
        handle_hotplug_queue();
        static int tick;
        if (tick++ % 4 == 0) /* about once a second */
            nightlight_poll();
    }
    libusb_hotplug_deregister_callback(ctx, hp);
    pthread_join(ctl, NULL);
    pthread_mutex_lock(&screens_mu);
    for (int i = 0; i < MAX_SCREENS; i++)
        if (screens[i]) {
            struct screen *s = screens[i];
            screens[i] = NULL;
            screen_stop(s, 0); /* power_off is a no-op or harmless failure if it is gone */
        }
    pthread_mutex_unlock(&screens_mu);
    libusb_exit(ctx);
    printf("racerd: stopped\n");
    return 0;
}
