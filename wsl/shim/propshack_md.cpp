// Minimal shim for MiniDash (non-Qt) Launcher:
// fake /dev/fb0 + frame dump into tmp/fb0.raw. No Qt symbols, no malloc/free/new overrides.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <unistd.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <sys/socket.h>
#include <stdint.h>

#define AE5_FB_MAX_W 1024
#define AE5_FB_MAX_H 600
static int g_fbw = AE5_FB_MAX_W, g_fbh = AE5_FB_MAX_H;
static size_t g_fbline = (size_t)AE5_FB_MAX_W * 4;
static size_t g_fbsize = (size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H;
static int g_fbfd = -1;
static unsigned char* g_fbmem = 0;
static size_t g_fbmaplen = 0;
static int g_fbprev_ok = 0;
static unsigned g_fbframes = 0;
static unsigned char g_fbprev[(size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H];
static unsigned char g_fbout[(size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H];
static int L = -1;

static void lg(const char* fmt, ...) {
    if (L < 0) {
        L = (int)syscall(__NR_openat, AT_FDCWD, "tmp/minishim.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    if (L < 0) return;
    char b[256];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) syscall(__NR_write, L, b, n);
}
static int is_fbpath(const char* p) { return p && strcmp(p, "/dev/fb0") == 0; }
static void fb_init_dims() {
    static int done = 0;
    if (done) return;
    done = 1;
    const char* w = getenv("AE5_FB_W");
    const char* h = getenv("AE5_FB_H");
    if (w) g_fbw = atoi(w);
    if (h) g_fbh = atoi(h);
    if (g_fbw <= 0 || g_fbw > AE5_FB_MAX_W) g_fbw = AE5_FB_MAX_W;
    if (g_fbh <= 0 || g_fbh > AE5_FB_MAX_H) g_fbh = AE5_FB_MAX_H;
    g_fbline = (size_t)g_fbw * 4;
    g_fbsize = g_fbline * (size_t)g_fbh;
}
static void fb_write_meta() {
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/fb.meta", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    char b[64];
    int n = snprintf(b, sizeof b, "%d %d %zu\n", g_fbw, g_fbh, g_fbsize);
    if (n > 0) syscall(__NR_write, fd, b, n);
    syscall(__NR_close, fd);
}
static void fb_get_var(struct fb_var_screeninfo* v) {
    fb_init_dims();
    memset(v, 0, sizeof *v);
    v->xres = g_fbw; v->yres = g_fbh;
    v->xres_virtual = g_fbw; v->yres_virtual = g_fbh;
    v->xoffset = 0; v->yoffset = 0;
    v->bits_per_pixel = 32;
    v->grayscale = 0;
    v->red.offset = 16;   v->red.length = 8;   v->red.msb_right = 0;
    v->green.offset = 8;  v->green.length = 8; v->green.msb_right = 0;
    v->blue.offset = 0;   v->blue.length = 8;  v->blue.msb_right = 0;
    v->transp.offset = 24; v->transp.length = 8; v->transp.msb_right = 0;
    v->nonstd = 0; v->activate = 0;
    v->width = 271; v->height = 159;
    v->accel_flags = 0; v->pixclock = 0;
    v->left_margin = v->right_margin = v->upper_margin = v->lower_margin = 0;
    v->hsync_len = v->vsync_len = 0; v->sync = 0; v->vmode = 0;
}
static void fb_get_fix(struct fb_fix_screeninfo* f) {
    fb_init_dims();
    memset(f, 0, sizeof *f);
    strcpy(f->id, "ae5fake");
    f->smem_start = 0; f->smem_len = g_fbsize;
    f->type = FB_TYPE_PACKED_PIXELS; f->type_aux = 0;
    f->visual = FB_VISUAL_TRUECOLOR;
    f->xpanstep = 0; f->ypanstep = 0; f->ywrapstep = 0;
    f->line_length = g_fbline;
    f->mmio_start = 0; f->mmio_len = 0; f->accel = FB_ACCEL_NONE;
}
static void fb_dump_frame() {
    if (!g_fbmem) return;
    if (g_fbprev_ok && memcmp(g_fbmem, g_fbprev, g_fbsize) == 0) return;
    memcpy(g_fbprev, g_fbmem, g_fbsize);
    memcpy(g_fbout, g_fbmem, g_fbsize);
    g_fbprev_ok = 1;
    g_fbframes++;
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/fb0.tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        size_t off = 0;
        while (off < g_fbsize) {
            long n = syscall(__NR_write, fd, g_fbout + off, g_fbsize - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        syscall(__NR_close, fd);
        syscall(__NR_rename, "tmp/fb0.tmp", "tmp/fb0.raw");
    }
    syscall(__NR_mkdir, "tmp/fb", 0777);
    char nm[64];
    snprintf(nm, sizeof nm, "tmp/fb/f%04u.raw", g_fbframes % 100);
    fd = (int)syscall(__NR_openat, AT_FDCWD, nm, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        size_t off = 0;
        while (off < g_fbsize) {
            long n = syscall(__NR_write, fd, g_fbout + off, g_fbsize - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        syscall(__NR_close, fd);
    }
    if (g_fbframes <= 3 || (g_fbframes % 150) == 0) lg("frame #%u\n", g_fbframes);
}
static void* fb_dump_thread(void*) {
    const char* sms = getenv("AE5_FB_SAMPLE_MS");
    long ms = sms ? atol(sms) : 16;
    if (ms < 5) ms = 5;
    for (;;) {
        struct timespec ts; ts.tv_sec = ms / 1000; ts.tv_nsec = (ms % 1000) * 1000000L;
        syscall(__NR_nanosleep, &ts, 0);
        fb_dump_frame();
    }
    return 0;
}
static void fb_start_dump() {
    static int started = 0;
    if (started) return;
    started = 1;
    fb_init_dims();
    fb_write_meta();
    typedef int (*pc_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pc_t pc = (pc_t)dlsym(RTLD_NEXT, "pthread_create");
    if (pc) {
        pthread_t t;
        if (pc(&t, 0, fb_dump_thread, 0) == 0) lg("fb dump thread started\n");
    }
}

/* ---------- fake /dev/input/event0：手把按键 -> Linux input_event ---------- */
static int g_key_rfd = -1, g_key_wfd = -1;
static int g_key_thread_started = 0;
static int g_key_fds[64];
static int g_key_fd_n = 0;
static int is_keyfd(int fd) {
    for (int i = 0; i < g_key_fd_n; i++) if (g_key_fds[i] == fd) return 1;
    return 0;
}

static void key_emit_raw(unsigned short type, unsigned short code, int value) {
    if (g_key_wfd < 0) return;
    struct input_event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = type; ev.code = code; ev.value = value;
    long wr; do { wr = syscall(__NR_write, g_key_wfd, &ev, sizeof ev); } while (wr < 0 && errno == EINTR);
}
static void key_send_code(int code, int down) {
    key_emit_raw(EV_KEY, (unsigned short)code, down ? 1 : 0);
    key_emit_raw(EV_SYN, SYN_REPORT, 0);
}
static int map_sim_key(int key) {
    /* 小值直接当 evdev 码（调试用）；大值是模拟器前端下发的 Qt 键值 */
    if (key > 0 && key < 0x1000) return key;
    switch (key) {
        case 0x1100227: return 103;  /* ▲ UP */
        case 0x110022b: return 108;  /* ▼ DOWN */
        case 0x1100226: return 28;   /* SET 确认 (ENTER) */
        case 0x110022e: return 158;  /* BACK 返回 */
        case 0x1100236: return 88;   /* 自定义键 * (CUSTOM_L) */
        case 0x1100238: return 88;   /* 自定义键值输入框默认值 -> CUSTOM_L */
        default: return 0;
    }
}
static void key_dispatch(int seq, int key, int mode, int hold) {
    int code = map_sim_key(key);
    lg("KEY seq=%d sim=%d evdev=%d mode=%d hold=%d\n", seq, key, code, mode, hold);
    if (code <= 0) return;
    int click_ms = hold > 0 ? hold : 40;
    if (click_ms < 10) click_ms = 10;
    if (click_ms > 5000) click_ms = 5000;
    if (mode == 1) {
        key_send_code(code, 1);
        /* 让固件至少看到一次真正的按下，即使抬起事件紧跟着到达 */
        usleep(18000);
    } else if (mode == 2) {
        key_send_code(code, 0);
    } else if (mode == 3) {
        key_send_code(code, 1); usleep(20000); key_send_code(code, 0);
    } else if (mode == 5) {
        key_send_code(code, 1); usleep(40000); key_send_code(code, 0); usleep(60000);
        key_send_code(code, 1); usleep(40000); key_send_code(code, 0);
    } else {
        key_send_code(code, 1); usleep((useconds_t)click_ms * 1000); key_send_code(code, 0);
    }
}
static void key_handle_line(const char* line) {
    int seq = 0, key = 0, mode = 0, hold = 0;
    int nf = sscanf(line, "%d %d %d %d", &seq, &key, &mode, &hold);
    if (nf >= 2 && key > 0) key_dispatch(seq, key, mode, hold);
}
static void* key_thread(void*) {
    /* 后端把按键事件按行追加到 tmp/ae5.keyq；这里按偏移顺序消费，
       避免前端“按下+抬起”两个事件因单行文件互相覆盖而丢键。 */
    long off = 0;
    {
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.keyq", O_RDONLY, 0);
        if (fd >= 0) {
            long e = syscall(__NR_lseek, fd, 0, SEEK_END);
            if (e > 0) off = e;   /* 跳过上次进程遗留的旧事件 */
            syscall(__NR_close, fd);
        }
    }
    char line[256];
    int ln = 0;
    for (;;) {
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 20000000;
        syscall(__NR_nanosleep, &ts, 0);
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.keyq", O_RDONLY, 0);
        if (fd < 0) continue;
        long sz = syscall(__NR_lseek, fd, 0, SEEK_END);
        if (sz < 0) { syscall(__NR_close, fd); continue; }
        if (sz < off) { off = 0; ln = 0; }
        if (sz == off) { syscall(__NR_close, fd); continue; }
        syscall(__NR_lseek, fd, off, SEEK_SET);
        char buf[1024];
        for (;;) {
            long n = syscall(__NR_read, fd, buf, sizeof buf);
            if (n <= 0) break;
            off += n;
            for (long k = 0; k < n; k++) {
                char ch = buf[k];
                if (ch == 0x0a) {
                    line[ln] = 0;
                    if (ln > 0) key_handle_line(line);
                    ln = 0;
                } else if (ln < (int)sizeof(line) - 1) {
                    line[ln++] = ch;
                }
            }
        }
        syscall(__NR_close, fd);
    }
    return 0;
}
static void key_start_thread() {
    if (g_key_thread_started) return;
    g_key_thread_started = 1;
    typedef int (*pc_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pc_t pc = (pc_t)dlsym(RTLD_NEXT, "pthread_create");
    if (pc) { pthread_t t; if (pc(&t, 0, key_thread, 0) == 0) lg("key inject thread started\n"); }
}
static int ev_keypad_open(const char* path, int flags) {
    if (!path || strcmp(path, "/dev/input/event0") != 0) return -1;
    if (g_key_rfd < 0) {
        int fds[2] = {-1, -1};
        if (syscall(__NR_pipe2, fds, 0) != 0) { lg("event0 pipe2 failed errno=%d\n", errno); return -1; }
        g_key_rfd = fds[0]; g_key_wfd = fds[1];
        key_start_thread();
        lg("event0 fake pipe rfd=%d wfd=%d flags=0x%x\n", g_key_rfd, g_key_wfd, flags);
    }
    long d = syscall(__NR_dup, g_key_rfd);
    if (d < 0) { lg("event0 dup failed errno=%d\n", errno); return -1; }
    if (g_key_fd_n < 64) g_key_fds[g_key_fd_n++] = (int)d;
    lg("event0 open -> dup fd=%ld flags=0x%x\n", d, flags);
    return (int)d;
}


/* ---------- fake /dev/cfmoto_cfcp + AF_NETLINK CFCP RX frames ---------- */
static int g_cfcp_dev_fds[16]; static int g_cfcp_dev_n = 0;
static int g_cfcp_sock = -1, g_cfcp_wr = -1;
static int g_cfcp_started = 0;
static int is_cfcp_path(const char* p) { return p && strcmp(p, "/dev/cfmoto_cfcp") == 0; }
static int is_cfcp_devfd(int fd) { for (int i=0;i<g_cfcp_dev_n;i++) if (g_cfcp_dev_fds[i]==fd) return 1; return 0; }
static int cfcp_dev_open() {
    long fd = syscall(__NR_openat, AT_FDCWD, "/dev/null", O_RDWR, 0);
    if (fd < 0) return -1;
    if (g_cfcp_dev_n < 16) g_cfcp_dev_fds[g_cfcp_dev_n++] = (int)fd;
    lg("cfcp dev open -> fd=%ld\n", fd);
    return (int)fd;
}
static void cfcp_send_frame(uint32_t prop, const unsigned char* payload, int plen) {
    if (g_cfcp_wr < 0) return;
    unsigned char buf[256]; memset(buf, 0, sizeof buf);
    if (plen > (int)sizeof(buf)-68) plen = (int)sizeof(buf)-68;
    int total = 68 + plen;
    buf[0] = (unsigned char)(total & 0xff); buf[1] = (unsigned char)((total >> 8) & 0xff);
    buf[2] = (unsigned char)(plen & 0xff); buf[3] = (unsigned char)((plen >> 8) & 0xff);
    buf[16] = (unsigned char)(prop & 0xff); buf[17] = (unsigned char)((prop >> 8) & 0xff);
    buf[18] = (unsigned char)((prop >> 16) & 0xff); buf[19] = (unsigned char)((prop >> 24) & 0xff);
    buf[48] = (unsigned char)(plen & 0xff); buf[49] = (unsigned char)((plen >> 8) & 0xff);
    if (plen > 0) memcpy(buf + 68, payload, plen);
    long r = syscall(__NR_sendto, g_cfcp_wr, buf, total, 0, 0, 0);
    (void)r;
}
struct cfcp_state {
    int seq, gear, speed, mode, turn, hazard, high, low, hold, ride;
    int raw951e; unsigned char hex951e[16];
    int raw951d; unsigned char hex951d[21];
    int raw9605; unsigned char hex9605[8];
    int raw9610; unsigned char hex9610[8];
    int turn_l, turn_r;
    int power, soc, volt;
    int nrp; uint32_t rp_prop[8]; unsigned char rp_data[8][64]; int rp_len[8];
};
static int parse_hex(const char* s, unsigned char* out, int maxn) {
    int n = 0; while (s && *s && n < maxn) {
        while (*s == 32 || *s == 9 || *s == 10 || *s == 13) s++;
        if (!*s) break;
        char tmp[3] = {s[0], s[1], 0};
        char* end = 0; long v = strtol(tmp, &end, 16);
        if (end != tmp + 2) break;
        out[n++] = (unsigned char)v; s += 2;
    }
    return n;
}
static void cfcp_read_state(struct cfcp_state* st) {
    memset(st, 0, sizeof *st);
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.cfcp", O_RDONLY, 0);
    if (fd < 0) return;
    char b[2048]; long n = syscall(__NR_read, fd, b, sizeof b - 1); syscall(__NR_close, fd);
    if (n <= 0) return; b[n] = 0;
    char* p = b;
    while (*p) {
        char* e = strchr(p, 10); if (e) *e = 0;
        char* eq = strchr(p, 61);
        if (eq) {
            *eq = 0; char* k = p; char* v = eq + 1;
            while (*k == 32) k++;
            if (!strncmp(k, "seq", 3)) st->seq = atoi(v);
            else if (!strncmp(k, "gear", 4)) st->gear = atoi(v);
            else if (!strncmp(k, "speed", 5)) st->speed = atoi(v);
            else if (!strncmp(k, "mode", 4)) st->mode = atoi(v);
            else if (!strncmp(k, "turn_l", 6)) st->turn_l = atoi(v);
            else if (!strncmp(k, "turn_r", 6)) st->turn_r = atoi(v);
            else if (!strncmp(k, "turn", 4)) st->turn = atoi(v);
            else if (!strncmp(k, "hazard", 6)) st->hazard = atoi(v);
            else if (!strncmp(k, "high", 4)) st->high = atoi(v);
            else if (!strncmp(k, "low", 3)) st->low = atoi(v);
            else if (!strncmp(k, "hold", 4)) st->hold = atoi(v);
            else if (!strncmp(k, "raw951e", 7)) { st->raw951e = parse_hex(v, st->hex951e, 16); }
            else if (!strncmp(k, "power", 5)) st->power = atoi(v);
            else if (!strncmp(k, "soc", 3)) st->soc = atoi(v);
            else if (!strncmp(k, "volt", 4)) st->volt = atoi(v);
            else if (!strncmp(k, "raw951d", 7)) { st->raw951d = parse_hex(v, st->hex951d, 21); }
            else if (!strncmp(k, "raw9605", 7)) { st->raw9605 = parse_hex(v, st->hex9605, 8); }
            else if (!strncmp(k, "raw9610", 7)) { st->raw9610 = parse_hex(v, st->hex9610, 8); }
            else if (!strncmp(k, "rawprop", 7)) {
                if (st->nrp < 8) {
                    char* co = strchr(v, 58);
                    if (co) {
                        *co = 0;
                        st->rp_prop[st->nrp] = (uint32_t)strtoul(v, 0, 16);
                        st->rp_len[st->nrp] = parse_hex(co + 1, st->rp_data[st->nrp], 64);
                        if (st->rp_len[st->nrp] >= 0) st->nrp++;
                    }
                }
            }
        }
        if (!e) break; p = e + 1;
    }
}
static void cfcp_send_state(const struct cfcp_state* st) {
    unsigned char p951d[21]; memset(p951d, 0, sizeof p951d);
    if (st->raw951d >= 21) memcpy(p951d, st->hex951d, 21);
    else {
        int g = st->gear;
        p951d[4] = (unsigned char)(g == 0 ? 0 : (g == 1 ? 3 : 2)); /* 0/1=P,2=D,3=H */
        p951d[5] = st->hold ? 1 : 0;
    }
    unsigned char p9605[8]; memset(p9605, 0, sizeof p9605);
    if (st->raw9605 >= 8) memcpy(p9605, st->hex9605, 8);
    unsigned char p1005[20]; memset(p1005, 0, sizeof p1005);
    int sp = st->speed; if (sp < 0) sp = 0; if (sp > 1990) sp = 1990;
    p1005[0] = (unsigned char)(sp & 0xff); p1005[1] = (unsigned char)((sp >> 8) & 0xff);
    unsigned char p951e[16]; memset(p951e, 0, sizeof p951e);
    if (st->raw951e >= 16) memcpy(p951e, st->hex951e, 16);
    else {
        if (st->turn == 1 || st->turn_l || st->hazard) p951e[11] |= 0x40; /* left */
        if (st->turn == 2 || st->turn_r || st->hazard) p951e[11] |= 0x10; /* right */
        if (st->low || st->high) p951e[6] |= 0x40; /* auto light indicator */
    }
    unsigned char p7402[16]; memset(p7402, 0, sizeof p7402);
    p7402[0] = (unsigned char)(sp & 0xff); p7402[1] = (unsigned char)((sp >> 8) & 0xff);
    p7402[2] = (unsigned char)((sp >> 16) & 0xff); p7402[3] = (unsigned char)((sp >> 24) & 0xff);
    cfcp_send_frame(0x2170951Du, p951d, 21);
    cfcp_send_frame(0x21709605u, p9605, 8);
    cfcp_send_frame(0x21701005u, p1005, 16);
    cfcp_send_frame(0x21707402u, p7402, 16);
    /* 0x2170952D BMS/驾驶信息: mode/SOC/电量/电压/电流/实时功率 */
    unsigned char p952d[21]; memset(p952d, 0, sizeof p952d);
    p952d[0] = (unsigned char)(st->mode & 3);
    int socv = st->soc > 0 && st->soc <= 100 ? st->soc : 80;
    p952d[2] = (unsigned char)socv;
    int pw = st->power;
    if (pw < -15000) pw = -15000;
    if (pw > 25000) pw = 25000;
    int rawp = pw + 30000;
    p952d[6] = (unsigned char)(rawp & 0xff);
    p952d[7] = (unsigned char)((rawp >> 8) & 0xff);
    int vv = st->volt;
    if (vv < 100 || vv > 1500) vv = 768;
    p952d[11] = (unsigned char)(vv & 0xff);
    p952d[12] = (unsigned char)((vv >> 8) & 0xff);
    int rawc = (int)((double)pw / (vv / 10.0) * 10.0) + 10000;
    if (rawc < 7500) rawc = 7500;
    if (rawc > 13500) rawc = 13500;
    p952d[13] = (unsigned char)(rawc & 0xff);
    p952d[14] = (unsigned char)((rawc >> 8) & 0xff);
    cfcp_send_frame(0x2170952Du, p952d, 21);
    cfcp_send_frame(0x2170951Eu, p951e, 16);
    if (st->raw9610 >= 4) {
        unsigned char p9610[8]; memcpy(p9610, st->hex9610, 8);
        cfcp_send_frame(0x21709610u, p9610, 8);
    }
    for (int i = 0; i < st->nrp; i++)
        cfcp_send_frame(st->rp_prop[i], st->rp_data[i], st->rp_len[i]);
}
static void* cfcp_thread(void*) {
    lg("cfcp thread started\n");
    for (;;) {
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 180000000L;
        syscall(__NR_nanosleep, &ts, 0);
        if (g_cfcp_wr < 0) continue;
        struct cfcp_state st; cfcp_read_state(&st);
        cfcp_send_state(&st);
    }
    return 0;
}
static void cfcp_start_thread() {
    if (g_cfcp_started) return; g_cfcp_started = 1;
    typedef int (*pc_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pc_t pc = (pc_t)dlsym(RTLD_NEXT, "pthread_create");
    if (pc) { pthread_t t; if (pc(&t, 0, cfcp_thread, 0) == 0) lg("cfcp thread created\n"); }
}
/* MiniDash 6.3.0 的 OTA 只接受 Ed25519 签名包；模拟器里用普通未签名 BIN 走它自己的
   /api/ota/upload 流程时，在进程内把 libcrypto 的验签结果放行（仅模拟器沙盒生效）。 */
extern "C" int EVP_DigestVerifyFinal(void* ctx, const unsigned char* sig, size_t siglen) {
    static int (*real)(void*, const unsigned char*, size_t) = 0;
    if (!real) real = (int(*)(void*, const unsigned char*, size_t))dlsym(RTLD_NEXT, "EVP_DigestVerifyFinal");
    if (getenv("AE5_SIM_RELAX_OTA")) {
        lg("EVP_DigestVerifyFinal BYPASS siglen=%zu\n", siglen);
        return 1;
    }
    return real ? real(ctx, sig, siglen) : 0;
}
extern "C" int EVP_DigestVerify(void* ctx, const unsigned char* sig, size_t siglen,
                                 const unsigned char* tbs, size_t tbslen) {
    static int (*real)(void*, const unsigned char*, size_t, const unsigned char*, size_t) = 0;
    if (!real) real = (int(*)(void*, const unsigned char*, size_t, const unsigned char*, size_t))dlsym(RTLD_NEXT, "EVP_DigestVerify");
    if (getenv("AE5_SIM_RELAX_OTA")) {
        lg("EVP_DigestVerify BYPASS siglen=%zu tbslen=%zu\n", siglen, tbslen);
        return 1;
    }
    return real ? real(ctx, sig, siglen, tbs, tbslen) : 0;
}

extern "C" int openat(int dirfd, const char* path, int flags, ...) {
    static int (*real)(int, const char*, int, mode_t) = 0;
    if (!real) real = (int(*)(int, const char*, int, mode_t))dlsym(RTLD_NEXT, "openat");
    va_list ap; va_start(ap, flags); mode_t m = (mode_t)va_arg(ap, int); va_end(ap);
    if (path && strcmp(path, "/dev/input/event0") == 0) { int kfd = ev_keypad_open(path, flags); if (kfd >= 0) return kfd; }
    if (is_cfcp_path(path)) return cfcp_dev_open();
    if (is_fbpath(path) && real) {
        int fd = real(AT_FDCWD, "tmp/fb0.raw", O_RDWR | O_CREAT, 0666);
        g_fbfd = fd; fb_start_dump();
        lg("fb0 openat -> fd=%d\n", fd);
        return fd;
    }
    return real ? real(dirfd, path, flags, m) : -1;
}
extern "C" int open64(const char* path, int flags, ...) {
    static int (*real)(const char*, int, mode_t) = 0;
    if (!real) real = (int(*)(const char*, int, mode_t))dlsym(RTLD_NEXT, "open64");
    va_list ap; va_start(ap, flags); mode_t m = (mode_t)va_arg(ap, int); va_end(ap);
    if (path && strcmp(path, "/dev/input/event0") == 0) { int kfd = ev_keypad_open(path, flags); if (kfd >= 0) return kfd; }
    if (is_cfcp_path(path)) return cfcp_dev_open();
    if (is_fbpath(path) && real) {
        int fd = real("tmp/fb0.raw", O_RDWR | O_CREAT, 0666);
        g_fbfd = fd; fb_start_dump();
        lg("fb0 open64 -> fd=%d\n", fd);
        return fd;
    }
    return real ? real(path, flags, m) : -1;
}
extern "C" int open(const char* path, int flags, ...) {
    static int (*real)(const char*, int, mode_t) = 0;
    if (!real) real = (int(*)(const char*, int, mode_t))dlsym(RTLD_NEXT, "open");
    va_list ap; va_start(ap, flags); mode_t m = (mode_t)va_arg(ap, int); va_end(ap);
    if (path && strcmp(path, "/dev/input/event0") == 0) { int kfd = ev_keypad_open(path, flags); if (kfd >= 0) return kfd; }
    if (is_cfcp_path(path)) return cfcp_dev_open();
    if (is_fbpath(path) && real) {
        int fd = real("tmp/fb0.raw", O_RDWR | O_CREAT, 0666);
        g_fbfd = fd; fb_start_dump();
        lg("fb0 open -> fd=%d\n", fd);
        return fd;
    }
    return real ? real(path, flags, m) : -1;
}
extern "C" int openat64(int dirfd, const char* path, int flags, ...) {
    static int (*real)(int, const char*, int, mode_t) = 0;
    if (!real) real = (int(*)(int, const char*, int, mode_t))dlsym(RTLD_NEXT, "openat64");
    va_list ap; va_start(ap, flags); mode_t m = (mode_t)va_arg(ap, int); va_end(ap);
    if (path && strcmp(path, "/dev/input/event0") == 0) { int kfd = ev_keypad_open(path, flags); if (kfd >= 0) return kfd; }
    if (is_cfcp_path(path)) return cfcp_dev_open();
    if (is_fbpath(path) && real) {
        int fd = real(AT_FDCWD, "tmp/fb0.raw", O_RDWR | O_CREAT, 0666);
        g_fbfd = fd; fb_start_dump();
        lg("fb0 openat64 -> fd=%d\n", fd);
        return fd;
    }
    return real ? real(dirfd, path, flags, m) : -1;
}

extern "C" int ioctl(int fd, unsigned long req, ...) {
    static int (*real)(int, unsigned long, void*) = 0;
    if (!real) real = (int(*)(int, unsigned long, void*))dlsym(RTLD_NEXT, "ioctl");
    va_list ap; va_start(ap, req); void* arg = va_arg(ap, void*); va_end(ap);
    if (fd == g_fbfd && fd >= 0) {
        switch (req) {
            case FBIOGET_VSCREENINFO: fb_get_var((struct fb_var_screeninfo*)arg); lg("fb ioctl GET_VAR\n"); return 0;
            case FBIOGET_FSCREENINFO: fb_get_fix((struct fb_fix_screeninfo*)arg); lg("fb ioctl GET_FIX\n"); return 0;
            case FBIOPUT_VSCREENINFO: lg("fb ioctl PUT_VAR\n"); return 0;
            case FBIOPAN_DISPLAY: return 0;
            case FBIOBLANK: return 0;
            default: lg("fb ioctl req=0x%lx\n", req); return 0;
        }
    }
    if (is_keyfd(fd)) {
        unsigned nr = req & 0xff;
        unsigned typ = (req >> 8) & 0xff;
        unsigned blen = (req >> 16) & 0x3fff;
        if (typ == 'E') {
            if (nr == 0x06) { /* EVIOCGNAME */
                const char* nm = "ae5 keypad";
                size_t l = strlen(nm) + 1;
                if (blen && l > blen) l = blen;
                memcpy(arg, nm, l);
                lg("ev ioctl NAME len=%u\n", blen);
                return (int)l;
            }
            if (nr == 0x01) { *(int*)arg = 0x010001; return 0; } /* EVIOCGVERSION */
            if (nr == 0x02) { /* EVIOCGID */
                struct input_id id; memset(&id, 0, sizeof id);
                id.bustype = 0x0019; id.vendor = 0x1234; id.product = 0xae5; id.version = 1;
                memcpy(arg, &id, sizeof id); return 0;
            }
            if (nr == 0x07 || nr == 0x08) { /* PHYS / UNIQ */
                const char* s = "ae5-keypad";
                size_t l = strlen(s) + 1; if (blen && l > blen) l = blen;
                memcpy(arg, s, l); return (int)l;
            }
            if (nr >= 0x20 && nr < 0x40) { /* EVIOCGBIT */
                unsigned ev = nr - 0x20;
                if (blen > 0) memcpy(arg, (ev == 1 || ev == 0) ? (const void*)"\xff\xff\xff\xff\xff\xff\xff\xff" : "", 0);
                unsigned char* p = (unsigned char*)arg;
                if (blen) memset(p, 0, blen);
                if (ev == 0 && blen >= 1) { p[0] = (1 << EV_SYN) | (1 << EV_KEY) | (1 << EV_REP); }
                else if (ev == 1) { memset(p, 0xFF, blen); }
                lg("ev ioctl GBIT ev=%u len=%u\n", ev, blen);
                return 0;
            }
            if (nr >= 0x40 && nr < 0x80) { /* EVIOCGABS / EVIOCSABS */
                if (arg && blen >= 24) memset(arg, 0, 24);
                return 0;
            }
            if (arg && blen > 0 && blen <= 512 && (req & 0x80000000u)) memset(arg, 0, blen);
            return 0;
        }
        return 0;
    }
    if (is_cfcp_devfd(fd)) {
        if (req == 0x4512 && arg) {
            unsigned char* q = (unsigned char*)arg;
            uint16_t sz1 = *(uint16_t*)(q+0), sz2 = *(uint16_t*)(q+2);
            uint32_t prop = *(uint32_t*)(q+16);
            uint32_t sz = *(uint32_t*)(q+44);
            lg("cfcp ioctl 4512 prop=0x%08x sz=%u hdr=%u,%u\n", prop, sz, sz1, sz2);
            return 0;
        }
        if (req == 0x4544) {
            unsigned char* q = (unsigned char*)arg;
            lg("cfcp ioctl 4544 tx %02x %02x %02x %02x %02x %02x\n", q?q[0]:0,q?q[1]:0,q?q[2]:0,q?q[3]:0,q?q[4]:0,q?q[5]:0);
            return 0;
        }
        lg("cfcp ioctl req=0x%lx\n", req);
        return 0;
    }
    return real ? real(fd, req, arg) : -1;
}

extern "C" int socket(int domain, int type, int protocol) {
    if (domain == 16) {
        int sv[2] = {-1, -1};
        long r = syscall(__NR_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv);
        if (r == 0) {
            g_cfcp_sock = sv[0]; g_cfcp_wr = sv[1];
            cfcp_start_thread();
            lg("cfcp netlink socket -> afunix sv %d,%d type=%d proto=%d\n", sv[0], sv[1], type, protocol);
            return g_cfcp_sock;
        }
        lg("cfcp socketpair fail r=%ld errno=%d\n", r, errno);
        return -1;
    }
    static int (*real)(int, int, int) = 0;
    if (!real) real = (int(*)(int, int, int))dlsym(RTLD_NEXT, "socket");
    return real ? real(domain, type, protocol) : -1;
}
extern "C" int bind(int fd, const struct sockaddr* addr, socklen_t len) {
    if (fd == g_cfcp_sock) { lg("cfcp bind len=%u ok\n", (unsigned)len); return 0; }
    static int (*real)(int, const struct sockaddr*, socklen_t) = 0;
    if (!real) real = (int(*)(int, const struct sockaddr*, socklen_t))dlsym(RTLD_NEXT, "bind");
    return real ? real(fd, addr, len) : -1;
}
extern "C" int setsockopt(int fd, int level, int optname, const void* optval, unsigned int optlen) {
    if (fd == g_cfcp_sock) { lg("cfcp setsockopt %d/%d len=%u ok\n", level, optname, optlen); return 0; }
    static int (*real)(int, int, int, const void*, unsigned int) = 0;
    if (!real) real = (int(*)(int, int, int, const void*, unsigned int))dlsym(RTLD_NEXT, "setsockopt");
    return real ? real(fd, level, optname, optval, optlen) : -1;
}
extern "C" ssize_t recvfrom(int fd, void* buf, size_t len, int flags, struct sockaddr* addr, socklen_t* alen) {
    if (fd == g_cfcp_sock && fd >= 0) return syscall(__NR_recvfrom, fd, buf, len, flags, addr, alen);
    static ssize_t (*real)(int, void*, size_t, int, struct sockaddr*, socklen_t*) = 0;
    if (!real) real = (ssize_t(*)(int, void*, size_t, int, struct sockaddr*, socklen_t*))dlsym(RTLD_NEXT, "recvfrom");
    return real ? real(fd, buf, len, flags, addr, alen) : -1;
}
extern "C" ssize_t recv(int fd, void* buf, size_t len, int flags) {
    if (fd == g_cfcp_sock && fd >= 0) return syscall(__NR_recvfrom, fd, buf, len, flags, 0, 0);
    static ssize_t (*real)(int, void*, size_t, int) = 0;
    if (!real) real = (ssize_t(*)(int, void*, size_t, int))dlsym(RTLD_NEXT, "recv");
    return real ? real(fd, buf, len, flags) : -1;
}

static void* raw_mmap2(void* addr, size_t len, int prot, int flags, int fd, long off) {
    long r = syscall(__NR_mmap2, addr, len, prot, flags, fd, off >> 12);
    if ((unsigned long)r >= (unsigned long)-4095) { errno = (int)-r; return (void*)-1; }
    return (void*)r;
}
static void* fb_mmap_common(void* (*real)(void*, size_t, int, int, int, long), void* addr, size_t len, int prot, int flags, int fd, long off) {
    if (fd == g_fbfd && fd >= 0) {
        size_t need = len < g_fbsize ? g_fbsize : len;
        void* a = raw_mmap2(0, need, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (a != (void*)-1) {
            g_fbmem = (unsigned char*)a;
            g_fbmaplen = need;
            memset(a, 0, need);
            fb_start_dump();
            lg("fb mmap len=%zu -> %p\n", need, a);
        } else {
            lg("fb mmap FAILED len=%zu errno=%d\n", need, errno);
        }
        return a;
    }
    return raw_mmap2(addr, len, prot, flags, fd, off);
}
extern "C" void* mmap(void* addr, size_t len, int prot, int flags, int fd, long off) {
    static void* (*real)(void*, size_t, int, int, int, long) = 0;
    if (!real) real = (void*(*)(void*, size_t, int, int, int, long))dlsym(RTLD_NEXT, "mmap");
    return fb_mmap_common(real, addr, len, prot, flags, fd, off);
}
extern "C" void* mmap64(void* addr, size_t len, int prot, int flags, int fd, long long off) {
    lg("mmap64 entry addr=%p len=%zu prot=%d flags=0x%x fd=%d off=%lld g_fbfd=%d\n", addr, len, prot, flags, fd, off, g_fbfd);
    static void* (*real)(void*, size_t, int, int, int, long) = 0;
    if (!real) real = (void*(*)(void*, size_t, int, int, int, long))dlsym(RTLD_NEXT, "mmap64");
    return fb_mmap_common(real, addr, len, prot, flags, fd, (long)off);
}