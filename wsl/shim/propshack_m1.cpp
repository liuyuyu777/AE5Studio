#define _GNU_SOURCE
#include <dlfcn.h>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <cstdio>
#include <cstdarg>
#include <sys/syscall.h>
#include <cerrno>
#include <execinfo.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>
#include <linux/fb.h>
#include <link.h>
static int L=-1;
static void lg(const char* fmt, ...){
    if(L<0){
        /* 同 segv：tmp/ 会在应用重启时被清空，用 AE5_LOGDIR 挪到外面 */
        const char* d = getenv("AE5_LOGDIR");
        char p[256];
        if(d && d[0]) snprintf(p, sizeof p, "%s/props.log", d);
        else snprintf(p, sizeof p, "tmp/props.log");
        L=(int)syscall(__NR_openat,AT_FDCWD,p,O_WRONLY|O_CREAT|O_APPEND,0644);
    }
    if(L<0) return;
    char b[256]; va_list ap; va_start(ap,fmt); int n=vsnprintf(b,sizeof b,fmt,ap); va_end(ap);
    if(n>0) syscall(__NR_write,L,b,n);
}
static const char* g_root=0;
static const char* rootp(){ if(!g_root){ g_root=getenv("AE5ROOT"); if(!g_root) g_root=""; } return g_root; }
static const char* mp(const char* p, char* b, int n){
    const char* r=rootp();
    if(!p || !*r || p[0]!='/') return p;
    if(strstr(p,"__properties__")) return p;
    static const char* pre[]={"/tmp/sp","/media/","/system/","/var/","/application","/usr/local","/lib/","/bin/","/etc/","/opt/","/home/","/sbin/","/usr/share/",0};
    for(int i=0; pre[i]; i++){
        size_t l=strlen(pre[i]);
        if(strncmp(p,pre[i],l)==0){
            if((int)(strlen(r)+strlen(p)+2)>n) return p;
            strcpy(b,r); strcat(b,p); return b;
        }
    }
    return p;
}
static void* g_real_init=0;
static int (*g_setf)(const char*)=0;
static int (*g_area_init)(void)=0;
static int props_fd(const char* path){ return path && strstr(path,"__properties__")!=nullptr; }
static void patch_stat(void* buf){
    unsigned* u=(unsigned*)buf;
    u[6]=0; u[7]=0;              /* uid, gid -> root:root */
    u[4]=(u[4]&~0x12u);          /* clear S_IWGRP|S_IWOTH */
}
extern "C" int __fxstat64(int ver, int fd, void* buf){
    static int (*real)(int,int,void*)=0;
    if(!real) real=(int(*)(int,int,void*))dlsym(RTLD_NEXT,"__fxstat64");
    int r=real?real(ver,fd,buf):-1;
    if(r==0 && buf){
        char p[64]; char lnk[256]; snprintf(p,sizeof p,"/proc/self/fd/%d",fd);
        ssize_t n=readlink(p,lnk,sizeof(lnk)-1);
        if(n>0){ lnk[n]=0; if(props_fd(lnk)) patch_stat(buf); }
    }
    return r;
}
static int blocked(const char* p){
    if(!p) return 0;
    return strncmp(p,"/dev/binder",11)==0 || strncmp(p,"/dev/hwbinder",13)==0 ||
           strncmp(p,"/dev/vndbinder",14)==0;
}

/* ---------- linuxfb 假 /dev/fb0（F1 方案） ---------- */
#define AE5_FB_BPP 32
#define AE5_FB_MAX_W 1024
#define AE5_FB_MAX_H 600
static int g_fbw = AE5_FB_MAX_W, g_fbh = AE5_FB_MAX_H;
static size_t g_fbline = (size_t)AE5_FB_MAX_W * 4;
static size_t g_fbsize = (size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H;
static int g_fbfd = -1;
static unsigned char* g_fbmem = 0;
static size_t g_fbmaplen = 0;
static int is_fbpath(const char* p){ return p && strcmp(p, "/dev/fb0")==0; }
static void fb_init_dims(){
    static int done = 0;
    if(done) return;
    done = 1;
    const char* w = getenv("AE5_FB_W");
    const char* h = getenv("AE5_FB_H");
    if(w) g_fbw = atoi(w);
    if(h) g_fbh = atoi(h);
    if(g_fbw <= 0 || g_fbw > AE5_FB_MAX_W) g_fbw = AE5_FB_MAX_W;
    if(g_fbh <= 0 || g_fbh > AE5_FB_MAX_H) g_fbh = AE5_FB_MAX_H;
    g_fbline = (size_t)g_fbw * 4;
    g_fbsize = g_fbline * (size_t)g_fbh;
}
static void fb_write_meta(){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/fb.meta", O_WRONLY|O_CREAT|O_TRUNC, 0644);
    if(fd < 0) return;
    char b[64];
    int n = snprintf(b, sizeof b, "%d %d %zu\n", g_fbw, g_fbh, g_fbsize);
    if(n > 0) syscall(__NR_write, fd, b, n);
    syscall(__NR_close, fd);
}

static void fb_get_var(struct fb_var_screeninfo* v){
    fb_init_dims();
    memset(v, 0, sizeof *v);
    v->xres = g_fbw; v->yres = g_fbh;
    v->xres_virtual = g_fbw; v->yres_virtual = g_fbh;
    v->xoffset = 0; v->yoffset = 0;
    v->bits_per_pixel = AE5_FB_BPP;
    v->grayscale = 0;
    v->red.offset = 16;   v->red.length = 8;   v->red.msb_right = 0;
    v->green.offset = 8;  v->green.length = 8; v->green.msb_right = 0;
    v->blue.offset = 0;   v->blue.length = 8;  v->blue.msb_right = 0;
    v->transp.offset = 24; v->transp.length = 8; v->transp.msb_right = 0;
    v->nonstd = 0; v->activate = 0;
    /* 物理尺寸（毫米）：固件 Qt 是 QT_NO_REGULAREXPRESSION 编的，linuxfb 的 mmSize= 参数解析不了
       （日志 "Unable to parsing linuxfb param..."），DPI 只能从 fb_var 的 width/height 来。
       这里报 271x159mm（1024x600 @ 96dpi，与后端 QT_QPA_PLATFORM=linuxfb:mmSize=271x159 一致），
       固件里按 pt 指定的字号（QFont(family, pointSize)）才会按固件自己的 96dpi 换算成像素。
       之前报 108x64（5寸屏的物理尺寸）= 240dpi，pt 字号会被放大 2.5 倍（2.36 手机互联页字体撑爆）。 */
    v->width = 271; v->height = 159;
    v->accel_flags = 0; v->pixclock = 0;
    v->left_margin = v->right_margin = v->upper_margin = v->lower_margin = 0;
    v->hsync_len = v->vsync_len = 0; v->sync = 0; v->vmode = 0;
}
static void fb_get_fix(struct fb_fix_screeninfo* f){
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
static unsigned char g_fbprev[(size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H];
static unsigned char g_fbout[(size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H];
static volatile int g_fb_noR = 0;   /* 1=骑行界面：抹掉底栏中间固件多余的挡位字母(R) */
static int g_fbprev_ok = 0;
static unsigned g_fbframes = 0;
static unsigned long long fb_now_ms(){
    struct timespec ts; syscall(__NR_clock_gettime, 1 /*CLOCK_MONOTONIC*/, &ts);
    return (unsigned long long)ts.tv_sec*1000ULL + (unsigned long long)ts.tv_nsec/1000000ULL;
}

/* ---------- 显示控制器视频层仿真（硬件 video plane） ----------
 * 真机显示链路：固件 Qt UI -> UI 层(fb0)；手机投屏流 -> 视频解码/视频层；
 * 固件 EasyConnectModule 通过 DisplayControl::startMainDisplay/setDisplayRect/
 * setOverscanMode/setMainDisplayVideoBlack 控制视频层开关和矩形；最终扫描输出由
 * 显示控制器把视频层叠加到 UI 层之上。模拟器没有硬件 video plane，这里在 shim
 * 里补出这一层：
 *   - 拦截 DisplayControl 的视频层控制符号，记录开关/矩形；
 *   - 手机流由后端写入共享内存文件 tmp/ae5.video（双缓冲，后端只当“解码器输入”）；
 *   - fb_dump 时把视频层按固件设置的矩形叠到 UI 帧上，再输出 fb0.raw。
 * 这样固件的上下状态栏、弹窗、UI 都参与最终画面，后端不再整帧覆盖固件输出。 */
#define AE5_VIDEO_MAGIC  0x56494450u   /* "VIDP" */
#define AE5_VIDEO_HDR    4096u
#define AE5_VIDEO_SLOT   ((size_t)AE5_FB_MAX_W * 4 * AE5_FB_MAX_H)
static volatile int g_disp_vid_on = 0;      /* DisplayControl::startMainDisplay(2) 开 / (6) 关 */
static volatile int g_disp_vid_black = 1;   /* setMainDisplayVideoBlack() */
static volatile int g_disp_rect_dirty = 1;
static volatile int g_disp_rect_x = 0, g_disp_rect_y = 56, g_disp_rect_w = 1024, g_disp_rect_h = 488;
static volatile int g_ec_active = 0;        /* cfeasyconnect activity 在前台（固件层 fallback 触发） */
static unsigned char* g_vidmap = (unsigned char*)0;
static int g_vidfd = -1;
static unsigned long long g_vid_map_try = 0;
static unsigned long long g_vid_stat_check = 0;
static unsigned long long g_vid_dev = 0, g_vid_ino = 0;
/* ARM EABI 内核 stat64 布局是 104 字节，和交叉编译器头文件里的 glibc struct stat(88B)
   不同；必须用内核布局接 raw syscall，否则会写穿栈。 */
struct ae5_kstat64 {
    unsigned long long st_dev;
    unsigned char __pad0[4];
    unsigned long __st_ino;
    unsigned int st_mode, st_nlink;
    unsigned long st_uid, st_gid;
    unsigned long long st_rdev;
    unsigned char __pad3[4];
    long long st_size;
    unsigned long st_blksize;
    unsigned long long st_blocks;
    unsigned long atime_s, atime_ns, mtime_s, mtime_ns, ctime_s, ctime_ns;
    unsigned long long st_ino;
};
static_assert(sizeof(ae5_kstat64) == 104, "ae5_kstat64 layout");
static unsigned g_vid_last_seq = 0;
static int g_vid_last_on = -1;
static int g_vid_last_x = -1, g_vid_last_y = -1, g_vid_last_w = -1, g_vid_last_h = -1;
static unsigned g_vid_frames = 0;

static unsigned vid_u32(int off){
    return *(volatile unsigned*)(g_vidmap + off);
}
static void video_unmap(const char* why){
    if(g_vidmap){
        lg("VIDEO unmap (%s) pid=%d\n", why, (int)syscall(__NR_getpid));
        syscall(__NR_munmap, g_vidmap, (size_t)AE5_VIDEO_HDR + 2 * AE5_VIDEO_SLOT);
        g_vidmap = (unsigned char*)0;
    }
    if(g_vidfd >= 0){ syscall(__NR_close, g_vidfd); g_vidfd = -1; }
    g_vid_dev = g_vid_ino = 0;
}
static void video_try_map(){
    /* 刷固件会替换整个 ROOT，tmp/ae5.video 是新建的 inode；旧映射还指着已删除的
       旧文件，永远看不到新帧。这里跟踪路径 inode，变了就重新映射。 */
    struct ae5_kstat64 pst;
    unsigned long long now = fb_now_ms();
    if(now - g_vid_stat_check < 200) return;
    g_vid_stat_check = now;
    /* 直接走 raw syscall：guest 是 glibc 2.30，没有新版 libc 的 stat/fstat 符号 */
    int has = (syscall(__NR_stat64, "tmp/ae5.video", &pst) == 0);
    if(g_vidmap){
        if(has && (unsigned long long)pst.st_dev == g_vid_dev &&
           (unsigned long long)pst.st_ino == g_vid_ino) return;
        video_unmap(has ? "inode changed" : "path removed");
    }
    if(!has) return;
    if(now - g_vid_map_try < 300) return;
    g_vid_map_try = now;
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.video", O_RDWR, 0);
    if(fd < 0) return;
    struct ae5_kstat64 fst;
    if(syscall(__NR_fstat64, fd, &fst) != 0){ syscall(__NR_close, fd); return; }
    size_t len = (size_t)AE5_VIDEO_HDR + 2 * AE5_VIDEO_SLOT;
    long r = syscall(__NR_mmap2, 0, len, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if(r < 0){ syscall(__NR_close, fd); return; }
    g_vidmap = (unsigned char*)r;
    g_vidfd = fd;
    g_vid_dev = (unsigned long long)fst.st_dev;
    g_vid_ino = (unsigned long long)fst.st_ino;
    lg("VIDEO map ok pid=%d %p len=%u ino=%llu\n", (int)syscall(__NR_getpid), (void*)r,
       (unsigned)len, g_vid_ino);
}
static void vid_fill_black(int x, int y, int w, int h){
    if(x < 0){ w += x; x = 0; }
    if(y < 0){ h += y; y = 0; }
    if(x + w > g_fbw) w = g_fbw - x;
    if(y + h > g_fbh) h = g_fbh - y;
    if(w <= 0 || h <= 0) return;
    for(int yy = 0; yy < h; yy++){
        unsigned* p = (unsigned*)(g_fbout + (size_t)(y + yy) * g_fbline + (size_t)x * 4);
        for(int xx = 0; xx < w; xx++) p[xx] = 0xff000000u;
    }
}
static void vid_blit(const unsigned char* src, int sw, int sh, int sstride,
                     int x, int y, int w, int h){
    if(!src || sw <= 0 || sh <= 0 || w <= 0 || h <= 0) return;
    int dx0 = x, dy0 = y, dx1 = x + w, dy1 = y + h;
    if(dx0 < 0) dx0 = 0;
    if(dy0 < 0) dy0 = 0;
    if(dx1 > g_fbw) dx1 = g_fbw;
    if(dy1 > g_fbh) dy1 = g_fbh;
    if(dx1 <= dx0 || dy1 <= dy0) return;
    for(int dy = dy0; dy < dy1; dy++){
        int sy = (int)(((long long)(dy - y) * sh) / h);
        if(sy < 0) sy = 0;
        if(sy >= sh) sy = sh - 1;
        const unsigned* srow = (const unsigned*)(src + (size_t)sy * (size_t)sstride);
        unsigned* drow = (unsigned*)(g_fbout + (size_t)dy * g_fbline);
        if(sw == w && x == dx0 && dx1 == x + w){
            /* 常见快路径：1:1 整行拷贝（1024x488 映射到 1024x488 矩形） */
            memcpy(drow + x, srow, (size_t)w * 4);
        } else {
            for(int dx = dx0; dx < dx1; dx++){
                int sx = (int)(((long long)(dx - x) * sw) / w);
                if(sx < 0) sx = 0;
                if(sx >= sw) sx = sw - 1;
                drow[dx] = srow[sx];
            }
        }
    }
}
extern "C" void _ZN14DisplayControl16startMainDisplayENS_11DisplayModeE(void* self, int mode){
    (void)self;
    lg("DISPCTRL startMainDisplay mode=%d\n", mode);
    if(mode == 2){ g_disp_vid_on = 1; g_disp_vid_black = 0; }
    else if(mode == 6){ g_disp_vid_on = 0; g_disp_vid_black = 1; }
    g_disp_rect_dirty = 1;
}
extern "C" void _ZN14DisplayControl14setDisplayRectERK5QRect(void* self, const void* qr){
    int* v = (int*)qr;
    if(!self || !qr) return;
    int x1 = v[0], y1 = v[1], x2 = v[2], y2 = v[3];
    int w = x2 - x1 + 1, h = y2 - y1 + 1;
    lg("DISPCTRL setDisplayRect (%d,%d,%d,%d) w=%d h=%d\n", x1, y1, x2, y2, w, h);
    if(w > 0 && h > 0 && w <= AE5_FB_MAX_W && h <= AE5_FB_MAX_H && x1 >= 0 && y1 >= 0){
        g_disp_rect_x = x1; g_disp_rect_y = y1; g_disp_rect_w = w; g_disp_rect_h = h;
        g_disp_rect_dirty = 1;
    }
}
extern "C" void _ZN14DisplayControl15setOverscanModeEj(void* self, unsigned mode){
    (void)self;
    lg("DISPCTRL setOverscanMode mode=%u\n", mode);
}
extern "C" void _ZN14DisplayControl24setMainDisplayVideoBlackEv(void* self){
    (void)self;
    lg("DISPCTRL setMainDisplayVideoBlack\n");
    g_disp_vid_black = 1;
    g_disp_rect_dirty = 1;
}
static void video_update_state(int* on, unsigned* seq, int* bx, int* by, int* bw, int* bh,
                               int* has_frame, int* black){
    video_try_map();
    int eff_on = 0, hx = g_disp_rect_x, hy = g_disp_rect_y, hw = g_disp_rect_w, hh = g_disp_rect_h;
    unsigned hseq = 0; int hactive = 0, hblank = 1;
    if(g_vidmap){
        if(vid_u32(0) == AE5_VIDEO_MAGIC){
            hseq = vid_u32(8);
            hactive = (int)vid_u32(28);
            hblank = (int)vid_u32(32);
            if(g_disp_vid_on){
                eff_on = 1;
                hblank = g_disp_vid_black ? 1 : hblank;
            } else if(g_ec_active && hactive){
                eff_on = 1;
            }
        } else if(g_disp_vid_on){
            eff_on = 1;
        }
    } else if(g_disp_vid_on){
        eff_on = 1;
    }
    *on = eff_on;
    {
        static int dv = -1;
        int cur = (eff_on << 2) | ((g_disp_vid_on ? 1 : 0) << 1) | (g_ec_active ? 1 : 0);
        if(cur != dv){
            dv = cur;
            lg("VID state pid=%d eff_on=%d disp_on=%d ec_active=%d active=%d seq=%u rect=%d,%d,%d,%d\n",
               (int)syscall(__NR_getpid), eff_on, g_disp_vid_on, g_ec_active, hactive, hseq, hx, hy, hw, hh);
        }
    }
    *seq = hseq;
    *bx = hx; *by = hy; *bw = hw; *bh = hh;
    *has_frame = (g_vidmap && hactive && hseq != 0);
    *black = hblank;
}

static void ecstate_write(int v){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.ecstate", O_WRONLY|O_CREAT|O_TRUNC, 0644);
    if(fd >= 0){
        char b[8]; int n = snprintf(b, sizeof b, "%d\n", v ? 1 : 0);
        if(n > 0) syscall(__NR_write, fd, b, n);
        syscall(__NR_close, fd);
    }
}
/* 投屏 activity 会 fork 到独立进程里跑 Qt，ec_active 要跨进程共享，
   所以用 tmp/ae5.ecstate 文件（由进/退投屏界面写）并定期同步到本进程。 */
static void poll_ecstate_file(){
    static unsigned long long last = 0;
    unsigned long long now = fb_now_ms();
    if(now - last < 100) return;
    last = now;
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.ecstate", O_RDONLY, 0);
    if(fd < 0) return;
    char b[8]; long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    int v = (b[0] == '1') ? 1 : 0;
    if(v != g_ec_active){
        g_ec_active = v;
        lg("ECSTATE sync pid=%d -> %d\n", (int)syscall(__NR_getpid), v);
    }
}

static unsigned long long g_fb_t0 = 0;
static void fb_dump_frame(){
    if(!g_fbmem) return;
    if(!g_fb_t0) g_fb_t0 = fb_now_ms();
    int ui_changed = !(g_fbprev_ok && memcmp(g_fbmem, g_fbprev, g_fbsize)==0);
    int von = 0, vx = 0, vy = 0, vw = 0, vh = 0, vhas = 0, vblack = 1;
    unsigned vseq = 0;
    video_update_state(&von, &vseq, &vx, &vy, &vw, &vh, &vhas, &vblack);
    int vid_changed = (von != g_vid_last_on) ||
                      (von && ((vseq != g_vid_last_seq) ||
                      (vx != g_vid_last_x) || (vy != g_vid_last_y) ||
                      (vw != g_vid_last_w) || (vh != g_vid_last_h)));
    if(!ui_changed && !vid_changed) return;
    if(ui_changed){
        memcpy(g_fbprev, g_fbmem, g_fbsize);
        g_fbframes++;
        g_fbprev_ok = 1;
    }
    memcpy(g_fbout, g_fbmem, g_fbsize);
        /* ---- 后处理：抹掉骑行/设置页底栏中间那个固件多余的挡位字母（R）。
           真机 READY 骑行态该位置本来不显示字母（只有倒挡激活才亮 R）。
           只改输出副本 g_fbout，不动原始帧缓冲与变化比较。 ---- */
        {
            int bw = (int)(g_fbline / 4);
            int bh = (int)(g_fbsize / g_fbline);
            if(g_fb_noR && bw >= 1024 && bh >= 600){
                int x0 = 718, x1 = 758, y0 = 550, y1 = 597;
                for(int y = y0; y < y1; y++){
                    unsigned char* base = g_fbout + (size_t)y * g_fbline;
                    unsigned char* lp = base + (size_t)(x0 - 1) * 4;
                    unsigned char c0 = lp[0], c1 = lp[1], c2 = lp[2], c3 = lp[3];
                    unsigned char* row = base + (size_t)x0 * 4;
                    for(int x = x0; x < x1; x++){ row[0] = c0; row[1] = c1; row[2] = c2; row[3] = c3; row += 4; }
                }
            }
        }
    /* ---- 视频层叠加：固件 DisplayControl 指定的矩形内显示手机流；没有帧/黑屏则填黑 ---- */
    if(von){
        if(!vhas || vblack){
            vid_fill_black(vx, vy, vw, vh);
        } else {
            int sw = (int)vid_u32(12), sh = (int)vid_u32(16), sstride = (int)vid_u32(20);
            unsigned seq1 = vid_u32(8);
            /* 后端写入顺序：填充另一个槽位 -> 几何 -> 最后写 seq。
               如果 scan 期间 seq 前进，说明新槽位已是完整帧；下一帧会写另一个槽位，
               不会覆盖它。直接采用新 seq 绘制，不能因为 seq 变化就先填黑一帧，
               否则 30fps 下偶发一次整块视频层闪黑（CarLife/投屏都会受影响）。 */
            if(seq1 != vseq && seq1 != 0 && sw > 0 && sh > 0 &&
               sw <= AE5_FB_MAX_W && sh <= AE5_FB_MAX_H && sstride >= sw * 4){
                vseq = seq1;
            }
            if(seq1 == vseq && seq1 != 0 && sw > 0 && sh > 0 &&
               sw <= AE5_FB_MAX_W && sh <= AE5_FB_MAX_H && sstride >= sw * 4){
                unsigned slot = seq1 & 1u;
                if(slot > 1u) slot = 0;
                const unsigned char* src = g_vidmap + AE5_VIDEO_HDR + (size_t)slot * AE5_VIDEO_SLOT;
                vid_blit(src, sw, sh, sstride, vx, vy, vw, vh);
                if(vseq != g_vid_last_seq){
                    g_vid_frames++;
                    if(g_vid_frames <= 3 || (g_vid_frames & 31) == 0)
                        lg("VID comp pid=%d seq=%u frames=%u on=%d rect=%d,%d,%d,%d\n",
                           (int)syscall(__NR_getpid), vseq, g_vid_frames, von, vx, vy, vw, vh);
                }
            } else {
                vid_fill_black(vx, vy, vw, vh);
            }
        }
    }
    g_vid_last_on = von; g_vid_last_seq = vseq;
    g_vid_last_x = vx; g_vid_last_y = vy; g_vid_last_w = vw; g_vid_last_h = vh;
    /* 最新帧（原子替换，给外部读取者整帧） */
    {
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/fb0.tmp", O_WRONLY|O_CREAT|O_TRUNC, 0644);
        if(fd >= 0){
            size_t off = 0;
            while(off < g_fbsize){
                long n = syscall(__NR_write, fd, g_fbout + off, g_fbsize - off);
                if(n <= 0) break;
                off += (size_t)n;
            }
            syscall(__NR_close, fd);
            syscall(__NR_rename, "tmp/fb0.tmp", "tmp/fb0.raw");
        }
    }
    /* 调试环形帧：视频层工作时不再每帧双写 2.4MB，避免拖慢真实显示帧率 */
    if(!(von && vhas)){
        syscall(__NR_mkdir, "tmp/fb", 0777);
        char nm[64];
        snprintf(nm, sizeof nm, "tmp/fb/f%04u.raw", g_fbframes % 100);
        int fd = (int)syscall(__NR_openat, AT_FDCWD, nm, O_WRONLY|O_CREAT|O_TRUNC, 0644);
        if(fd >= 0){
            size_t off = 0;
            while(off < g_fbsize){
                long n = syscall(__NR_write, fd, g_fbout + off, g_fbsize - off);
                if(n <= 0) break;
                off += (size_t)n;
            }
            syscall(__NR_close, fd);
        }
    }
    if(!(von && vhas)) lg("frame #%u t=%llums\n", g_fbframes, fb_now_ms()-g_fb_t0);
}
static int g_ec_req = 0;           /* GUI 线程调 ActivityManager->startActivity("cfeasyconnect") 进投屏界面 */
static void* g_paint_widget = 0;   /* 最近一次 QGraphicsView::paintEvent 的 widget（GUI 线程活对象） */
static void ec_wake_gui(void);
static char g_ecgo_last[32] = "";  /* tmp/ae5.ecgo 上次的令牌（后端写 go<序号> = 进投屏界面） */
static int g_ec_pending = 0;         /* 1=投屏 activity 还没注册好，稍后重试 */
static unsigned long long g_ec_last_try = 0;
static void poll_ecgo_file(){
    if(g_ec_pending && !g_ec_req && fb_now_ms() - g_ec_last_try >= 500){ g_ec_req = 1; ec_wake_gui(); }
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.ecgo", O_RDONLY, 0);
    if(fd < 0) return;
    char b[32];
    long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    b[n] = 0;
    while(n > 0 && (b[n-1] == '\n' || b[n-1] == '\r' || b[n-1] == ' ')) b[--n] = 0;
    if(strcmp(b, g_ecgo_last) == 0) return;
    strncpy(g_ecgo_last, b, sizeof g_ecgo_last - 1);
    g_ecgo_last[sizeof g_ecgo_last - 1] = 0;
    if(b[0] == 'g' && b[1] == 'o'){ g_ec_pending = 0; g_ec_req = 1; lg("ecgo token %s -> ec_req\n", b); ec_wake_gui(); }
    else if(b[0] == '0' || b[0] == 'c'){ g_ec_pending = 0; g_ec_req = 0; lg("ecgo cancel %s -> clear\n", b); }
    /* 不管有没有新令牌：投屏 activity 没注册好时每 500ms 重试一次 */
    if(g_ec_pending && !g_ec_req && fb_now_ms() - g_ec_last_try >= 500){ g_ec_req = 1; ec_wake_gui(); }
}
static void* fb_dump_thread(void*){
    const char* sms = getenv("AE5_FB_SAMPLE_MS");
    long ms = sms ? atol(sms) : 16;
    if(ms < 5) ms = 5;
    unsigned long long last = 0, acc = 0; unsigned cnt = 0, f0 = 0;
    for(;;){
        struct timespec ts; ts.tv_sec = ms/1000; ts.tv_nsec = (ms%1000)*1000000L;
        syscall(__NR_nanosleep, &ts, 0);
        unsigned long long t = fb_now_ms();
        if(last) acc += t - last;
        last = t;
        { static int ecpc = 0; if((++ecpc % 6) == 0) poll_ecgo_file(); }   /* 约每 100ms 看一次投屏界面请求 */
        poll_ecstate_file();
        fb_dump_frame();   /* 只在内容变化时写 tmp/fb0.raw + tmp/fb/fNNNN.raw */
        if(++cnt >= 25){
            /* 采样线程自己的节拍：avg 远大于 16ms 就说明「慢在采样」，不是固件画得慢 */
            lg("FBLOOP %u 次 avg=%.1fms 采样到 %u 帧\n", cnt, (double)acc / (double)(cnt - 1), g_fbframes - f0);
            cnt = 0; acc = 0; f0 = g_fbframes;
        }
    }
    return 0;
}
static void key_start_thread();
static void tap_start_thread();
static void mcu_start_thread();
static void cw_start_thread();
static void* act_sym(const char* sym);
static void set_prop(const char* name, const char* val);
static int g_force_speed = -1;
static int g_force_gear = -1;     /* vgear:<n> 强制 vehicle_info2 byte4（挡位）+ 触发主题挡位刷新 */
static int g_gear_poke = 0;       /* 非 0 时在 info1 钩子里按节流调 updateViewGear(gear) */
static int g_ifobj_req = -1;      /* 一次性：INFOobj_show(n) */
static int g_pinit_req = -1;      /* 一次性：PGEARobj_showInit(bool) */
static int g_psheet_req = 0;      /* 一次性：PgearUiSheet() */
static int g_ginfo_req = 0;       /* 一次性：把主题 6 个图元的位置/可见/层级/文本打出来 */
static int g_ztop_req = 0;        /* 一次性：把 4 个文本项置顶+显示，验证是否被上层遮住 */
static int g_sitems_req = 0;      /* 一次性：列出当前场景里的文本项 */
static int g_dlg_req = 0;         /* 一次性：列出顶层弹窗控件和它们的 QLabel 文本 */
static int g_dlg_show_idx = -1;   /* dlgshow:<n>：强制 show/raise 第 n 个顶层控件（用于固件漏显示的功率图层） */
static int g_dlg_tree_idx = -1;   /* dlgtree:<n>：递归列出第 n 个顶层控件的全部子控件 */
static int g_pow_auto_off = 0;    /* powauto:0 可关掉自动保持功率层显示（默认开） */
static unsigned long long g_pow_last_ms = 0;    /* 上次自动检查时间（毫秒），限频避免每帧遍历 */
static int g_pow_shown_once = 0;  /* 首次强制显示时打一条日志 */
static int g_repall_req = 0;      /* 一次性：擦掉弹窗残影，强制整窗重绘 */
static int g_fscap = 0;           /* 弹窗样式表里 font-size 的 px 上限；0 = 不干预（fb 物理尺寸已修正为 96dpi，字号按固件自己的来，不再钳制） */
static int g_lblcap = 0;           /* 弹窗 QLabel 字体的 px 上限；0 = 不干预 */
static int g_tfast = 0;            /* 1 = 把固件里 60~500ms 的 QTimer 压到 60ms（只改节奏，不碰绘制） */
static int g_flog = 0;             /* 1 = 字体诊断：记录 setFont / setStyleSheet / QPainter::setFont 的字号 */
static void lg_flog_path(char* p, int n){
    const char* d = getenv("AE5_LOGDIR");
    if(d && d[0]) snprintf(p, n, "%s/ae5.flog", d);
    else snprintf(p, n, "tmp/ae5.flog");
}
/* 字体诊断开关跨进程共享：activity 跑在 fork 出来的子进程里，子进程收不到 ae5.mcu 的 flog 命令，
   所以用标记文件 tmp/ae5.flog：父进程收到 flog:1 就建文件，钩子里看到文件就开日志。 */
static int flog_on(void){
    if(g_flog) return 1;
    static unsigned cnt = 0;
    if((cnt++ & 31) != 0) return 0;
    char p[256]; lg_flog_path(p, sizeof p);
    int fd = (int)syscall(__NR_openat, AT_FDCWD, p, O_RDONLY, 0);
    if(fd >= 0){ syscall(__NR_close, fd); g_flog = 1; return 1; }
    return 0;
}
static unsigned long g_qdoc_c = 0, g_qdoc_d = 0, g_setdoc = 0;   /* QTextDocument ctor/dtor/setDocument 计数 */
static unsigned long g_qti_c = 0, g_qti_st = 0;                 /* QGraphicsTextItem ctor / setPlainText 计数 */
static unsigned long g_pt_n = 0, g_pt_us = 0;                   /* 每秒绘制次数与累计耗时 */
static unsigned long g_upd_n = 0, g_rp_n = 0;                    /* QWidget::update/repaint 调用次数 */
static unsigned long g_di_n = 0;                                 /* QGraphicsView::drawItems 次数 = 真画笔次数 */
static int g_qdoc_tick = 0;
static void* g_text_vtable = 0;   /* QGraphicsTextItem 的 vtable，用来认出场景里的文本项 */
static int g_rsub_on = 0;          /* 1 = 固件每次写挡位字母都替换成指定字 */
static int g_rsub_ch = 82;         /* 替换字，默认 'R' */
static int g_rev_state = 0;        /* 倒挡态：照真车规则，只允许在车速为 0 时进入，有速度立即脱落 */
static int g_rev_redraw = 0;       /* 松开 BACK 后让固件自己把车速数字画回来（GUI 线程处理） */
static volatile int g_rev_show = -1; /* 待执行：调固件 INFOobj_show(3=倒挡卡 / 0=普通速度卡) */
static int g_rev_shown = -1;       /* 已经让固件显示成哪种卡，避免重复调 */
static int g_last_speed = 0;       /* 固件最近一次喂给 updateViewSpeed 的车速 */
static int g_rsub_vis = 0;        /* rsub 替换时顺手把图元顶成可见 */
static int g_rvis_on = 0;         /* 常驻：把活字母项钉成可见 'R'（挡住固件的 hide） */
static unsigned long g_rvis_ms = 0;
static int g_rletter_req = 0;     /* 一次性：让固件自己的字母文本项写指定字符（默认 'R'） */
static int g_rletter_hide = 0;    /* 1 = 恢复隐藏 */
static void* g_rletter_item = 0;  /* 记住上次成功操作的文本项指针 */
static int g_rletter_use_last = 1;/* 1 = 让固件自己的字母项在写字母时改成 R（钩子内替换）；0 = 用 theme+0xc4 硬写 */
static int g_rletter_off = 0xc4;  /* 硬写时取哪个主题槽：0xc4=挡位字母项，0xbc=卡片里第二个小字项 */
static void* g_last_txt_self = 0; /* 固件自己调 setPlainText 时传进来的图元指针（最可靠的活指针） */
static char g_last_txt_val[32] = {0};
static void gui_pending_rletter(void);  /* 前向声明：真正的 Qt 操作放在 GUI 线程执行 */
static void gui_pending_qt(void);       /* rev: / hslot 也走 GUI 线程 */
static void gui_item_probe2(void* it, const char* tag);
static void gui_item_pos(void* it, const char* tag);
static int g_ota_req = 0;         /* 一次性：GUI 线程拉起固件自带 OTA 升级页（DashTheme01::slot_startPhoneAppOta(1)） */
static int g_otaprog_req = -1;    /* 一次性：给 Upgrade 控件设置进度 0..100 */
static volatile int g_ota_top = 0; /* OTA 页显示后连续若干次重绘期间保持置顶 */
static volatile int g_ota_active = 0; /* ae5.mcu 中仍有 otashow 行：持续把 Upgrade 页置顶 */
static char g_ota_last_show[64] = {0};
static char g_ota_last_prog[32] = {0};
static void ota_gui_apply_progress(void);
static int g_rev_req = -1;        /* 一次性：DashTheme04::updateReverseAssist(n)（内部读 info2 byte4 再走 vtable+0x198） */
static int g_force_h = -1;        /* h81:<n> 强制 vehicle_info2 byte81（H 挡标志） */
static volatile int g_hslot_req = 0; /* 一次性：GUI 线程调 DashTheme04::slot_updateViewGear() */
static int g_info_req = -1;      /* 一次性：GUI 线程调固件自己的 platformtheme::INFOobj_show(DashGearInfo) */
static int g_revtest_req = -1;   /* 一次性：调 INFOobj_show(n) 并打印 0xB4/0xC4 前后状态 */
static int g_info4_req = -1;     /* 同上，但对象换成真正在显示的 DashTheme04 实例 */
static int g_slot4_req = 0;      /* 一次性：对真实 DashTheme04 调 slot_updateViewGear */
static int g_show4_req = 0;      /* 一次性：对真实 DashTheme04 调 BaseTheme::showViewGear */
static int g_rlet4_req = 0;      /* 一次性：往真实 DashTheme04 的挡位文本项写一个字符 */
static int g_vgx_req = -1;       /* 一次性：调固件 platformtheme::updateViewGear(int) */
static int g_t4set_req = 0;      /* 一次性：写 DashTheme04 对象内某个 int 偏移 */
static unsigned g_t4set_off = 0;
static int g_t4set_val = 0;
static void* g_sport_obj = 0;
static char g_hide_name[64] = {0};
static char g_show_name[64] = {0};
static const char* item_name_lookup(void* item);
static void fb_start_dump(){
    static int started = 0;
    if(started) return;
    started = 1;
    fb_init_dims();
    fb_write_meta();
    typedef void* (*pthread_create_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pthread_create_t rp = (pthread_create_t)dlsym(RTLD_NEXT, "pthread_create");
    if(rp){ pthread_t t; rp(&t, 0, fb_dump_thread, 0); lg("fb dump thread started\n"); }
    key_start_thread();
    tap_start_thread();
    mcu_start_thread();
    cw_start_thread();
}

/* ---------- 按键注入：把 Windows 侧的手把按键变成 Qt 键盘事件 ----------
 * 只负责把每次按下/抬起原样送进 Qt。单击/双击/切换信息/切档等全部由固件
 * 自己的按键逻辑判断，shim 不做双击识别、不延迟、不吞按键、不改 ConfigWord。 */
static void key_inject(int key, int mode, int hold_ms);
static void ec_return_main(void);
static void ec_post_stop_gui(void);
static void* key_thread(void*){
    unsigned last = 0;
    for(;;){
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 30000000;
        syscall(__NR_nanosleep, &ts, 0);
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.key", O_RDONLY, 0);
        if(fd < 0) continue;
        char b[64];
        long n = (long)syscall(__NR_read, fd, b, sizeof b - 1);
        syscall(__NR_close, fd);
        if(n <= 0) continue;
        b[n] = 0;
        unsigned seq = 0; int key = 0;
        int mode = 0;
        int hold = 0;
        int nf = sscanf(b, "%u %d %d %d", &seq, &key, &mode, &hold);
        if(nf >= 2 && seq != last && key > 0){
            last = seq;
            lg("KEY inject seq=%u key=%d mode=%d hold=%d\n", seq, key, mode, hold);
            key_inject(key, mode, hold);
        }
    }
    return 0;
}
static void key_start_thread(){
    static int started = 0;
    if(started) return;
    started = 1;
    typedef void* (*pthread_create_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pthread_create_t rp = (pthread_create_t)dlsym(RTLD_NEXT, "pthread_create");
    if(rp){ pthread_t t; rp(&t, 0, key_thread, 0); lg("key thread started\n"); }
}

/* ---------- ConfigWord 速度档位篡改：切 25 / 50 / 299 三档表显钳位 ----------
 * libdashclustoractivity.so 里 BaseWidget::slots_lamp_acc_dest_speed / refresh_speed
 * 都按 ConfigWord 第 11 字节 [4:3] 两位决定表显上限：2→25、3→50、1→299。
 * 这里直接改运行中的 ConfigWord 单例（不是自己画数字，钳位仍由固件做题）。 */
static unsigned long cw_base(){
    FILE* fp = fopen("/proc/self/maps", "r");
    if(!fp) return 0;
    char line[512]; unsigned long start = 0, off = 0;
    while(fgets(line, sizeof line, fp)){
        if(!strstr(line, "libdashclustoractivity.so")) continue;
        if(sscanf(line, "%lx-%*lx %*s %lx", &start, &off) == 2){
            fclose(fp);
            return start - off;
        }
    }
    fclose(fp);
    return 0;
}
static unsigned char* cw_get_cfg(){
    typedef void* (*gi_t)();
    gi_t gi = (gi_t)act_sym("_ZN10ConfigWord11GetInstanceEv");
    unsigned long b = 0;
    if(!gi){
        b = cw_base();
        if(b) gi = (gi_t)(b + 0xad314);      /* ConfigWord::GetInstance（thumb） */
    }
    if(!gi) gi = (gi_t)dlsym(RTLD_DEFAULT, "_ZN10ConfigWord11GetInstanceEv");
    if(!gi){ lg("CW no GetInstance base=%lx\n", b); return 0; }
    return (unsigned char*)gi();
}
static int cw_get(){
    unsigned char* cw = cw_get_cfg();
    if(!cw) return -1;
    return (cw[11] >> 3) & 3;
}
static int cw_apply(int mode){
    unsigned char* cw = cw_get_cfg();
    if(!cw){ lg("CW null\n"); return 0; }
    cw[11] = (unsigned char)((cw[11] & ~0x18) | ((mode & 3) << 3));
    lg("CW byte11=0x%02x mode=%d\n", cw[11], mode);
    return 1;
}
/* 2.36 包解速表显上限 299（叠加层 libae5projection.so 存在）；
 * 2.37 包是 25/50 双档（叠加层 libae5settings.so）。 */
static int cw_is299(){
    return access("/usr/local/lib/libae5projection.so", R_OK) == 0
        || access("/tmp/sp/usr/local/lib/libae5projection.so", R_OK) == 0;
}
/* stage_cw_patch: 双击自定义键统一切 25 <-> 299（不按包分 50 档） */
static void cw_toggle(){
    int cur = cw_get();
    int target = (cur == 2) ? 1 : 2;
    lg("DBL toggle cur=%d -> %d (25/299)\n", cur, target);
    cw_apply(target);
}
static void* cw_thread(void*){
    char last[32] = {0};
    unsigned long t0 = fb_now_ms();
    for(;;){
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 30000000;
        syscall(__NR_nanosleep, &ts, 0);
        /* 前 8s 不动：act_sym() 里的 dlopen 在 UI 库还没进内存时会带崩固件 */
        if(fb_now_ms() - t0 < 8000) continue;
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.cw", O_RDONLY, 0);
        if(fd < 0) continue;
        char b[32];
        long n = syscall(__NR_read, fd, b, sizeof b - 1);
        syscall(__NR_close, fd);
        if(n <= 0) continue;
        b[n] = 0;
        char* p = b; while(*p==' '||*p=='\n'||*p=='\r'||*p=='\t') p++;
        char* e = p + strlen(p); while(e > p && (e[-1]=='\n'||e[-1]=='\r'||e[-1]==' '||e[-1]=='\t')) *--e = 0;
        if(!*p) continue;
        if(strncmp(p, last, 31) == 0) continue;
        if(p[0] == 't'){          /* "t<seq>" = 双击切档：25 <-> 299 */
            strncpy(last, p, 31); last[31] = 0;
            cw_toggle();
        }else{
            int mode = atoi(p);
            if(cw_apply(mode)){ strncpy(last, p, 31); last[31] = 0; }   /* 失败则下次轮询重试 */
        }
    }
    return 0;
}
/* 按键只发按键事件；自定义键的双击/切档完全由固件自己的按键逻辑处理，
   模拟器 shim 不再启动 cw 改内存线程，也不代管 ConfigWord 档位。 */
static void cw_start_thread(){
    static int started = 0;
    if(started) return;
    started = 1;
    lg("cw thread disabled (firmware owns key handling)\n");
}

/* 触摸/点击注入：把 Windows 预览区的点击变成 Qt 鼠标事件（手把 SET 等价于点选中项） */
static void tap_inject(int x, int y);
static void* tap_thread(void*){
    unsigned last = 0;
    for(;;){
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 30000000;
        syscall(__NR_nanosleep, &ts, 0);
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.tap", O_RDONLY, 0);
        if(fd < 0) continue;
        char b[64];
        long n = syscall(__NR_read, fd, b, sizeof b - 1);
        syscall(__NR_close, fd);
        if(n <= 0) continue;
        b[n] = 0;
        unsigned seq = 0; int x = 0, y = 0;
        if(sscanf(b, "%u %d %d", &seq, &x, &y) == 3 && seq != last){
            last = seq;
            lg("TAP inject seq=%u %d,%d\n", seq, x, y);
            tap_inject(x, y);
        }
    }
    return 0;
}
static void tap_start_thread(){
    static int started = 0;
    if(started) return;
    started = 1;
    typedef void* (*pthread_create_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pthread_create_t rp = (pthread_create_t)dlsym(RTLD_NEXT, "pthread_create");
    if(rp){ pthread_t t; rp(&t, 0, tap_thread, 0); lg("tap thread started\n"); }
}
static void tap_inject(int x, int y){
    typedef bool (*mouse_t)(void*, const void*, const void*, int, int, int);
    typedef void* (*getter_t)();
    typedef void* (*winhandle_t)(void*);
    static mouse_t mouse = 0;
    static getter_t active_window = 0;
    static winhandle_t window_handle = 0;
    static int fmt = -1;
    if(!mouse){
        mouse = (mouse_t)dlsym(RTLD_DEFAULT,
            "_ZN22QWindowSystemInterface16handleMouseEventEP7QWindowRK7QPointFS4_6QFlagsIN2Qt11MouseButtonEES5_INS6_16KeyboardModifierEENS6_16MouseEventSourceE");
        active_window = (getter_t)dlsym(RTLD_DEFAULT, "_ZN12QApplication12activeWindowEv");
        window_handle = (winhandle_t)dlsym(RTLD_DEFAULT, "_ZNK7QWidget12windowHandleEv");
        const char* f = getenv("AE5_TAP_FMT");
        fmt = f ? atoi(f) : 0;      /* 0=double, 1=float */
        lg("tap symbols: mouse=%p aw=%p wh=%p fmt=%d\n",
           (void*)mouse, (void*)active_window, (void*)window_handle, fmt);
    }
    if(!mouse || !active_window || !window_handle) return;
    void* w = active_window();
    void* qw = w ? window_handle(w) : 0;
    if(!qw){ lg("tap: no window\n"); return; }
    unsigned char pt[32];
    if(fmt == 1){
        float* p = (float*)pt; p[0] = (float)x; p[1] = (float)y;
    } else {
        double* p = (double*)pt; p[0] = (double)x; p[1] = (double)y;
    }
    /* Qt::LeftButton=1, NoModifier=0, MouseEventNotSynthesized=0 */
    mouse(qw, pt, pt, 1, 0, 0);
    struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 60000000;
    syscall(__NR_nanosleep, &ts, 0);
    mouse(qw, pt, pt, 0, 0, 0);
    lg("tap %d,%d -> window %p\n", x, y, qw);
}

/* ---------------- MCU 数据通道 ----------------
 * 固件的数据来自 libmcucommodule 的信号；这里直接把信号 emit 出去，
 * 槽函数在 GUI 线程，Qt 会自动用 QueuedConnection 投递，安全。
 */
/* 信号静音：mute:<key> 后不再 emit 对应信号 */
static char g_mute_list[16][32];
static int g_nmute = 0;
static int is_muted(const char* key){
    for(int i = 0; i < g_nmute; i++) if(strcmp(g_mute_list[i], key) == 0) return 1;
    return 0;
}
static void add_mute(const char* key){
    for(int i = 0; i < g_nmute; i++) if(strcmp(g_mute_list[i], key) == 0) return;
    if(g_nmute >= 16) return;
    strncpy(g_mute_list[g_nmute], key, 31); g_mute_list[g_nmute][31] = 0;
    g_nmute++;
    lg("mute add %s\n", key);
}
struct McuEnt { const char* key; const char* sym; void* fn; int last; int seen; };
static McuEnt g_mcu[] = {
    {"speed",     "_ZN12MCUCOMModule23MCUCOM_SIGNAL_WHEEL_SPDEi", 0, 0, 0},
    {"odo",       "_ZN12MCUCOMModule17MCUCOM_SIGNAL_ODOEi", 0, 0, 0},
    {"battery",   "_ZN12MCUCOMModule21MCUCOM_SIGNAL_BATTERYEi", 0, 0, 0},
    {"trip1",     "_ZN12MCUCOMModule19MCUCOM_SIGNAL_TRIP1Ei", 0, 0, 0},
    {"trip2",     "_ZN12MCUCOMModule19MCUCOM_SIGNAL_TRIP2Ei", 0, 0, 0},
    {"range",     "_ZN12MCUCOMModule28MCUCOM_SIGNAL_REMAIND_MILAGEEi", 0, 0, 0},
    {"gear",      "_ZN12MCUCOMModule23MCUCOM_SIGNAL_GEAR_INFOEi", 0, 0, 0},
    {"seat",      "_ZN12MCUCOMModule26MCUCOM_SIGNAL_SEAT_CUSHIONEi", 0, 0, 0},
    {"seat_ready","_ZN12MCUCOMModule32MCUCOM_SIGNAL_SEAT_CUSHION_READYEi", 0, 0, 0},
    {"sidestand", "_ZN12MCUCOMModule28MCUCOM_SIGNAL_LAMP_sideStandEi", 0, 0, 0},
    {"power100",  "_ZN12MCUCOMModule23MCUCOM_SIGNAL_POWER_100Ei", 0, 0, 0},
    {"power_num", "_ZN12MCUCOMModule23MCUCOM_SIGNAL_POWER_NUMEi", 0, 0, 0},
    {"instant_e", "_ZN12MCUCOMModule34MCUCOM_SIGNAL_INSTANT_ELEC_CONSUMEEi", 0, 0, 0},
    {"instant_e100","_ZN12MCUCOMModule38MCUCOM_SIGNAL_INSTANT_ELEC_CONSUME_100Ei", 0, 0, 0},
    {"avg_power", "_ZN12MCUCOMModule38MCUCOM_SIGNAL_ODO_AVERAGE_POWER_CONSUMEi", 0, 0, 0},
    {"trip1_e",   "_ZN12MCUCOMModule40MCUCOM_SIGNAL_TRIP1_AVERAGE_POWER_CONSUMEi", 0, 0, 0},
    {"avg_speed", "_ZN12MCUCOMModule29MCUCOM_SIGNAL_ODO_AVERAGE_SPDEi", 0, 0, 0},
    {"drive_mode","_ZN12MCUCOMModule26MCUCOM_SIGNAL_DRIVING_MODEEi", 0, 0, 0},
    {"spd_unit",  "_ZN12MCUCOMModule26MCUCOM_SIGNAL_CAR_SPD_UNITEi", 0, 0, 0},
    {"temp_unit", "_ZN12MCUCOMModule27MCUCOM_SIGNAL_CAR_TEMP_UNITEi", 0, 0, 0},
    {"kl15",      "_ZN12MCUCOMModule27mcucom_rx_KL15_STATE_handleEi", 0, 0, 0},
    {"batt_l1",   "_ZN12MCUCOMModule47MCUCOM_SIGNAL_POWER_BATTERY_LELECTRICITY_LEVEL1Ei", 0, 0, 0},
    {"batt_l2",   "_ZN12MCUCOMModule47MCUCOM_SIGNAL_POWER_BATTERY_LELECTRICITY_LEVEL2Ei", 0, 0, 0},
    {"batt_all",  "_ZN12MCUCOMModule44MCUCOM_SIGNAL_POWER_BATTERY_LELECTRICITY_ALLEi", 0, 0, 0},
    {"turn_l",    "_ZN12MCUCOMModule28MCUCOM_SIGNAL_LAMP_TURN_LEFTEi", 0, 0, 0},
    {"turn_r",    "_ZN12MCUCOMModule29MCUCOM_SIGNAL_LAMP_TURN_RIGHTEi", 0, 0, 0},
    {"big_light", "_ZN12MCUCOMModule28MCUCOM_SIGNAL_LAMP_BIG_LIGHTEi", 0, 0, 0},
    {"auto_light","_ZN12MCUCOMModule29MCUCOM_SIGNAL_LAMP_AUTO_LIGHTEi", 0, 0, 0},
    {"cruise",    "_ZN12MCUCOMModule32MCUCOM_SIGNAL_LAMP_CruiseControlEi", 0, 0, 0},
    {"cruise_dest_speed", "_ZN12MCUCOMModule31MCUCOM_SIGNAL_CRUISE_DEST_SPEEDEi", 0, 0, 0},
    {"high_beam", "_ZN12MCUCOMModule28MCUCOM_SIGNAL_LAMP_HIGH_BEAMEi", 0, 0, 0},
    {"pos_light", "_ZN12MCUCOMModule28MCUCOM_SIGNAL_LAMP_POS_LIGHTEi", 0, 0, 0},
    {"rev",       "_ZN12MCUCOMModule40MCUCOM_SIGNAL_USE_REVERSE_IN_READY_STATEEi", 0, 0, 0},
    {"rev_assist","_ZN12MCUCOMModule43MCUCOM_SIGNAL_LAMP_REVERSE_ASSIST_POWEREi", 0, 0, 0},
    {"batt_cur",  "_ZN12MCUCOMModule32MCUCOM_SIGNAL_POWER_BATT_CURRENTEi", 0, 0, 0},
    {"batt_vol",  "_ZN12MCUCOMModule32MCUCOM_SIGNAL_POWER_BATT_VOLTAGEEi", 0, 0, 0},
};
static const int g_mcu_n = (int)(sizeof(g_mcu)/sizeof(g_mcu[0]));
static void* g_mcu_mod = 0;

static void* qsym(const char* name);
static const char* class_of(void* o);

/* 捕获 Qt 日志：把 qDebug 的内容写进 props.log（dumpObjectInfo 的输出走这里） */
static void ae5_msg_handler(int type, const void* ctx, const void* qstr){
    typedef void (*to8_t)(void*, const void*);
    typedef const char* (*cd_t)(void*);
    static to8_t to8 = 0;
    static cd_t cd = 0;
    if(!to8) to8 = (to8_t)qsym("_ZNK7QString6toUtf8Ev");
    if(!cd)  cd  = (cd_t)qsym("_ZNK10QByteArray9constDataEv");
    if(!to8 || !cd || !qstr){ lg("[qt %d] (unprintable)\n", type); return; }
    unsigned char ba[8]; memset(ba, 0, sizeof ba);
    to8(ba, qstr);
    const char* s = cd(ba);
    lg("[qt %d] %s\n", type, s ? s : "?");
}
static void ae5_install_msg_handler(){
    typedef void* (*inst_t)(void*);
    static int done = 0;
    if(done) return;
    done = 1;
    inst_t f = (inst_t)qsym("_Z21qInstallMessageHandlerPFv9QtMsgTypeRK18QMessageLogContextRK7QStringE");
    if(!f){ lg("qInstallMessageHandler: symbol missing\n"); return; }
    f((void*)ae5_msg_handler);
    lg("qt message handler installed\n");
}
/* 调试：把某个 QObject 的连接信息打到 stderr（qDebug），写进 launcher.out */
static void dump_obj_info(void* o, const char* tag){
    typedef void (*t)(void*);
    t f = (t)qsym("_ZN7QObject14dumpObjectInfoEv");
    if(!f){ lg("dumpObjectInfo: symbol missing\n"); return; }
    if(!o){ lg("dumpObjectInfo: null obj (%s)\n", tag); return; }
    lg("dumpObjectInfo: %s obj=%p class=%s\n", tag, o, class_of(o) ? class_of(o) : "?");
    f(o);
}
static void* mcu_module(){
    if(g_mcu_mod) return g_mcu_mod;
    typedef void* (*getinst_t)();
    getinst_t g = (getinst_t)dlsym(RTLD_DEFAULT, "_ZN12MCUCOMModule11getInstanceEv");
    if(!g) return 0;
    g_mcu_mod = g();
    return g_mcu_mod;
}

static void mcu_cruise_bits(void* mod, int val){
    /* 真车 MCU 在巡航激活时会把 indicator_lamp 的 bit7:6 置 1；只发 Qt 信号不会改这个字段，
     * 投屏/仪表库的 slots_lamp_css_speed() 检查该字段为 0 就隐藏目标时速。 */
    if(!mod) return;
    unsigned char* p = (unsigned char*)mod + 0x59;
    unsigned char b = *p;
    unsigned char n = (unsigned char)((b & 0x3F) | ((val ? 1 : 0) << 6));
    if(n != b){
        *p = n;
        lg("mcu cruise indicator[0x59]: %02x -> %02x\n", b, n);
    }
}

static void mcu_apply(const char* key, int val){
    for(int i=0;i<g_mcu_n;i++){
        if(strcmp(g_mcu[i].key, key) != 0) continue;
        if(is_muted(key)) return;
        if(g_mcu[i].seen && g_mcu[i].last == val) return;
        g_mcu[i].seen = 1;
        g_mcu[i].last = val;
        if(!g_mcu[i].fn) g_mcu[i].fn = dlsym(RTLD_DEFAULT, g_mcu[i].sym);
        void* mod = mcu_module();
        if(!mod || !g_mcu[i].fn){
            lg("mcu: missing %s mod=%p fn=%p\n", key, mod, g_mcu[i].fn);
            return;
        }
        if(strcmp(key, "cruise") == 0) mcu_cruise_bits(mod, val);
        typedef void (*sig_t)(void*, int);
        ((sig_t)g_mcu[i].fn)(mod, val);
        lg("mcu %s=%d\n", key, val);
        return;
    }
}

/* ---- MCU 原始帧注入：直接调 libmcucommodule 的 rx_*_handle ---- */
static void ckc_call(int action);
struct McuFrameEnt { const char* key; const char* sym; };
static McuFrameEnt g_mcu_frames[] = {
    {"info1", "_ZN12MCUCOMModule30mcucom_rx_vehicle_info1_handleESt6vectorIhSaIhEE"},
    {"info2", "_ZN12MCUCOMModule30mcucom_rx_vehicle_info2_handleESt6vectorIhSaIhEE"},
    {"info3", "_ZN12MCUCOMModule30mcucom_rx_vehicle_info3_handleESt6vectorIhSaIhEE"},
    {"power", "_ZN12MCUCOMModule30mcucom_rx_power_battery_handleESt6vectorIhSaIhEE"},
    {"trip1", "_ZN12MCUCOMModule16mcucom_rx_trip_1ESt6vectorIhSaIhEE"},
    {"trip2", "_ZN12MCUCOMModule16mcucom_rx_trip_2ESt6vectorIhSaIhEE"},
    {"lamp", "_ZN12MCUCOMModule31mcucom_rx_indicator_lamp_handleESt6vectorIhSaIhEE"},
    {"cfride", "_ZN12MCUCOMModule16mcucom_rx_CFRideESt6vectorIhSaIhEE"},
};
static const int g_mcu_frames_n = (int)(sizeof(g_mcu_frames)/sizeof(g_mcu_frames[0]));

static int hexval(char c){
    if(c>='0'&&c<='9') return c-'0';
    if(c>='a'&&c<='f') return c-'a'+10;
    if(c>='A'&&c<='F') return c-'A'+10;
    return -1;
}

static char g_framelast[8][160];
static void mcu_frame_apply(const char* key, const char* hex){
    const char* sym = 0; int _idx = -1;
    for(int i=0;i<g_mcu_frames_n;i++){
        if(strcmp(g_mcu_frames[i].key, key) == 0){ sym = g_mcu_frames[i].sym; _idx = i; break; }
    }
    if(!sym) return;
    if(hex[0] == 0){ if(_idx >= 0) g_framelast[_idx][0] = 0; return; }
    if(_idx >= 0 && strcmp(g_framelast[_idx], hex) == 0) return;
    if(_idx >= 0){ strncpy(g_framelast[_idx], hex, 159); g_framelast[_idx][159] = 0; }
    void* fn = dlsym(RTLD_DEFAULT, sym);
    void* mod = mcu_module();
    if(!fn || !mod){ lg("mcu frame: missing %s mod=%p fn=%p\n", key, mod, fn); return; }
    size_t hl = strlen(hex);
    size_t n = hl / 2;
    if(n == 0 || n > 64) return;
    unsigned char* buf = (unsigned char*)malloc(n);
    if(!buf) return;
    for(size_t i=0;i<n;i++){
        int hi = hexval(hex[i*2]), lo = hexval(hex[i*2+1]);
        if(hi < 0 || lo < 0){ free(buf); return; }
        buf[i] = (unsigned char)((hi<<4)|lo);
    }
    struct { unsigned char* b; unsigned char* e; unsigned char* c; } v;
    v.b = buf; v.e = buf + n; v.c = buf + n;
    typedef void (*handle_t)(void*, void*);
    ((handle_t)fn)(mod, &v);
    lg("mcu frame %s len=%u\n", key, (unsigned)n);
}

/* 任意两参调用：call:<mangled>=a,b  →  fn(mod, a, b) */
/* 对当前活动窗口调 BaseWidget::sig_CustomKey(int actionId, bool) */
static void* qsym(const char* name){
    void* p = dlsym(RTLD_DEFAULT, name);
    if(p) return p;
    static void* h = 0;
    if(!h) h = dlopen("libQt5Widgets.so.5", RTLD_NOW | RTLD_NOLOAD);
    if(!h) h = dlopen("/usr/local/qt/lib/libQt5Widgets.so.5", RTLD_NOW);
    if(!h) h = dlopen("libQt5Widgets.so", RTLD_NOW);
    if(h) p = dlsym(h, name);
    return p;
}

/* 取活动窗口并确认它是 BaseWidget 子类（不需要 QApplication::topLevelWidgets） */
static int g_ckc_seq = 0;
static int g_dbg_seq = 0;
/* BaseWidget 实例登记：拦截构造函数（同库内调用也走 PLT，可被 LD_PRELOAD 抢占） */
static void* g_bw[128];
static int g_nbw = 0;
static void bw_reg(void* p){
    if(!p) return;
    for(int i = 0; i < g_nbw; i++) if(g_bw[i] == p) return;
    if(g_nbw < 128){
        g_bw[g_nbw++] = p;
        lg("BaseWidget ctor %p (#%d)\n", p, g_nbw - 1);
    }
}
/* activity 库通常是 dlopen 进来的（不在全局符号表里），RTLD_NEXT 找不到；
 * 用它自己的 handle 解析真实函数。 */
static void* act_sym(const char* sym){
    static void* h = 0;
    static int tried = 0;
    if(!tried){
        tried = 1;
        h = dlopen("/application/lib/activity/default/libdashclustoractivity.so", RTLD_NOW | RTLD_NOLOAD);
        if(!h) h = dlopen("libdashclustoractivity.so", RTLD_NOW | RTLD_NOLOAD);
        if(!h) h = dlopen("/application/lib/activity/default/libdashclustoractivity.so", RTLD_NOW | RTLD_GLOBAL);
        lg("act_sym handle=%p\n", h);
    }
    return h ? dlsym(h, sym) : 0;
}
struct QListD { int ref; int alloc; int begin; int end; void** array; };
static void** qarr(void* d){ return (void**)((char*)d + 16); }
static void* mo_of_obj(void* o){
    typedef void* (*mo_t)(void*);
    void** vt = *(void***)o;
    mo_t f = (mo_t)vt[0];              /* QObject vtable[0] = metaObject() */
    return f ? f(o) : 0;
}
static const char* class_of(void* o){
    typedef const char* (*cn_t)(void*);
    static cn_t cn = 0;
    if(!cn) cn = (cn_t)qsym("_ZNK11QMetaObject9classNameEv");
    void* m = o ? mo_of_obj(o) : 0;
    return (m && cn) ? cn(m) : 0;
}
static int is_basewidget_obj(void* o){
    typedef const char* (*cn_t)(void*);
    static cn_t cn = 0;
    if(!cn) cn = (cn_t)qsym("_ZNK11QMetaObject9classNameEv");
    if(!cn) return 0;
    void* m = mo_of_obj(o);
    for(int i = 0; i < 8 && m; i++){
        const char* c = cn(m);
        if(c && strcmp(c, "BaseWidget") == 0) return 1;
        m = *(void**)m;
    }
    return 0;
}
static void* find_base_child(void* o, int depth){
    if(!o || depth > 8) return 0;
    if(is_basewidget_obj(o)) return o;
    /* Qt5: QObject::children() 是 inline，直接读 d_ptr->children（QObjectData 偏移 12） */
    void* d_ptr = *(void**)o;
    if(!d_ptr) return 0;
    void* d = *(void**)((char*)d_ptr + 12);
    if(!d) return 0;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    if(n < 0 || n > 5000) return 0;
    void** arr = qarr(d);
    for(int i = 0; i < n; i++){
        void* c = arr[i];
        void* r = find_base_child(c, depth + 1);
        if(r) return r;
    }
    return 0;
}
static void tree_dump(void* o, int depth){
    if(!o || depth > 5) return;
    const char* c = class_of(o);
    lg("%*s%s %p\n", depth * 2, "", c ? c : "?", o);
    void* d_ptr = *(void**)o;
    if(!d_ptr) return;
    void* d = *(void**)((char*)d_ptr + 12);
    if(!d) return;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    if(n < 0 || n > 5000) return;
    void** arr = qarr(d);
    for(int i = 0; i < n; i++) tree_dump(arr[i], depth + 1);
}
static void wl_dump(void){
    typedef void (*tlw_t)(void*);
    tlw_t tlw = (tlw_t)qsym("_ZN12QApplication15topLevelWidgetsEv");
    tlw_t all = (tlw_t)qsym("_ZN12QApplication10allWidgetsEv");
    typedef void* (*aw_t)();
    aw_t aw = (aw_t)qsym("_ZN12QApplication12activeWindowEv");
    lg("wl: topLevel=%p all=%p active=%p aw()=%p\n", (void*)tlw, (void*)all, (void*)aw, aw ? aw() : 0);
    if(!tlw) return;
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    tlw(ql);
    void* d = *(void**)ql;
    if(!d){ lg("wl: empty\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    lg("wl: n=%d begin=%d end=%d alloc=%d d=%p arr=%p\n", n, ld->begin, ld->end, ld->alloc, d, (void*)qarr(d));
    for(int i = 0; i < n && i < 32; i++){
        void* w = qarr(d)[i];
        const char* c = w ? class_of(w) : 0;
        lg("wl[%d] %s %p\n", i, c ? c : "?", w);
    }
    if(!all) return;
    unsigned char ql2[16]; memset(ql2, 0, sizeof ql2);
    all(ql2);
    void* d2 = *(void**)ql2;
    if(!d2) return;
    struct QListD* ld2 = (struct QListD*)d2;
    int n2 = ld2->end - ld2->begin;
    lg("all: n=%d\n", n2);
    void** arr2 = qarr(d2);
    for(int i = 0; i < n2 && i < 80; i++){
        void* w = arr2[i];
        const char* c = w ? class_of(w) : 0;
        lg("aw[%d] %s %p\n", i, c ? c : "?", w);
    }
}
static void vt_dump(void* obj){
    void** vt = *(void***)obj;
    lg("vt dump obj=%p vt=%p\n", obj, (void*)vt);
    for(int i = 0; i < 10; i++){
        void* f = vt[i];
        Dl_info di;
        if(f && dladdr(f, &di) && di.dli_sname)
            lg("vt[%d] %p %s+0x%lx\n", i, f, di.dli_sname, (unsigned long)f - (unsigned long)di.dli_saddr);
        else
            lg("vt[%d] %p ?\n", i, f);
    }
}

/* BaseWidget 构造函数拦截（C1/C2 都可能是真正被调用的那个） */
#if 0
extern "C" void _ZN10BaseWidgetC2EP7QWidget(void* self, void* parent){
    typedef void (*ct_t)(void*, void*);
    static ct_t real = 0;
    if(!real) real = (ct_t)act_sym("_ZN10BaseWidgetC2EP7QWidget");
    if(!real) real = (ct_t)dlsym(RTLD_NEXT, "_ZN10BaseWidgetC2EP7QWidget");
    bw_reg(self);
    lg("BaseWidget C2 real=%p self=%p\n", (void*)real, self);
    if(real) real(self, parent);
}
#endif
#ifndef AE5_MINIMAL
extern "C" void _ZN10BaseWidgetC1EP7QWidget(void* self, void* parent){
    typedef void (*ct_t)(void*, void*);
    static ct_t real = 0;
    if(!real) real = (ct_t)act_sym("_ZN10BaseWidgetC1EP7QWidget");
    if(!real) real = (ct_t)dlsym(RTLD_NEXT, "_ZN10BaseWidgetC1EP7QWidget");
    bw_reg(self);
    lg("BaseWidget C1 real=%p self=%p\n", (void*)real, self);
    if(real) real(self, parent);
}
#endif
static void ckc_call(int action){
    typedef void* (*getter_t)();
    getter_t aw = (getter_t)qsym("_ZN12QApplication12activeWindowEv");
    getter_t fw = (getter_t)qsym("_ZN12QApplication11focusWidgetEv");
    (void)fw;
    void* w = 0;
    /* 优先 DashClustorView，其次任何 metaobject 链里含 BaseWidget 的控件 */
    typedef void (*allw_t)(void*);
    allw_t all = (allw_t)qsym("_ZN12QApplication10allWidgetsEv");
    if(all){
        unsigned char ql[16]; memset(ql, 0, sizeof ql);
        all(ql);
        void* d = *(void**)ql;
        if(d){
            struct QListD* ld = (struct QListD*)d;
            int n = ld->end - ld->begin;
            void** arr = qarr(d);
            for(int i = 0; i < n && i < 2000; i++){
                void* c = arr[i];
                if(!c) continue;
                const char* nm = class_of(c);
                if(nm && strcmp(nm, "DashClustorView") == 0){ w = c; lg("ckc: pick DashClustorView %p\n", c); break; }
                if(!w && is_basewidget_obj(c)){ w = c; }
            }
            if(!w) lg("ckc: no BaseWidget in allWidgets (n=%d)\n", n);
        }
    }
    if(!w && g_nbw){
        for(int i = 0; i < g_nbw; i++) if(is_basewidget_obj(g_bw[i])){ w = g_bw[i]; break; }
    }
    if(!w && aw){
        void* top = aw();
        w = find_base_child(top, 0);
    }
    if(!w){ lg("ckc: no BaseWidget found\n"); return; }
    lg("ckc: target %p class=%s\n", w, class_of(w) ? class_of(w) : "?");
    typedef void (*fn_t)(void*, int, bool);
    fn_t fn = (fn_t)act_sym("_ZN10BaseWidget20CustomKeyFunctionSetEib");
    if(!fn) fn = (fn_t)qsym("_ZN10BaseWidget20CustomKeyFunctionSetEib");
    if(!fn){ lg("ckc: no CustomKeyFunctionSet\n"); return; }
    lg("ckc action=%d w=%p -> call\n", action, w);
    fn(w, action, true);
    lg("ckc action=%d done\n", action);
}

/* 任意 MCU 信号/帧调用：
 *   mi:<mangled>=<int>      → fn(mod, int)      （MCUCOM_SIGNAL_XXX(int)）
 *   mv:<mangled>=<hex>      → fn(mod, vec<u8>*)（MCUCOM_SIGNAL_XXX(vector<u8>) / rx_*_handle）
 */
/* 读 MCU 模块某个 getter 的返回值：ret:<mangled>  →  fn(mod) 的 int 返回 */
/* ---- 直接改函数返回值（Thumb 补丁）----
 * patch:<mangled>=<int>        → fn 开头写 movs r0,#v ; bx lr
 * patchs:<mangled>=<a>,<b>     → sret 型 getter：往 [r0] / [r0+4] 各写一个立即数
 * 用于绕过“信号连不上”的问题，直接改仪表读到的状态。
 */
static int mcu_patch_page(unsigned long addr){
    unsigned long page = addr & ~0xFFFUL;
    long r = syscall(125 /* __NR_mprotect */, (void*)page, (size_t)0x2000, 7 /* RWX */);
    return (int)r;
}
/* ---- chroot 里没有 wlan：把 WifiControlPrivate::getSupplicantApAttribute 短路，
 * 避免 wifi 工作线程 SIGSEGV 把整个固件带死（产品稳定性）。 */
static volatile int g_wifi_fixed = 0;
static int mcu_patch_page(unsigned long addr);
static void mcu_cacheflush(unsigned long a, unsigned long b);
static void* vs_plugin_hook_thread(void*);
static void* vs_module_hook_thread(void*);
static void* vs_impl_hook_thread(void*);
static void* vs_misc_hook_thread(void*);
static void ae5_install_probe(void);
static const char* g_wifi_syms[] = {
    "_ZN18WifiControlPrivate24getSupplicantApAttributeERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_RS5_",
    "_ZN18WifiControlPrivate15getServiceStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE",
    "_ZN11WifiControl12getWifiStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE",
    "_ZN18WifiControlPrivate6enableERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEN11WifiControl8WifiTypeE",
    "_ZN18WifiControlPrivate15enableWifiStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEN11WifiControl8WifiTypeE",
    "_ZN18WifiControlPrivate13initWifiStateEv",
    "_ZN11WifiControl12setWifiStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS_8WifiTypeE",
    "_ZN11WifiControl13emitWifiStateEv",
    "_ZN18WifiControlPrivate13initWifiStateEv",
    0
};
static int g_wifi_n = 0;
static void* wifi_fix_thread(void*){
    for(int i = 0; i < 4000 && g_wifi_n < 8; i++){
        for(int k = 0; g_wifi_syms[k]; k++){
            void* fn = dlsym(RTLD_DEFAULT, g_wifi_syms[k]);
            if(!fn) continue;
            unsigned long a = ((unsigned long)fn) & ~1UL;
            mcu_patch_page(a);
            *(unsigned*)a = 0x477020FFu;   /* movs r0,#-1 ; bx lr */
            mcu_cacheflush(a, a + 4);
            g_wifi_n++;
            lg("wififix: %s short-circuited @%p\n", g_wifi_syms[k], (void*)a);
        }
        struct timespec q = {0, 50000000};
        syscall(__NR_nanosleep, &q, 0);
    }
    g_wifi_fixed = 1;
    return 0;
}
static int hot_hit(const char* sym, int id);
__attribute__((constructor)) static void ae5_wifi_fixer(void){
    static int (*pc)(pthread_t*, const void*, void*(*)(void*), void*) = 0;
    if(!pc) pc = (int(*)(pthread_t*, const void*, void*(*)(void*), void*))dlsym(RTLD_NEXT, "pthread_create");
    ae5_install_probe();
    if(pc){
        pthread_t t; pc(&t, 0, wifi_fix_thread, 0);
        /* 观测钩子默认关闭：只有存在 tmp/ae5.hooks 时才挂，避免影响开机 */
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.hooks", O_RDONLY, 0);
        if(fd >= 0){
            syscall(__NR_close, fd);
            pthread_t t2; pc(&t2, 0, vs_plugin_hook_thread, 0);
            lg("hooks: 观测钩子已启用（tmp/ae5.hooks 存在）\n");
        }
    }
}
static void mcu_cacheflush(unsigned long a, unsigned long b){
    syscall(0x0f0002 /* __ARM_NR_cacheflush */, (void*)a, (void*)b, 0);
}
/* 直接写模块内部结构：mod:<偏移>=<int>  →  *(int*)(module + off) = v
 * getter 都是从 this+偏移 拷出来的，所以改内存比打补丁更轻、可逆。 */
static void mcu_mem_write(int off, int val){
    void* mod = mcu_module();
    if(!mod){ lg("mod: no module\n"); return; }
    if(off < 0 || off > 0x2000){ lg("mod: bad off %d\n", off); return; }
    *(int*)((char*)mod + off) = val;
    lg("mod +%d = %d (mod=%p)\n", off, val, mod);
}
/* 多字补丁：patchv:<mangled>=v0,v1,v2,v3 —— 用于 sret 且返回多个字的函数
 * 每个值限 0..255（movs r2,#imm8 ; str r2,[r0,#4k]）。 */
static void mcu_patch_multi(const char* sym, const int* vals, int n){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    if(!fn){ lg("patchv: no sym %s\n", sym); return; }
    if(n <= 0 || n > 4) return;
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    int rc = mcu_patch_page(addr);
    unsigned char* p = (unsigned char*)addr;
    int off = 0;
    for(int k = 0; k < n; k++){
        unsigned short c0 = (unsigned short)(0x2200u | (vals[k] & 0xFFu));
        unsigned short c1 = (unsigned short)(0x6000u | ((k & 0x1F) << 6) | 2u);
        p[off++] = (unsigned char)(c0 & 0xFF); p[off++] = (unsigned char)(c0 >> 8);
        p[off++] = (unsigned char)(c1 & 0xFF); p[off++] = (unsigned char)(c1 >> 8);
    }
    p[off++] = 0x70; p[off++] = 0x47;   /* bx lr */
    mcu_cacheflush(addr, addr + (unsigned long)off);
    lg("patchv %s @%p n=%d (mprotect=%d)\n", sym, (void*)addr, n, rc);
}
static void mcu_patch_int(const char* sym, int v){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    if(!fn){ lg("patch: no sym %s\n", sym); return; }
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    int rc = mcu_patch_page(addr);
    unsigned char* p = (unsigned char*)addr;
    unsigned short c0 = (unsigned short)(0x2000u | (v & 0xFFu));   /* movs r0,#imm8 */
    unsigned short c1 = 0x4770;                                    /* bx lr */
    p[0] = (unsigned char)(c0 & 0xFF); p[1] = (unsigned char)(c0 >> 8);
    p[2] = (unsigned char)(c1 & 0xFF); p[3] = (unsigned char)(c1 >> 8);
    mcu_cacheflush(addr, addr + 4);
    lg("patched %s @%p -> %d (mprotect=%d)\n", sym, (void*)addr, v, rc);
}
static void mcu_patch_sret2(const char* sym, int a, int b){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    if(!fn){ lg("patchs: no sym %s\n", sym); return; }
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    int rc = mcu_patch_page(addr);
    unsigned char* p = (unsigned char*)addr;
    /* movs r2,#a ; str r2,[r0] ; movs r2,#b ; str r2,[r0,#4] ; bx lr */
    unsigned short c[5];
    c[0] = (unsigned short)(0x2200u | (a & 0xFFu));   /* movs r2,#a */
    c[1] = 0x6002;                                     /* str r2,[r0] */
    c[2] = (unsigned short)(0x2200u | (b & 0xFFu));   /* movs r2,#b */
    c[3] = 0x6042;                                     /* str r2,[r0,#4] */
    c[4] = 0x4770;                                     /* bx lr */
    for(int i = 0; i < 5; i++){
        p[i*2] = (unsigned char)(c[i] & 0xFF);
        p[i*2+1] = (unsigned char)(c[i] >> 8);
    }
    mcu_cacheflush(addr, addr + 10);
    lg("patcheds %s @%p -> (%d,%d) (mprotect=%d)\n", sym, (void*)addr, a, b, rc);
}
static void mcu_ret(const char* sym){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    void* mod = mcu_module();
    if(!fn || !mod){ lg("ret: missing %s mod=%p fn=%p\n", sym, mod, fn); return; }
    typedef int (*fn_t)(void*);
    int v = ((fn_t)fn)(mod);
    lg("ret %s = %d\n", sym, v);
}
static void mcu_call_int(const char* sym, int v){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    void* mod = mcu_module();
    if(!fn || !mod){ lg("mcu mi: missing %s mod=%p fn=%p\n", sym, mod, fn); return; }
    typedef void (*fn_t)(void*, int);
    ((fn_t)fn)(mod, v);
    lg("mcu mi %s=%d\n", sym, v);
}
static void mcu_call_vec(const char* sym, const char* hex){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    void* mod = mcu_module();
    if(!fn || !mod){ lg("mcu mv: missing %s mod=%p fn=%p\n", sym, mod, fn); return; }
    size_t hl = strlen(hex);
    size_t n = hl / 2;
    if(n == 0 || n > 64) return;
    unsigned char* buf = (unsigned char*)malloc(n);
    if(!buf) return;
    for(size_t i=0;i<n;i++){
        int hi = hexval(hex[i*2]), lo = hexval(hex[i*2+1]);
        if(hi < 0 || lo < 0){ free(buf); return; }
        buf[i] = (unsigned char)((hi<<4)|lo);
    }
    struct { unsigned char* b; unsigned char* e; unsigned char* c; } v;
    v.b = buf; v.e = buf + n; v.c = buf + n;
    typedef void (*fn_t)(void*, void*);
    ((fn_t)fn)(mod, &v);
    free(buf);
    lg("mcu mv %s len=%u\n", sym, (unsigned)n);
}
/* 按类名找控件并调用：wcallc:<ClassName>|<mangled>=<int> */
static void* find_widget_class(const char* want){
    typedef void (*allw_t)(void*);
    allw_t all = (allw_t)qsym("_ZN12QApplication10allWidgetsEv");
    if(!all){ lg("wcallc: no allWidgets\n"); return 0; }
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    all(ql);
    void* d = *(void**)ql;
    if(!d) return 0;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    for(int i = 0; i < n && i < 2000; i++){
        void* c = arr[i];
        if(!c) continue;
        const char* nm = class_of(c);
        if(nm && strcmp(nm, want) == 0) return c;
    }
    return 0;
}
static void wcallc(const char* cls, const char* sym, int v){
    void* w = find_widget_class(cls);
    if(!w){ lg("wcallc: no widget %s\n", cls); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("wcallc: no sym %s\n", sym); return; }
    typedef void (*fn_t)(void*, int);
    ((fn_t)fn)(w, v);
    lg("wcallc %s %s(%d) w=%p\n", cls, sym, v, w);
}
/* 直接在仪表 widget 上调用方法（绕过 MCU 状态机的验证手段）
 *   wcall:<mangled>=<int>         →  fn(dashWidget, int)
 *   wcall2:<mangled>=<a>,<b>      →  fn(dashWidget, a, b)
 * 用途：确认 BaseWidget::update_odo/update_fuel/update_TRIP1… 对应的界面字段。 */
static void* find_dash_widget(){
    /* 1) 优先 activeWindow 里的 BaseWidget —— 这是屏幕上真正活着的那一个 */
    typedef void* (*aw_t)();
    aw_t aw = (aw_t)qsym("_ZN12QApplication12activeWindowEv");
    void* top = aw ? aw() : 0;
    if(top){
        void* w = find_base_child(top, 0);
        if(w){ lg("dash: activeWindow %p -> %p\n", top, w); return w; }
    }
    typedef void (*allw_t)(void*);
    allw_t all = (allw_t)qsym("_ZN12QApplication10allWidgetsEv");
    if(all){
        unsigned char ql[16]; memset(ql, 0, sizeof ql);
        all(ql);
        void* d = *(void**)ql;
        if(d){
            struct QListD* ld = (struct QListD*)d;
            int n = ld->end - ld->begin;
            void** arr = qarr(d);
            for(int i = 0; i < n && i < 2000; i++){
                void* c = arr[i];
                if(!c) continue;
                const char* nm = class_of(c);
                /* 真正的 BaseWidget（initCfmotoRide 的 this）可能是普通 Widget 类名，
                 * 用 metaobject 链判断更可靠；DashClustorView 是外层 activity 包装。 */
                /* 精确定位：BaseWidget 且 +0x54 存的就是我们的模块指针 */
                if(is_basewidget_obj(c)){
                    unsigned mp = *(unsigned*)((char*)c + 0x54);
                    void* mod = mcu_module();
                    if(mod && mp == (unsigned)mod){ lg("dash: pick %p (module match)\n", c); return c; }
                }
            }
        }
    }
    if(g_nbw){
        for(int i = 0; i < g_nbw; i++) if(is_basewidget_obj(g_bw[i])) return g_bw[i];
    }
    return 0;
}
/* 把方法调用投递到 GUI 线程：invoke:<方法名>=<seq>
 * Qt widget 不能在别的线程直接调方法（会崩），必须走 QueuedConnection。 */
typedef struct { const char* n; const void* d; } QGA;
/* 仪表平时静止不重绘，而进 EasyConnect 的请求是在 GUI 线程的 paintEvent 钩子里消费的。
   后端写 ecgo 后由 fb 采样线程向 Qt 主线程投递一次 queued update()，立即触发一次 paint，
   不用等仪表时钟分钟跳变才进投屏界面。 */
static void ec_wake_gui(void){
    void* w = g_paint_widget;
    if(!w) return;
    typedef int (*im_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    static im_t f = 0;
    if(!f) f = (im_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f) return;
    QGA e; e.n = 0; e.d = 0;
    int rc = f(w, "update", 2, e, e, e, e, e, e, e, e, e, e, e);  /* 2 = Qt::QueuedConnection */
    static int n = 0;
    if(n < 5){ n++; lg("ECWAKE update rc=%d w=%p\n", rc, w); }
}
/* 写仪表 widget 内部字节：wmod:<偏移>=<值>（0..255） */
/* 列出所有 DashClustorView 实例及其关键字段：dashlist:<seq> */
static void dash_list(void){
    typedef void (*allw_t)(void*);
    allw_t all = (allw_t)qsym("_ZN12QApplication10allWidgetsEv");
    if(!all){ lg("dashlist: no allWidgets\n"); return; }
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    all(ql);
    void* d = *(void**)ql;
    if(!d){ lg("dashlist: empty\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    int k = 0;
    for(int i = 0; i < n && i < 2000; i++){
        void* c = arr[i];
        if(!c) continue;
        const char* nm = class_of(c);
        if(!nm) continue;
        int isbw = is_basewidget_obj(c);
        if(strcmp(nm, "DashClustorView") != 0 && !isbw) continue;
        unsigned mod = *(unsigned*)((char*)c + 0x54);
        unsigned char b = *(unsigned char*)((char*)c + 0x1a1);
        lg("dashlist[%d] %p class=%s bw=%d module=0x%x byte1a1=0x%02x\n", k++, c, nm, isbw, mod, b);
    }
    lg("dashlist: done count=%d\n", k);
}
/* 读仪表 widget 内部一个 int：wread:<偏移> */
static void widget_mem_read(int off){
    void* w = find_dash_widget();
    if(!w){ lg("wread: no dash widget\n"); return; }
    if(off < 0 || off > 0x800){ lg("wread: bad off %d\n", off); return; }
    int v = *(int*)((char*)w + off);
    lg("wread +%d = 0x%x (%d) w=%p\n", off, (unsigned)v, v, w);
}
/* 对 widget 某个偏移里存的对象投递方法：invokeobj:<偏移>:<方法名> */
static void invoke_on(void* obj, const char* method){
    if(!obj){ lg("invoke_on: null obj\n"); return; }
    typedef int (*fn_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    fn_t f = (fn_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f){ lg("invoke_on: symbol missing\n"); return; }
    QGA e; e.n = 0; e.d = 0;
    int rc = f(obj, method, 1, e, e, e, e, e, e, e, e, e, e, e);
    lg("invoke_on %s -> %p (queued) rc=%d\n", method, obj, rc);
}
static void invoke_at_offset(int off, const char* method){
    void* w = find_dash_widget();
    if(!w){ lg("invokeobj: no dash\n"); return; }
    void* obj = *(void**)((char*)w + off);
    if(!obj){ lg("invokeobj: +%d is null\n", off); return; }
    invoke_on(obj, method);
}
/* 读 widget 偏移处对象的 geometry：ogeo:<偏移> */
/* 在 d_ptr 里找 QRect：宽高匹配 given w/h 时打印偏移 */
static void obj_geo_find(int off, int wantw, int wanth){
    void* w = find_dash_widget();
    if(!w){ lg("ogeo: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("ogeo: +%d null\n", off); return; }
    void* dp = *(void**)obj;
    if(!dp){ lg("ogeo: no d_ptr\n"); return; }
    for(int i = 4; i < 120; i++){
        int* q = (int*)((char*)dp + i*4);
        if(q[2] == wantw && q[3] == wanth){
            lg("ogeo +%d obj=%p d=%p rect@+%d x=%d y=%d w=%d h=%d\n",
               off, obj, dp, i*4, q[0], q[1], q[2], q[3]);
        }
    }
}
/* 扫 QWidgetPrivate 里的 QRect 候选：ogeo:<偏移>（0 = dash 自身） */
static void obj_geometry(int off){
    void* w = find_dash_widget();
    if(!w){ lg("ogeo: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("ogeo: +%d null\n", off); return; }
    void* dp = *(void**)obj;
    if(!dp){ lg("ogeo: no d_ptr\n"); return; }
    lg("ogeo +%d obj=%p d=%p\n", off, obj, dp);
    for(int i = 6; i < 40; i++){
        int* q = (int*)((char*)dp + i*4);
        int x = q[0], y = q[1], ww = q[2], hh = q[3];
        if(ww > 8 && ww <= 4096 && hh > 8 && hh <= 4096 && x >= -4096 && x <= 4096 && y >= -4096 && y <= 4096){
            lg("  crect? off=+%d  x=%d y=%d w=%d h=%d\n", i*4, x, y, ww, hh);
        }
    }
}

/* 直接对 widget 偏移处的对象调 QWidget::resize(w,h)：oresize:<偏移>=<w>,<h> */
static void obj_resize(int off, int ww, int hh){
    void* w = find_dash_widget();
    if(!w){ lg("oresize: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("oresize: +%d null\n", off); return; }
    void* fn = qsym("_ZN7QWidget6resizeEii");
    if(!fn){ lg("oresize: no symbol\n"); return; }
    typedef void (*fn_t)(void*, int, int);
    lg("oresize %dx%d on %p\n", ww, hh, obj);
    ((fn_t)fn)(obj, ww, hh);
    lg("oresize done\n");
}
/* 列出 widget 偏移处对象的子控件：childlist:<偏移> */
static void obj_children(int off){
    void* w = find_dash_widget();
    if(!w){ lg("childlist: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("childlist: +%d null\n", off); return; }
    void* d_ptr = *(void**)obj;
    if(!d_ptr){ lg("childlist: no d_ptr\n"); return; }
    void* d = *(void**)((char*)d_ptr + 12);
    if(!d){ lg("childlist: no children\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    lg("childlist +%d obj=%p n=%d\n", off, obj, n);
    void** arr = qarr(d);
    for(int i = 0; i < n && i < 60; i++){
        void* c = arr[i];
        const char* nm = c ? class_of(c) : 0;
        lg("  child[%d] %p %s\n", i, c, nm ? nm : "?");
    }
}
/* 写 widget 偏移处对象的字节：owmod:<对象偏移>:<字段偏移>=<值> */
static void obj_byte_write(int off, int field, int val){
    void* w = find_dash_widget();
    if(!w){ lg("owmod: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("owmod: +%d null\n", off); return; }
    *(unsigned char*)((char*)obj + field) = (unsigned char)(val & 0xFF);
    lg("owmod obj+%d = %d (%p)\n", field, val, obj);
}
/* 对 widget 偏移处的对象里的子对象投递方法：oinvoke:<objoff>:<fieldoff>:<method> */
static void invoke_child(int off, int field, const char* method){
    void* w = find_dash_widget();
    if(!w){ lg("oinvoke: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("oinvoke: +%d null\n", off); return; }
    void* child = *(void**)((char*)obj + field);
    if(!child){ lg("oinvoke: +%d+%d null\n", off, field); return; }
    invoke_on(child, method);
}
/* 打印对象虚表：ovt:<对象偏移> */
static void obj_vtable(int off){
    void* w = find_dash_widget();
    if(!w){ lg("ovt: no dash\n"); return; }
    void* obj = off ? *(void**)((char*)w + off) : w;
    if(!obj){ lg("ovt: +%d null\n", off); return; }
    void** vt = *(void***)obj;
    lg("ovt +%d obj=%p vt=%p class=%s\n", off, obj, (void*)vt, class_of(obj) ? class_of(obj) : "?");
    for(int i = 0; i < 40; i++){
        void* fn = vt[i];
        Dl_info di;
        if(fn && dladdr(fn, &di) && di.dli_sname){
            lg("  vt[%d] %p %s+0x%lx\n", i, fn, di.dli_sname, (unsigned long)fn - (unsigned long)di.dli_saddr);
        } else {
            lg("  vt[%d] %p ?\n", i, fn);
        }
    }
}
/* 取 DashTheme01 单例并对它调方法：themem:<方法mangled> */
static void* theme_instance(void){
    void* w = find_dash_widget();
    if(!w){ lg("theme: no dash\n"); return 0; }
    void* g = act_sym("_ZN11DashTheme0111getInstanceEP7QWidget");
    if(!g) g = qsym("_ZN11DashTheme0111getInstanceEP7QWidget");
    if(!g){ lg("theme: no getInstance\n"); return 0; }
    typedef void* (*gi_t)(void*);
    void* t = ((gi_t)g)(w);
    return t;
}
static void theme_call(const char* sym){
    void* t = theme_instance();
    if(!t){ lg("themem: no instance\n"); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("themem: no sym %s\n", sym); return; }
    typedef void (*fn_t)(void*);
    lg("themem %s on %p\n", sym, t);
    ((fn_t)fn)(t);
    lg("themem %s done\n", sym);
}
/* 对 DashTheme01 单例调带 int 参数的方法：thememi:<mangled>=<int> */
/* 对主题实例排队投递带 int 参数的方法：tinvokei:<方法名>=<int> */
static void theme_invoke_int(const char* method, int v){
    void* t = theme_instance();
    if(!t){ lg("tinvokei: no theme\n"); return; }
    typedef int (*fn_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    fn_t f = (fn_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f){ lg("tinvokei: symbol missing\n"); return; }
    int val = v;
    QGA e; e.n = 0; e.d = 0;
    QGA a0; a0.n = "int"; a0.d = &val;
    int rc = f(t, method, 1, e, a0, e, e, e, e, e, e, e, e, e);
    lg("tinvokei %s(%d) on %p rc=%d\n", method, v, t, rc);
}
/* 对主题实例排队投递无参方法：tinvoke:<方法名> */
static void theme_invoke_noarg(const char* method){
    void* t = theme_instance();
    if(!t){ lg("tinvoke: no theme\n"); return; }
    typedef int (*fn_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    fn_t f = (fn_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f){ lg("tinvoke: symbol missing\n"); return; }
    QGA e; e.n = 0; e.d = 0;
    int rc = f(t, method, 1, e, e, e, e, e, e, e, e, e, e, e);
    lg("tinvoke %s on %p rc=%d\n", method, t, rc);
}
static void theme_call_int(const char* sym, int v){
    void* t = theme_instance();
    if(!t){ lg("thememi: no instance\n"); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("thememi: no sym %s\n", sym); return; }
    typedef void (*fn_t)(void*, int);
    lg("thememi %s(%d) on %p\n", sym, v, t);
    ((fn_t)fn)(t, v);
    lg("thememi done\n");
}
/* 隐藏主题里某个 QGraphicsItem：pghide:<主题内偏移>（item 指针在 theme+off，QGraphicsItem 在 item+8） */
static void theme_item_visible(int off, int visible){
    void* t = theme_instance();
    if(!t){ lg("pghide: no theme\n"); return; }
    void* item = *(void**)((char*)t + off);
    if(!item){ lg("pghide: +%d null\n", off); return; }
    void* fn = qsym("_ZN13QGraphicsItem10setVisibleEb");
    if(!fn){ lg("pghide: no symbol\n"); return; }
    typedef void (*fn_t)(void*, bool);
    lg("pghide item+%d = %p -> visible=%d\n", off, item, visible);
    ((fn_t)fn)((char*)item + 8, visible != 0);
    lg("pghide done\n");
}
/* 按类名找控件并调用方法：fcall:<类名>|<mangled>[:<int>] */
static void* find_widget_by_class(const char* want){
    typedef void (*allw_t)(void*);
    allw_t all = (allw_t)qsym("_ZN12QApplication10allWidgetsEv");
    if(!all) return 0;
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    all(ql);
    void* d = *(void**)ql;
    if(!d) return 0;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    for(int i = 0; i < n && i < 3000; i++){
        void* c = arr[i];
        if(!c) continue;
        const char* nm = class_of(c);
        if(nm && strcmp(nm, want) == 0) return c;
    }
    return 0;
}
static void fcall(const char* spec, int hasArg, int arg){
    char buf[256];
    strncpy(buf, spec, sizeof(buf) - 1); buf[sizeof(buf)-1] = 0;
    char* bar = strchr(buf, '|');
    if(!bar){ lg("fcall: need class|sym\n"); return; }
    *bar = 0;
    const char* cls = buf;
    const char* sym = bar + 1;
    void* w = find_widget_by_class(cls);
    if(!w){ lg("fcall: no widget %s\n", cls); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("fcall: no sym %s\n", sym); return; }
    if(hasArg){
        typedef void (*fn_t)(void*, int);
        lg("fcall %s %s(%d) on %p\n", cls, sym, arg, w);
        ((fn_t)fn)(w, arg);
    } else {
        typedef void (*fn_t)(void*);
        lg("fcall %s %s() on %p\n", cls, sym, w);
        ((fn_t)fn)(w);
    }
    lg("fcall done\n");
}
/* 显示/隐藏 DrawSportMode（主题 +0x68c 处的 QSharedPointer）：sport:<0|1> */
static void theme_sport_visible(int vis){
    void* t = theme_instance();
    if(!t){ lg("sport: no theme\n"); return; }
    void* item = *(void**)((char*)t + 0x68c);
    lg("sport: item=%p vis=%d\n", item, vis);
    if(!item){ lg("sport: null item\n"); return; }
    void* fn = qsym("_ZN13QGraphicsItem10setVisibleEb");
    if(!fn){ lg("sport: no symbol\n"); return; }
    typedef void (*fn_t)(void*, bool);
    ((fn_t)fn)(item, vis != 0);
    ((fn_t)fn)((char*)item + 8, vis != 0);
    lg("sport: setVisible(%d) done\n", vis);
}
/* 打印主题内存：tmem:<起始偏移> 输出 8 个字 */
static void theme_mem(int off){
    void* t = theme_instance();
    if(!t){ lg("tmem: no theme\n"); return; }
    lg("tmem base=%p off=0x%x\n", t, off);
    for(int i = 0; i < 8; i++){
        unsigned v = *(unsigned*)((char*)t + off + i*4);
        lg("  +0x%x = 0x%08x\n", off + i*4, v);
    }
}
/* 读 MCU 模块内存：mread:<偏移> 输出 4 个字（看 cfride @0x1438 等） */
static void module_mem(int off){
    void* m = mcu_module();
    if(!m){ lg("mread: no module\n"); return; }
    lg("mread base=%p off=0x%x\n", m, off);
    for(int i = 0; i < 4; i++){
        unsigned v = *(unsigned*)((char*)m + off + i*4);
        lg("  m+0x%x = 0x%08x\n", off + i*4, v);
    }
}
/* 打印各模块加载基址：libbase: */
static void log_lib_bases(void){
    const char* syms[] = {
        "_ZN11DashTheme0111getInstanceEP7QWidget",
        "_ZN13platformtheme12PgearUiSheetEv",
        "_ZN13DrawSportMode4paintEP8QPainterPK24QStyleOptionGraphicsItemP7QWidget",
        "_ZN10BaseWidget14initCfmotoRideEv",
        "_ZN12MCUCOMModule17mcucom_get_cfrideEv",
        0
    };
    for(int i = 0; syms[i]; i++){
        void* fn = act_sym(syms[i]);
        if(!fn) fn = qsym(syms[i]);
        if(!fn){ lg("libbase: %s not found\n", syms[i]); continue; }
        Dl_info di;
        if(dladdr(fn, &di)) lg("libbase: %s fbase=%p saddr=%p name=%s\n", syms[i], di.dli_fbase, di.dli_saddr, di.dli_fname ? di.dli_fname : "?");
        else lg("libbase: %s no dladdr\n", syms[i]);
    }
}
/* 写主题对象的一个字节：thw:<偏移>=<值> */
static void theme_byte_write(int off, int val){
    void* t = theme_instance();
    if(!t){ lg("thw: no theme\n"); return; }
    *(unsigned char*)((char*)t + off) = (unsigned char)(val & 0xFF);
    lg("thw +0x%x = %d\n", off, val);
}
/* 在主题对象内存里查找某个值：tfind:<值> */
static void theme_find(unsigned val){
    void* t = theme_instance();
    if(!t){ lg("tfind: no theme\n"); return; }
    lg("tfind scanning theme=%p for 0x%x / 0x%x / 0x%x\n", t, val, val - 8, val + 8);
    int hits = 0;
    for(int off = 0; off < 0x3000; off += 4){
        unsigned v = *(unsigned*)((char*)t + off);
        if(v == val || v == val - 8 || v == val + 8){ lg("tfind 0x%x at theme+0x%x\n", v, off); hits++; }
    }
    lg("tfind done hits=%d\n", hits);
}
/* 按成员偏移显隐图元：spset:<成员偏移>=<0|1> */
static void theme_sp_visible(int off, int vis){
    void* t = theme_instance();
    if(!t){ lg("spset: no theme\n"); return; }
    void* wrapper = *(void**)((char*)t + off);
    if(!wrapper){ lg("spset: +0x%x null\n", off); return; }
    void* fn = qsym("_ZN13QGraphicsItem10setVisibleEb");
    if(!fn){ lg("spset: no symbol\n"); return; }
    typedef void (*fn_t)(void*, bool);
    ((fn_t)fn)((char*)wrapper + 8, vis != 0);
    lg("spset +0x%x wrapper=%p vis=%d\n", off, wrapper, vis);
}
/* 扫描主题成员，输出 偏移↔图片名 对照表：spmap */
static void theme_sp_map(void){
    void* t = theme_instance();
    if(!t){ lg("spmap: no theme\n"); return; }
    lg("spmap theme=%p\n", t);
    for(int off = 0x380; off < 0x700; off += 8){
        void* wrapper = *(void**)((char*)t + off);
        if(!wrapper) continue;
        const char* nm = item_name_lookup((char*)wrapper + 8);
        if(nm && strcmp(nm, "?") != 0) lg("spmap +0x%x = %p name=%s\n", off, wrapper, nm);
    }
    lg("spmap done\n");
}
/* 读取/设置图元位置：spinfo:<成员偏移> ; spmove:<成员偏移>=<x>,<y> */
/* 通过 setVisible 所在库的句柄查找其它 QGraphicsItem 符号 */
static void* qsym_qt(const char* name){
    static void* qh = 0;
    if(!qh){
        void* sv = qsym("_ZN13QGraphicsItem10setVisibleEb");
        if(!sv) sv = dlsym(RTLD_DEFAULT, "_ZN13QGraphicsItem10setVisibleEb");
        if(sv){
            Dl_info di;
            if(dladdr(sv, &di) && di.dli_fname) qh = dlopen(di.dli_fname, RTLD_NOW | RTLD_NOLOAD);
            lg("qsym_qt: base=%p file=%s handle=%p\n", di.dli_fbase, di.dli_fname ? di.dli_fname : "?", qh);
        }
    }
    void* p = qsym(name);
    if(p) return p;
    p = dlsym(RTLD_DEFAULT, name);
    if(p) return p;
    if(qh) p = dlsym(qh, name);
    return p;
}
static void* member_item(int off){
    void* t = theme_instance();
    if(!t) return 0;
    void* wrapper = *(void**)((char*)t + off);
    if(!wrapper) return 0;
    return (char*)wrapper + 8;
}
static void theme_sp_info(int off){
    void* item = member_item(off);
    if(!item){ lg("spinfo: +0x%x null\n", off); return; }
    lg("spinfo +0x%x item=%p\n", off, item);
}
static void theme_sp_move(int off, float x, float y){
    void* item = member_item(off);
    if(!item){ lg("spmove: +0x%x null\n", off); return; }
    void* fn = qsym_qt("_ZN13QGraphicsItem6setPosERK7QPointF");
    if(fn){
        float pt[2] = { x, y };
        typedef void (*fn_t)(void*, const void*);
        ((fn_t)fn)(item, pt);
        lg("spmove(QPointF) +0x%x -> (%.1f, %.1f)\n", off, x, y);
        return;
    }
    void* fx = qsym_qt("_ZN13QGraphicsItem4setXEf");
    if(fx){ typedef void (*fn_t)(void*, float); ((fn_t)fx)(item, x); lg("spmove(setX) +0x%x -> %.1f\n", off, x); return; }
    lg("spmove: no symbol\n");
}
/* 图元缩放：spscale:<成员偏移>=<比例> */
static void theme_sp_scale(int off, float s){
    void* item = member_item(off);
    if(!item){ lg("spscale: +0x%x null\n", off); return; }
    void* fn = qsym_qt("_ZN13QGraphicsItem8setScaleEf");
    if(!fn){ lg("spscale: no symbol\n"); return; }
    typedef void (*fn_t)(void*, float);
    ((fn_t)fn)(item, s);
    lg("spscale +0x%x -> %.2f\n", off, s);
}
/* 对 DrawSportMode（主题 +0x688）调用 setMode：sportmode:<int> */
static void sport_set_mode(int v){
    void* t = theme_instance();
    if(!t) return;
    void* obj = *(void**)((char*)t + 0x688);
    if(!obj){ lg("sportmode: null\n"); return; }
    void* fn = qsym("_ZN13DrawSportMode7setModeEi");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN13DrawSportMode7setModeEi");
    if(!fn){ lg("sportmode: no symbol obj=%p\n", obj); return; }
    typedef void (*fn_t)(void*, int);
    ((fn_t)fn)(obj, v);
    lg("sportmode %d on %p\n", v, obj);
}
/* 诊断：截获固件自己调用 DrawSportMode::drawInsEleConsumption(int)，
 * 只在数值变化时记一行（对象地址 + 数值），用来确认到底是谁在驱动功率条。 */
extern "C" void iec_hook(void* self, int v) asm("_ZN13DrawSportMode21drawInsEleConsumptionEi");
static volatile int g_ele_ovr_on = 0;   /* 1 = 用模拟器给的功率值覆盖 MCU 原始值 */
static volatile int g_ele_ovr_v = 0;    /* 覆盖值（单位 0.1，0 = 虚线） */
static void* g_iec_obj = 0;             /* 固件真正在画的那个 DrawSportMode 实例 */
extern "C" void iec_hook(void* self, int v){
    static void* real = 0;
    static void* lastobj = 0;
    static int lastv = 0x7fffffff;
    if(self) g_iec_obj = self;
    if(!real){ real = act_sym("_ZN13DrawSportMode21drawInsEleConsumptionEi"); lg("iecreal=%p\n", real); }
    if(g_ele_ovr_on) v = g_ele_ovr_v;
    if(real && !(self == lastobj && v == lastv)){
        lastobj = self; lastv = v;
        lg("iec obj=%p v=%d\n", self, v);
    }
    if(real){ typedef void (*f_t)(void*, int); ((f_t)real)(self, v); }
}
/* 右侧功率条（DrawSportMode 的瞬时电耗图）：spel:<千分数>
 * 固件自己的生产者推出来的值是 -2xxxxx（贴着底部），所以把绘制入口
 * drawInsEleConsumption 的输入换成模拟器给的功率值，图仍然由固件自己画。
 * 0 = 虚线（无功率输出），正 = 功率输出（往上），负 = 动能回收（往下）。 */
static void sport_ele(double d){
    static double last = -1e9;
    void* t = theme_instance();
    if(!t){ lg("spel: no theme\n"); return; }
    void* obj = *(void**)((char*)t + 0x688);
    if(!obj){ lg("spel: sport obj null\n"); return; }
    void* dw = act_sym("_ZN13DrawSportMode21drawInsEleConsumptionEi");
    if(!dw) dw = qsym("_ZN13DrawSportMode21drawInsEleConsumptionEi");
    if(!dw){ lg("spel: no draw sym\n"); return; }
    typedef void (*dw_t)(void*, int);
    int v = (int)(d * 10.0 + (d >= 0 ? 0.5 : -0.5));
    g_ele_ovr_v = v;
    g_ele_ovr_on = 1;
    if(d == last) return;              /* 只在数值变化时重绘，避免 10Hz 刷 pixmap */
    last = d;
    ((dw_t)dw)(obj, v);
    lg("spel d=%.1f v=%d obj=%p\n", d, v, obj);
}
/* 实车链路：直接顶替主题层入口 DashTheme01::updateDashViewInsEleConsumption(int)。
 * 这条是固件「瞬时电耗」信号（MCUCOM_SIGNAL_INSTANT_ELEC_CONSUME）接进来的槽，
 * 它把 e 解成 d=e-30000，再 updateEleConsumption(d) 写数字、slot 读回×10 画条。
 * 我们只把「MCU 报上来的 e」换成模拟值，后面的解码/文案/绘制全由固件自己跑。 */
static volatile int g_ele_e_on = 0;
static volatile int g_ele_e_v = 30000;
static void* g_ele_theme = 0;
static volatile int g_uec_on = 0;      /* 1 = 顶替瞬时电耗数值（唯一收口点） */
static volatile double g_uec_d = 0.0;  /* 顶替值：条高 = 10 × 该数 */
extern "C" void dvie_hook(void* self, int e) asm("_ZN11DashTheme0131updateDashViewInsEleConsumptionEi");
extern "C" void dvie_hook(void* self, int e){
    static void* real = 0;
    static int laste = 0x7fffffff;
    if(self) g_ele_theme = self;
    if(!real) real = act_sym("_ZN11DashTheme0131updateDashViewInsEleConsumptionEi");
    if(g_ele_e_on) e = g_ele_e_v;
    if(e != laste){ lg("dvie e=%d\n", e); laste = e; }
    if(real){ typedef void (*f_t)(void*, int); ((f_t)real)(self, e); }
}
/* 探针：谁在写这个瞬时电耗数字 */
extern "C" void uec_hook(void* self, double d) asm("_ZN13DrawSportMode20updateEleConsumptionEd");
extern "C" void uec_hook(void* self, double d){
    static void* real = 0;
    static double last = -1e18;
    if(!real) real = act_sym("_ZN13DrawSportMode20updateEleConsumptionEd");
    if(g_uec_on) d = g_uec_d;
    if(d != last){ lg("uec d=%.1f obj=%p ret=%p ovr=%d\n", d, self, __builtin_return_address(0), (int)g_uec_on); last = d; }
    if(real){ typedef void (*f_t)(void*, double); ((f_t)real)(self, d); }
}
/* ele:<数值> —— 模拟计量模块报上来的瞬时电耗数字
 * 收口点选 DrawSportMode::updateEleConsumption(double)：固件里所有生产者
 * （MCU 信号槽、主题内部换算）都经 PLT 调它，覆盖这里等于「让 MCU 报这个数」，
 * 之后写数字、slot 读回 ×10、drawInsEleConsumption 画条全由固件自己完成。 */
static void sport_ele_real(double d){
    g_ele_ovr_on = 0;
    g_uec_d = d;
    g_uec_on = 1;
    lg("ele d=%.0f set\n", d);
}
/* 把 DrawSportMode 加入场景：sportadd */static void sport_add_to_scene(void){
    void* t = theme_instance();
    if(!t){ lg("sportadd: no theme\n"); return; }
    void* scene = *(void**)((char*)t + 0x1e4);
    void* obj = *(void**)((char*)t + 0x688);
    lg("sportadd scene=%p obj=%p\n", scene, obj);
    if(!scene || !obj) return;
    void* fn = qsym("_ZN14QGraphicsScene7addItemEP13QGraphicsItem");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN14QGraphicsScene7addItemEP13QGraphicsItem");
    if(!fn){ lg("sportadd: no symbol\n"); return; }
    typedef void (*fn_t)(void*, void*);
    ((fn_t)fn)(scene, (char*)obj + 8);
    lg("sportadd done\n");
}
/* 一键切换仪表模式：dashmode:1=骑行界面 / 0=停车界面
 * 全部走宿主侧 shim（不改固件），效果由固件真实渲染。 */
/* 只允许固件自己渲染：这里不再手工摆任何图元。
 * 真正的切换走 firmware_apply_layout()（GUI 线程调用固件自己的布局函数）。 */
static void apply_dash_mode(int ride){
    lg("dashmode: item-compose DISABLED (firmware-render only), ride=%d\n", ride);
}
/* 调用 mcucom_rx_ride_info_update(a,b,c,buf,len)：rideinfo:<a>,<b>,<c>,<hex> */
static void call_ride_info(int a, int b, int c, const char* hex){
    void* mod = mcu_module();
    if(!mod){ lg("rideinfo: no module\n"); return; }
    unsigned char buf[64]; int n = 0;
    const char* p = hex;
    while(p[0] && p[1] && n < (int)sizeof(buf)){
        auto hv = [](char ch)->int{ if(ch>='0'&&ch<='9') return ch-'0'; if(ch>='a'&&ch<='f') return ch-'a'+10; if(ch>='A'&&ch<='F') return ch-'A'+10; return 0; };
        buf[n++] = (unsigned char)((hv(p[0])<<4) | hv(p[1]));
        p += 2;
    }
    void* fn = dlsym(RTLD_DEFAULT, "_ZN12MCUCOMModule26mcucom_rx_ride_info_updateEhhhPht");
    if(!fn){ lg("rideinfo: no symbol\n"); return; }
    typedef void (*fn_t)(void*, int, int, int, void*, int);
    ((fn_t)fn)(mod, a, b, c, buf, n);
    lg("rideinfo a=%d b=%d c=%d len=%d\n", a, b, c, n);
}
/* 调 INFOobj_show(DashGearInfo)：infoobj:<值>  —— 值 2..5 对应四种档位布局 */
static void call_infoobj(int v){
    void* t = theme_instance();
    if(!t){ lg("infoobj: no theme\n"); return; }
    void* fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN13platformtheme12INFOobj_showE12DashGearInfo");
    if(!fn){ lg("infoobj: no symbol\n"); return; }
    typedef void (*fn_t)(void*, int);
    ((fn_t)fn)(t, v);
    lg("infoobj %d done\n", v);
}
/* 在 GUI 线程执行任意函数：把槽入口改成跳板，跳板内调用目标函数并写完成标记
 * 跳板指令（Thumb，LDR literal 的 imm8 按 4 缩放）：
 *   @0  push {r4,lr}
 *   @2  ldr  r0,[pc,#12]   -> @16 (theme)
 *   @4  ldr  r3,[pc,#12]   -> @20 (fn)
 *   @6  movs r1,#arg
 *   @8  blx  r3
 *   @10 ldr  r3,[pc,#12]   -> @24 (marker)
 *   @12 blx  r3
 *   @14 pop  {r4,pc}
 *   @16 .word theme / @20 .word fn / @24 .word marker
 */
static void* g_stub_page = 0;
static int   g_hook_patched = 0;
static int   g_hook_busy = 0;
static int   g_stub_done = 0;
static int   g_hook_ticks = 0;
static int   g_hook_gear = -1;
static unsigned long g_hook_addr = 0;
static unsigned g_hook_saved[3] = {0,0,0};
static char g_hook_slot[192] = {0};
static char g_last_gui_cmd[256] = {0};
extern "C" void ae5_stub_done(void){ g_stub_done = 1; lg("guihook stub done\n"); }
/* 在 GUI 线程装载骑行卡片：先按 vtable 扫描主题成员找到真正的 DrawSportMode */
/* 只调用固件自己的刷新函数（不再手工加入场景/设显隐/设坐标）：
 *   DashTheme01::updateDashViewInsEleConsumption(int)
 *   platformtheme::DASHobj_showInit(bool)
 * 由跳板在 GUI 线程执行。 */
/* 只调用固件自己的刷新函数（固件负责绘制）：
 *   BaseWidget::update_speed_data(int) / update_gear_data(int)
 * 由跳板在 GUI 线程执行；arg 作为车速/档位值。 */
/* 只调用固件自己的场景切换函数（固件负责绘制）：
 *   platformtheme::Animation_Setinit(SenceEnum=arg)
 *   platformtheme::COMMobj/DASHobj_showInit(true)
 * 由跳板在 GUI 线程执行。 */
static void vs_connect(void);
extern "C" void ae5_vs_gui(void* theme, int arg);
extern "C" void ae5_gui_gear(void* theme, int arg);
extern "C" void ae5_gui_stand(void* theme, int arg);
static void* find_dash_widget(void);
extern "C" void ae5_gui_ride(void* theme, int arg){
    if(!theme){ lg("gui_ride: no theme\n"); return; }
    void* si = act_sym("_ZN13platformtheme17Animation_SetinitE9SenceEnum");
    if(!si) si = dlsym(RTLD_DEFAULT, "_ZN13platformtheme17Animation_SetinitE9SenceEnum");
    void* di = act_sym("_ZN13platformtheme16DASHobj_showInitEb");
    if(!di) di = dlsym(RTLD_DEFAULT, "_ZN13platformtheme16DASHobj_showInitEb");
    lg("gui_ride: setinit=%p dashobj=%p sence=%d\n", si, di, arg);
    if(si){ ((void(*)(void*, int))si)(theme, arg); lg("gui_ride: Animation_Setinit(%d) done\n", arg); }
    if(di){ ((void(*)(void*, int))di)(theme, 1); lg("gui_ride: DASHobj_showInit(1) done\n"); }
}
/* 旧实现已移除（vtable 扫描版见下） */

static void* build_gui_stub(void* theme, void* fn, int arg){
    if(g_stub_page) return g_stub_page;
    void* page = (void*)syscall(__NR_mmap2, 0, 4096, 7 /*RWX*/, 0x22 /*PRIVATE|ANON*/, -1, 0);
    if((long)page < 0 && (long)page > -4096){ lg("guihook: mmap2 failed %ld\n", (long)page); return 0; }
    unsigned short* w = (unsigned short*)page;
    w[0] = 0xB510;                                    /* push {r4,lr} */
    w[1] = 0x4803;                                    /* ldr r0,[pc,#12] -> @16 */
    w[2] = 0x4B03;                                    /* ldr r3,[pc,#12] -> @20 */
    w[3] = (unsigned short)(0x2100 | (arg & 0xFF));  /* movs r1,#arg */
    w[4] = 0x4798;                                    /* blx r3 */
    w[5] = 0x4B03;                                    /* ldr r3,[pc,#12] -> @24 */
    w[6] = 0x4798;                                    /* blx r3 (marker) */
    w[7] = 0xBD10;                                    /* pop {r4,pc} */
    *(unsigned long*)((char*)page + 16) = (unsigned long)theme;
    *(unsigned long*)((char*)page + 20) = (unsigned long)fn;
    *(unsigned long*)((char*)page + 24) = (unsigned long)(void*)&ae5_stub_done;
    mcu_cacheflush((unsigned long)page, (unsigned long)page + 32);
    g_stub_page = page;
    lg("guihook stub=%p theme=%p fn=%p arg=%d marker=%p\n", page, theme, fn, arg, (void*)&ae5_stub_done);
    return page;
}
static void gui_restore(void){
    if(!g_hook_patched || !g_hook_addr) return;
    unsigned* p = (unsigned*)g_hook_addr;
    mcu_patch_page(g_hook_addr);
    p[0] = g_hook_saved[0]; p[1] = g_hook_saved[1]; p[2] = g_hook_saved[2];
    mcu_cacheflush(g_hook_addr, g_hook_addr + 16);
    g_hook_patched = 0;
    g_hook_busy = 0;
    lg("guihook restored %s @%p\n", g_hook_slot, (void*)g_hook_addr);
}
static int gui_patch(const char* slot, void* theme, void* target, int arg){
    if(g_hook_patched) gui_restore();
    void* fn = act_sym(slot);
    if(!fn) fn = dlsym(RTLD_DEFAULT, slot);
    if(!fn){ lg("guihook: no slot %s\n", slot); return 0; }
    void* stub = build_gui_stub(theme, target, arg);
    if(!stub){ lg("guihook: no stub\n"); return 0; }
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    unsigned* p = (unsigned*)addr;
    g_hook_saved[0] = p[0]; g_hook_saved[1] = p[1]; g_hook_saved[2] = p[2];
    mcu_patch_page(addr);
    unsigned short* h = (unsigned short*)addr;
    h[0] = 0x4B00;   /* ldr r3,[pc,#0] -> @4 */
    h[1] = 0x4718;   /* bx r3 */
    *(unsigned long*)(addr + 4) = ((unsigned long)stub) | 1UL;  /* Thumb 位：bx 目标必须是奇数 */
    mcu_cacheflush(addr, addr + 16);
    g_hook_addr = addr;
    g_hook_patched = 1;
    g_hook_busy = 1;
    g_stub_done = 0;
    g_hook_ticks = 0;
    strncpy(g_hook_slot, slot, sizeof(g_hook_slot) - 1); g_hook_slot[sizeof(g_hook_slot)-1] = 0;
    lg("guihook patched %s @%p -> stub\n", slot, (void*)addr);
    return 1;
}
/* cfcpstart:<timeout> —— 调固件自己的 CfcpControl::getInstance()->startCFCP(t)
 * 这是 power 模块在开机流程里做的事；我们直接触发，看 netlink/ioctl/read 真实行为。 */
/* ===== 命中标记：patched 函数入口 -> 记录 id 与 r0..r3 -> 跳回 ===== */
static char g_hit_names[64][48];
static int  g_hit_id_max = 0;
static void* g_vs_plugin = 0;
static void* g_vs_module = 0;
static void* g_vs_impl = 0;
/* 返回值：1 = 跳过原函数（stub 直接 return 0），0 = 正常执行 */
static unsigned long g_last_layout;
static int g_tid_dl;
static int g_orphan_n;
extern "C" int ae5_safe_read(void* addr, unsigned n, void* dst);

/* ---- 符号级 begin 守卫 ----
   为什么不用 hotmark 改代码页：begin 有 7 个调用点且被反复进出，改代码页会引入
   新的不稳定（实测把崩点搬到 positionInlineObject/QTextEngine）。
   这里走 LD_PRELOAD 符号覆盖：固件内部调用走的是 _ZNK10QTextFrame5beginEv@plt，
   我们定义同名符号把它接住，入口零代码修改。
   ABI：begin 返回 iterator(20B) 走 sret -> r0=sret, r1=this。
   this 为 NULL 或身份不符（QTextFrame vptr 0x41bf3dfc + d_ptr 可读）时，
   直接回一个全零 iterator（f/b/e 全 0，调用方循环一次都不进）。 */
static int bg_on = -1, bg_n = 0, bg_null = 0, bg_bad = 0, bg_ok = 0;
extern "C" __attribute__((visibility("default")))
void* _ZNK10QTextFrame5beginEv(void* sret, void* self){
    static void* (*real)(void*, void*) = 0;
    if(!real) real = (void*(*)(void*,void*))dlsym(RTLD_NEXT, "_ZNK10QTextFrame5beginEv");
    if(bg_on < 0){ const char* e = getenv("AE5_BG"); bg_on = (e && e[0]=='0') ? 0 : 1; }
    if(!bg_on || !real) return real ? real(sret, self) : sret;
    bg_n++;
    unsigned vp = 0, dp = 0;
    int ok = self && ae5_safe_read(self, 4, &vp) && (vp == 0x41bf3dfcu) &&
             ae5_safe_read((void*)((char*)self + 4), 4, &dp) && dp;
    if(!ok){
        if(!self){ if(bg_null < 10){ bg_null++; lg("bg: NULL -> empty iterator\n"); } }
        else if(bg_bad < 10){ bg_bad++; lg("bg: BAD this=%p vp=%08x dp=%08x -> empty iterator\n", self, vp, dp); }
        if(sret) memset(sret, 0, 20);
        return sret;
    }
    if(bg_ok < 3){ bg_ok++; lg("bg: ok this=%p vp=%08x dp=%08x\n", self, vp, dp); }
    return real(sret, self);
}
extern "C" int ae5_bg_stats(void){ return (bg_n << 0); }

/* ---- 符号级 layoutData 守卫 ----
   实测崩点 positionInlineObject(0x41b388e8)：0x41b367b4 `blx layoutData@plt` 返回的
   指针 +0x50 是野值 -> ldrd 打在 0x1fffffc8。调用方在 0x41b367be 用 cbnz 判过零，
   零值走"没有 layoutData，自己建一个"的分支，所以非法 frame 直接回 0 是安全语义。 */
extern "C" __attribute__((visibility("default")))
unsigned* _ZNK10QTextFrame10layoutDataEv(void* self, unsigned, unsigned){
    static unsigned* (*real)(void*, unsigned, unsigned) = 0;
    if(!real) real = (unsigned*(*)(void*, unsigned, unsigned))dlsym(RTLD_NEXT, "_ZNK10QTextFrame10layoutDataEv");
    if(bg_on < 0){ const char* e = getenv("AE5_BG"); bg_on = (e && e[0]=='0') ? 0 : 1; }
    if(!bg_on || !real) return real ? real(self, 0, 0) : 0;
    unsigned vp = 0, dp = 0;
    int ok = self && ae5_safe_read(self, 4, &vp) && (vp == 0x41bf3dfcu) &&
             ae5_safe_read((void*)((char*)self + 4), 4, &dp) && dp;
    if(!ok){
        static int cl = 0;
        if(cl < 10){ cl++; lg("bg: layoutData BAD this=%p vp=%08x dp=%08x -> 0\n", self, vp, dp); }
        return 0;
    }
    return real(self, 0, 0);
}

/* ---- 符号级 QTextObject::document 守卫 ----
   崩点 0x41b26066（iterator::currentBlock 里调），内部 `ldr r0,[r0,#4]` 打在 4 上。
   非法 this 回 NULL；调用方拿到 NULL 只会渲染不出字，不会解引用它去写。 */
extern "C" __attribute__((visibility("default")))
void* _ZNK11QTextObject8documentEv(void* self, unsigned, unsigned){
    static void* (*real)(void*, unsigned, unsigned) = 0;
    if(!real) real = (void*(*)(void*, unsigned, unsigned))dlsym(RTLD_NEXT, "_ZNK11QTextObject8documentEv");
    if(bg_on < 0){ const char* e = getenv("AE5_BG"); bg_on = (e && e[0]=='0') ? 0 : 1; }
    if(!bg_on || !real) return real ? real(self, 0, 0) : 0;
    unsigned vp = 0, dp = 0;
    int ok = self && ae5_safe_read(self, 4, &vp) && ((vp & 0xFFF00000u) == 0x41b00000u) &&
             ae5_safe_read((void*)((char*)self + 4), 4, &dp) && dp;
    if(!ok){
        static int cd = 0;
        if(cd < 10){ cd++; lg("bg: document BAD this=%p vp=%08x dp=%08x -> NULL\n", self, vp, dp); }
        return 0;
    }
    return real(self, 0, 0);
}
static int g_rt_fix_n = 0;
static int g_rt_ok_n = 0;
extern "C" int ae5_hit(void* a0, void* a1, int id){
    if(id == 71) g_vs_plugin = a0;
    if(id == 72) g_vs_module = a0;
    if(id == 73) g_vs_impl = a0;
    if(id == 74 || id == 75) { lg("vs misc hit id=%d a0=%p\n", id, a0); }
    const char* nm = (id >= 0 && id < 64) ? g_hit_names[id] : "?";
    char h[160];
    int o = snprintf(h, sizeof h, "hit id=%d %s a0=%p a1=0x%x\n", id, nm, a0, (unsigned)(unsigned long)a1);
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/hits.log", 0x441, 0644);
    if(fd >= 0){ syscall(__NR_write, fd, h, (long)o); syscall(__NR_close, fd); }
    if(id == 20){
        /* QTextDocument::clear() 入口：看栈上有没有 doLayout 的调用痕迹（重入） */
        unsigned marker = 0;
        unsigned* p = (unsigned*)&marker;
        for(int i = 0; i < 96; i++){ unsigned v = p[i]; if(v >= 0x41b3ab5c && v < 0x41b3b048){ marker = v; break; } }
        static int c20 = 0; if(c20 < 200){ c20++; lg("hitclear#%d a0=%p reent=%08x\n", c20, a0, marker); }
        return 0;
    }
    if(id == 14 || id == 15 || id == 16){
        lg("hitdtorD0 id=%d obj=%p\n", id, a0);
        return 0;
    }
    if(id == 11 || id == 12 || id == 13){
        lg("hitdtor id=%d obj=%p\n", id, a0);
        return 0;
    }
    if(id == 8){
        /* QTextFrame::begin(sret=r0, this=r1)
           内存会在布局途中被整块收走（线程 arena/预留区），所以必须在**使用点**验身份：
           读 this 的 vptr，必须等于 QTextFrame 虚表 +8 = 0x41bf3dfc。
           不是就返回一个全零 iterator（f/b/e 都 0 -> 调用方那个循环一次都不进），跳过原函数。 */
        void* sret = a0; void* self = a1;
        static int c8 = 0;
        if(!self){
            if(sret) memset(sret, 0, 20);
            if(c8 < 20){ c8++; lg("hitbegin NULL -> empty iterator\n"); }
            return 1;
        }
        {
            unsigned vp = 0, dp = 0, probe = 0;
            int ok = ae5_safe_read(self, 4, &vp);
            int ok2 = ok && ae5_safe_read((void*)((char*)self + 4), 4, &dp);
            int ok3 = ok2 && dp && ae5_safe_read((void*)(long)dp, 4, &probe);
            if(!(ok && vp == 0x41bf3dfcu && ok2 && ok3)){
                if(c8 < 20){ c8++; lg("hitbegin BAD this=%p ok=%d vp=%08x ok2=%d dp=%08x ok3=%d -> empty iterator\n",
                                      self, ok, vp, ok2, dp, ok3); }
                if(sret) memset(sret, 0, 20);
                return 1;
            }
            if(c8 < 3){ c8++; lg("hitbegin ok this=%p vp=%08x dp=%08x\n", self, vp, dp); }
        }
        return 0;
    }
    if(id >= 9 && id <= 14){
        /* QTextFrame / QTextObject 的只读访问器统一守卫。
           id 9=parentFrame 10=layoutData 11=firstPosition 12=lastPosition
              13=QTextObject::document 14=childFrames(sret)
           身份判定：this 可读 + vptr 落在 libQt5Gui 的 vtable 区 + d_ptr(+4) 可读
           + d 的 vptr 也在同一区。实测崩法就是 "vptr 还是 QTextFrame，但 d 已经野"
           （layoutData: ldr r3,[r0,#4]; ldr r0,[r3,#0x58]，si_addr = d+0x58），
           只看 vptr 抓不住，必须连 d 一起验。不合法就返回 0（sret 的清零整块），
           让上层循环自然退出，而不是把进程打死。 */
        void* self = (id == 14) ? a1 : a0;
        static int c9 = 0;
        unsigned vp = 0, dp = 0, dvp = 0;
        int ok = self && ae5_safe_read(self, 4, &vp) && ((vp & 0xFFF00000u) == 0x41b00000u) &&
                 ae5_safe_read((void*)((char*)self + 4), 4, &dp) && dp &&
                 ae5_safe_read((void*)(long)dp, 4, &dvp) && ((dvp & 0xFFF00000u) == 0x41b00000u);
        if(!ok){
            if(c9 < 40){ c9++; lg("acc BAD id=%d this=%p vp=%08x dp=%08x dvp=%08x -> 0\n", id, self, vp, dp, dvp); }
            if(id == 14 && a0) memset(a0, 0, 24);
            return 1;
        }
        if(c9 < 3){ c9++; lg("acc ok id=%d this=%p vp=%08x dp=%08x\n", id, self, vp, dp); }
        return 0;
    }
    if(id >= 21 && id <= 23){
        /* 观测：QTextDocument::clear / setPlainText / setHtml 与 doLayout 的先后关系。
           它们都会走 QTextDocumentPrivate::clear()，删掉旧 root frame 并换新的。
           若在 doLayout 期间被调用，doLayout 里缓存的那个 root(r8) 立刻变成悬垂指针。 */
        static int c21 = 0;
        unsigned dp = 0, rt = 0, vp = 0;
        int ok = a0 && ae5_safe_read((char*)a0 + 4, 4, &dp);
        if(ok && dp){
            ae5_safe_read((void*)(long)dp, 4, &vp);
            ae5_safe_read((void*)(long)dp + 0x90, 4, &rt);
        }
        if(c21 < 60){ c21++; lg("docchg id=%d doc=%p priv=%08x pvp=%08x rt=%08x\n", id, a0, dp, vp, rt); }
        return 0;
    }
    if(id == 5){
        g_last_layout = (unsigned long)a0;
        g_tid_dl = (int)syscall(__NR_gettid);
        static int ctid = 0; if(ctid < 8){ ctid++; lg("dltid layout=%p tid=%d\n", a0, g_tid_dl); }
        /* ---- rtFrame 自愈 ----
           QTextDocumentPrivate::rtFrame(+0x90) 被 rootFrame() 直接返回，只看非零。
           字段一旦是野值，doLayout 就把野指针交给 markFrames/begin，必崩。
           这里在每次 doLayout 入口校验：读 vptr，必须等于 QTextFrame 的虚表 +8
           (_ZTV10QTextFrame=0x41bf3df4 -> vptr=0x41bf3dfc)；不是就清零，
           交给 rootFrame() 惰性重建一个合法的空根 frame。 */
        {
            unsigned ld = *(unsigned*)((char*)a0 + 4);
            unsigned pv = ld ? *(unsigned*)((char*)(long)ld + 0x4c) : 0;
            unsigned rt = pv ? *(unsigned*)((char*)(long)pv + 0x90) : 0;
            /* ---- 孤儿布局判定 ----
               实测崩点 positionInlineObject(0x41b388e8)：layoutData() 拿到的 d 里
               +0x50 是野值，而 CHK 显示 priv+0x48(document)=0、docmatch=0 ——
               说明 QTextDocument 已被销毁，它的 QTextDocumentLayout 还活着并被调 doLayout。
               这种布局没有任何人还要它的结果，直接跳过即可（不建根、不动 frame）。
               判定用三重一致：layout_d+0x48(doc) 非零且 vptr=QTextDocument，
               priv 的 vptr 在 QtGui 区，且 priv+0x48 必须等于同一个 doc。 */
            static int so_on = -1;
            if(so_on < 0){ const char* e = getenv("AE5_SKIPORPHAN"); so_on = (e && e[0]=='1') ? 1 : 0; }
            if(so_on && ld && pv){
                unsigned doc = *(unsigned*)((char*)(long)ld + 0x48);
                unsigned dvp = 0, pvp = 0, back = 0;
                int dok = doc && ae5_safe_read((void*)(long)doc, 4, &dvp) && (dvp == 0x41bf3e88u);
                /* 真正的绑定关系：QTextDocument::d_ptr(+4) 必须指回这个 priv */
                int bok = dok && ae5_safe_read((void*)(long)(doc + 4), 4, &back) && (back == pv);
                int pok = ae5_safe_read((void*)(long)pv, 4, &pvp) && ((pvp & 0xFFF00000u) == 0x41b00000u);
                if(!dok || !bok || !pok){
                    static int co = 0;
                    if(co < 20){ co++; lg("orphan: layout=%p ld=%08x doc=%08x dvp=%08x priv=%08x pvp=%08x back=%08x -> skip\n", a0, ld, doc, dvp, pv, pvp, back); }
                    g_orphan_n++;
                    return 1;
                }
            }
            /* ---- 重入闸门 ----
               rtFrame 为 0 时，doLayout 自己会走 privRootFrame() 惰性建根；
               而"建根"要 insertFrame + 发 documentChanged，会同步触发**嵌套 doLayout**，
               此刻 priv->rtFrame 仍然是 0 -> 嵌套那层拿到的 root 就是 NULL
               -> QTextFrame::begin(NULL) -> docHandle 里 ldr r0,[r0,#4] 打在地址 4 上。
               实测崩点就是这个（si_addr=4, PC=41b28a7c, LR=begin+0xd）。
               对策：进 doLayout 前先自己把根建好；建根期间的嵌套布局直接跳过。 */
            static int gate_on = -1;
            if(gate_on < 0){ const char* e = getenv("AE5_GATE"); gate_on = (e && e[0]=='1') ? 1 : 0; }
            if(!rt && pv && gate_on){
                static __thread int gate = 0;
                if(gate){
                    static int cg = 0;
                    if(cg < 20){ cg++; lg("gate: skip nested doLayout (rt=0)\n"); }
                    return 1;
                }
                gate = 1;
                void* doc = *(void**)((char*)(long)ld + 0x48);
                typedef void* (*rf_t)(void*);
                rf_t rf = (rf_t)dlsym(RTLD_DEFAULT, "_ZNK13QTextDocument9rootFrameEv");
                static int cg2 = 0;
                if(doc && rf){ rf(doc); }
                gate = 0;
                rt = *(unsigned*)((char*)(long)pv + 0x90);
                if(cg2 < 20){ cg2++; lg("gate: doc=%p forced rt=%08x\n", doc, rt); }
                if(!rt){
                    if(cg2 < 20){ cg2++; lg("gate: still 0 -> skip doLayout\n"); }
                    return 1;
                }
            }
            if(rt){
                unsigned vp = 0, dp = 0, dvp = 0;
                int ok = ae5_safe_read((void*)(long)rt, 4, &vp) &&
                         ae5_safe_read((void*)(long)(rt + 4), 4, &dp);
                /* 关键补充：只看 vptr 不够。frame 被 delete 后 vptr 仍是 QTextFrame，
                   真正先烂的是它的 d_ptr（+4）—— 指向已释放/已归还的 QTextFramePrivate。
                   实测崩点 layoutData = ldr r3,[r0,#4]; ldr r0,[r3,#0x58]，
                   si_addr = d+0x58，正是 d 这一层已经不可读。所以 d 也必须验。 */
                int okd = ok && dp && ae5_safe_read((void*)(long)dp, 4, &dvp);
                int isframe = ok && (vp == 0x41bf3dfcu) && okd && (dvp >= 0x41be0000u) && (dvp < 0x41c00000u);
                static unsigned long last_lyt = 0; static unsigned last_rt = 0;
                if(!isframe){
                    if(g_rt_fix_n < 40){
                        g_rt_fix_n++;
                        lg("rt90 BAD#%d layout=%p priv=%p rt=%08x vp=%08x dp=%08x okd=%d dvp=%08x -> zero\n",
                           g_rt_fix_n, a0, (void*)(long)pv, rt, vp, dp, okd, dvp);
                    }
                    static int heal_on = -1;
                    if(heal_on < 0) heal_on = getenv("AE5_RT_HEAL") ? 1 : 0;
                    if(heal_on) *(unsigned*)((char*)(long)pv + 0x90) = 0;
                    last_lyt = 0; last_rt = 0;
                } else if((unsigned long)a0 != last_lyt || rt != last_rt){
                    last_lyt = (unsigned long)a0; last_rt = rt;
                    if(g_rt_ok_n < 60){
                        g_rt_ok_n++;
                        lg("rt90 OK#%d layout=%p rt=%08x vp=%08x dp=%08x dvp=%08x\n", g_rt_ok_n, a0, rt, vp, dp, dvp);
                    }
                }
            }
        }
    }
    if(id == 5 || id == 6){
        /* QTextDocumentLayout::doLayout(5) / documentChanged(6)：
           document()==NULL 的孤儿 layout。
           路 A：给它回填一个新 QTextDocument（字段 = *(d_ptr+0x48)），然后让 doLayout 正常继续。 */
        typedef void* (*docfn_t)(void*);
        docfn_t df = (docfn_t)dlsym(RTLD_DEFAULT, "_ZNK27QAbstractTextDocumentLayout8documentEv");
        if(df){
            void* doc = df(a0);
            /* —— childFrames dump：只读，内存缓冲后一次 lg() —— */
            {
                typedef void* (*rf_t)(void*);
                rf_t rf = (rf_t)dlsym(RTLD_DEFAULT, "_ZNK13QTextDocument9rootFrameEv");
                typedef void (*cf_t)(void*, void*);
                cf_t cf = (cf_t)dlsym(RTLD_DEFAULT, "_ZNK10QTextFrame11childFramesEv");
                static int did = 0;
                if(did < 6 && doc && rf && cf){
                    did++;
                    void* root = rf(doc);
                    static char buf[4096]; int o = 0;
                    o += snprintf(buf+o, sizeof(buf)-o, "hitchild#%d root=%p vptr=%p\n", did, root, root ? *(void**)root : (void*)0);
                    if(root && o < 3500){
                        char out1[16]; memset(out1, 0, sizeof out1);
                        cf((void*)out1, root);
                        void* d1 = *(void**)out1;
                        if(d1){
                            int b1 = *(int*)((char*)d1+8), e1 = *(int*)((char*)d1+0xc), c1 = (e1-b1)/4;
                            o += snprintf(buf+o, sizeof(buf)-o, "  root children d=%p begin=%d end=%d count=%d\n", d1, b1, e1, c1);
                            for(int i = 0; i < c1 && o < 3600; i++){
                                void* ch = *(void**)((char*)d1 + 0x10 + b1 + 4*i);
                                o += snprintf(buf+o, sizeof(buf)-o, "   [%d] %p vptr=%p\n", i, ch, ch ? *(void**)ch : (void*)0);
                                if(ch && o < 3600){
                                    char out2[16]; memset(out2, 0, sizeof out2);
                                    cf((void*)out2, ch);
                                    void* d2 = *(void**)out2;
                                    if(d2){
                                        int b2 = *(int*)((char*)d2+8), e2 = *(int*)((char*)d2+0xc), c2 = (e2-b2)/4;
                                        o += snprintf(buf+o, sizeof(buf)-o, "        children count=%d\n", c2);
                                        for(int j = 0; j < c2 && o < 3800; j++){
                                            void* ch2 = *(void**)((char*)d2 + 0x10 + b2 + 4*j);
                                            o += snprintf(buf+o, sizeof(buf)-o, "        [%d] %p vptr=%p\n", j, ch2, ch2 ? *(void**)ch2 : (void*)0);
                                        }
                                    }
                                }
                            }
                        } else {
                            o += snprintf(buf+o, sizeof(buf)-o, "  childFrames d=0\n");
                        }
                    }
                    lg("%s", buf);
                }
            }
            if(!doc){
                /* 路 B：拿 QObject::sender() → disconnect(sender → layout) → 跳过这次 doLayout */
                typedef void* (*senderfn_t)(void*);
                senderfn_t sf = (senderfn_t)dlsym(RTLD_DEFAULT, "_ZNK7QObject6senderEv");
                typedef int (*discfn_t)(const void*, const char*, const void*, const char*);
                discfn_t dc = (discfn_t)dlsym(RTLD_DEFAULT, "_ZN7QObject10disconnectEPKS_PKcS1_S3_");
                void* sd = sf ? sf(a0) : 0;
                lg("hitsender layout=%p sender=%p sf=%p dc=%p\n", a0, sd, (void*)sf, (void*)dc);
                if(sd && dc){
                    int rr = dc(sd, 0, a0, 0);
                    lg("hitsender disconnect -> %d\n", rr);
                }
                return 1;   /* skip this doLayout call (已断信号) */
            }
        }
    }
    return 0;
}

/* ---- GOT 槽改写：不碰 .text，直接改 PLT 的数据槽（Thumb 位天然保留） ---- */
static void* g_got_begin_old = 0;
static void* g_got_pf_old = 0;
static int g_got_log_n = 0;

/* 只在 this==NULL 时才落盘；正常调用零开销直跳（不写盘、不扰动时序） */
extern "C" void* ae5_begin_got(void* sret, void* this_){
    if(!this_){
        lg("GOTbegin NULL sret=%p lr=%p f0=%p f4=%p\n", sret, __builtin_return_address(0), (void*)0, (void*)0);
    }
    return ((void*(*)(void*, void*))g_got_begin_old)(sret, this_);
}

extern "C" void* ae5_pf_got(void* this_){
    if(!this_){
        lg("GOTpf NULL lr=%p\n", __builtin_return_address(0));
    }
    return ((void*(*)(void*))g_got_pf_old)(this_);
}

static void got_patch_apply(void){
    /* Qt5Gui base 0x41a40000（qemu 下固定）：begin 0x41bf550c、parentFrame 0x41bf6914 */
    unsigned long slots[2] = {0x41bf550cu, 0x41bf6914u};
    for(int i = 0; i < 2; i++){
        unsigned long a = slots[i];
        void** pp = (void**)a;
        void* old = *pp;
        lg("gotpatch slot=0x%lx old=%p\n", a, old);
        if(!old) continue;
        unsigned long pg = a & ~0xFFFUL;
        long mr = syscall(__NR_mprotect, (void*)pg, 4096, 7);
        lg("gotpatch mprotect=%ld\n", mr);
        if(i == 0){ g_got_begin_old = old; *pp = (void*)((unsigned long)&ae5_begin_got | 1UL); }
        else       { g_got_pf_old = old;    *pp = (void*)((unsigned long)&ae5_pf_got | 1UL); }
        lg("gotpatch slot=0x%lx -> %p\n", a, *pp);
    }
}
static int g_fr_n;
extern "C" unsigned long ae5_get_last_layout(void){ return g_last_layout; }
extern "C" int ae5_get_tid_dl(void){ return g_tid_dl; }
/* ---- QTextDocument::clear LD_PRELOAD 覆盖：重入探针 ---- */
extern "C" void _ZN13QTextDocument5clearEv(void* self){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZN13QTextDocument5clearEv");
    unsigned marker = 0;
    unsigned* p = (unsigned*)&marker;
    for(int i = 0; i < 96; i++){ unsigned v = p[i]; if(v >= 0x41b3ab5c && v < 0x41b3b048){ marker = v; break; } }
    static int c20 = 0; if(c20 < 200){ c20++; lg("hitclear#%d self=%p reent=%08x frn=%d\n", c20, self, marker, g_fr_n); }
    if(real) real(self);
}
/* ---- operator delete 环形缓冲（零写盘）+ clear 重入探针 ---- */
#define FRERING_N 65536
static unsigned g_fr_ptr[FRERING_N];
static unsigned g_fr_lr[FRERING_N];
/* ---- 释放隔离区（quarantine）----
   实测结论：骑行卡片每次刷新都会新建并销毁一个 QTextDocument（rt90 每次都换），
   被 delete/free 的内存立刻被后面的分配复用，而布局线程手里还握着旧 frame
   -> 崩在 begin(NULL) / layoutData(d 已野)。把释放的块先扣住一小段时间，
   就不会被立刻复用；每线程上限 8MB、满了放最老的，内存有界。
   开关：AE5_KEEP=quar（隔离区）/ AE5_KEEP=1 或 AE5_LEAK=1（永不放）。 */
#define QCAP   1024
static __thread unsigned q_limit = 0;   /* 由 AE5_QB(MB) 决定，默认 8MB */
#define QDEF   (64u*1024*1024)
extern "C" size_t malloc_usable_size(void*);
static __thread void*    q_ptr[QCAP];
static __thread unsigned q_sz[QCAP];
static __thread int      q_n, q_head;
static __thread unsigned q_bytes;
static void (*g_rfree)(void*) = 0;
static void q_release(void* p){
    if(!g_rfree){ g_rfree = (void(*)(void*))dlsym(RTLD_NEXT, "free"); }
    if(g_rfree) g_rfree(p);
}
static void q_evict(void){
    if(!q_n) return;
    void* p = q_ptr[q_head];
    q_bytes -= q_sz[q_head];
    q_head = (q_head + 1) % QCAP; q_n--;
    q_release(p);
}
static void q_push(void* p){
    if(!p) return;
    if(!q_limit){
        const char* e = getenv("AE5_QB");
        unsigned mb = (e && e[0]) ? (unsigned)atoi(e) : 64;
        if(mb < 8) mb = 8;
        if(mb > 512) mb = 512;
        q_limit = mb * 1024u * 1024u;
    }
    unsigned s = (unsigned)malloc_usable_size(p);
    if(s == 0 || s > q_limit){ q_release(p); return; }
    if(q_n >= QCAP) q_evict();
    while(q_bytes + s > q_limit && q_n) q_evict();
    int i = (q_head + q_n) % QCAP;
    q_ptr[i] = p; q_sz[i] = s; q_n++; q_bytes += s;
}
static int keep_mode(void){   /* 0=原样 1=永不放 2=隔离区 */
    const char* e = getenv("AE5_KEEP");
    if(e && e[0]){
        if(e[0] == 'q' || e[0] == 'Q') return 2;
        if(e[0] == '1') return 1;
        if(e[0] == '0') return 0;
    }
    const char* l = getenv("AE5_LEAK");
    if(l && l[0] == '1') return 1;
    return 0;
}
extern "C" void _ZdlPv(void* p){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZdlPv");
    { int k = g_fr_n % FRERING_N; g_fr_ptr[k] = (unsigned)p; g_fr_lr[k] = (unsigned)__builtin_return_address(0); g_fr_n++; }
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 2){ q_push(p); return; }
    if(m == 1) return;
    if(real) real(p);
}
extern "C" void _ZdaPv(void* p){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZdaPv");
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 2){ q_push(p); return; }
    if(m == 1) return;
    if(real) real(p);
}
extern "C" void free(void* p){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "free");
    static int m = -1; if(m < 0) m = keep_mode();
    if(p && m == 2){ q_push(p); return; }
    if(real) real(p);
}

/* ---- C++14 sized delete 也要扣住 ----
   GCC5+ 对"带完整类型的 delete"会发 _ZdlPvm(ptr, size) / _ZdaPvm(ptr, size)，
   不走 _ZdlPv。只覆盖 _ZdlPv 会漏掉一批释放 —— 原始栈证据显示崩点 this=0x3f3117b8
   落在 qemu 的 PROT_NONE 预留区（已归还给系统），正是漏网的那批块。
   nothrow 版本同理。 */
static void keep_free_sized(void* p){
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 2){ q_push(p); return; }
    if(m == 1) return;
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "free");
    if(real) real(p);
}
extern "C" void _ZdlPvm(void* p, unsigned long){
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 1){ return; }
    static void (*real)(void*, unsigned long) = 0;
    if(!real) real = (void(*)(void*, unsigned long))dlsym(RTLD_NEXT, "_ZdlPvm");
    if(m == 2){ q_push(p); return; }
    if(real) real(p, 0); else keep_free_sized(p);
}
extern "C" void _ZdaPvm(void* p, unsigned long){
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 1){ return; }
    static void (*real)(void*, unsigned long) = 0;
    if(!real) real = (void(*)(void*, unsigned long))dlsym(RTLD_NEXT, "_ZdaPvm");
    if(m == 2){ q_push(p); return; }
    if(real) real(p, 0); else keep_free_sized(p);
}
extern "C" void _ZdlPvRKSt9nothrow_t(void* p, void*){
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 1) return;
    if(m == 2){ q_push(p); return; }
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZdlPvRKSt9nothrow_t");
    if(real) real(p, 0); else keep_free_sized(p);
}
extern "C" void _ZdaPvRKSt9nothrow_t(void* p, void*){
    static int m = -1; if(m < 0) m = keep_mode();
    if(m == 1) return;
    if(m == 2){ q_push(p); return; }
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZdaPvRKSt9nothrow_t");
    if(real) real(p, 0); else keep_free_sized(p);
}
extern "C" void cfree(void* p){ keep_free_sized(p); }
extern "C" int ae5_freering_lookup(unsigned p, unsigned* lr){
    int n = g_fr_n < FRERING_N ? g_fr_n : FRERING_N;
    for(int i = 0; i < n; i++) if(g_fr_ptr[i] == p){ if(lr) *lr = g_fr_lr[i]; return i + 1; }
    return 0;
}
/* ---- munmap / mmap 追踪环（按 lr 找凶手） ---- */
#define MTRACK_N 16384
static unsigned g_mt_addr[MTRACK_N], g_mt_len[MTRACK_N], g_mt_lr[MTRACK_N], g_mt_kind[MTRACK_N], g_mt_seq[MTRACK_N];
static unsigned g_mt_n = 0;
static void mt_rec(unsigned addr, unsigned len, unsigned lr, unsigned kind){
    unsigned k = g_mt_n % MTRACK_N;
    g_mt_addr[k]=addr; g_mt_len[k]=len; g_mt_lr[k]=lr; g_mt_kind[k]=kind; g_mt_seq[k]=g_mt_n;
    g_mt_n++;
}
extern "C" int munmap(void* addr, size_t len){
    static int (*real)(void*, size_t) = 0;
    if(!real) real = (int(*)(void*, size_t))dlsym(RTLD_NEXT, "munmap");
    mt_rec((unsigned)addr, (unsigned)len, (unsigned)__builtin_return_address(0), 1);
    return real ? real(addr, len) : -1;
}
extern "C" int ae5_mtrack_lookup(unsigned t, unsigned* out){
    unsigned n = g_mt_n < MTRACK_N ? g_mt_n : MTRACK_N;
    for(unsigned i = 0; i < n; i++){
        unsigned k = (g_mt_n - 1 - i) % MTRACK_N;
        if(t >= g_mt_addr[k] && t < g_mt_addr[k] + g_mt_len[k]){
            out[0]=g_mt_seq[k]; out[1]=g_mt_addr[k]; out[2]=g_mt_len[k]; out[3]=g_mt_lr[k]; out[4]=g_mt_kind[k];
            return 1;
        }
    }
    return 0;
}
static unsigned long g_hit_done[128];
static int g_hit_done_n = 0;
static int hot_hit(const char* sym, int id){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    /* 坑：我们自己用 LD_PRELOAD 导出了同名符号（begin/layoutData/document 的守卫），
       RTLD_DEFAULT 会先命中**我们自己**，打补丁就打在自己函数上 -> 安全检查拒绝。
       所以先看命中的是不是 libpropshack，是就改从 libQt5Gui 的句柄里取。 */
    if(fn){
        Dl_info di;
        if(dladdr(fn, &di) && di.dli_fname && strstr(di.dli_fname, "libpropshack")) fn = 0;
    }
    if(!fn){
        void* h = dlopen("libQt5Gui.so.5", RTLD_LAZY | RTLD_NOLOAD);
        if(!h) h = dlopen("libQt5Gui.so.5", RTLD_LAZY);
        if(h) fn = dlsym(h, sym);
    }
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("hotmark: no sym %s\n", sym); return 0; }
    unsigned long a0chk = ((unsigned long)fn) & ~1UL;
    for(int i = 0; i < g_hit_done_n; i++) if(g_hit_done[i] == a0chk) return 1;
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    unsigned* at = (unsigned*)addr;
    unsigned w0 = at[0], w1 = at[1];
    /* 安全检查：前两条指令若是 PC 相对寻址/分支，搬进 stub 会算错地址 -> 拒绝挂钩 */
    {
        unsigned short hs[2] = { (unsigned short)(w0 & 0xFFFF), (unsigned short)(w1 & 0xFFFF) };
        for(int k = 0; k < 2; k++){
            unsigned short h = hs[k];
            if((h & 0xF800) == 0x4800 || (h & 0xF800) == 0x4A00 || (h & 0xF800) == 0x4B00 ||
               (h & 0xF800) == 0xA000 || (h & 0xF800) == 0xE000 || (h & 0xF800) == 0xF000){
                lg("hotmark: skip %s (h%d=0x%04x PC相对/宽指令)\n", sym, k, h);
                return 0;
            }
        }
    }
    void* page = (void*)syscall(__NR_mmap2, 0, 4096, 7, 0x22, -1, 0);
    if((long)page < 0 && (long)page > -4096){ lg("hotmark: mmap fail\n"); return 0; }
    unsigned char* p8 = (unsigned char*)page;
    unsigned short* s = (unsigned short*)page;
    /* 新跳板：先存参数 -> 调 ae5_hit -> 决定跳过 or 继续。
       关键：跳过时**不执行原函数序言**（原版先执行序言再 pop 自己的栈，会破坏 sp）；
       继续时先恢复 r0-r3/lr，再原样执行函数开头的 8 字节并跳回 addr+8。 */
    s[0]  = 0xB4F0;  /* P+0  push {r4-r7} */
    s[1]  = 0xB500;  /* P+2  push {lr} */
    s[2]  = 0xB081;  /* P+4  sub sp,#4   (共 24 字节，保持 8 对齐) */
    s[3]  = 0x4604;  /* P+6  mov r4,r0 */
    s[4]  = 0x460D;  /* P+8  mov r5,r1 */
    s[5]  = 0x4616;  /* P+10 mov r6,r2 */
    s[6]  = 0x461F;  /* P+12 mov r7,r3 */
    s[7]  = 0x4620;  /* P+14 mov r0,r4 */
    s[8]  = 0x4629;  /* P+16 mov r1,r5 */
    s[9]  = 0x4A10;  /* P+18 ldr r2,[pc] -> P+84 id */
    s[10] = 0x4B10;  /* P+20 ldr r3,[pc] -> P+88 ae5_hit */
    s[11] = 0x4798;  /* P+22 blx r3 */
    s[12] = 0x2800;  /* P+24 cmp r0,#0 */
    s[13] = 0xD10D;  /* P+26 bne P+56 (跳过) */
    /* 继续：恢复参数，展开自己的栈，执行原 8 字节 */
    s[14] = 0x4620;  /* P+28 mov r0,r4 */
    s[15] = 0x4629;  /* P+30 mov r1,r5 */
    s[16] = 0x4632;  /* P+32 mov r2,r6 */
    s[17] = 0x463B;  /* P+34 mov r3,r7 */
    s[18] = 0xB001;  /* P+36 add sp,#4 */
    s[19] = 0xBC08;  /* P+38 pop {r3}      ; r3 = 原 lr */
    s[20] = 0xBCF0;  /* P+40 pop {r4-r7} */
    s[21] = 0x469E;  /* P+42 mov lr,r3 */
    *(unsigned*)(p8 + 44) = w0;      /* P+44 原 8 字节 */
    *(unsigned*)(p8 + 48) = w1;
    s[26] = 0x4B09;  /* P+52 ldr r3,[pc] -> P+92 resume */
    s[27] = 0x4718;  /* P+54 bx r3 */
    /* 跳过：返回 0（doLayout 的 QSizeF 也清 0） */
    s[28] = 0x2000;  /* P+56 movs r0,#0 */
    s[29] = 0xEE00; s[30] = 0x0A10;  /* vmov s0,r0 */
    s[31] = 0xEE00; s[32] = 0x1A10;  /* vmov s1,r0 */
    s[33] = 0xEE00; s[34] = 0x2A10;  /* vmov s2,r0 */
    s[35] = 0xEE00; s[36] = 0x3A10;  /* vmov s3,r0 */
    s[37] = 0xB001;  /* P+74 add sp,#4 */
    s[38] = 0xBC08;  /* P+76 pop {r3} */
    s[39] = 0xBCF0;  /* P+78 pop {r4-r7} */
    s[40] = 0x469E;  /* P+80 mov lr,r3 */
    s[41] = 0x4770;  /* P+82 bx lr */
    *(unsigned long*)(p8 + 84) = (unsigned long)id;
    *(unsigned long*)(p8 + 88) = (unsigned long)(void*)&ae5_hit;
    *(unsigned long*)(p8 + 92) = (unsigned long)(addr + 8) | 1UL;
    mcu_cacheflush((unsigned long)page, (unsigned long)page + 96);
    mcu_patch_page(addr);
    unsigned short* h = (unsigned short*)addr;
    /* ldr r3,[pc,#0] 的基准是 Align(PC,4)，PC=addr+4。
       addr%4==0 -> 读 addr+4；addr%4==2 -> 读 addr+2。必须按对齐放置指针，
       否则会把指令字节当指针跳飞（begin@0x41b2669e 就踩过这个坑，PC 飞 0x70014718）。 */
    if((addr & 3) == 0){
        h[0] = 0x4B00; h[1] = 0x4718;
        *(unsigned*)(addr + 4) = (unsigned)(((unsigned long)page) | 1UL);
    } else {
        h[0] = 0x4B00;                                   /* ldr r3,[pc,#0] -> addr+2 */
        *(unsigned*)(addr + 2) = (unsigned)(((unsigned long)page) | 1UL);  /* 指针 */
        h[3] = 0x4718;                                   /* bx r3 (addr+6) */
    }
    mcu_cacheflush(addr, addr + 8);
    if(id >= 0 && id < 64){ strncpy(g_hit_names[id], sym, sizeof(g_hit_names[0]) - 1); g_hit_names[id][47] = 0; }
    if(g_hit_done_n < 128) g_hit_done[g_hit_done_n++] = addr;
    lg("hotmark#%d %s @%p -> stub %p\n", id, sym, (void*)addr, page);
    return 1;
}

/* ---- 加载时自动挂 begin 守卫 ----
   以前靠 mcu 注入 `hotmark:...beginEv,8`，但 ae5.mcu 是应用自己会重写的双向文件，
   写进去的指令要抢在它被重写前被读到，装不装得上全看时序（实测有时 hits.log 都不生成）。
   这里改成 shim 加载后自己起线程装，等 libQt5Gui 被 dlopen 出来再动手。
   DSO 内部的 blx 不走 PLT，LD_PRELOAD 符号覆盖拦不住，必须改代码页。 */
static void* ae5_autohot_thread(void*){
    for(int i = 0; i < 180; i++){
        if(dlsym(RTLD_DEFAULT, "_ZNK10QTextFrame5beginEv")){
            if(hot_hit("_ZNK10QTextFrame5beginEv", 8)) lg("autohot: begin guarded (%ds)\n", i);
            else lg("autohot: begin patch failed\n");
            return 0;
        }
        syscall(__NR_nanosleep, 0, 0);   /* 占位，真正睡在下面 */
        struct timespec ts; ts.tv_sec = 1; ts.tv_nsec = 0;
        syscall(__NR_nanosleep, &ts, 0);
    }
    lg("autohot: begin sym never appeared\n");
    return 0;
}
__attribute__((constructor)) static void ae5_autohot_init(void){
    const char* e = getenv("AE5_AUTOHOT");
    if(!(e && e[0] == '1')) return;   /* 默认关：改代码页会在 begin+0x41 带出新崩点 */
    pthread_t t;
    if(pthread_create(&t, 0, ae5_autohot_thread, 0) == 0) pthread_detach(t);
}

/* ---- 信号恢复机制的自测 ----
   崩溃是概率性的（同一配置有时 200s 稳、有时 10s 内崩），等它自然出现太慢。
   这里主动按同样的 ABI 调一次 begin(NULL)：sret=it, this=0
   -> begin 压栈后 `bl docHandle`，docHandle 里 `ldr r0,[r0,#4]` 打在地址 4，
      PC=0x41b28a7c / LR=begin+0xd，与真实现场一模一样。
   若 libsegv 的恢复逻辑生效，本函数会"正常返回"，并打印 it 前两个字。 */
static void* ae5_resume_test_thread(void*){
    struct timespec ts; ts.tv_sec = 15; ts.tv_nsec = 0;
    syscall(__NR_nanosleep, &ts, 0);
    unsigned it[6] = {0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF, 0xDEADBEEF};
    lg("resume-test: calling begin(NULL)\n");
    ((void(*)(void*, void*))(unsigned long)0x41b2669eu)(it, 0);
    lg("resume-test: survived, it0=%08x it1=%08x it4=%08x\n", it[0], it[1], it[4]);
    return 0;
}
__attribute__((constructor)) static void ae5_resume_test_init(void){
    const char* e = getenv("AE5_RESUME_TEST");
    if(!(e && e[0] == '1')) return;
    pthread_t t;
    if(pthread_create(&t, 0, ae5_resume_test_thread, 0) == 0) pthread_detach(t);
}
/* 扫描：scan:<start>,<count>,<val> —— propId 从 start 递增，val 固定 */
static long g_scan_start = 0, g_scan_left = 0;
static long g_scan_val = 1;
/* ===== 解析入口标记：patch parseRxCFCPBuf 入口 -> stub -> 写 tmp/parse.mark 后跳回 ===== */
extern "C" void ae5_parse_mark(void* a0, void* a1){
    static int n = 0;
    if(n > 40) return;
    n++;
    unsigned char* vec = (unsigned char*)a1;
    unsigned char* data = vec ? *(unsigned char**)vec : 0;
    unsigned len = (vec && data) ? (unsigned)(*(unsigned char**)((char*)vec + 4) - data) : 0;
    char h[320]; int o = 0;
    int flen = (data && len > 1) ? (data[0] | (data[1] << 8)) : -1;
    o += snprintf(h + o, sizeof h - (size_t)o, "parse#%d this=%p buflen=%u flen=%d data=", n, a0, len, flen);
    for(unsigned i = 0; i < len && i < 80; i++) o += snprintf(h + o, sizeof h - (size_t)o, "%02x", data[i]);
    o += snprintf(h + o, sizeof h - (size_t)o, "\n");
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/parse.mark", 0x441 /*O_WRONLY|O_CREAT|O_APPEND*/, 0644);
    if(fd >= 0){ syscall(__NR_write, fd, h, (long)o); syscall(__NR_close, fd); }
    lg("parse MARK #%d len=%u\n", n, len);
}
static int hot_mark(const char* sym){
    static unsigned long done_addr = 0;
    void* fn = dlsym(RTLD_DEFAULT, sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("hotmark: no sym %s\n", sym); return 0; }
    if(done_addr && done_addr == (((unsigned long)fn) & ~1UL)){ return 1; }   /* 只装一次 */
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    unsigned* at = (unsigned*)addr;
    unsigned w0 = at[0], w1 = at[1];
    void* page = (void*)syscall(__NR_mmap2, 0, 4096, 7, 0x22, -1, 0);
    if((long)page < 0 && (long)page > -4096){ lg("hotmark: mmap fail\n"); return 0; }
    unsigned* pw = (unsigned*)page;
    unsigned short* s = (unsigned short*)page;
    pw[0] = w0;   /* 原始第 1 条 */
    pw[1] = w1;   /* 原始第 2 条 */
    s[4] = 0x4B02;  /* @8  ldr r3,[pc,#8] -> @20 */
    s[5] = 0x4798;  /* @10 blx r3 */
    s[6] = 0x4B02;  /* @12 ldr r3,[pc,#8] -> @24 */
    s[7] = 0x4718;  /* @14 bx r3 */
    s[8] = 0xBF00; s[9] = 0xBF00;
    *(unsigned long*)((char*)page + 20) = (unsigned long)(void*)&ae5_parse_mark;
    *(unsigned long*)((char*)page + 24) = (unsigned long)(addr + 8) | 1UL;
    mcu_cacheflush((unsigned long)page, (unsigned long)page + 32);
    mcu_patch_page(addr);
    unsigned short* h = (unsigned short*)addr;
    h[0] = 0x4B00;   /* ldr r3,[pc,#0] -> addr+4 */
    h[1] = 0x4718;   /* bx r3 */
    *(unsigned long*)(addr + 4) = ((unsigned long)page) | 1UL;
    mcu_cacheflush(addr, addr + 8);
    done_addr = addr;
    lg("hotmark %s @%p -> stub %p (orig=%08x %08x)\n", sym, (void*)addr, page, w0, w1);
    return 1;
}
/* cfcpskip / cfcpunskip：运行时把 CfcpControl::startReport() 改成直接 return 0，
 * 绕过它内部的 setIntVehiclePropValue（那条 TX 路径依赖 mempool，RX 用不到）。
 * 只改内存，不碰固件文件；cfcpunskip 可原样恢复。 */
static unsigned long g_sr_addr = 0;
static unsigned g_sr_saved = 0;
static int g_sr_patched = 0;
static void cfcp_skip_startreport(int on){
    void* fn = dlsym(RTLD_DEFAULT, "_ZN11CfcpControl11startReportEv");
    if(!fn) fn = qsym("_ZN11CfcpControl11startReportEv");
    if(!fn){ lg("cfcpskip: no symbol\n"); return; }
    unsigned long addr = ((unsigned long)fn) & ~1UL;
    if(on){
        if(g_sr_patched) return;
        g_sr_addr = addr;
        g_sr_saved = *(unsigned*)addr;
        mcu_patch_page(addr);
        *(unsigned*)addr = 0x47702000u;   /* movs r0,#0 ; bx lr */
        mcu_cacheflush(addr, addr + 4);
        g_sr_patched = 1;
        lg("cfcpskip: startReport patched @%p (orig=0x%x)\n", (void*)addr, g_sr_saved);
    } else {
        if(!g_sr_patched) return;
        mcu_patch_page(g_sr_addr);
        *(unsigned*)g_sr_addr = g_sr_saved;
        mcu_cacheflush(g_sr_addr, g_sr_addr + 4);
        g_sr_patched = 0;
        lg("cfcpskip: startReport restored\n");
    }
}
/* vsconnect：按 vtable 扫描找 VehicleSignalModule 实例，并调用 connectSlots() */
static void* scan_find_vtable(void* vtable_ptr, int* out_n){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
    if(fd < 0) return 0;
    char buf[8192]; long n = syscall(__NR_read, fd, buf, sizeof buf - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return 0;
    buf[n] = 0;
    void* first = 0; int cnt = 0;
    char* ln = buf;
    while(ln && *ln){
        char* e = strchr(ln, '\n'); if(e) *e = 0;
        unsigned long a = 0, b = 0; char perm[8] = {0};
        if(sscanf(ln, "%lx-%lx %7s", &a, &b, perm) == 3 && strchr(perm, 'w')){
            unsigned long sz = b - a;
            if(sz <= (unsigned long)64*1024*1024){
                unsigned long* p = (unsigned long*)a;
                for(unsigned long off = 0; off < sz/sizeof(unsigned long); off++){
                    if(p[off] == (unsigned long)vtable_ptr){
                        cnt++;
                        if(!first) first = (void*)(a + off*sizeof(unsigned long));
                        if(cnt > 8) break;
                    }
                }
            }
        }
        ln = e ? e + 1 : 0;
    }
    if(out_n) *out_n = cnt;
    return first;
}
/* ---- 抓 VehicleSignalPlugin 实例：hook 其 initial() ---- */
static volatile int g_vs_plugin_hooked = 0;
static void* vs_plugin_hook_thread(void*){
    for(int i = 0; i < 2400 && !g_vs_plugin_hooked; i++){
        void* fn = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalPlugin7initialEv");
        if(fn){
            hot_hit("_ZN19VehicleSignalPlugin7initialEv", 71);
            g_vs_plugin_hooked = 1;
            lg("vsplugin: initial() hooked @%p\n", fn);
            break;
        }
        struct timespec q = {0, 50000000};
        syscall(__NR_nanosleep, &q, 0);
    }
    return 0;
}
static volatile int g_vs_module_hooked = 0;
static void* vs_module_hook_thread(void*){
    for(int i = 0; i < 2400 && !g_vs_module_hooked; i++){
        void* fn = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModuleC1Ev");
        if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModuleC2Ev");
        if(fn){
            hot_hit("_ZN19VehicleSignalModuleC1Ev", 72);
            g_vs_module_hooked = 1;
            lg("vsmodule: ctor hooked @%p\n", fn);
            break;
        }
        struct timespec q = {0, 50000000};
        syscall(__NR_nanosleep, &q, 0);
    }
    return 0;
}
static volatile int g_vs_misc_hooked = 0;
static void* vs_misc_hook_thread(void*){
    const char* syms[] = { "_ZN19VehicleSignalPlugin7startupEv", "_ZN19VehicleSignalPlugin12getModuleObjEv", 0 };
    int ids[] = { 74, 75 };
    for(int i = 0; i < 2400 && !g_vs_misc_hooked; i++){
        int done = 1;
        for(int k = 0; syms[k]; k++){
            void* fn = dlsym(RTLD_DEFAULT, syms[k]);
            if(fn){ hot_hit(syms[k], ids[k]); }
            else done = 0;
        }
        if(done){ g_vs_misc_hooked = 1; lg("vsmisc: startup/getModuleObj hooked\n"); break; }
        struct timespec q = {0, 50000};
        syscall(__NR_nanosleep, &q, 0);
    }
    return 0;
}
/* ---- 安全探测：SIGSEGV 时 longjmp 回来，避免探测野指针把固件搞崩 ---- */
#include <setjmp.h>
#include <signal.h>
static sigjmp_buf g_probe_jb;
static volatile sig_atomic_t g_probe_on = 0;
static struct sigaction g_old_segv;
static void ae5_segv_handler(int sig, siginfo_t* si, void* ctx){
    (void)si; (void)ctx;
    if(g_probe_on){ g_probe_on = 0; siglongjmp(g_probe_jb, 1); }
    sigaction(SIGSEGV, &g_old_segv, 0);
    raise(sig);
}
static void ae5_install_probe(void){
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ae5_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, 0);
    sigaction(SIGILL, &sa, 0);
}
static int probe_ptr(void* addr, void** out){
    if(g_probe_on || !addr) return 0;
    if(sigsetjmp(g_probe_jb, 1)){ g_probe_on = 0; return 0; }
    g_probe_on = 1;
    *out = *(void**)addr;
    g_probe_on = 0;
    return 1;
}
static void* probe_call(void* fn){
    if(!fn || g_probe_on) return 0;
    if(sigsetjmp(g_probe_jb, 1)){ g_probe_on = 0; return 0; }
    g_probe_on = 1;
    void* r = ((void*(*)(void))fn)();
    g_probe_on = 0;
    return r;
}
/* 安全地找插件实例：module = [plugin+16]，vtable 命中即为目标 */
static void vs_find_safe(void){
    ae5_install_probe();   /* 在应用装完自己的处理后再装，确保我们的生效 */
    /* 优先：直接读全局 gModuleManager，避免调用 self() */
    void* mm = 0;
    void* gsym = dlsym(RTLD_DEFAULT, "_ZN14spappframework14gModuleManagerE");
    lg("vssafe: gModuleManager=%p\n", gsym);
    if(gsym){ void* v = 0; if(probe_ptr(gsym, &v)) mm = v; lg("vssafe: *(gModuleManager)=%p\n", mm); }
    if(!mm){
        void* self = qsym("_ZN14spappframework13ModuleManager4selfEv");
        if(!self) self = dlsym(RTLD_DEFAULT, "_ZN14spappframework13ModuleManager4selfEv");
        lg("vssafe: fallback self=%p\n", self);
        mm = probe_call(self);
    }
    lg("vssafe: mm=%p\n", mm);
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    if(!mm || !want){ lg("vssafe: mm=%p want=%p\n", mm, want); return; }
    void* found_plugin = 0; void* found_mod = 0; int found_off = -1;
    for(int off = 0; off < 2048; off += 4){
        void* p = 0;
        if(!probe_ptr((char*)mm + off, &p) || !p) continue;
        unsigned long up = (unsigned long)p;
        if(up < 0x10000 || up > 0x80000000UL) continue;
        void* m = 0;
        if(!probe_ptr((char*)p + 16, &m) || !m) continue;
        void* vp = 0;
        if(!probe_ptr(m, &vp)) continue;
        if(vp == want){ found_plugin = p; found_mod = m; found_off = off; break; }
    }
    lg("vssafe: plugin=%p module=%p (mm+0x%x)\n", found_plugin, found_mod, found_off);
    if(found_mod){
        void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
        if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
        if(cs){
            if(sigsetjmp(g_probe_jb, 1) == 0){
                g_probe_on = 1;
                ((void(*)(void*))cs)(found_mod);
                g_probe_on = 0;
                lg("vssafe: connectSlots(%p) OK\n", found_mod);
            } else { g_probe_on = 0; lg("vssafe: connectSlots 崩了（已拦下）\n"); }
        }
    }
}
/* 不打钩子：从 ModuleManager 单例结构里扫出插件实例（plugin+16 = module） */
/* setitem4:<hex> —— 调固件 Api_VeData::api_logic_setItem4(buf)，伪造车辆设置位 */
static void set_item4(const char* hex){
    void* gi = dlsym(RTLD_DEFAULT, "_ZN10Api_VeData11getInstanceEv");
    if(!gi) gi = qsym("_ZN10Api_VeData11getInstanceEv");
    void* fn = dlsym(RTLD_DEFAULT, "_ZN10Api_VeData18api_logic_setItem4EPh");
    if(!fn) fn = qsym("_ZN10Api_VeData18api_logic_setItem4EPh");
    if(!gi || !fn){ lg("setitem4: gi=%p fn=%p\n", gi, fn); return; }
    void* inst = ((void*(*)(void))gi)();
    unsigned char buf[16]; memset(buf, 0, sizeof buf);
    int n = 0;
    for(const char* p = hex; p[0] && p[1] && n < 16; p += 2){
        char b[3] = { p[0], p[1], 0 };
        buf[n++] = (unsigned char)strtol(b, 0, 16);
    }
    lg("setitem4: inst=%p bytes=%d\n", inst, n);
    ((void(*)(void*, unsigned char*))fn)(inst, buf);
    lg("setitem4: called, buf0=%02x buf1=%02x\n", buf[0], buf[1]);
}
static void vs_find_scan(void){
    void* self = qsym("_ZN14spappframework13ModuleManager4selfEv");
    if(!self) self = dlsym(RTLD_DEFAULT, "_ZN14spappframework13ModuleManager4selfEv");
    if(!self){ lg("vsscan: no self\n"); return; }
    void* mm = ((void*(*)(void))self)();
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    lg("vsscan: mm=%p want=%p\n", mm, want);
    if(!mm || !want) return;
    void* found_plugin = 0; void* found_mod = 0; int found_off = -1;
    for(int off = 0; off < 4096; off += 4){
        void* p = *(void**)((char*)mm + off);
        unsigned long up = (unsigned long)p;
        if(up < 0x10000 || up > 0x80000000UL) continue;
        void* m = *(void**)((char*)p + 16);
        unsigned long um = (unsigned long)m;
        if(um < 0x10000 || um > 0x80000000UL) continue;
        void* vp = *(void**)m;
        if(vp == want){ found_plugin = p; found_mod = m; found_off = off; break; }
    }
    lg("vsscan: plugin=%p module=%p (mm+0x%x)\n", found_plugin, found_mod, found_off);
    if(found_mod){
        void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
        if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
        if(cs){ ((void(*)(void*))cs)(found_mod); lg("vsscan: connectSlots(%p) done\n", found_mod); }
    }
}
extern "C" void ae5_vs_gui(void* theme, int arg){ (void)theme; (void)arg; lg("ae5_vs_gui: GUI 线程调用 vs_connect\n"); vs_connect(); }

extern "C" void ae5_gui_stand(void* theme, int arg){
    (void)theme;
    void* w = find_dash_widget();
    if(!w){ lg("gui_stand: no dash widget\n"); return; }
    void* fn = act_sym("_ZN10BaseWidget17update_side_standEi");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN10BaseWidget17update_side_standEi");
    if(!fn){ lg("gui_stand: no update_side_stand\n"); return; }
    ((void(*)(void*, int))fn)(w, arg);
    lg("gui_stand: update_side_stand(%d) done\n", arg);
}

extern "C" void ae5_gui_gear(void* theme, int arg){
    (void)theme;
    void* w = find_dash_widget();
    if(!w){ lg("gui_gear: no dash widget\n"); return; }
    void* fn = act_sym("_ZN10BaseWidget16update_gear_dataEi");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN10BaseWidget16update_gear_dataEi");
    if(!fn){ lg("gui_gear: no update_gear_data\n"); return; }
    ((void(*)(void*, int))fn)(w, arg);
    lg("gui_gear: update_gear_data(%d) done\n", arg);
}

static void vs_peek(void){
    lg("vspeek: plugin=%p module=%p\n", g_vs_plugin, g_vs_module);
    if(!g_vs_plugin){ lg("vspeek: 无插件实例\n"); return; }
    for(int off = 0; off < 40; off += 4){
        void* p = *(void**)((char*)g_vs_plugin + off);
        lg("  plugin+0x%02x = %p\n", off, p);
    }
    void* m = *(void**)((char*)g_vs_plugin + 16);
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    lg("vspeek: [plugin+16]=%p vptr=%p want=%p\n", m, m ? *(void**)m : 0, want);
}

static void vs_connect4(void){
    lg("vsconnect4: impl=%p\n", g_vs_impl);
    if(!g_vs_impl){ lg("vsconnect4: 未捕获 Impl（updateInfo 可能未触发）\n"); return; }
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    void* mod = 0; int off_hit = -1;
    for(int off = 0; off < 256; off += 4){
        void* p = *(void**)((char*)g_vs_impl + off);
        if(!p) continue;
        if((unsigned long)p < 0x1000) continue;
        void* vp = *(void**)p;
        if(vp == want){ mod = p; off_hit = off; break; }
    }
    lg("vsconnect4: module=%p (impl+0x%x) want=%p\n", mod, off_hit, want);
    if(!mod) return;
    void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
    if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
    if(cs){ ((void(*)(void*))cs)(mod); lg("vsconnect4: connectSlots(%p) done\n", mod); }
}
static void* vs_impl_hook_thread(void*){
    for(int i = 0; i < 2400; i++){
        void* fn = dlsym(RTLD_DEFAULT, "_ZN23VehicleSignalModuleImpl10updateInfoEv");
        if(fn){ hot_hit("_ZN23VehicleSignalModuleImpl10updateInfoEv", 73); lg("vsmodule: updateInfo hooked @%p\n", fn); break; }
        struct timespec q = {0, 50000000};
        syscall(__NR_nanosleep, &q, 0);
    }
    return 0;
}
static void vs_connect3(void){
    lg("vsconnect3: module=%p\n", g_vs_module);
    if(!g_vs_module){ lg("vsconnect3: 未捕获模块实例\n"); return; }
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    void* vp = *(void**)g_vs_module;
    lg("vsconnect3: vptr=%p want=%p\n", vp, want);
    if(vp != want){ lg("vsconnect3: vtable mismatch，跳过\n"); return; }
    void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
    if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
    if(cs){ ((void(*)(void*))cs)(g_vs_module); lg("vsconnect3: connectSlots(%p) done\n", g_vs_module); }
}
static void vs_connect2(void){
    lg("vsconnect2: plugin=%p\n", g_vs_plugin);
    if(!g_vs_plugin){ lg("vsconnect2: 未捕获到插件实例（可能 initial 已执行过）\n"); return; }
    void* gmo = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalPlugin12getModuleObjEv");
    if(!gmo) gmo = qsym("_ZN19VehicleSignalPlugin12getModuleObjEv");
    if(!gmo){ lg("vsconnect2: no getModuleObj\n"); return; }
    void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
    void* want = vtv ? (void*)((char*)vtv + 8) : 0;
    void* mod = 0; void* vp = 0;
    /* 约定1：普通指针返回 */
    {
        void* m1 = ((void*(*)(void*))gmo)(g_vs_plugin);
        void* v1 = m1 ? *(void**)m1 : 0;
        lg("vsconnect2: direct ret=%p vptr=%p\n", m1, v1);
        if(v1 == want){ mod = m1; vp = v1; }
    }
    /* 约定2：sret */
    if(!mod){
        unsigned long ret[2] = {0, 0};
        ((void(*)(void*, void*))gmo)(ret, g_vs_plugin);
        void* m2 = (void*)ret[0];
        void* v2 = m2 ? *(void**)m2 : 0;
        lg("vsconnect2: sret ret=%p,%p vptr=%p\n", (void*)ret[0], (void*)ret[1], v2);
        if(v2 == want){ mod = m2; vp = v2; }
        else if (ret[1]) { void* v3 = *(void**)ret[1]; if(v3 == want){ mod = (void*)ret[1]; vp = v3; } }
    }
    if(vp != want){ lg("vsconnect2: module vtable mismatch\n"); return; }
    void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
    if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
    if(cs){ ((void(*)(void*))cs)(mod); lg("vsconnect2: connectSlots(%p) done\n", mod); }
}
static void vs_connect(void){
    void* qctor = qsym("_ZN7QStringC1EPKc");
    if(!qctor) qctor = dlsym(RTLD_DEFAULT, "_ZN7QStringC1EPKc");
    void* self  = qsym("_ZN14spappframework13ModuleManager4selfEv");
    if(!self) self = dlsym(RTLD_DEFAULT, "_ZN14spappframework13ModuleManager4selfEv");
    if(!qctor || !self){ lg("vsconnect: qctor=%p self=%p\n", qctor, self); return; }
    /* 先取单例（此前成功顺序），再构造 QString */
    void* mm = ((void*(*)(int))self)(0);
    lg("vsconnect: mm=%p\n", mm);
    unsigned char qs[16]; memset(qs, 0, sizeof qs);
    ((void(*)(void*, const char*))qctor)(qs, "vehiclesignalmodule");
    lg("vsconnect: QString d=%p\n", *(void**)qs);
    if(!mm) return;
    void* gm = qsym("_ZN14spappframework17ModuleManagerImpl9getModuleERK7QString");
    if(!gm) gm = dlsym(RTLD_DEFAULT, "_ZN14spappframework17ModuleManagerImpl9getModuleERK7QString");
    void* ms = qsym("_ZN14spappframework17ModuleManagerImpl14moduleStartupERK7QString");
    if(!ms) ms = dlsym(RTLD_DEFAULT, "_ZN14spappframework17ModuleManagerImpl14moduleStartupERK7QString");
    lg("vsconnect: getModule=%p moduleStartup=%p\n", gm, ms);
    if(gm){
        unsigned long ret[2] = {0, 0};
        ((void(*)(void*, void*, void*))gm)(ret, mm, qs);
        lg("vsconnect: getModule ret=%p,%p\n", (void*)ret[0], (void*)ret[1]);
        void* vtv = dlsym(RTLD_DEFAULT, "_ZTV19VehicleSignalModule");
        void* want = vtv ? (void*)((char*)vtv + 8) : 0;
        void* mod = 0;
        for(int k = 0; k < 2; k++){
            void* cand = (void*)ret[k];
            if(!cand) continue;
            void* vp = *(void**)cand;
            lg("vsconnect: cand%d=%p vptr=%p want=%p\n", k, cand, vp, want);
            if(vp == want){ mod = cand; break; }
        }
        if(!mod){
            /* Qt5 新版 QSharedPointer 只有一个 d 指针，对象在 d+8 */
            void* d = (void*)ret[0];
            if(d){
                void* cand = *(void**)((char*)d + 8);
                void* vp = cand ? *(void**)cand : 0;
                lg("vsconnect: d+8 cand=%p vptr=%p\n", cand, vp);
                if(vp == want) mod = cand;
            }
        }
        if(mod){
            void* cs = dlsym(RTLD_DEFAULT, "_ZN19VehicleSignalModule12connectSlotsEv");
            if(!cs) cs = qsym("_ZN19VehicleSignalModule12connectSlotsEv");
            if(cs){ ((void(*)(void*))cs)(mod); lg("vsconnect: connectSlots(%p) done\n", mod); }
        } else lg("vsconnect: module instance not found\n");
    }
    if(ms){ ((void(*)(void*, void*))ms)(mm, qs); lg("vsconnect: moduleStartup done\n"); }
}
static void cfcp_start(int timeout){
    void* inst = 0;
    void* gi = dlsym(RTLD_DEFAULT, "_ZN11CfcpControl11getInstanceEv");
    if(!gi) gi = qsym("_ZN11CfcpControl11getInstanceEv");
    if(gi){ inst = ((void*(*)(void))gi)(); }
    lg("cfcpstart: inst=%p gi=%p\n", inst, gi);
    if(!inst) return;
    void* st = dlsym(RTLD_DEFAULT, "_ZN11CfcpControl9startCFCPEj");
    if(!st) st = qsym("_ZN11CfcpControl9startCFCPEj");
    if(st){ ((void(*)(void*, unsigned))st)(inst, (unsigned)timeout); lg("cfcpstart: startCFCP(%d) called\n", timeout); }
    void* gt = dlsym(RTLD_DEFAULT, "_ZN11CfcpControl12getThreadRunEv");
    if(!gt) gt = qsym("_ZN11CfcpControl12getThreadRunEv");
    if(gt){ int run = ((int(*)(void*))gt)(inst); lg("cfcpstart: getThreadRun()=%d\n", run); }
}
static void gui_set_gear(int gear){
    if(gear < 0) return;
    void* t = theme_instance();
    if(!t) return;
    *(int*)((char*)t + 1412) = gear;
    g_hook_gear = gear;
    lg("guihook gearinfo=%d\n", gear);
}
/* 只调用固件自己的布局函数（GUI 线程执行），不做任何手工摆图元。
 * ride=1: DashGearInfo=ride_gear（默认 4）；ride=0: park_gear（默认 2） */
static void invoke_dash(const char* method);
static int g_profile_ride_gear = 4;
static int g_profile_park_gear = 2;
/* 真车 MCU 每 100ms 都会重发一遍灯状态，READY 这类灯是"持续喂"才稳得住的。
   这里做同样的周期重放：只重发 READY 灯这一个信号，不打日志。 */
static int g_ride_hold = -1;
static void* g_ready_sig = 0;
static void ride_hold_tick(){
    if(g_ride_hold < 0) return;
    if(!g_ready_sig) g_ready_sig = dlsym(RTLD_DEFAULT, "_ZN12MCUCOMModule27MCUCOM_SIGNAL_LAMP_EV_READYEi");
    if(!g_ready_sig) return;
    void* mod = mcu_module();
    if(!mod) return;
    typedef void (*fn_t)(void*, int);
    ((fn_t)g_ready_sig)(mod, g_ride_hold ? 1 : 0);
}
static void firmware_apply_layout(int ride){
    /* 走真车同一条数据通路，固件自己判场景、自己画：
     *   1) 指示光灯帧 lamp[12] 的 bits[3:2]==01 -> platformtheme::slot_delayUpdateGear()
     *      算出 theme[0x584] 并调 Animation_Setinit(SenceEnum 1) 切进骑行场景；
     *      清掉这几位就回到 P 场景。
     *   2) 顶栏 READY 字样由 MCUCOM_SIGNAL_LAMP_EV_READY(int) 驱动。
     * 两条都是 MCU 数据，不新增/不挪动任何图元。 */
    const char* lamp_ride  = "00000000000000000000000004000000";
    const char* lamp_park  = "00000000000000000000000000000000";
    mcu_frame_apply("lamp", ride ? lamp_ride : lamp_park);
    mcu_call_int("_ZN12MCUCOMModule27MCUCOM_SIGNAL_LAMP_EV_READYEi", ride ? 1 : 0);
    g_ride_hold = ride ? 1 : 0;   /* 交给 mcu_thread 周期重放 */
    lg("fw_layout: %s via lamp+ready signal\n", ride ? "ride" : "park");
}
static void widget_mem_write(int off, int val){
    void* w = find_dash_widget();
    if(!w){ lg("wmod: no dash widget\n"); return; }
    if(off < 0 || off > 0x800){ lg("wmod: bad off %d\n", off); return; }
    *(unsigned char*)((char*)w + off) = (unsigned char)(val & 0xFF);
    lg("wmod +%d = %d (w=%p)\n", off, val, w);
}
static void invoke_dash(const char* method){
    void* w = find_dash_widget();
    if(!w){ lg("invoke: no dash widget\n"); return; }
    typedef void (*fn_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    fn_t f = (fn_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f){ lg("invoke: symbol missing\n"); return; }
    QGA e; e.n = 0; e.d = 0;
    f(w, method, 1 /* QueuedConnection */, e, e, e, e, e, e, e, e, e, e, e);
    lg("invoke %s on %p (queued)\n", method, w);
}
/* 投递带一个 int 参数的槽：invokei:<方法名>=<int> */
static void invoke_dash_int(const char* method, int v){
    void* w = find_dash_widget();
    if(!w){ lg("invokei: no dash widget\n"); return; }
    typedef void (*fn_t)(void*, const char*, int, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA, QGA);
    fn_t f = (fn_t)qsym("_ZN11QMetaObject12invokeMethodEP7QObjectPKcN2Qt14ConnectionTypeE22QGenericReturnArgument16QGenericArgumentS7_S7_S7_S7_S7_S7_S7_S7_S7_");
    if(!f){ lg("invokei: symbol missing\n"); return; }
    int val = v;
    QGA e; e.n = 0; e.d = 0;
    QGA a0; a0.n = "int"; a0.d = &val;
    f(w, method, 1, e, a0, e, e, e, e, e, e, e, e, e);
    lg("invokei %s(%d) on %p (queued)\n", method, v, w);
}
static void wcall0(const char* sym){
    void* w = find_dash_widget();
    if(!w) return;
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn) return;
    typedef void (*fn_t)(void*);
    ((fn_t)fn)(w);
}
static void wcall1(const char* sym, int v){
    void* w = find_dash_widget();
    if(!w){ lg("wcall: no dash widget\n"); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("wcall: no sym %s\n", sym); return; }
    typedef void (*fn_t)(void*, int);
    ((fn_t)fn)(w, v);
    lg("wcall %s(%d) w=%p\n", sym, v, w);
}
static void wcall2(const char* sym, int a, int b){
    void* w = find_dash_widget();
    if(!w){ lg("wcall2: no dash widget\n"); return; }
    void* fn = act_sym(sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("wcall2: no sym %s\n", sym); return; }
    typedef void (*fn_t)(void*, int, int);
    ((fn_t)fn)(w, a, b);
    lg("wcall2 %s(%d,%d) w=%p\n", sym, a, b, w);
}
static void mcu_call2(const char* sym, int a, int b){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    void* mod = mcu_module();
    if(!fn || !mod){ lg("mcu call2: missing %s mod=%p fn=%p\n", sym, mod, fn); return; }
    typedef void (*fn_t)(void*, int, int);
    ((fn_t)fn)(mod, a, b);
    lg("mcu call2 %s(%d,%d)\n", sym, a, b);
}

static void vcall2(const char* sym, void* thisp, int a){
    void* fn = dlsym(RTLD_DEFAULT, sym);
    if(!fn) fn = qsym(sym);
    if(!fn){ lg("vcall: no sym %s\n", sym); return; }
    typedef long (*fn_t)(void*, int);
    long rc = ((fn_t)fn)(thisp, a);
    lg("vcall %s this=%p a=%d rc=%ld\n", sym, thisp, a, rc);
}

/* 诊断：比较 getInstance() 与 ModuleManager::getModule("mcucommodule") 是否是同一个对象 */
static void mcu_report_instances(){
    void* inst = mcu_module();
    typedef void* (*self_t)();
    self_t ms = (self_t)qsym("_ZN14spappframework13ModuleManager4selfEv");
    void* mm = ms ? ms() : 0;
    typedef void (*frm_t)(void*, const char*, int);
    frm_t frm = (frm_t)qsym("_ZN7QString8fromUtf8EPKci");
    typedef void* (*gm_t)(void*, void*);
    gm_t gm = (gm_t)qsym("_ZN14spappframework17ModuleManagerImpl9getModuleERK7QString");
    if(!gm) gm = (gm_t)qsym("_ZN14spappframework13ModuleManager9getModuleERK7QString");
    void* mod = 0;
    unsigned char qb[16]; memset(qb, 0, sizeof qb);
    if(frm && gm && mm){
        frm(qb, "mcucommodule", -1);
        mod = gm(mm, qb);
    }
    lg("mcuinst: getInstance=%p  manager=%p  getModule=%p  mm=%p  frm=%p\n",
       inst, mod, mm, (void*)(gm ? 1 : 0), (void*)(frm ? 1 : 0));
    if(mod) lg("mcuinst: manager obj class=%s\n", class_of(mod) ? class_of(mod) : "?");
    if(inst) lg("mcuinst: getInstance class=%s\n", class_of(inst) ? class_of(inst) : "?");
}
/* 开机预置：tmp/ae5.preset 里的 mod: 行在仪表建页面前就写进模块结构
 * （后端启动时会重写 tmp/ae5.mcu，所以预置值必须放在单独文件里） */
static void mcu_apply_preset(){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.preset", O_RDONLY, 0);
    if(fd < 0) return;
    char b[2048];
    long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    b[n] = 0;
    char* p = b;
    while(*p){
        char* nl = strchr(p, '\n');
        if(nl) *nl = 0;
        if(strncmp(p, "mod:", 4) == 0){
            char* eq = strchr(p, '=');
            if(eq){ *eq = 0; mcu_mem_write(atoi(p + 4), atoi(eq + 1)); }
        }
        if(strncmp(p, "hidename:", 9) == 0){
            strncpy(g_hide_name, p + 9, sizeof(g_hide_name) - 1); g_hide_name[sizeof(g_hide_name)-1] = 0;
            lg("preset hidename=%s\n", g_hide_name);
        }
        if(strncmp(p, "showname:", 9) == 0){
            strncpy(g_show_name, p + 9, sizeof(g_show_name) - 1); g_show_name[sizeof(g_show_name)-1] = 0;
            lg("preset showname=%s\n", g_show_name);
        }
        if(!nl) break;
        p = nl + 1;
    }
    lg("preset applied\n");
}
static int g_dash_last = -1;
static int g_dash_reapply = 0;
static int g_cfcp_enable = 0;   /* 默认不喂帧：先让固件正常启动，按需开启 */
static int g_layout_last = -1;
static void poll_layout_file(void){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.layout", O_RDONLY, 0);
    if(fd < 0) return;
    char b[32];
    long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    b[n] = 0;
    int v = atoi(b);
    if(v == g_layout_last) return;
    g_layout_last = v;
    lg("layout file -> %d\n", v);
    void* theme = theme_instance();
    void* fn = act_sym("_ZN13platformtheme16DASHobj_showInitEb");
    if(!fn) fn = dlsym(RTLD_DEFAULT, "_ZN13platformtheme16DASHobj_showInitEb");
    if(!theme || !fn){ lg("layout: theme=%p fn=%p\n", theme, fn); return; }
    gui_set_gear(v);
    if(gui_patch("_ZN10BaseWidget25slots_get_fun_config_wordEv", theme, fn, 1))
        invoke_dash("slots_get_fun_config_word");
}
static void poll_dash_file(void){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.dash", O_RDONLY, 0);
    if(fd < 0) return;
    char b[32];
    long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    b[n] = 0;
    int v = atoi(b);
    if(v == g_dash_last) return;
    g_dash_last = v;
    g_fb_noR = (v == 1);
    lg("dash file -> %d\n", v);
    g_dash_reapply = 0;
    firmware_apply_layout(v);
}
/* 周期性把「上一次喂过的值」整套重发一遍。
 * 原因：shim 的 mcu 线程启动得比活动库建控件早，首批信号打到空控件上就丢了；
 * 之后值不变就不再发（去重），于是单次里程/单次电耗/平均电耗/电量/续航会一直停在占位文案。
 * 每 2s 重发一次等价于真 MCU 的周期帧，界面自己会补上。 */
static void mcu_emit_one(const char* key){
    /* 只认「已经存在的」模块实例：这里调 mcu_module() 会提前 new 出一个半成品，
     * 开机 1 秒内这么干固件必崩（实测 rc=139，frame #1 就死）。 */
    void* mod = g_mcu_mod;
    if(!mod) return;
    for(int i=0;i<g_mcu_n;i++){
        if(strcmp(g_mcu[i].key, key) != 0) continue;
        if(!g_mcu[i].seen) return;
        if(!g_mcu[i].fn) g_mcu[i].fn = dlsym(RTLD_DEFAULT, g_mcu[i].sym);
        if(!g_mcu[i].fn) return;
        if(strcmp(g_mcu[i].key, "cruise") == 0) mcu_cruise_bits(mod, g_mcu[i].last);
        typedef void (*sig_t)(void*, int);
        ((sig_t)g_mcu[i].fn)(mod, g_mcu[i].last);
        return;
    }
}

static void mcu_reapply(){
    void* mod = g_mcu_mod;
    if(!mod) return;
    typedef void (*sig_t)(void*, int);
    for(int i=0;i<g_mcu_n;i++){
        if(!g_mcu[i].seen) continue;
        /* speed 不能重发：updateViewSpeed 连续收到同值会把数字动画重置回 0 */
        if(strcmp(g_mcu[i].key, "speed") == 0) continue;
        /* rev / rev_assist 不重发：这两条是"事件型"状态位，
         * 重发会让 fault#133 灰条常驻、倒挡助力一直挂在激活态。
         * 真车里它们是整车条件驱动的一次性跳变，这里只保留一次性下发。 */
        if(strcmp(g_mcu[i].key, "rev") == 0) continue;
        if(strcmp(g_mcu[i].key, "rev_assist") == 0) continue;
        if(!g_mcu[i].fn) g_mcu[i].fn = dlsym(RTLD_DEFAULT, g_mcu[i].sym);
        if(g_mcu[i].fn){
            if(strcmp(g_mcu[i].key, "cruise") == 0) mcu_cruise_bits(mod, g_mcu[i].last);
            ((sig_t)g_mcu[i].fn)(mod, g_mcu[i].last);
        }
    }
}

static int g_reap_ticks = 0;
static int g_spd_ticks = 0;
/* 倒挡的“按住 BACK”状态：1=按住，0=松开。真车是长按 BACK 进倒挡、松手就退出。 */
static void rev_set_hold(int nv){
    if(g_rsub_on && !nv && g_rev_state){
        g_rev_state = 0;
        g_rev_redraw = 1;          /* GUI 线程：换回普通卡 + 重画车速 */
        g_rev_show = 0;
        lg("REV 松手 -> 退出倒挡（重画车速 %d）\n", g_last_speed);
    }
    g_rsub_on = nv;
    if(nv && !g_rev_state && g_last_speed == 0){
        /* 按住 BACK 且车速为 0：立刻进倒挡（不等下一次 updateViewSpeed） */
        g_rev_state = 1;
        g_rev_show = 3;
        lg("REV 进入[hold] v=0 -> 倒挡态\n");
    }
    if(!nv && g_rev_shown == 3 && g_rev_show < 0){
        g_rev_show = 0;            /* 兜底：松手一定换回普通卡 */
        g_rev_state = 0;
    }
    lg("REV hold=%d\n", nv);
}
/* 按住状态单独走 tmp/ae5.rev 这个文件（内容 '1'/'0'），
   不和 ae5.mcu 里那堆一次性命令混在一起，避免被顶掉。 */
static void poll_rev_hold(){
    static int last = -1;
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.rev", O_RDONLY, 0);
    if(fd < 0) return;
    char c = 0;
    long n = syscall(__NR_read, fd, &c, 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    int v = (c == '1') ? 1 : 0;
    if(v == last) return;
    last = v;
    rev_set_hold(v);
}
static void* mcu_thread(void*){
    int boot_ticks = 0;
    for(;;){
        /* 100ms → 33ms：这是所有 MCU 信号进固件的总节拍。原来 10Hz 的上限直接
         * 决定了仪表最多 4~5 次/秒重绘（GUI 上看着“帧率很低”）。改成 30Hz 后
         * 车速/电量/里程这些值的下发延迟压到 ~33ms，固件自己按信号重绘就能到 20fps+。 */
        struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 33000000;
        syscall(__NR_nanosleep, &ts, 0);
        /* 头 8 秒不读指令：太早调 getInstance() 会自己造出一个半成品模块，固件直接崩 */
        if(boot_ticks < 3){ boot_ticks++; continue; }
        if(boot_ticks == 3){ boot_ticks++; mcu_apply_preset(); continue; }
        if(boot_ticks < 240){ boot_ticks++; continue; }     /* 前 8s（240×33ms）让固件自己把模块建起来 */
        if(++g_reap_ticks >= 20){ g_reap_ticks = 0; mcu_reapply(); }
        poll_rev_hold();
        /* 车速交给包内 mod 的文件通道 + 信号槽一起走，这里只保留慢心跳保活。
         * 注意：不能每帧都调 update_speed_data/refresh_speed —— 那是 GUI 线程的东西，
         * 从工作线程直接调实测必崩（rc=139，segv.log 里能看到）。 */
        /* 车速改走 vehicle_info1 帧（20 字节，模块自己判断变化后发 WHEEL_SPD），
         * 不再反复调信号槽 —— 反复调会让中间大数字在“值/0”之间翻转。 */
        g_spd_ticks++;
        poll_dash_file();
        poll_layout_file();
        ride_hold_tick();
        if(++g_qdoc_tick >= 30){     /* ≈1s：每秒新建/销毁了多少份 QTextDocument、setDocument 调了几次 */
            g_qdoc_tick = 0;
            lg("QTDOC ctor=%lu dtor=%lu setdoc=%lu | item_ctor=%lu setPlainText=%lu | paint n=%lu avg=%.1fms | upd=%lu rp=%lu draw=%lu\n",
               g_qdoc_c, g_qdoc_d, g_setdoc, g_qti_c, g_qti_st, g_pt_n, g_pt_n ? (double)g_pt_us / 1000.0 / (double)g_pt_n : 0.0, g_upd_n, g_rp_n, g_di_n);
            g_pt_n = 0; g_pt_us = 0;
        }
        if(g_hook_busy){
            g_hook_ticks++;
            if(g_stub_done || g_hook_ticks > 100){ gui_restore(); }
        }
        int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.mcu", O_RDONLY, 0);
        if(fd < 0){ g_ota_active = 0; continue; }
        char b[4096];
        long n = syscall(__NR_read, fd, b, sizeof b - 1);
        syscall(__NR_close, fd);
        if(n <= 0){ g_ota_active = 0; continue; }
        b[n] = 0;
        char* p = b;
        int ota_seen = 0;
        while(*p){
            char* nl = strchr(p, '\n');
            if(nl) *nl = 0;
            char* eq = strchr(p, '=');
            /* ===== 只允许固件自己渲染：禁用所有「手工摆图元」命令 ===== */
            {
                static const char* banned[] = {
                    "spset:", "spmove:", "spscale:", "sportadd", "sportmode:", "sportshow:",
                    "sport:", "pghide:", "pgshow:", "hidename:", "showname:", 0
                };
                int isb = 0;
                for(int bi = 0; banned[bi]; bi++)
                    if(strncmp(p, banned[bi], strlen(banned[bi])) == 0){ isb = 1; break; }
                if(isb){ lg("cmd disabled (firmware-render only): %s\n", p); goto next_line; }
            }
            if(strncmp(p, "vt:", 3) == 0){
                int seq = atoi(p + 3);
                if(seq == g_dbg_seq) goto next_line;
                g_dbg_seq = seq;
                typedef void* (*getter_t)();
                getter_t aw = (getter_t)qsym("_ZN12QApplication12activeWindowEv");
                void* w = aw ? aw() : 0;
                if(w) vt_dump(w); else lg("vt: no active window\n");
                goto next_line;
            }
            if(strncmp(p, "tree:", 5) == 0){
                int seq = atoi(p + 5);
                if(seq == g_dbg_seq) goto next_line;
                g_dbg_seq = seq;
                typedef void* (*getter_t)();
                getter_t aw = (getter_t)qsym("_ZN12QApplication12activeWindowEv");
                void* w = aw ? aw() : 0;
                lg("tree: activeWindow=%p\n", w);
                if(w) tree_dump(w, 0);
                goto next_line;
            }
            if(strncmp(p, "fcalli:", 7) == 0){
                char* eq2 = strchr(p + 7, '=');
                if(eq2){ *eq2 = 0; fcall(p + 7, 1, atoi(eq2 + 1)); }
                goto next_line;
            }
            if(strncmp(p, "fcall:", 6) == 0){
                fcall(p + 6, 0, 0);
                goto next_line;
            }
            if(strncmp(p, "tinvokei:", 9) == 0){
                *eq = 0;
                theme_invoke_int(p + 9, atoi(eq + 1));
                goto next_line;
            }
            if(strncmp(p, "mute:", 5) == 0){
                char* q = (char*)(p + 5);
                while(*q && *q != ',' && *q != ' '){ q++; }
                int save = *q; *q = 0;
                add_mute(p + 5);
                *q = (char)save;
                goto next_line;
            }
            if(strncmp(p, "hidename:", 9) == 0){
                strncpy(g_hide_name, p + 9, sizeof(g_hide_name) - 1);
                g_hide_name[sizeof(g_hide_name)-1] = 0;
                lg("hidename=%s\n", g_hide_name);
                goto next_line;
            }
            if(strncmp(p, "showname:", 9) == 0){
                strncpy(g_show_name, p + 9, sizeof(g_show_name) - 1);
                g_show_name[sizeof(g_show_name)-1] = 0;
                lg("showname=%s\n", g_show_name);
                goto next_line;
            }
            if(strncmp(p, "sportshow:", 10) == 0){
                int vis = atoi(p + 10);
                if(g_sport_obj){
                    void* fn = qsym("_ZN13QGraphicsItem10setVisibleEb");
                    if(fn){ ((void(*)(void*, bool))fn)((char*)g_sport_obj + 8, vis != 0); lg("sportshow %p vis=%d\n", g_sport_obj, vis); }
                } else lg("sportshow: no object\n");
                goto next_line;
            }
            if(strncmp(p, "fspd:", 5) == 0){
                g_force_speed = atoi(p + 5);
                lg("fspd=%d\n", g_force_speed);
                goto next_line;
            }
            if(strncmp(p, "vgear:", 6) == 0){
                g_force_gear = atoi(p + 6);
                g_gear_poke = 1;
                lg("vgear=%d (poke on)\n", g_force_gear);
                goto next_line;
            }
            if(strncmp(p, "rev:", 4) == 0){
                g_force_gear = atoi(p + 4);
                g_gear_poke = 0;
                g_rev_req = g_force_gear;
                lg("rev=%d (one-shot updateReverseAssist)\n", g_force_gear);
                goto next_line;
            }
            if(strncmp(p, "h5:", 3) == 0){
                g_force_h = atoi(p + 3);
                g_gear_poke = 0;
                g_hslot_req = 1;
                lg("h5=%d (info2[5] forced, one-shot slot_updateViewGear)\n", g_force_h);
                goto next_line;
            }
            /* 这四个是一次性调试命令，但 ae5.mcu 会被后端每轮重写、启动时也会重放，
               同一行内容只认一次，否则开机就自动执行上一次的命令（曾因此启动即崩）。 */
            if(strncmp(p, "slot4", 5) == 0 || strncmp(p, "show4", 5) == 0 ||
               strncmp(p, "info4:", 6) == 0 || strncmp(p, "info:", 5) == 0 ||
               strncmp(p, "rlet4:", 6) == 0 || strncmp(p, "t4set:", 6) == 0 || strncmp(p, "vgx:", 4) == 0){
                static time_t t_boot = 0;
                if(!t_boot) t_boot = time(NULL);
                if(time(NULL) - t_boot < 20) goto next_line;  /* 启动 20s 内不认（ae5.mcu 启动会重放旧命令） */
                static char l1[96]; static int h1 = 0;
                char t1[96]; snprintf(t1, sizeof t1, "%s", p);
                if(h1 && strcmp(l1, t1) == 0) goto next_line;
                strncpy(l1, t1, sizeof l1 - 1); l1[sizeof l1 - 1] = 0; h1 = 1;
            }
            if(strncmp(p, "slot4", 5) == 0){  /* 对真实 DashTheme04 调 slot_updateViewGear() */
                g_slot4_req = (p[5] == ':') ? atoi(p + 6) : 1;
                lg("slot4 req=%d\n", g_slot4_req);
                goto next_line;
            }
            if(strncmp(p, "show4", 5) == 0){  /* 对真实 DashTheme04 调 BaseTheme::showViewGear() */
                g_show4_req = (p[5] == ':') ? atoi(p + 6) : 1;
                lg("show4 req=%d\n", g_show4_req);
                goto next_line;
            }
            if(strncmp(p, "rsub:", 5) == 0){  /* rsub:1 = 按住 BACK（长按进倒挡，松手退出，且只有车速 0 才进） */
                rev_set_hold((p[6] != '0') ? 1 : 0);
                goto next_line;
            }
            if(strncmp(p, "vgx:", 4) == 0){  /* vgx:<n> = 调固件自己的 platformtheme::updateViewGear(n) */
                g_vgx_req = atoi(p + 4);
                lg("vgx=%d req\n", g_vgx_req);
                goto next_line;
            }
            if(strncmp(p, "t4set:", 6) == 0){  /* t4set:<hex偏移>=<十进制值>，写真实 DashTheme04 对象内部 */
                unsigned off = 0; int val = 0;
                if(sscanf(p + 6, "%x=%d", &off, &val) == 2){ g_t4set_off = off; g_t4set_val = val; g_t4set_req = 1; lg("t4set [+0x%x]=%d req\n", off, val); }
                else lg("t4set: bad args '%s'\n", p);
                goto next_line;
            }
            if(strncmp(p, "rlet4:", 6) == 0){  /* 往真实 DashTheme04 的挡位文本项写字符（固件自己的项渲染字形） */
                g_rlet4_req = p[6] ? p[6] : 'R';
                lg("rlet4=%c req\n", g_rlet4_req);
                goto next_line;
            }
            if(strncmp(p, "info4:", 6) == 0){  /* 对真正在显示的那个主题 DashTheme04 调 INFOobj_show */
                g_info4_req = atoi(p + 6);
                lg("info4=%d req\n", g_info4_req);
                goto next_line;
            }
            if(strncmp(p, "otashow", 7) == 0 || strncmp(p, "otaprog:", 8) == 0){
                /* 拉起固件自带的 OTA 升级页 / 推进进度条（同一条各记各的，避免 ae5.mcu 重写时重复触发） */
                if(strncmp(p, "otashow", 7) == 0){
                    ota_seen = 1;
                    g_ota_active = 1;
                    if(strcmp(g_ota_last_show, p) != 0){
                        strncpy(g_ota_last_show, p, sizeof(g_ota_last_show) - 1);
                        g_ota_last_show[sizeof(g_ota_last_show) - 1] = 0;
                        g_ota_req = (p[7] == ':') ? atoi(p + 8) : 1;
                        lg("otashow req=%d\n", g_ota_req);
                    }
                } else {
                    if(strcmp(g_ota_last_prog, p) != 0){
                        strncpy(g_ota_last_prog, p, sizeof(g_ota_last_prog) - 1);
                        g_ota_last_prog[sizeof(g_ota_last_prog) - 1] = 0;
                        int v = atoi(p + 8);
                        if(v < 0) v = 0;
                        if(v > 100) v = 100;
                        wcallc("Upgrade", "_ZN7Upgrade15upgradeProgressEi", v);
                        wcallc("Upgrade", "_ZN7QWidget5raiseEv", 0);
                        if(g_ota_top < 6) g_ota_top = 6;
                        lg("otaprog direct=%d\n", v);
                    }
                }
                goto next_line;
            }
            if(strncmp(p, "ecstart", 7) == 0){  /* 强制拉起固件自带的投屏(EasyConnect)界面（只执行一次） */
                { static int ec_done = 0; if(!ec_done){ ec_done = 1; g_ec_req = 1; lg("ecstart req\n"); } }
                goto next_line;
            }
            if(strncmp(p, "info:", 5) == 0){   /* 直接调固件自己的 platformtheme::INFOobj_show(DashGearInfo) */
                g_info_req = atoi(p + 5);
                lg("info=%d req\n", g_info_req);
                goto next_line;
            }
            if(strncmp(p, "revtest:", 8) == 0){ /* 探针：调 INFOobj_show(n) 前后看 0xB4/0xC4 指针与字号 */
                g_revtest_req = atoi(p + 8);
                lg("revtest=%d req\n", g_revtest_req);
                goto next_line;
            }
            if(strncmp(p, "ifobj:", 6) == 0){
                g_ifobj_req = atoi(p + 6);
                lg("ifobj=%d req\n", g_ifobj_req);
                goto next_line;
            }
            if(strncmp(p, "pinit:", 6) == 0){
                g_pinit_req = atoi(p + 6);
                lg("pinit=%d req\n", g_pinit_req);
                goto next_line;
            }
            if(strncmp(p, "psheet", 6) == 0){
                g_psheet_req = 1;
                lg("psheet req\n");
                goto next_line;
            }
            if(strncmp(p, "ginfo", 5) == 0){
                g_ginfo_req = 1;
                g_ztop_req = (strstr(p, "top") != 0) ? 1 : 0;
                lg("ginfo req top=%d\n", g_ztop_req);
                goto next_line;
            }
            if(strncmp(p, "sitems", 6) == 0){  /* 列出当前场景里所有 QGraphicsTextItem */
                g_sitems_req = 1;
                lg("sitems req\n");
                goto next_line;
            }
            if(strncmp(p, "dlgdump", 7) == 0){  /* 列出顶层弹窗控件 + 里面 QLabel 的文本 */
                g_dlg_req = 1;
                lg("dlgdump req\n");
                goto next_line;
            }
            if(strncmp(p, "dlgshow:", 8) == 0){  /* 强制 show/raise 第 n 个顶层控件（功率图层） */
                g_dlg_show_idx = atoi(p + 8);
                lg("dlgshow req %d\n", g_dlg_show_idx);
                goto next_line;
            }
            if(strncmp(p, "dlgtree:", 8) == 0){  /* 递归列出第 n 个顶层控件的子控件 */
                g_dlg_tree_idx = atoi(p + 8);
                lg("dlgtree req %d\n", g_dlg_tree_idx);
                goto next_line;
            }
            if(strncmp(p, "powauto:", 8) == 0){  /* 自动保持功率层显示开关 */
                g_pow_auto_off = !atoi(p + 8);
                lg("powauto=%d\n", !g_pow_auto_off);
                goto next_line;
            }
            if(strncmp(p, "repall", 6) == 0){  /* 强制整窗重绘，擦掉弹窗残影 */
                g_repall_req = 1;
                lg("repall req\n");
                goto next_line;
            }
            if(strncmp(p, "tfast:", 6) == 0){   /* tfast:1 把 60~500ms 的 QTimer 压到 60ms；tfast:0 恢复 */
                g_tfast = atoi(p + 6);
                lg("TFAST set %d\n", g_tfast);
                goto next_line;
            }
            if(strncmp(p, "fscap:", 6) == 0){   /* fscap:<px> 弹窗 QLabel 字号上限；0 = 不干预 */
                g_fscap = atoi(p + 6); g_lblcap = g_fscap;
                lg("FSCAP set %d\n", g_fscap);
                goto next_line;
            }
            if(strncmp(p, "flog", 4) == 0){     /* flog:1 / flog:0 字体诊断日志开关（setFont/setStyleSheet/QPainter::setFont 字号） */
                g_flog = (p[4] == ':') ? atoi(p + 5) : 1;
                {
                    char fp[256]; lg_flog_path(fp, sizeof fp);
                    if(g_flog){ int fd = (int)syscall(__NR_openat, AT_FDCWD, fp, O_WRONLY|O_CREAT|O_APPEND, 0644); if(fd>=0) syscall(__NR_close, fd); }
                    else syscall(__NR_unlinkat, AT_FDCWD, fp, 0);
                    if(g_flog){ int fd = (int)syscall(__NR_openat, AT_FDCWD, fp, O_RDONLY, 0); if(fd>=0){ syscall(__NR_close, fd); g_flog = 1; } }
                }
                lg("FLOG set %d\n", g_flog);
                goto next_line;
            }
            if(strncmp(p, "dpi", 3) == 0){   /* 打印屏幕 DPI：弹窗字号是按 DPI 换算成 px 的，DPI 不对字就撑爆 */
                typedef void* (*scr_t)();
                typedef double (*dd_t)(void*);
                typedef int (*ii_t)(void*);
                scr_t fs = (scr_t)qsym("_ZN15QGuiApplication13primaryScreenEv");
                void* sc = fs ? fs() : 0;
                dd_t f1 = (dd_t)qsym("_ZNK7QScreen19logicalDotsPerInchEv");
                dd_t f2 = (dd_t)qsym("_ZNK7QScreen20physicalDotsPerInchEv");
                lg("DPI screen=%p logical=%.2f physical=%.2f\n", sc,
                   (sc && f1) ? f1(sc) : -1.0, (sc && f2) ? f2(sc) : -1.0);
                /* Qt4 风格：QApplication::desktop()->logicalDpiX() */
                scr_t fd = (scr_t)qsym("_ZN12QApplication7desktopEv");
                if(!fd) fd = (scr_t)qsym("_ZN15QGuiApplication7desktopEv");
                void* dk = fd ? fd() : 0;
                ii_t fx = (ii_t)qsym("_ZNK15QDesktopWidget11logicalDpiXEv");
                ii_t fy = (ii_t)qsym("_ZNK15QDesktopWidget11logicalDpiYEv");
                lg("DPI desktop=%p dpiX=%d dpiY=%d\n", dk,
                   (dk && fx) ? fx(dk) : -1, (dk && fy) ? fy(dk) : -1);
                goto next_line;
            }
            if(strncmp(p, "flags", 5) == 0){   /* 查运行时开关状态 */
                lg("FLAGS rsub=%d rev=%d rsubvis=%d rvis=%d ch=%c last=%p\n",
                   g_rsub_on, g_rev_state, g_rsub_vis, g_rvis_on, (char)g_rsub_ch, g_last_txt_self);
                goto next_line;
            }
            if(strncmp(p, "rvis:", 5) == 0){   /* 常驻：把固件自己的挡位字母项钉成可见的 'R' */
                g_rvis_on = p[5] ? (p[5] != '0') : 1;
                lg("rvis=%d item=%p\n", g_rvis_on, g_last_txt_self);
                goto next_line;
            }
            if(strncmp(p, "rsubvis:", 8) == 0){ /* rsub 替换时同时顶成可见 */
                g_rsub_vis = p[8] ? (p[8] != '0') : 1;
                lg("rsubvis=%d\n", g_rsub_vis);
                goto next_line;
            }
            if(strncmp(p, "rletter:", 8) == 0){
                g_rletter_off = 0xc4;
                g_rletter_req = p[8];
                if(g_rletter_req) g_rletter_hide = 0; else g_rletter_hide = 1;
                g_rletter_use_last = 1;   /* 默认写固件自己刚写过的那个字母项（活指针） */
                lg("rletter=%c hide=%d use_last=1\n", g_rletter_req ? g_rletter_req : '0', g_rletter_hide);
                goto next_line;
            }
            if(strncmp(p, "rlet2:", 6) == 0){   /* 强制写 theme+0xc4（对照用） */
                g_rletter_off = 0xc4;
                g_rletter_req = p[6];
                if(g_rletter_req) g_rletter_hide = 0; else g_rletter_hide = 1;
                g_rletter_use_last = 0;
                lg("rlet2=%c hide=%d use_last=0\n", g_rletter_req ? g_rletter_req : '0', g_rletter_hide);
                goto next_line;
            }
            if(strncmp(p, "rsmall:", 7) == 0){   /* 写 theme+0xbc 那个第二文本项（真车 R 屏下面那行小字） */
                g_rletter_off = 0xbc;
                g_rletter_req = p[7];
                if(g_rletter_req) g_rletter_hide = 0; else g_rletter_hide = 1;
                g_rletter_use_last = 0;
                lg("rsmall=%c hide=%d off=0xbc\n", g_rletter_req ? g_rletter_req : '0', g_rletter_hide);
                goto next_line;
            }
            if(strncmp(p, "rslot:", 6) == 0){    /* 通用：rslot:<十六进制槽>:<字符>，往主题任一文本槽写一个字 */
                unsigned off = 0; char ch = 0; int got = 0;
                got = sscanf(p + 6, "%x:%c", &off, &ch);
                if(got >= 1 && off){
                    g_rletter_off = (int)off;
                    g_rletter_req = ch ? ch : 0;
                    g_rletter_hide = ch ? 0 : 1;
                    g_rletter_use_last = 0;
                    lg("rslot off=0x%x ch='%c' hide=%d\n", off, ch ? ch : '-', g_rletter_hide);
                }
                goto next_line;
            }
            if(strncmp(p, "libbase:", 8) == 0){
                log_lib_bases();
                goto next_line;
            }
            if(strncmp(p, "tmem:", 5) == 0){
                theme_mem(atoi(p + 5));
                goto next_line;
            }
            if(strncmp(p, "mread:", 6) == 0){
                module_mem(atoi(p + 6));
                goto next_line;
            }
            if(strncmp(p, "gread:", 6) == 0){
                unsigned ga = (unsigned)strtoul(p + 6, 0, 0);
                lg("gread %08x = %08x\n", ga, *(unsigned*)ga);
                goto next_line;
            }
            if(strncmp(p, "qrecv:", 6) == 0){
                void* qm = mcu_module();
                void* qf = dlsym(RTLD_DEFAULT, "_ZNK7QObject9receiversEPKc");
                static char qnb[160];
                snprintf(qnb, sizeof qnb, "%s(int)", p + 6);
                int qrc = (qf && qm) ? ((int(*)(void*, const char*))qf)(qm, qnb) : -1;
                lg("qrecv %s -> %d (f=%p mod=%p)\n", qnb, qrc, qf, qm);
                goto next_line;
            }
            if(strncmp(p, "sport:", 6) == 0){
                theme_sport_visible(atoi(p + 6));
                goto next_line;
            }
            if(strncmp(p, "pghide:", 7) == 0){
                theme_item_visible(atoi(p + 7), 0);
                goto next_line;
            }
            if(strncmp(p, "pgshow:", 7) == 0){
                theme_item_visible(atoi(p + 7), 1);
                goto next_line;
            }
            if(strncmp(p, "thememi:", 8) == 0){
                *eq = 0;
                theme_call_int(p + 8, atoi(eq + 1));
                goto next_line;
            }
            if(strncmp(p, "guihook:", 8) == 0){
                if(strcmp(g_last_gui_cmd, p) == 0) goto next_line;  /* 同一行只执行一次 */
                strncpy(g_last_gui_cmd, p, sizeof(g_last_gui_cmd) - 1); g_last_gui_cmd[sizeof(g_last_gui_cmd)-1] = 0;
                /* 语法：guihook:<槽mangled>=<目标mangled>,<arg>[,<gear>] */
                char* eqg = strchr(p + 8, '=');
                if(eqg){
                    *eqg = 0;
                    char* spec = eqg + 1;
                    char fname[192], invoke_name[96];
                    strncpy(fname, spec, sizeof(fname) - 1); fname[sizeof(fname)-1] = 0;
                    invoke_name[0] = 0;
                    int arg = 0, gear = -1;
                    char* comma = strchr(fname, ',');
                    if(comma){
                        *comma = 0;
                        arg = atoi(comma + 1);
                        char* c2 = strchr(comma + 1, ',');
                        if(c2){
                            *c2 = 0;
                            gear = atoi(c2 + 1);
                            char* c3 = strchr(c2 + 1, ',');
                            if(c3){
                                strncpy(invoke_name, c3 + 1, sizeof(invoke_name) - 1);
                                invoke_name[sizeof(invoke_name)-1] = 0;
                                /* 去掉可能带的参数括号 */
                                char* par = strchr(invoke_name, '(');
                                if(par) *par = 0;
                            }
                        }
                    }
                    void* theme = theme_instance();
                    void* fn = act_sym(fname);
                    if(!fn) fn = dlsym(RTLD_DEFAULT, fname);
                    if(theme && fn){
                        gui_set_gear(gear);
                        if(gui_patch(p + 8, theme, fn, arg) && invoke_name[0]){
                            lg("guihook fire %s\n", invoke_name);
                            invoke_dash(invoke_name);
                        }
                    } else lg("guihook: theme=%p fn=%p\n", theme, fn);
                }
                goto next_line;
            }
            if(strncmp(p, "hotmark:", 8) == 0){
                char b2[200]; strncpy(b2, p + 8, sizeof(b2) - 1); b2[sizeof(b2)-1] = 0;
                char* cm = strchr(b2, ',');
                int hid = 0;
                if(cm){ *cm = 0; hid = atoi(cm + 1); }
                hot_hit(b2, hid);
                goto next_line;
            }
            if(strncmp(p, "gotpatch", 8) == 0){ got_patch_apply(); goto next_line; }
            if(strncmp(p, "scan:", 5) == 0){
                long a = 0, c = 0, v = 1;
                char b3[128]; strncpy(b3, p + 5, sizeof(b3) - 1); b3[sizeof(b3)-1] = 0;
                char* c1 = strchr(b3, ',');
                if(c1){ *c1 = 0; a = strtol(b3, 0, 0); c = atol(c1 + 1);
                    char* c2 = strchr(c1 + 1, ','); if(c2) v = atol(c2 + 1); }
                g_scan_start = a; g_scan_left = c; g_scan_val = v;
                g_cfcp_enable = 1;
                lg("scan: start=0x%lx count=%ld val=%ld\n", a, c, v);
                goto next_line;
            }
            if(strncmp(p, "setitem4:", 9) == 0){ set_item4(p + 9); goto next_line; }
            if(strncmp(p, "vssafe", 6) == 0){ vs_find_safe(); goto next_line; }
            if(strncmp(p, "vsscan", 6) == 0){ vs_find_scan(); goto next_line; }
            if(strncmp(p, "vspeek", 6) == 0){ vs_peek(); goto next_line; }
            if(strncmp(p, "vsconnect4", 10) == 0){ vs_connect4(); goto next_line; }
            if(strncmp(p, "vsconnect3", 10) == 0){ vs_connect3(); goto next_line; }
            if(strncmp(p, "vsconnect2", 10) == 0){ vs_connect2(); goto next_line; }
            if(strncmp(p, "vsconnect", 9) == 0){ vs_connect(); goto next_line; }
            if(strncmp(p, "cfcpskip", 8) == 0){ cfcp_skip_startreport(1); goto next_line; }
            if(strncmp(p, "cfcpunskip", 10) == 0){ cfcp_skip_startreport(0); goto next_line; }
            if(strncmp(p, "cfcpon", 6) == 0){ g_cfcp_enable = 1; lg("cfcp: frame feed ON\n"); goto next_line; }
            if(strncmp(p, "cfcpoff", 7) == 0){ g_cfcp_enable = 0; lg("cfcp: frame feed OFF\n"); goto next_line; }
            if(strncmp(p, "cfcpstart:", 10) == 0){
                cfcp_start(atoi(p + 10));
                goto next_line;
            }
            if(strncmp(p, "guirestore", 10) == 0){
                gui_restore();
                goto next_line;
            }
            if(strncmp(p, "guistat", 7) == 0){
                lg("guistat patched=%d busy=%d done=%d ticks=%d slot=%s addr=0x%lx gear=%d\n",
                   g_hook_patched, g_hook_busy, g_stub_done, g_hook_ticks, g_hook_slot, g_hook_addr, g_hook_gear);
                goto next_line;
            }
            if(strncmp(p, "infoobj:", 8) == 0){
                call_infoobj(atoi(p + 8));
                goto next_line;
            }
            if(strncmp(p, "rideinfo:", 9) == 0){
                char buf[128]; strncpy(buf, p + 9, sizeof(buf) - 1); buf[sizeof(buf)-1] = 0;
                int a = atoi(buf); char* c1 = strchr(buf, ','); int b = c1 ? atoi(c1 + 1) : 0;
                char* c2 = c1 ? strchr(c1 + 1, ',') : 0; int cc = c2 ? atoi(c2 + 1) : 0;
                char* c3 = c2 ? strchr(c2 + 1, ',') : 0;
                call_ride_info(a, b, cc, c3 ? c3 + 1 : "");
                goto next_line;
            }
            if(strncmp(p, "dashmode:", 9) == 0){
                firmware_apply_layout(atoi(p + 9));
                goto next_line;
            }
            if(strncmp(p, "sportadd", 8) == 0){
                sport_add_to_scene();
                goto next_line;
            }
            if(strncmp(p, "sportmode:", 10) == 0){
                sport_set_mode(atoi(p + 10));
                goto next_line;
            }
            if(strncmp(p, "ele:", 4) == 0){
                sport_ele_real(atof(p + 4));
                goto next_line;
            }
            if(strncmp(p, "spel:", 5) == 0){
                sport_ele(atof(p + 5) / 1000.0);
                goto next_line;
            }
            if(strncmp(p, "spscale:", 8) == 0){
                char* eqs = strchr(p + 8, '=');
                if(eqs){ *eqs = 0; theme_sp_scale(atoi(p + 8), (float)atof(eqs + 1)); }
                goto next_line;
            }
            if(strncmp(p, "spinfo:", 7) == 0){
                theme_sp_info(atoi(p + 7));
                goto next_line;
            }
            if(strncmp(p, "spmove:", 7) == 0){
                char* eqm = strchr(p + 7, '=');
                if(eqm){
                    *eqm = 0;
                    char* comma = strchr(eqm + 1, ',');
                    if(comma){ *comma = 0; theme_sp_move(atoi(p + 7), (float)atof(eqm + 1), (float)atof(comma + 1)); }
                }
                goto next_line;
            }
            if(strncmp(p, "spmap", 5) == 0){
                theme_sp_map();
                goto next_line;
            }
            if(strncmp(p, "spset:", 6) == 0){
                char* eq4 = strchr(p + 6, '=');
                if(eq4){ *eq4 = 0; theme_sp_visible(atoi(p + 6), atoi(eq4 + 1)); }
                goto next_line;
            }
            if(strncmp(p, "tinvoke:", 8) == 0){
                theme_invoke_noarg(p + 8);
                goto next_line;
            }
            if(strncmp(p, "tfind:", 6) == 0){
                theme_find((unsigned)strtoul(p + 6, 0, 0));
                goto next_line;
            }
            if(strncmp(p, "thw:", 4) == 0){
                char* eq3 = strchr(p + 4, '=');
                if(eq3){ *eq3 = 0; theme_byte_write(atoi(p + 4), atoi(eq3 + 1)); }
                goto next_line;
            }
            if(strncmp(p, "themem:", 7) == 0){
                theme_call(p + 7);
                goto next_line;
            }
            if(strncmp(p, "theme:", 6) == 0){
                void* t = theme_instance();
                lg("theme instance=%p\n", t);
                goto next_line;
            }
            if(strncmp(p, "ovt:", 4) == 0){
                obj_vtable(atoi(p + 4));
                goto next_line;
            }
            if(strncmp(p, "oinvoke:", 8) == 0){
                char* c1 = strchr(p + 8, ':');
                if(c1){
                    *c1 = 0;
                    char* c2 = strchr(c1 + 1, ':');
                    if(c2){ *c2 = 0; invoke_child(atoi(p + 8), atoi(c1 + 1), c2 + 1); }
                }
                goto next_line;
            }
            if(strncmp(p, "owmod:", 6) == 0){
                char* c1 = strchr(p + 6, ':');
                if(c1){
                    *c1 = 0;
                    char* eq2 = strchr(c1 + 1, '=');
                    if(eq2){ *eq2 = 0; obj_byte_write(atoi(p + 6), atoi(c1 + 1), atoi(eq2 + 1)); }
                }
                goto next_line;
            }
            if(strncmp(p, "childlist:", 10) == 0){
                obj_children(atoi(p + 10));
                goto next_line;
            }
            if(strncmp(p, "invokeobj:", 10) == 0){
                char* colon = strchr(p + 10, ':');
                if(colon){ *colon = 0; invoke_at_offset(atoi(p + 10), colon + 1); }
                goto next_line;
            }
            if(strncmp(p, "dashlist:", 9) == 0){
                int seq = atoi(p + 9);
                if(seq == g_dbg_seq) goto next_line;
                g_dbg_seq = seq;
                dash_list();
                goto next_line;
            }
            if(strncmp(p, "oresize:", 8) == 0){
                char* colon = strchr(p + 8, '=');
                if(colon){
                    *colon = 0;
                    char* comma = strchr(colon + 1, ',');
                    if(comma){ *comma = 0; obj_resize(atoi(p + 8), atoi(colon + 1), atoi(comma + 1)); }
                }
                goto next_line;
            }
            if(strncmp(p, "ogeo:", 5) == 0){
                obj_geo_find(atoi(p + 5), 1024, 600);
                goto next_line;
            }
            if(strncmp(p, "wread:", 6) == 0){
                widget_mem_read(atoi(p + 6));
                goto next_line;
            }
            if(eq && strncmp(p, "wmod:", 5) == 0){
                *eq = 0;
                widget_mem_write(atoi(p + 5), atoi(eq + 1));
                goto next_line;
            }
            if(eq && strncmp(p, "invokei:", 8) == 0){
                *eq = 0;
                invoke_dash_int(p + 8, atoi(eq + 1));
                goto next_line;
            }
            if(eq && strncmp(p, "invoke:", 7) == 0){
                *eq = 0;
                static char g_last_inv[160]; static unsigned long long g_last_inv_ms;
                unsigned long long _nowi = fb_now_ms();
                if(!(strcmp(g_last_inv, p) == 0 && _nowi - g_last_inv_ms < 2000)){
                    strncpy(g_last_inv, p, 159); g_last_inv_ms = _nowi;
                    invoke_dash(p + 7);
                }
                goto next_line;
            }
            if(eq && strncmp(p, "mod:", 4) == 0){
                *eq = 0;
                mcu_mem_write(atoi(p + 4), atoi(eq + 1));
                goto next_line;
            }
            if(eq && strncmp(p, "patchv:", 7) == 0){
                *eq = 0;
                static char g_last_pv[160]; static unsigned long long g_last_pv_ms;
                unsigned long long _nowp = fb_now_ms();
                if(strcmp(g_last_pv, p) == 0 && _nowp - g_last_pv_ms < 2000) goto next_line;
                strncpy(g_last_pv, p, 159); g_last_pv_ms = _nowp;
                int vals[4]; int n = 0;
                char* q = eq + 1;
                while(n < 4 && q && *q){
                    vals[n++] = atoi(q);
                    char* c = strchr(q, ',');
                    if(!c) break;
                    *c = 0; q = c + 1;
                }
                mcu_patch_multi(p + 7, vals, n);
                goto next_line;
            }
            if(eq && strncmp(p, "patchs:", 7) == 0){
                *eq = 0;
                char* comma = strchr(eq + 1, ',');
                if(comma){ *comma = 0; mcu_patch_sret2(p + 7, atoi(eq + 1), atoi(comma + 1)); }
                goto next_line;
            }
            if(eq && strncmp(p, "patch:", 6) == 0){
                *eq = 0;
                mcu_patch_int(p + 6, atoi(eq + 1));
                goto next_line;
            }
            if(strncmp(p, "dbg:", 4) == 0){
                int seq = atoi(p + 4);
                if(seq == g_dbg_seq) goto next_line;
                g_dbg_seq = seq;
                ae5_install_msg_handler();
                dump_obj_info(mcu_module(), "mcu");
                dump_obj_info(find_dash_widget(), "dash");
                goto next_line;
            }
            if(strncmp(p, "wl:", 3) == 0){
                int seq = atoi(p + 3);
                if(seq == g_dbg_seq) goto next_line;
                g_dbg_seq = seq;
                wl_dump();
                goto next_line;
            }
            if(strncmp(p, "ckc:", 4) == 0){
                /* ckc:<id> 或 ckc:<seq>:<id>（带序号时同一条只执行一次） */
                char* a = p + 4;
                char* colon = strchr(a, ':');
                if(colon){
                    *colon = 0;
                    int seq = atoi(a);
                    int id = atoi(colon + 1);
                    if(seq != g_ckc_seq){ g_ckc_seq = seq; ckc_call(id); }
                } else {
                    ckc_call(atoi(a));
                }
                goto next_line;
            }
            if(eq){
                *eq = 0;
                if(strncmp(p, "call:", 5) == 0){
                    char* comma = strchr(eq + 1, ',');
                    if(comma){ *comma = 0; mcu_call2(p + 5, atoi(eq + 1), atoi(comma + 1)); }
                }
                else if(strncmp(p, "vcall:", 6) == 0){
                    char* comma = strchr(eq + 1, ',');
                    if(comma){ *comma = 0; vcall2(p + 6, (void*)strtoul(eq + 1, 0, 0), atoi(comma + 1)); }
                }
                else if(strncmp(p, "wcallc:", 7) == 0){
                    char* bar = strchr(p + 7, '|');
                    if(bar){ *bar = 0; wcallc(p + 7, bar + 1, atoi(eq + 1)); }
                }
                else if(strncmp(p, "mi:", 3) == 0) mcu_call_int(p + 3, atoi(eq + 1));
                else if(strncmp(p, "mv:", 3) == 0) mcu_call_vec(p + 3, eq + 1);
                else if(strncmp(p, "wcall2:", 7) == 0){
                    char* comma = strchr(eq + 1, ',');
                    if(comma){ *comma = 0; wcall2(p + 7, atoi(eq + 1), atoi(comma + 1)); }
                }
                else if(strncmp(p, "wcall:", 6) == 0) wcall1(p + 6, atoi(eq + 1));
                else if(strncmp(p, "prop:", 5) == 0){
                    static char lastprop[160];
                    if(strcmp(lastprop, p) != 0){
                        strncpy(lastprop, p, sizeof(lastprop) - 1);
                        lastprop[sizeof(lastprop) - 1] = 0;
                        set_prop(p + 5, eq + 1);
                    }
                }
                else if(p[0] == 'f' && p[1] == ':') mcu_frame_apply(p + 2, eq + 1);
                else mcu_apply(p, atoi(eq+1));
            }
        next_line:
            if(!nl) break;
            p = nl + 1;
        }
        if(!ota_seen) g_ota_active = 0;
        if(g_ota_active && (g_spd_ticks & 1) == 0){
            /* 固件绘制状态栏/边框时会把兄弟控件重新盖上来，OTA 期间持续把 Upgrade 置顶 */
            void* uw = find_widget_class("Upgrade");
            if(uw){
                void* rf = qsym("_ZN7QWidget5raiseEv");
                if(rf) ((void(*)(void*))rf)(uw);
            }
        }
    }
    return 0;
}
static void mcu_start_thread(){
    static int started = 0;
    if(started) return;
    started = 1;
    typedef void* (*pthread_create_t)(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
    pthread_create_t rp = (pthread_create_t)dlsym(RTLD_NEXT, "pthread_create");
    if(rp){ pthread_t t; rp(&t, 0, mcu_thread, 0); lg("mcu thread started\n"); }
}
static void key_inject(int key, int mode, int hold_ms){
    if(g_ec_active && key == 0x110022E && mode != 1 && mode != 3){
        g_ec_active = 0;
        g_disp_rect_dirty = 1;
        ecstate_write(0);
        lg("ECSTOP back key pid=%d -> ec_active=0\n", (int)syscall(__NR_getpid));
        ec_post_stop_gui();
    }
    typedef void (*qs_ctor_t)(void*);
    typedef void (*kq_ctor_t)(void*, int, int, int, void*, bool, unsigned short);
    typedef bool (*send_t)(void*, void*);
    typedef void* (*getter_t)();
    typedef void* (*winhandle_t)(void*);
    typedef bool (*qpa_key_t)(void*, int, int, int, void*, bool, unsigned short);
    static qs_ctor_t qs_ctor = 0;
    static kq_ctor_t kq_ctor = 0;
    static send_t send = 0;
    static getter_t focus_widget = 0, active_window = 0;
    static winhandle_t window_handle = 0;
    static qpa_key_t qpa_key = 0;
    if(!kq_ctor){
        qs_ctor = (qs_ctor_t)dlsym(RTLD_DEFAULT, "_ZN7QStringC1Ev");
        kq_ctor = (kq_ctor_t)dlsym(RTLD_DEFAULT,
            "_ZN9QKeyEventC1EN6QEvent4TypeEi6QFlagsIN2Qt16KeyboardModifierEERK7QStringbt");
        send = (send_t)dlsym(RTLD_DEFAULT, "_ZN16QCoreApplication9sendEventEP7QObjectP6QEvent");
        focus_widget = (getter_t)dlsym(RTLD_DEFAULT, "_ZN12QApplication11focusWidgetEv");
        active_window = (getter_t)dlsym(RTLD_DEFAULT, "_ZN12QApplication12activeWindowEv");
        window_handle = (winhandle_t)dlsym(RTLD_DEFAULT, "_ZNK7QWidget12windowHandleEv");
        qpa_key = (qpa_key_t)dlsym(RTLD_DEFAULT,
            "_ZN22QWindowSystemInterface14handleKeyEventEP7QWindowN6QEvent4TypeEi6QFlagsIN2Qt16KeyboardModifierEERK7QStringbt");
        lg("key symbols: qs=%p kq=%p send=%p fw=%p aw=%p wh=%p qpa=%p\n",
           (void*)qs_ctor, (void*)kq_ctor, (void*)send, (void*)focus_widget,
           (void*)active_window, (void*)window_handle, (void*)qpa_key);
    }
    unsigned char qs[16]; memset(qs, 0, sizeof qs);
    if(qs_ctor) qs_ctor(qs);
    /* 首选 QPA 层注入：等价于平台插件送进来的键盘事件，会走 Qt 的焦点分发 */
    if(qpa_key && window_handle && active_window){
        void* w = active_window();
        void* qw = w ? window_handle(w) : 0;
        if(qw){
            /* 事件语义（mode）：
               0 单击      —— 按下、40ms、抬起（真实按键时长，不是 0ms）
               1 按下      —— 只送 KeyPress，一直按着，等 2 抬起（长按由它组成）
               2 抬起      —— 只送 KeyRelease；按住时长由调用方决定
               3 连发      —— 按住期间的自动重复（autorep=1）
               5 双击      —— 按下/抬起/按下/抬起，间隔 40/60/40ms
               hold_ms>0 时 0 号语义把按下时长拉到 hold_ms（一次性长按）
               hold_ms==-1/-2 保留为调试用的单边事件 */
            int kd = 6, ku = 7;
            int click_ms = hold_ms > 0 ? hold_ms : 40;
            if(hold_ms == -1 || mode == 1){
                qpa_key(qw, kd, key, 0, qs, false, 1);
                lg("key %d down -> QWindow %p\n", key, qw);
                return;
            }
            if(hold_ms == -2 || mode == 2){
                qpa_key(qw, ku, key, 0, qs, false, 1);
                lg("key %d up -> QWindow %p\n", key, qw);
                return;
            }
            if(mode == 3){
                qpa_key(qw, kd, key, 0, qs, true, 2);
                lg("key %d repeat -> QWindow %p\n", key, qw);
                return;
            }
            if(mode == 5){
                qpa_key(qw, kd, key, 0, qs, false, 1);
                struct timespec t1; t1.tv_sec = 0; t1.tv_nsec = 40000000L;
                syscall(__NR_nanosleep, &t1, 0);
                qpa_key(qw, ku, key, 0, qs, false, 1);
                struct timespec t2; t2.tv_sec = 0; t2.tv_nsec = 60000000L;
                syscall(__NR_nanosleep, &t2, 0);
                qpa_key(qw, kd, key, 0, qs, false, 1);
                struct timespec t3; t3.tv_sec = 0; t3.tv_nsec = 40000000L;
                syscall(__NR_nanosleep, &t3, 0);
                qpa_key(qw, ku, key, 0, qs, false, 1);
                lg("key %d double-click -> QWindow %p\n", key, qw);
                return;
            }
            qpa_key(qw, kd, key, 0, qs, false, 1);
            if(click_ms > 0){
                struct timespec ts; ts.tv_sec = click_ms / 1000;
                ts.tv_nsec = (long)(click_ms % 1000) * 1000000L;
                syscall(__NR_nanosleep, &ts, 0);
            }
            qpa_key(qw, ku, key, 0, qs, false, 1);
            lg("key %d click %dms -> QWindow %p\n", key, click_ms, qw);
            return;
        }
    }
    if(!kq_ctor || !send){ lg("key: no symbols\n"); return; }
    void* target = focus_widget ? focus_widget() : 0;
    if(!target && active_window) target = active_window();
    if(!target){ lg("key: no target\n"); return; }
    unsigned char ev[160]; memset(ev, 0, sizeof ev);
    kq_ctor(ev, 6 /*KeyPress*/, key, 0, qs, false, 1);   /* QEvent::KeyPress */
    bool ok1 = send(target, ev);
    unsigned char ev2[160]; memset(ev2, 0, sizeof ev2);
    kq_ctor(ev2, 7 /*KeyRelease*/, key, 0, qs, false, 1);
    bool ok2 = send(target, ev2);
    lg("key %d -> target %p ok=%d/%d\n", key, target, (int)ok1, (int)ok2);
}

static int g_binderfd=-1;
static const char* binder_nul(const char* p){ if(blocked(p)){ lg("binder->null %s\n", p); return "/dev/null"; } return p; }

/* ---------- A-lite：进程内假 binder 驱动 ---------- */
#define BC_TRANSACTION      0x40286300UL
#define BR_REPLY            0x80287203UL
#define BINDER_WRITE_READ   0xc0186201UL
struct bwr_s { unsigned ws, wc, wb, rs, rc, rb; };
struct txn_s { unsigned target, cookie, code, flags, pid, euid, dsize, osize, dbuf, doffs; };
static unsigned char g_reply_data[4096];
static unsigned g_reply_len = 0;

static void put_u32(unsigned char** p, unsigned v){ *(unsigned*)(*p) = v; *p += 4; }
/* Parcel::writeString16 兼容编码：len, utf16 chars, 0 终止符, 4 字节对齐 */
static void put_string16(unsigned char** p, const char* s){
    unsigned n = 0; while (s && s[n]) n++;
    put_u32(p, n);
    for (unsigned i = 0; i < n; i++){ unsigned short c = (unsigned char)s[i]; *(unsigned short*)(*p) = c; *p += 2; }
    *(unsigned short*)(*p) = 0; *p += 2;
    while (((unsigned long)*p) & 3) { **p = 0; (*p)++; }
}

static void binder_reply(struct bwr_s* w, const char* str) {
    unsigned char* d = g_reply_data;
    g_reply_len = 0;
    if (str) { put_string16(&d, str); g_reply_len = (unsigned)(d - g_reply_data); }
    if (!w->rb || w->rs < 44) return;
    unsigned char* p = (unsigned char*)(unsigned long)w->rb;
    struct txn_s t;
    memset(&t, 0, sizeof t);
    t.dsize = g_reply_len;
    t.dbuf = g_reply_len ? (unsigned)(unsigned long)g_reply_data : 0;
    put_u32(&p, BR_REPLY);
    memcpy(p, &t, sizeof t);
    w->rc = (unsigned)(4 + sizeof t);
}

/* --- 简单服务表：名字 -> handle --- */
struct svc_s { char name[64]; unsigned handle; };
static svc_s g_svcs[64];
static int g_nsvc = 0;
static unsigned g_next_handle = 2;
static unsigned svc_handle_for(const char* name){
    for(int i=0;i<g_nsvc;i++) if(!strcmp(g_svcs[i].name,name)) return g_svcs[i].handle;
    if(g_nsvc<64){
        int n=g_nsvc++;
        strncpy(g_svcs[n].name,name,63); g_svcs[n].name[63]=0;
        g_svcs[n].handle=g_next_handle++;
        return g_svcs[n].handle;
    }
    return 0;
}
static const char* svc_name_of(unsigned h){
    for(int i=0;i<g_nsvc;i++) if(g_svcs[i].handle==h) return g_svcs[i].name;
    return "?";
}
static void reply_buf(struct bwr_s* w, const void* data, unsigned dsize, const void* offs, unsigned osize){
    if(!w->rb || w->rs < 44) return;
    unsigned char* p=(unsigned char*)(unsigned long)w->rb;
    struct txn_s t; memset(&t,0,sizeof t);
    t.dsize=dsize; t.dbuf=dsize?(unsigned)(unsigned long)data:0;
    t.osize=osize; t.doffs=osize?(unsigned)(unsigned long)offs:0;
    put_u32(&p, BR_REPLY);
    memcpy(p,&t,sizeof t);
    w->rc=(unsigned)(4+sizeof t);
}
static unsigned char g_flat[16];
static unsigned g_offs_zero = 0;
static void reply_binder(struct bwr_s* w, unsigned handle){
    unsigned* o=(unsigned*)g_flat;
    o[0]=0x73682a85UL;   /* BINDER_TYPE_HANDLE */
    o[1]=0;              /* flags */
    o[2]=handle;         /* value.handle */
    o[3]=0;              /* cookie */
    reply_buf(w, g_flat, 16, &g_offs_zero, 4);
}

static unsigned g_zero32 = 0;
static void reply_int32(struct bwr_s* w, unsigned v){
    g_zero32 = v;                       /* 复用同一块，够用（立即被消费） */
    reply_buf(w, &g_zero32, 4, 0, 0);
}
/* BR_FAILED_REPLY：让 transact() 返回失败，客户端会走错误分支而不是读垃圾数据 */
#define BR_FAILED_REPLY 0x00007211UL
static void reply_failed(struct bwr_s* w){
    if(!w->rb || w->rs < 4) return;
    unsigned char* p=(unsigned char*)(unsigned long)w->rb;
    put_u32((unsigned char**)&p, BR_FAILED_REPLY);
    w->rc = 4;
}

/* Parcel::readString16 兼容解析 */
static int parse_str16(const unsigned char* db, unsigned dsize, unsigned* off, char* out, int outsz){
    unsigned o=*off;
    if(o+4>dsize) return 0;
    int len=(int)*(const unsigned*)(db+o); o+=4;
    if(len<0){ out[0]=0; *off=o; return 1; }
    unsigned n=(unsigned)len;
    if(o+n*2+2>dsize) return 0;
    int k=0;
    for(unsigned i=0;i<n && k<outsz-1;i++){
        unsigned short ch=*(const unsigned short*)(db+o+i*2);
        out[k++]=(ch<0x80)?(char)ch:'?';
    }
    out[k]=0;
    o += n*2 + 2;              /* 含 2 字节 0 终止符 */
    o = (o+3)&~3u;             /* 4 字节对齐 */
    *off=o;
    return 1;
}

struct flat_s { unsigned type, flags, binder, cookie; };
struct svc2_s { char name[64]; unsigned handle; struct flat_s obj; int registered; };
static struct svc2_s g_svcs2[64];
static int g_nsvc2 = 0;
static unsigned g_next_handle2 = 2;
static struct svc2_s* svc_slot(const char* name){
    for(int i=0;i<g_nsvc2;i++) if(!strcmp(g_svcs2[i].name,name)) return &g_svcs2[i];
    if(g_nsvc2>=64) return 0;
    struct svc2_s* s=&g_svcs2[g_nsvc2++];
    strncpy(s->name,name,63); s->name[63]=0;
    s->handle=g_next_handle2++;
    s->registered=0;
    memset(&s->obj,0,sizeof s->obj);
    return s;
}
static void reply_flat(struct bwr_s* w, const struct flat_s* f){
    memcpy(g_flat, f, 16);
    reply_buf(w, g_flat, 16, &g_offs_zero, 4);
}

/* 处理发往 servicemanager 的请求（IServiceManager AIDL: 1=check 2=get 3=add） */
static void sm_dispatch(struct bwr_s* w, const struct txn_s* t, const unsigned char* db){
    unsigned off=4;                     /* 跳过 strict-mode 头 */
    char iface[80]; iface[0]=0;
    parse_str16(db, t->dsize, &off, iface, sizeof iface);
    char n1[80]; n1[0]=0;
    if(!parse_str16(db, t->dsize, &off, n1, sizeof n1)) n1[0]=0;
    int is_iface = !strcmp(iface, "android.os.IServiceManager");
    if(!is_iface){
        /* 某个具体服务的调用：我们没有实现 -> 回 BR_FAILED_REPLY，让 transact 干净地失败 */
        lg("  call svc h=%u iface=%s code=0x%x -> FAILED\n", t->target, iface, t->code);
        reply_failed(w);
        return;
    }
    if(t->code==2){                     /* GET_SERVICE */
        struct svc2_s* s=svc_slot(n1);
        if(s && s->registered){
            lg("  GET_SERVICE '%s' -> local binder %p\n", n1, (void*)(unsigned long)s->obj.binder);
            reply_flat(w, &s->obj);
        } else if(s){
            struct flat_s f; memset(&f,0,sizeof f);
            f.type=0x73682a85UL;        /* BINDER_TYPE_HANDLE */
            f.binder=s->handle;
            lg("  GET_SERVICE '%s' -> fake handle %u\n", n1, s->handle);
            reply_flat(w, &f);
        } else {
            reply_int32(w, 0);
        }
    } else if(t->code==3){              /* ADD_SERVICE */
        struct svc2_s* s=svc_slot(n1);
        if(s && t->osize>=4 && t->doffs){
            const unsigned* fo=(const unsigned*)(unsigned long)t->doffs;
            unsigned foff=fo[0];
            if(foff+16<=t->dsize){
                const struct flat_s* f=(const struct flat_s*)(db+foff);
                s->obj=*f; s->registered=1;
                lg("  ADD_SERVICE '%s' type=0x%x binder=%p cookie=%p handle=%u\n",
                   n1, f->type, (void*)(unsigned long)f->binder, (void*)(unsigned long)f->cookie, s->handle);
            }
        }
        reply_int32(w, 0);
    } else if(t->code==1){              /* CHECK_SERVICE */
        struct svc2_s* s=svc_slot(n1);
        if(s && s->registered) reply_flat(w, &s->obj);
        else reply_int32(w, 0);
    } else {
        lg("  sm code=0x%x '%s' -> empty\n", t->code, n1);
        reply_int32(w, 0);
    }
}

/* ---- 假 /dev/cfmoto_cfcp：固件与 MCU 的车载数据通道（用户提供的关键线索）---- */
static int g_cfcp_fd = -1;
static int g_cfcp_rn = 0, g_cfcp_wn = 0, g_cfcp_ic = 0;
static void* g_cfcp_pool = 0;
static int g_cfcp_poolsz = 0;
static void hexlog(const char* tag, const void* p, int n){
    const unsigned char* b = (const unsigned char*)p;
    char h[192]; int o = 0;
    for(int i = 0; i < n && i < 48; i++) o += snprintf(h + o, sizeof h - (size_t)o, "%02x", b[i]);
    lg("%s len=%d %s%s\n", tag, n, h, n > 48 ? "..." : "");
}
extern "C" int openat(int dirfd, const char* path, int flags, ...){
    static int (*real)(int,const char*,int,mode_t)=0;
    if(!real) real=(int(*)(int,const char*,int,mode_t))dlsym(RTLD_NEXT,"openat");
    va_list ap; va_start(ap,flags); mode_t m=(mode_t)va_arg(ap,int); va_end(ap);
    if(path && strcmp(path, "/dev/cfmoto_cfcp") == 0 && real){
        int cfd = real(AT_FDCWD,"tmp/cfcp.dev", O_RDWR|O_CREAT, 0666);
        g_cfcp_fd = cfd;
        lg("cfcp: FAKE open(openat) -> fd=%d flags=%x\n", cfd, flags);
        return cfd;
    }
    if(is_fbpath(path) && real){
        int fd=real(AT_FDCWD,"tmp/fb0.raw",O_RDWR|O_CREAT,0666);
        g_fbfd=fd; fb_start_dump();
        lg("fb0 openat -> fd=%d\n",fd);
        return fd;
    }
    char b[512]; const char* q=mp(binder_nul(path),b,sizeof b);
    int r=real?real(dirfd,q,flags,m):-1;
    if(blocked(path)){ g_binderfd=r; lg("openat(%s)->fd=%d errno=%d\n",q,r,errno); }
    else if(path && strncmp(path,"/dev/",5)==0) lg("openat(%s) flags=%x -> %d errno=%d\n",q,flags,r,errno);
    return r;
}
static int g_spgpio_fd = -1;
extern "C" int open64(const char* path, int flags, ...){
    static int (*real)(const char*,int,mode_t)=0;
    if(!real) real=(int(*)(const char*,int,mode_t))dlsym(RTLD_NEXT,"open64");
    va_list ap; va_start(ap,flags); mode_t m=(mode_t)va_arg(ap,int); va_end(ap);
    if(path && strstr(path, "sp_gpio")) lg("open64 entry sp_gpio path=%p len=%d real=%p\n", (void*)path, (int)strlen(path), (void*)real);
    if(path && strcmp(path, "/dev/sp_gpio") == 0 && real){
        int sfd = real("tmp/sp_gpio.raw", O_RDWR|O_CREAT, 0666);
        g_spgpio_fd = sfd;
        lg("sp_gpio: FAKE open -> fd=%d\n", sfd);
        return sfd;
    }
    if(path && strcmp(path, "/dev/cfmoto_cfcp") == 0 && real){
        int cfd = real("tmp/cfcp.dev", O_RDWR|O_CREAT, 0666);
        g_cfcp_fd = cfd;
        lg("cfcp: FAKE open(/dev/cfmoto_cfcp) -> fd=%d flags=%x\n", cfd, flags);
        return cfd;
    }
    if(is_fbpath(path) && real){
        int fd=real("tmp/fb0.raw",O_RDWR|O_CREAT,0666);
        g_fbfd=fd; fb_start_dump();
        lg("fb0 open64 -> fd=%d\n",fd);
        return fd;
    }
    char b[512]; const char* q=mp(binder_nul(path),b,sizeof b);
    int r=real?real(q,flags,m):-1;
    if(blocked(path)){ g_binderfd=r; lg("open64(%s)->fd=%d errno=%d\n",q,r,errno); }
    else if(path && strncmp(path,"/dev/",5)==0) lg("open64(%s) flags=%x -> %d errno=%d\n",q,flags,r,errno);
    return r;
}
extern "C" int open(const char* path, int flags, ...){
    static int (*real)(const char*,int,mode_t)=0;
    if(!real) real=(int(*)(const char*,int,mode_t))dlsym(RTLD_NEXT,"open");
    va_list ap; va_start(ap,flags); mode_t m=(mode_t)va_arg(ap,int); va_end(ap);
    if(path && strcmp(path, "/dev/cfmoto_cfcp") == 0 && real){
        int cfd = real("tmp/cfcp.dev", O_RDWR|O_CREAT, 0666);
        g_cfcp_fd = cfd;
        lg("cfcp: FAKE open(open) -> fd=%d flags=%x\n", cfd, flags);
        return cfd;
    }
    if(is_fbpath(path) && real){
        int fd=real("tmp/fb0.raw",O_RDWR|O_CREAT,0666);
        g_fbfd=fd; fb_start_dump();
        lg("fb0 open -> fd=%d\n",fd);
        return fd;
    }
    char b[512]; const char* q=mp(binder_nul(path),b,sizeof b);
    int r=real?real(q,flags,m):-1;
    if(blocked(path)){ g_binderfd=r; lg("open(%s)->fd=%d errno=%d\n",q,r,errno); }
    return r;
}
extern "C" int openat64(int dirfd, const char* path, int flags, ...){
    static int (*real)(int,const char*,int,mode_t)=0;
    if(!real) real=(int(*)(int,const char*,int,mode_t))dlsym(RTLD_NEXT,"openat64");
    va_list ap; va_start(ap,flags); mode_t m=(mode_t)va_arg(ap,int); va_end(ap);
    char b[512]; const char* q=mp(binder_nul(path),b,sizeof b);
    return real?real(dirfd,q,flags,m):-1;
}
extern "C" int access(const char* path, int mode){
    static int (*real)(const char*,int)=0;
    if(!real) real=(int(*)(const char*,int))dlsym(RTLD_NEXT,"access");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(q,mode):-1;
}
extern "C" FILE* fopen(const char* path, const char* mode){
    static FILE* (*real)(const char*,const char*)=0;
    if(!real) real=(FILE*(*)(const char*,const char*))dlsym(RTLD_NEXT,"fopen");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(q,mode):0;
}
extern "C" FILE* fopen64(const char* path, const char* mode){
    static FILE* (*real)(const char*,const char*)=0;
    if(!real) real=(FILE*(*)(const char*,const char*))dlsym(RTLD_NEXT,"fopen64");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(q,mode):0;
}
extern "C" int stat64(const char* path, struct stat64* buf){
    static int (*real)(const char*,void*)=0;
    if(!real) real=(int(*)(const char*,void*))dlsym(RTLD_NEXT,"stat64");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(q,(void*)buf):-1;
}
extern "C" int lstat64(const char* path, struct stat64* buf){
    static int (*real)(const char*,void*)=0;
    if(!real) real=(int(*)(const char*,void*))dlsym(RTLD_NEXT,"lstat64");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(q,(void*)buf):-1;
}
extern "C" int __xstat64(int ver, const char* path, void* buf){
    static int (*real)(int,const char*,void*)=0;
    if(!real) real=(int(*)(int,const char*,void*))dlsym(RTLD_NEXT,"__xstat64");
    char b[512]; const char* q=mp(path,b,sizeof b);
    return real?real(ver,q,buf):-1;
}
/* ---- 记录固件对 /dev/cfmoto_cfcp 的真实读写 ---- */
/* ---- CFCP 帧构造（RX 方向：我们从 proto=22 fd 里发给固件）----
 * 布局（据 parseRxCFCPBuf 反汇编）：
 *   +0  s16 帧总长   +2  s16 数据长   +16 u32 魔数 0x2140706e
 *   末字节 = (~sum(前面所有字节)) & 0xFF */
#define CFCP_FRAME_MAX 256
static unsigned char g_cfcp_frame[CFCP_FRAME_MAX];
static int g_cfcp_frlen = 0;
static int g_cfcp_delivered = 0;
static void cfcp_build_frame(void){
    int len = 80;
    unsigned char* f = g_cfcp_frame;
    memset(f, 0, (size_t)len);
    f[0] = (unsigned char)(len & 0xFF);
    f[1] = (unsigned char)((len >> 8) & 0xFF);
    f[2] = (unsigned char)((len - 4) & 0xFF);
    f[3] = (unsigned char)(((len - 4) >> 8) & 0xFF);
    unsigned prop = 0x2140706Eu, val = 0;
    int icnt = 1;
    if(g_scan_left > 0){
        prop = (unsigned)g_scan_start;
        val  = (unsigned)g_scan_val;
        g_scan_start++; g_scan_left--;
        if(g_scan_left == 0){ g_cfcp_enable = 0; lg("scan: done prop=0x%x\n", prop); }
    }
    /* +12 area=0, +16 propId, +24 intCount, +68 payload */
    f[16] = (unsigned char)(prop & 0xFF);
    f[17] = (unsigned char)((prop >> 8) & 0xFF);
    f[18] = (unsigned char)((prop >> 16) & 0xFF);
    f[19] = (unsigned char)((prop >> 24) & 0xFF);
    f[24] = (unsigned char)(icnt & 0xFF);
    f[68] = (unsigned char)(val & 0xFF);
    f[69] = (unsigned char)((val >> 8) & 0xFF);
    f[70] = (unsigned char)((val >> 16) & 0xFF);
    f[71] = (unsigned char)((val >> 24) & 0xFF);
    unsigned sum = 0;
    for(int i = 0; i < len - 1; i++) sum += f[i];
    f[len - 1] = (unsigned char)(~sum);
    g_cfcp_frlen = len;
}
static long g_cfcp_last_ms = 0;
static ssize_t cfcp_deliver(void* buf, size_t n){
    if(!g_cfcp_enable){
        struct timespec q = {0, 100000000};
        syscall(__NR_nanosleep, &q, 0);
        errno = 11; return -1;
    }
    /* 30fps 阻塞节拍：read 在这里睡到下一帧，不在固件侧空转 */
    struct timespec ts; syscall(__NR_clock_gettime, 1 /*CLOCK_MONOTONIC*/, &ts);
    long now_us = (long)ts.tv_sec * 1000000L + (long)ts.tv_nsec / 1000L;
    static long next_us = 0;
    if(next_us == 0 || next_us < now_us - 200000L) next_us = now_us;
    long wait_us = next_us - now_us;
    if(wait_us > 0){
        struct timespec w;
        w.tv_sec = wait_us / 1000000L; w.tv_nsec = (wait_us % 1000000L) * 1000L;
        syscall(__NR_nanosleep, &w, 0);
    }
    long step = (g_scan_left > 0) ? 5000L : 33333L;   /* 扫描时 200Hz，正常 30fps */
    next_us += step;
    if(next_us < now_us) next_us = now_us + step;
    g_cfcp_last_ms = now_us / 1000L;
    cfcp_build_frame();
    int k = g_cfcp_frlen;
    if((size_t)k > n) k = (int)n;
    memcpy(buf, g_cfcp_frame, (size_t)k);
    g_cfcp_delivered++;
    lg("cfcp deliver #%d -> %d bytes (req %d)\n", g_cfcp_delivered, k, (int)n);
    return k;
}
/* ---- netlink 拦截：只针对 libapis 的 proto=22 fd（白名单），其它一律透传 ---- */
static int g_nl_fds[8] = {-1,-1,-1,-1,-1,-1,-1,-1};
static int g_nl_peer[8] = {-1,-1,-1,-1,-1,-1,-1,-1};
static int g_nl_n = 0, g_nl_tx = 0, g_nl_rx = 0;
static int nl_is(int fd){ for(int i=0;i<8;i++) if(g_nl_fds[i]==fd) return 1; return 0; }
extern "C" int socket(int domain, int type, int protocol){
    static int (*real)(int,int,int)=0;
    if(!real) real=(int(*)(int,int,int))dlsym(RTLD_NEXT,"socket");
    if(domain == 16 && protocol == 22 && !g_cfcp_enable){
        lg("nl: proto=22 requested but fake disabled (pass-through)\n");
    }
    if(domain == 16 && protocol == 22 && g_cfcp_enable){
        int sv[2] = {-1,-1};
        static int (*sp)(int,int,int,int*) = 0;
        if(!sp) sp = (int(*)(int,int,int,int*))dlsym(RTLD_NEXT,"socketpair");
        int rc = sp ? sp(1, 2, 0, sv) : -1;
        if(rc == 0 && g_nl_n < 8){
            g_nl_fds[g_nl_n] = sv[0]; g_nl_peer[g_nl_n] = sv[1]; g_nl_n++;
            lg("nl: FAKE proto=22 -> fd=%d (peer=%d)\n", sv[0], sv[1]);
            return sv[0];
        }
        lg("nl: socketpair failed rc=%d\n", rc);
        return -1;
    }
    int r = real ? real(domain,type,protocol) : -1;
    if(domain == 16 && protocol == 22) lg("nl: real proto=22 socket -> %d errno=%d\n", r, errno);
    return r;
}
static int nl_peer(int fd){ for(int i=0;i<8;i++) if(g_nl_fds[i]==fd) return g_nl_peer[i]; return -1; }
extern "C" int bind(int fd, const void* addr, unsigned alen){
    static int (*real)(int,const void*,unsigned)=0;
    if(!real) real=(int(*)(int,const void*,unsigned))dlsym(RTLD_NEXT,"bind");
    if(nl_peer(fd) >= 0){ lg("nl: bind(fd=%d alen=%d)\n", fd, (int)alen); return 0; }
    return real ? real(fd,addr,alen) : -1;
}
extern "C" ssize_t sendto(int fd, const void* buf, size_t len, int flags, const void* addr, unsigned alen){
    static ssize_t (*real)(int,const void*,size_t,int,const void*,unsigned)=0;
    if(!real) real=(ssize_t(*)(int,const void*,size_t,int,const void*,unsigned))dlsym(RTLD_NEXT,"sendto");
    if(nl_peer(fd) >= 0){
        if(g_nl_tx < 30){ g_nl_tx++; lg("nl TX#%d fd=%d len=%d\n", g_nl_tx, fd, (int)len); hexlog("nl TX", buf, (int)len); }
        return (ssize_t)len;   /* 假装发给驱动 */
    }
    return real ? real(fd,buf,len,flags,addr,alen) : -1;
}
extern "C" ssize_t recvfrom(int fd, void* buf, size_t len, int flags, void* addr, unsigned* alen){
    static ssize_t (*real)(int,void*,size_t,int,void*,unsigned*)=0;
    if(!real) real=(ssize_t(*)(int,void*,size_t,int,void*,unsigned*))dlsym(RTLD_NEXT,"recvfrom");
    if(nl_peer(fd) >= 0) return cfcp_deliver(buf, len);
    ssize_t r = real ? real(fd,buf,len,flags,addr,alen) : -1;
    return r;
}
extern "C" ssize_t send(int fd, const void* buf, size_t len, int flags){
    static ssize_t (*real)(int,const void*,size_t,int)=0;
    if(!real) real=(ssize_t(*)(int,const void*,size_t,int))dlsym(RTLD_NEXT,"send");
    if(nl_peer(fd) >= 0){ if(g_nl_tx < 30){ g_nl_tx++; lg("nl send#%d fd=%d len=%d\n", g_nl_tx, fd, (int)len); hexlog("nl TX", buf, (int)len); } return (ssize_t)len; }
    return real ? real(fd,buf,len,flags) : -1;
}
extern "C" long sendmsg(int fd, const void* msg, int flags){
    static long (*real)(int,const void*,int)=0;
    if(!real) real=(long(*)(int,const void*,int))dlsym(RTLD_NEXT,"sendmsg");
    if(nl_peer(fd) >= 0){
        const unsigned char* m = (const unsigned char*)msg;
        const void* iov = *(const void**)(m + 8);      /* msghdr: name, namelen, iov, iovlen */
        size_t iovcnt = (size_t)*(const int*)(m + 12);
        if(g_nl_tx < 30){ g_nl_tx++; lg("nl sendmsg#%d fd=%d iovcnt=%d\n", g_nl_tx, fd, (int)iovcnt); }
        for(size_t i = 0; i < iovcnt && i < 4; i++){
            const unsigned char* e = (const unsigned char*)iov + i * 8;
            const void* base = *(const void**)(e + 0);
            size_t blen = (size_t)*(const unsigned*)(e + 4);
            if(base && blen && g_nl_tx <= 30) hexlog("nl TX iov", base, (int)blen);
        }
        long tot = 0; for(size_t i = 0; i < iovcnt && i < 4; i++){ const unsigned char* e = (const unsigned char*)iov + i * 8; tot += *(const unsigned*)(e + 4); }
        return tot > 0 ? tot : 1;
    }
    return real ? real(fd,msg,flags) : -1;
}
extern "C" int getsockopt(int fd, int level, int opt, void* val, unsigned* len){
    static int (*real)(int,int,int,void*,unsigned*)=0;
    if(!real) real=(int(*)(int,int,int,void*,unsigned*))dlsym(RTLD_NEXT,"getsockopt");
    if(nl_peer(fd) >= 0){ if(val && len && *len >= 4) *(int*)val = 0; lg("nl getsockopt(fd=%d level=%d opt=%d)\n", fd, level, opt); return 0; }
    return real ? real(fd,level,opt,val,len) : -1;
}
extern "C" int setsockopt(int fd, int level, int opt, const void* val, unsigned len){
    static int (*real)(int,int,int,const void*,unsigned)=0;
    if(!real) real=(int(*)(int,int,int,const void*,unsigned))dlsym(RTLD_NEXT,"setsockopt");
    if(nl_peer(fd) >= 0){ lg("nl setsockopt(fd=%d level=%d opt=%d len=%d)\n", fd, level, opt, (int)len); return 0; }
    return real ? real(fd,level,opt,val,len) : -1;
}
extern "C" ssize_t recv(int fd, void* buf, size_t len, int flags){
    static ssize_t (*real)(int,void*,size_t,int)=0;
    if(!real) real=(ssize_t(*)(int,void*,size_t,int))dlsym(RTLD_NEXT,"recv");
    if(nl_peer(fd) >= 0) return cfcp_deliver(buf, len);
    ssize_t r = real ? real(fd,buf,len,flags) : -1;
    return r;
}

extern "C" ssize_t read(int fd, void* buf, size_t n){
    static ssize_t (*real)(int,void*,size_t)=0;
    if(!real) real=(ssize_t(*)(int,void*,size_t))dlsym(RTLD_NEXT,"read");
    if(nl_peer(fd) >= 0) return cfcp_deliver(buf, n);
    ssize_t r = real ? real(fd, buf, n) : -1;
    if(fd == g_cfcp_fd && g_cfcp_fd >= 0){
        if(g_cfcp_rn < 40){ g_cfcp_rn++; lg("cfcp read#%d n=%d -> %ld errno=%d\n", g_cfcp_rn, (int)n, (long)r, errno); if(r > 0) hexlog("cfcp RX", buf, (int)r); }
    } else if(g_cfcp_fd >= 0 && n >= 64 && g_cfcp_rn < 60){
        /* 任何大小像帧的 read 都记一下，防止 fd 被 dup 后漏掉 */
        g_cfcp_rn++;
        lg("read? fd=%d n=%d -> %ld (cfcp_fd=%d)\n", fd, (int)n, (long)r, g_cfcp_fd);
    }
    return r;
}
extern "C" ssize_t write(int fd, const void* buf, size_t n){
    static ssize_t (*real)(int,const void*,size_t)=0;
    if(!real) real=(ssize_t(*)(int,const void*,size_t))dlsym(RTLD_NEXT,"write");
    if(fd == g_cfcp_fd && g_cfcp_fd >= 0 && g_cfcp_wn < 40){
        g_cfcp_wn++; lg("cfcp write#%d n=%d\n", g_cfcp_wn, (int)n); hexlog("cfcp TX", buf, (int)n);
    }
    ssize_t r = real ? real(fd, buf, n) : -1;
    return r;
}
extern "C" int ioctl(int fd, unsigned long req, ...){
    static int (*real)(int,unsigned long,void*)=0;
    if(!real) real=(int(*)(int,unsigned long,void*))dlsym(RTLD_NEXT,"ioctl");
    va_list ap; va_start(ap,req); void* arg=va_arg(ap,void*); va_end(ap);
    if(fd == g_cfcp_fd && g_cfcp_fd >= 0){
        if(g_cfcp_ic < 40){ g_cfcp_ic++; lg("cfcp ioctl#%d req=0x%lx arg=%p\n", g_cfcp_ic, req, arg); if(arg) hexlog("cfcp ioctl arg", arg, 32); }
        return 0;
    }
    if(fd==g_fbfd && fd>=0){
        switch(req){
            case FBIOGET_VSCREENINFO: fb_get_var((struct fb_var_screeninfo*)arg); lg("fb ioctl GET_VAR\n"); return 0;
            case FBIOGET_FSCREENINFO: fb_get_fix((struct fb_fix_screeninfo*)arg); lg("fb ioctl GET_FIX\n"); return 0;
            case FBIOPUT_VSCREENINFO: lg("fb ioctl PUT_VAR\n"); return 0;
            case FBIOPAN_DISPLAY:    return 0;
            case FBIOBLANK:          return 0;
            default: lg("fb ioctl req=0x%lx\n", req); return 0;
        }
    }
    if(fd > 0 && fd == g_spgpio_fd){
        static int n=0; if(n<200){ n++; int g = arg ? *(int*)arg : -1; lg("sp_gpio ioctl req=0x%lx gpio=%d\n", (unsigned long)req, g); }
        return 0;
    }
    { static int n=0; if(n<40 && (req>>16)==0xc004UL){ n++; lg("ioctl fd=%d req=%lx\n",fd,req);} }
    /* M1：本固件的 libbinder 期望 protocol_version == 7（0x1c1b8: cmp r3,#7），
       旧版伪造 8 会被判不一致 -> close(fd); mDriverFD=-1 -> ProcessState 致命断言。 */
    if(req==0xc0046209UL){ if(arg) *(int*)arg=7; lg("ioctl BINDER_VERSION fd=%d -> fake 7 (ok)\n",fd); return 0; }         /* BINDER_VERSION */
    if(req==0x40046205UL){ lg("ioctl BINDER_SET_MAX_THREADS fd=%d -> 0\n",fd); return 0; }                                   /* BINDER_SET_MAX_THREADS */
    if(req==BINDER_WRITE_READ){                                                                                               /* BINDER_WRITE_READ */
        struct bwr_s* w=(struct bwr_s*)arg;
        if(!w) return 0;
        if(w->ws && w->wb){
            unsigned* c=(unsigned*)(unsigned long)w->wb;
            unsigned n=w->ws/4, i=0;
            while(i<n){
                unsigned cmd=c[i];
                if(cmd==BC_TRANSACTION && i+11<=n){
                    struct txn_s* t=(struct txn_s*)&c[i+1];
                    unsigned char* db=(unsigned char*)(unsigned long)t->dbuf;
                    lg("txn handle=%u code=0x%x flags=0x%x dsize=%u osize=%u ", t->target,t->code,t->flags,t->dsize,t->osize);
                    if(db && t->dsize){ unsigned k=t->dsize<64?t->dsize:64; for(unsigned j=0;j<k;j++) lg("%02x",db[j]); }
                    lg("\n");
                    if(t->code==0x5f4e5446UL){ /* INTERFACE_TRANSACTION */
                        binder_reply(w, (t->target<2) ? "android.os.IServiceManager" : "android.os.IBinder");
                    } else if(t->code==0x5f504e47UL){ /* PING_TRANSACTION */
                        reply_int32(w, 0);
                    } else if(db && t->dsize>=8){
                        sm_dispatch(w, t, db);
                    } else {
                        lg("  empty txn\n");
                        reply_int32(w, 0);
                    }
                    i+=1+10;
                } else {
                    if(cmd) lg("bwr cmd=0x%x\n", cmd);
                    unsigned extra = 0;
                    switch(cmd){
                        case 0x40046302UL: case 0x40046303UL: case 0x40046304UL:
                        case 0x40046305UL: case 0x40046306UL: case 0x40046307UL:
                        case 0x40046310UL: extra=1; break;          /* u32 / ptr */
                        case 0x40086308UL: case 0x40086309UL:
                        case 0x4008630eUL: case 0x4008630fUL: extra=2; break;  /* ptr+cookie */
                        case 0x400c630aUL: extra=3; break;          /* pri_ptr_cookie */
                        default: extra=0; break;
                    }
                    i += 1 + extra;
                }
            }
            w->wc = w->ws;
        }
        /* 假驱动不会阻塞；如果调用方在等读（binder 线程池 looper），睡几毫秒，
           否则这里会 100% 自旋，既费 CPU 又干扰帧率测量。 */
        if(w->rc == 0 && w->rs > 0){
            struct timespec ts; ts.tv_sec = 0; ts.tv_nsec = 3000000;
            syscall(__NR_nanosleep, &ts, 0);
        }
        return 0;
    }
    if(req==0xc0046202UL || req==0xc0046203UL || req==0xc0046204UL || req==0xc0046205UL) return 0;
    return real?real(fd,req,arg):-1;
}
extern "C" void* mmap64(void* addr, size_t len, int prot, int flags, int fd, long long off){
    static void* (*real)(void*,size_t,int,int,int,long long)=0;
    if(!real) real=(void*(*)(void*,size_t,int,int,int,long long))dlsym(RTLD_NEXT,"mmap64");
    if(fd==g_fbfd && fd>=0){
        size_t need = len < g_fbsize ? g_fbsize : len;
        void* a=real?real(0,need,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0):(void*)-1;
        if(a!=(void*)-1){ g_fbmem=(unsigned char*)a; g_fbmaplen=need; fb_start_dump(); }
        lg("fb mmap64 len=%zu -> %p\n", need, a);
        mt_rec((unsigned)a, (unsigned)need, (unsigned)__builtin_return_address(0), 3);
        return a;
    }
    if(g_binderfd>=0 && fd==g_binderfd){
        void* a=real?real(0,len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0):(void*)-1;
        lg("binder mmap64 len=%zu -> %p\n",len,a);
        mt_rec((unsigned)a, (unsigned)len, (unsigned)__builtin_return_address(0), 3);
        return a;
    }
    if(g_cfcp_fd>=0 && fd==g_cfcp_fd){
        void* a=real?real(0,len,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0):(void*)-1;
        if(a!=(void*)-1){ memset(a,0,len); g_cfcp_pool=a; g_cfcp_poolsz=(int)len; }
        lg("cfcp mmap len=%zu -> %p (mempool ring)\n",len,a);
        mt_rec((unsigned)a, (unsigned)len, (unsigned)__builtin_return_address(0), 3);
        return a;
    }
    void* r=real?real(addr,len,prot,flags,fd,off):(void*)-1;
    if(fd>2){ lg("mmap64 fd=%d len=%zu flags=%x -> %p errno=%d\n",fd,len,flags,r,errno); }
    mt_rec((flags & 0x10) ? (unsigned)addr : (unsigned)r, (unsigned)len, (unsigned)__builtin_return_address(0), (flags & 0x10) ? 2 : 3);
    return r;
}
extern "C" void* mmap(void* addr, size_t len, int prot, int flags, int fd, long off){
    static void* (*real)(void*,size_t,int,int,int,long)=0;
    if(!real) real=(void*(*)(void*,size_t,int,int,int,long))dlsym(RTLD_NEXT,"mmap");
    if(fd==g_fbfd && fd>=0){
        size_t need = len < g_fbsize ? g_fbsize : len;
        void* a=real?real(0,need,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0):(void*)-1;
        if(a!=(void*)-1){ g_fbmem=(unsigned char*)a; g_fbmaplen=need; fb_start_dump(); }
        lg("fb mmap len=%zu -> %p\n", need, a);
        mt_rec((unsigned)a, (unsigned)need, (unsigned)__builtin_return_address(0), 3);
        return a;
    }
    if(g_cfcp_fd>=0 && fd==g_cfcp_fd){
        void* a=real?real(0,len,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0):(void*)-1;
        if(a!=(void*)-1){ memset(a,0,len); g_cfcp_pool=a; g_cfcp_poolsz=(int)len; }
        lg("cfcp mmap len=%zu -> %p (mempool ring)\n",len,a);
        mt_rec((unsigned)a, (unsigned)len, (unsigned)__builtin_return_address(0), 3);
        return a;
    }
    void* r=real?real(addr,len,prot,flags,fd,off):(void*)-1;
    if(fd>2){ lg("mmap fd=%d len=%zu flags=%x -> %p errno=%d\n",fd,len,flags,r,errno); }
    mt_rec((flags & 0x10) ? (unsigned)addr : (unsigned)r, (unsigned)len, (unsigned)__builtin_return_address(0), (flags & 0x10) ? 2 : 3);
    return r;
}
extern "C" int pthread_create(pthread_t* t, const pthread_attr_t* a, void* (*fn)(void*), void* arg){
    static int (*real)(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*)=0;
    if(!real) real=(int(*)(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*))dlsym(RTLD_NEXT,"pthread_create");
    static int n=0; n++;
    /* ---- 线程栈判定实验 ----
       崩时 SP 恒在 0x40800xxx、用栈约 128KB，怀疑小栈线程被压爆。
       AE5_BIGSTACK=1 时把所有线程的栈换成 16MB（其余属性尽量沿用），做 A/B。 */
    static int big = -1;
    if(big < 0) big = getenv("AE5_BIGSTACK") ? 1 : 0;
    size_t ss = 0;
    if(a) pthread_attr_getstacksize(a, &ss);
    pthread_attr_t na; int use_na = 0;
    if(big){
        if(pthread_attr_init(&na) == 0){
            if(a){ int ds = 0; if(pthread_attr_getdetachstate(a,&ds)==0) pthread_attr_setdetachstate(&na, ds); }
            if(pthread_attr_setstacksize(&na, (size_t)16*1024*1024) == 0) use_na = 1;
        }
    }
    int r=real?real(t, use_na?(&na):a, fn, arg):-1;
    if(use_na) pthread_attr_destroy(&na);
    if(r!=0) lg("pthread_create #%d FAILED rc=%d\n", n, r);
    else {
        Dl_info d1, d2; void* ra=(void*)__builtin_return_address(0);
        const char* fnm="?"; unsigned long foff=0;
        if(fn && dladdr((void*)fn,&d1) && d1.dli_fname){ fnm=d1.dli_fname; foff=(unsigned long)fn-(unsigned long)d1.dli_fbase; }
        const char* who="?";
        if(ra && dladdr(ra,&d2) && d2.dli_fname) who=d2.dli_fname;
        lg("pthread_create #%d ok req_stk=%u big=%d fn=%s+0x%lx from %s\n", n, (unsigned)ss, big, fnm, foff, who);
    }
    return r;
}
/* 里程碑标记：进入 Qt 事件循环 */
#ifndef AE5_MINIMAL
extern "C" int _ZN12QApplication4execEv(void* self){
    int (*real)(void*)=0;
    if(!real) real=(int(*)(void*))dlsym(RTLD_NEXT,"_ZN12QApplication4execEv");
    lg("=== QApplication::exec ENTER ===\n");
    int r=real?real(self):-1;
    lg("=== QApplication::exec LEAVE rc=%d ===\n", r);
    return r;
}
#endif
/* 计数：QBackingStore::flush(const QRegion&, QWindow*, const QPoint&) */
#ifndef AE5_MINIMAL
extern "C" void _ZN13QBackingStore5flushERK7QRegionP7QWindowRK6QPoint(void* self, void* region, void* window, void* offset){
    static void (*real)(void*,void*,void*,void*)=0;
    if(!real) real=(void(*)(void*,void*,void*,void*))dlsym(RTLD_NEXT,"_ZN13QBackingStore5flushERK7QRegionP7QWindowRK6QPoint");
    static unsigned n=0; n++;
    if(n<=3 || n%100==0) lg("backingstore flush #%u\n", n);
    if(real) real(self,region,window,offset);
}
#endif
/* 蓝牙模块指针为空时（PowerManager 在没有 BT 服务的情况下拿到 null）做空保护，
   避免 ldr r0,[r0,#0x5c] 解引用空指针。 */
static int bt_null_guard(const char* who, void* self){
    if(self) return 0;
    lg("%s(NULL) -> 0\n", who);
    return 1;
}
extern "C" int _ZN15BlueToothModule18btSetServiceEnableEv(void* self){
    static int (*real)(void*)=0;
    if(!real) real=(int(*)(void*))dlsym(RTLD_NEXT,"_ZN15BlueToothModule18btSetServiceEnableEv");
    if(bt_null_guard("btSetServiceEnable",self)) return 0;
    return real?real(self):0;
}
extern "C" int _ZN15BlueToothModule19btSetServiceDisableEv(void* self){
    static int (*real)(void*)=0;
    if(!real) real=(int(*)(void*))dlsym(RTLD_NEXT,"_ZN15BlueToothModule19btSetServiceDisableEv");
    if(bt_null_guard("btSetServiceDisable",self)) return 0;
    return real?real(self):0;
}
extern "C" int _ZN15BlueToothModule10btSetStateEb(void* self, int on){
    static int (*real)(void*,int)=0;
    if(!real) real=(int(*)(void*,int))dlsym(RTLD_NEXT,"_ZN15BlueToothModule10btSetStateEb");
    if(bt_null_guard("btSetState",self)) return 0;
    return real?real(self,on):0;
}
extern "C" void abort(void){
    lg("abort() called\n");
    { void* ra=(void*)__builtin_return_address(0); Dl_info di;
      if(ra && dladdr(ra,&di) && di.dli_fname) lg("  abort caller %s+0x%lx\n", di.dli_fname, (unsigned long)ra-(unsigned long)di.dli_fbase); }
    { unsigned* sp=(unsigned*)__builtin_frame_address(0);
      for(int i=0;i<320;i++){ unsigned v=sp[i];
        if(v<0x30000000u || v>0x50000000u) continue;
        Dl_info d; if(dladdr((void*)v,&d) && d.dli_fname && d.dli_sname) lg("  ab stk+%03x %08x %s+0x%lx\n", i*4, v, d.dli_fname, v-(unsigned)d.dli_fbase);
      } }
    lg("--- abort trace end ---\n");
    _exit(134);
}
#ifndef NOSKIP
extern "C" int _ZN14spappframework17ModuleManagerImpl7initialEv(void* self){
    lg("SKIP ModuleManagerImpl::initial\n");
    return 0;
}
extern "C" void _ZN14spappframework17ModuleManagerImpl14initAllModulesEv(void* self){
    lg("SKIP ModuleManagerImpl::initAllModules\n");
}
#endif
extern "C" void __cxa_throw(void* obj, void* tinfo, void (*dest)(void*)){
    static void (*real)(void*,void*,void(*)(void*))=0;
    if(!real) real=(void(*)(void*,void*,void(*)(void*)))dlsym(RTLD_NEXT,"__cxa_throw");
    const char* nm = tinfo ? *(const char**)((char*)tinfo+4) : "-";
    void* ra=__builtin_return_address(0);
    Dl_info di; const char* lib="?";
    if(dladdr(ra,&di)&&di.dli_fname){ static char buf[128]; snprintf(buf,sizeof buf,"%s+0x%lx",di.dli_fname,(unsigned long)ra-(unsigned long)di.dli_fbase); lib=buf; }
    lg("cxa_throw %s from %s\n", nm, lib);
    real(obj,tinfo,dest);
}
extern "C" void _ZSt9terminatev(){
    lg("std::terminate called\n");
    void* ra=(void*)__builtin_return_address(0);
    Dl_info di0; if(dladdr(ra,&di0)&&di0.dli_fname) lg("  terminate caller %s+0x%lx\n", di0.dli_fname, (unsigned long)ra-(unsigned long)di0.dli_fbase);
    void* bt[40]; int n=backtrace(bt,40);
    for(int i=0;i<n;i++){ Dl_info di; if(dladdr(bt[i],&di)&&di.dli_fname) lg("  #%d %s+0x%lx\n", i, di.dli_fname, (unsigned long)bt[i]-(unsigned long)di.dli_fbase); }
    lg("--- terminate trace end ---\n");
    _exit(70);
}
extern "C" void __android_log_assert(const char* cond, const char* tag, const char* fmt, ...){
    char b[512]; int n=0;
    va_list ap; va_start(ap,fmt); n=vsnprintf(b,sizeof b,fmt,ap); va_end(ap);
    lg("LOG_ASSERT cond=%s tag=%s msg=%s\n", cond?cond:"-", tag?tag:"-", n>0?b:"-");
    { void* ra=(void*)__builtin_return_address(0); Dl_info di; if(dladdr(ra,&di)&&di.dli_fname) lg("  RA0 %s+0x%lx\n", di.dli_fname, (unsigned long)ra-(unsigned long)di.dli_fbase); else lg("  RA0 %p (no sym)\n", ra); }
    void* bt[32]; int nb=backtrace(bt,32); lg("  bt frames=%d\n", nb);
    for(int i=0;i<nb;i++){ Dl_info di; if(dladdr(bt[i],&di)&&di.dli_fname) lg("  A#%d %s+0x%lx\n", i, di.dli_fname, (unsigned long)bt[i]-(unsigned long)di.dli_fbase); }
}
extern "C" int raise(int sig){
    static int (*real)(int)=0;
    if(!real) real=(int(*)(int))dlsym(RTLD_NEXT,"raise");
    if(sig==4){ lg("swallowed raise(SIGILL)\n"); return 0; }
    return real?real(sig):-1;
}
extern "C" int execve(const char* path, char* const argv[], char* const envp[]){
    static int (*real)(const char*,char* const[],char* const[])=0;
    if(!real) real=(int(*)(const char*,char* const[],char* const[]))dlsym(RTLD_NEXT,"execve");
    if(!envp) return real?real(path,argv,envp):-1;
    int n=0; while(envp[n]) n++;
    char** ne=(char**)calloc(n+1,sizeof(char*));
    int k=0;
    for(int i=0;i<n;i++){
        if(strncmp(envp[i],"LD_PRELOAD=",11)==0 || strncmp(envp[i],"DASHPROP=",9)==0) continue;
        ne[k++]=(char*)envp[i];
    }
    ne[k]=nullptr;
    return real?real(path,argv,ne):-1;
}
/* 钩 QGraphicsItem::setVisible，记录图元指针 + 调用者 */
#ifndef AE5_MINIMAL
extern "C" void _ZN13QGraphicsItem10setVisibleEb(void* self, bool vis){
    static void (*real)(void*, bool) = 0;
    if(!real) real = (void(*)(void*, bool))dlsym(RTLD_NEXT, "_ZN13QGraphicsItem10setVisibleEb");
    /* rvis 常驻：固件想 hide 那个活字母项时，直接拦成 show */
    if(g_rvis_on && !vis && self && self == g_last_txt_self){
        vis = true;
        static int nz = 0;
        if(nz < 20){ nz++; lg("RVIS block-hide self=%p\n", self); }
    }
    static int cnt = 0;
    if(cnt < 400){
        cnt++;
        lg("setVis item=%p vis=%d name=%s from=%p\n", self, (int)vis, item_name_lookup(self), __builtin_return_address(0));
    }
    if(real) real(self, vis);
}
#endif
/* 从 QString 里读 UTF-16 文本（Qt5: QString 只有一个 d 指针） */
static void qs_ascii(const void* qs, char* out, int cap){
    out[0] = 0;
    if(!qs) return;
    void* d = *(void**)qs;
    if(!d) return;
    int size = *(int*)((char*)d + 4);
    int off = *(int*)((char*)d + 12);
    if(size < 0 || size > 200 || off < 0 || off > 64) return;
    const unsigned short* u = (const unsigned short*)((char*)d + off);
    int n = size < cap - 1 ? size : cap - 1;
    for(int i = 0; i < n; i++){ unsigned short c = u[i]; out[i] = (c && c < 128) ? (char)c : '?'; }
    out[n] = 0;
}
/* QString -> UTF-8（简化版，支持 BMP） */
static void qs_utf8(const void* qs, char* out, int cap){
    out[0] = 0;
    if(!qs) return;
    void* d = *(void**)qs;
    if(!d) return;
    int size = *(int*)((char*)d + 4);
    int off = *(int*)((char*)d + 12);
    if(size < 0 || size > 300 || off < 0 || off > 64) return;
    const unsigned short* u = (const unsigned short*)((char*)d + off);
    int o = 0;
    for(int i = 0; i < size && o < cap - 4; i++){
        unsigned int c = u[i];
        if(c < 0x80) out[o++] = (char)c;
        else if(c < 0x800){ out[o++] = (char)(0xC0 | (c >> 6)); out[o++] = (char)(0x80 | (c & 0x3F)); }
        else { out[o++] = (char)(0xE0 | (c >> 12)); out[o++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[o++] = (char)(0x80 | (c & 0x3F)); }
    }
    out[o] = 0;
}
/* 记录 图元指针 -> 资源名 的映射，供 setVisibleSenceItem 钩子查询 */
struct ItemName { void* item; char name[96]; };
static ItemName g_items[256];
static int g_nitems = 0;
static void item_name_remember(void* item, const char* name){
    if(!item) return;
    for(int i = 0; i < g_nitems; i++) if(g_items[i].item == item){ strncpy(g_items[i].name, name, 95); g_items[i].name[95]=0; return; }
    if(g_nitems >= 256) return;
    g_items[g_nitems].item = item;
    strncpy(g_items[g_nitems].name, name, 95); g_items[g_nitems].name[95] = 0;
    g_nitems++;
}
static const char* item_name_lookup(void* item){
    for(int i = 0; i < g_nitems; i++) if(g_items[i].item == item) return g_items[i].name;
    return "?";
}
/* 钩 setVisibleSenceItem：记录谁把哪个图元显/隐 */
static void log_sence_visible(void* itemRef, int vis, void* from){
    void* item = itemRef ? *(void**)itemRef : 0;
    static int cnt = 0;
    if(cnt < 300){ cnt++; lg("sence vis=%d item=%p name=%s from=%p\n", vis, item, item_name_lookup(item), from); }
}
#ifndef AE5_MINIMAL
extern "C" void _ZN13platformtheme19setVisibleSenceItemE14QSharedPointerI21MyQGraphicsPixmapItemEb(void* self, void* itemRef, int vis);
extern "C" void _ZN13platformtheme19setVisibleSenceItemE14QSharedPointerI21MyQGraphicsPixmapItemEb(void* self, void* itemRef, int vis){
    static void (*real)(void*, void*, int) = 0;
    static void* handle = 0;
    if(!handle) handle = dlopen("/tmp/sp/application/lib/activity/default/libdashclustoractivity.so", RTLD_NOW | RTLD_NOLOAD);
    if(!real && handle) real = (void(*)(void*,void*,int))dlsym(handle, "_ZN13platformtheme19setVisibleSenceItemE14QSharedPointerI21MyQGraphicsPixmapItemEb");
    log_sence_visible(itemRef, vis, __builtin_return_address(0));
    {
        void* it = itemRef ? *(void**)itemRef : 0;
        char nm[96]; const char* f = item_name_lookup(it);
        strncpy(nm, f, 95); nm[95] = 0;
        if(g_hide_name[0] && strstr(nm, g_hide_name) && vis){ vis = 0; lg("sence BLOCK %s\n", nm); }
        if(g_show_name[0] && strstr(nm, g_show_name) && !vis){ vis = 1; lg("sence FORCE-ON %s\n", nm); }
    }
    if(real) real(self, itemRef, vis);
}
#endif
/* 钩 setQGraphicsPixmapItem（带 QString 的版本）：记录资源名 + 可见标志 */
#ifndef AE5_MINIMAL
extern "C" void _ZN13platformtheme22setQGraphicsPixmapItemE14QSharedPointerI14QGraphicsSceneES0_I21MyQGraphicsPixmapItemERK7QStringRK7QPointFbb(void* self, void* a, void* b, void* c, void* d, void* qs, void* pt, int v1, int v2);
extern "C" void _ZN13platformtheme22setQGraphicsPixmapItemE14QSharedPointerI14QGraphicsSceneES0_I21MyQGraphicsPixmapItemERK7QStringRK7QPointFbb(void* self, void* a, void* b, void* c, void* d, void* qs, void* pt, int v1, int v2){
    static void (*real)(void*, void*, void*, void*, void*, void*, void*, int, int) = 0;
    static void* handle = 0;
    if(!handle) handle = dlopen("/tmp/sp/application/lib/activity/default/libdashclustoractivity.so", RTLD_NOW | RTLD_NOLOAD);
    if(!real && handle) real = (void(*)(void*,void*,void*,void*,void*,void*,void*,int,int))dlsym(handle,
        "_ZN13platformtheme22setQGraphicsPixmapItemE14QSharedPointerI14QGraphicsSceneES0_I21MyQGraphicsPixmapItemERK7QStringRK7QPointFbb");
    if(!real) real = (void(*)(void*,void*,void*,void*,void*,void*,void*,int,int))dlsym(RTLD_NEXT,
        "_ZN13platformtheme22setQGraphicsPixmapItemE14QSharedPointerI14QGraphicsSceneES0_I21MyQGraphicsPixmapItemERK7QStringRK7QPointFbb");
    static int cnt = 0;
    if(cnt < 150){
        cnt++;
        (void)0;
        char nm[300]; qs_utf8(c, nm, sizeof nm);
        int b1 = (int)(long)qs, b2 = (int)(long)pt;
        if(b){ void* it = *(void**)b; item_name_remember(it, nm); item_name_remember((char*)it + 8, nm); }
        lg("pixitem[%d] name=%s b1=%d b2=%d\n", cnt, nm, b1, b2);
        if(g_hide_name[0] && strstr(nm, g_hide_name)){ pt = (void*)0; lg("pixitem FORCE-HIDE %s\n", nm); }
        if(g_show_name[0] && strstr(nm, g_show_name)){ pt = (void*)1; lg("pixitem FORCE-SHOW %s\n", nm); }
    }
    if(real) real(self, a, b, c, d, qs, pt, v1, v2);
}
#endif
/* 记录 DrawSportMode 的分配（sizeof=0x170），以便拿到对象指针 */
#ifndef AE5_MINIMAL
extern "C" void* _Znwj(unsigned n){
    typedef void* (*fn_t)(unsigned);
    static fn_t real = 0;
    if(!real) real = (fn_t)dlsym(RTLD_NEXT, "_Znwj");
    void* p = real ? real(n) : 0;
    if(n == 0x170){ g_sport_obj = p; lg("alloc 0x170 -> %p (sport?)\n", p); }
    return p;
}
#endif
/* 篡改 vehicle_info1 的返回：fspd:<值> 强制第0个字（车速）；顺带在 GUI 线程里
 * 节流调用 platformtheme::updateViewGear(gear) 把挡位刷新定时器启起来 */
extern "C" void _ZN12MCUCOMModule24mcucom_get_vehicle_info1Ev(void* out, void* self){
    typedef void (*fn_t)(void*, void*);
    static fn_t real = 0;
    if(!real) real = (fn_t)dlsym(RTLD_NEXT, "_ZN12MCUCOMModule24mcucom_get_vehicle_info1Ev");
    if(real) real(out, self);
    int* p = (int*)out;
    static int cnt = 0;
    if(cnt < 20){ cnt++; lg("info1: %d %d %d %d %d\n", p[0], p[1], p[2], p[3], p[4]); }
    if(g_force_speed >= 0){
        /* 统一数据注入：对所有固件完全一样，直接给同一份原始车速，
           不按固件型号/版本分支，不读固件限速档位，不代固件做任何限速判断。 */
        p[0] = g_force_speed;
    }
    if(g_gear_poke){
        static int pk = 0;
        if(++pk % 10 == 0){
            void* t = theme_instance();
            if(t){
                void* fn = act_sym("_ZN11DashTheme0419slot_updateViewGearEv");
                if(!fn) fn = qsym("_ZN11DashTheme0419slot_updateViewGearEv");
                if(fn){
                    static int lg1 = 0;
                    if(lg1 < 2){ lg1++; lg("vgear poke slot=%p theme=%p gear=%d\n", fn, t, g_force_gear); }
                    ((void(*)(void*))fn)(t);
                } else { static int w=0; if(w<3){ w++; lg("vgear: no slot_updateViewGear\n"); } }
            }
        }
    }
    /* 一次性请求：在 GUI 线程里调固件自己的 P 挡 / 挡位信息面板函数 */
    if(g_ifobj_req >= 0){
        int v = g_ifobj_req; g_ifobj_req = -1;
        void* t = theme_instance();
        if(t){
            void* fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
            if(!fn) fn = qsym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
            if(fn){ lg("ifobj call %d theme=%p fn=%p\n", v, t, fn); ((void(*)(void*, int))fn)(t, v); }
            else lg("ifobj: no symbol\n");
        } else lg("ifobj: no theme\n");
    }
    if(g_pinit_req >= 0){
        int v = g_pinit_req; g_pinit_req = -1;
        void* t = theme_instance();
        if(t){
            void* fn = act_sym("_ZN13platformtheme17PGEARobj_showInitEb");
            if(!fn) fn = qsym("_ZN13platformtheme17PGEARobj_showInitEb");
            if(fn){ lg("pinit call %d theme=%p fn=%p\n", v, t, fn); ((void(*)(void*, bool))fn)(t, v != 0); }
            else lg("pinit: no symbol\n");
        } else lg("pinit: no theme\n");
    }
    /* rev / hslot 都要碰 Qt 图元，统一排队到 GUI 线程（paintEvent 钩子）里执行 */
    if(g_rev_req >= 0) gui_pending_qt();
    if(g_hslot_req) gui_pending_qt();
    if(g_psheet_req){
        g_psheet_req = 0;
        void* t = theme_instance();
        if(t){
            void* fn = act_sym("_ZN13platformtheme12PgearUiSheetEv");
            if(!fn) fn = qsym("_ZN13platformtheme12PgearUiSheetEv");
            if(fn){ lg("psheet call theme=%p fn=%p\n", t, fn); void* r = ((void*(*)(void*))fn)(t); lg("psheet -> %p\n", r); }
            else lg("psheet: no symbol\n");
        } else lg("psheet: no theme\n");
    }
    if(g_ginfo_req){
        g_ginfo_req = 0;
        void* t = theme_instance();
        if(t){
            typedef int (*iv_t)(const void*);
            typedef float (*fv_t)(const void*);
            typedef void (*setz_t)(void*, float);
            typedef void (*setv_t)(void*, int);
            typedef void (*rect_t)(float*, const void*);
            typedef void (*tp_t)(void*, const void*);
            iv_t f_vis = (iv_t)qsym("_ZNK13QGraphicsItem9isVisibleEv");
            fv_t f_z   = (fv_t)qsym("_ZNK13QGraphicsItem6zValueEv");
            rect_t f_rect = 0;  /* sceneBoundingRect 在野指针/无 scene 时会 SIGSEGV，攻不掉先不调 */
            tp_t f_txt = (tp_t)qsym("_ZNK17QGraphicsTextItem11toPlainTextEv");
            setz_t f_setz = (setz_t)qsym("_ZN13QGraphicsItem10setZValueEf");
            setv_t f_setv = (setv_t)qsym("_ZN13QGraphicsItem10setVisibleEb");
            static const int offs[6] = {0x7c,0xb4,0xbc,0xc4,0xd4,0x1e0};
            lg("GINFO theme=%p vis=%p z=%p rect=%p txt=%p\n", t, (void*)f_vis, (void*)f_z, (void*)f_rect, (void*)f_txt);
            for(int i=0;i<6;i++){
                void* it = *(void**)((char*)t + offs[i]);
                if(!it){ lg("G%02x)- null\n", offs[i]); continue; }
                float r[4] = {0,0,0,0};
                if(f_rect) f_rect(r, it);
                lg("G%02x) %p cls=%s vis=%d z=%.2f rect=%.0f,%.0f %.0fx%.0f",
                   offs[i], it, class_of(it) ? class_of(it) : "?",
                   f_vis ? f_vis(it) : -1, f_z ? (double)f_z(it) : 0.0,
                   r[0], r[1], r[2], r[3]);
                if(f_txt){
                    unsigned char q[16]; memset(q,0,sizeof q);
                    f_txt(q, it);
                    char s[160]; s[0] = 0;
                    qs_utf8(q, s, sizeof s);
                    if(s[0]) lg(" text='%s'", s);
                }
                lg("\n");
            }
            if(g_ztop_req){
                g_ztop_req = 0;
                static const int zt[4] = {0xb4,0xbc,0xc4,0xd4};
                for(int i=0;i<4;i++){
                    void* it = *(void**)((char*)t + zt[i]);
                    if(!it) continue;
                    if(f_setv) f_setv(it, 1);
                    if(f_setz) f_setz(it, 1000.0f);
                    lg("ZTOP %02x %p vis=1 z=1000 cls=%s\n", zt[i], it, class_of(it) ? class_of(it) : "?");
                }
            }
        } else lg("ginfo: no theme\n");
    }
    /* rletter 的替换动作已在 QGraphicsTextItem::setPlainText 钩子里就地完成（GUI 线程、活图元） */
}
/* 篡改 vehicle_info2 的返回：vgear:<n> 强制 byte4（挡位值） */
extern "C" void _ZN12MCUCOMModule24mcucom_get_vehicle_info2Ev(void* out, void* self){
    typedef void (*fn_t)(void*, void*);
    static fn_t real = 0;
    if(!real) real = (fn_t)dlsym(RTLD_NEXT, "_ZN12MCUCOMModule24mcucom_get_vehicle_info2Ev");
    if(real) real(out, self);
    unsigned char* b = (unsigned char*)out;
    static int cnt = 0;
    if(cnt < 10){ cnt++; lg("info2: %02x %02x %02x %02x %02x %02x %02x %02x\n", b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7]); }
    if(g_force_gear >= 0) b[4] = (unsigned char)g_force_gear;
    if(g_force_h >= 0) b[5] = (unsigned char)g_force_h;
}
/* 钩 QString::QString(char const*)，记录资源名（前 300 条） */
#ifndef AE5_MINIMAL
extern "C" void* _ZN7QStringC1EPKc(void* self, const char* s){
    typedef void* (*fn_t)(void*, const char*);
    static fn_t real = 0;
    if(!real) real = (fn_t)dlsym(RTLD_NEXT, "_ZN7QStringC1EPKc");
    static int cnt = 0;
    if(cnt < 300 && s && s[0] && (strstr(s, ".png") || strstr(s, "/") || strstr(s, "image"))){
        cnt++;
        lg("qstr[%d] %s\n", cnt, s);
    }
    return real ? real(self, s) : self;
}
#endif
/* ---------- 属性读写的观测 / 设置 ---------- */
static int prop_interesting(const char* n){
    return n && (strstr(n, "custom") || strstr(n, "key") || strstr(n, "version"));
}
/* 本地属性覆盖表：让 `prop:` 命令能设置任意属性（真属性服务只认预置 key） */
struct PropOv { char n[64]; char v[64]; };
static PropOv g_pov[64];
static int g_npov = 0;
static PropOv* prop_ov_find(const char* name){
    for(int i = 0; i < g_npov; i++) if(strcmp(g_pov[i].n, name) == 0) return &g_pov[i];
    return 0;
}
static void prop_ov_set(const char* name, const char* val){
    if(!name || !*name) return;
    PropOv* p = prop_ov_find(name);
    if(!p){
        if(g_npov >= 64) return;
        p = &g_pov[g_npov++];
        strncpy(p->n, name, sizeof(p->n) - 1); p->n[sizeof(p->n)-1] = 0;
    }
    strncpy(p->v, val ? val : "", sizeof(p->v) - 1); p->v[sizeof(p->v)-1] = 0;
    lg("prop ov %s=%s\n", p->n, p->v);
}
extern "C" int property_get(const char* name, char* value, const char* def){
    static int (*real)(const char*, char*, const char*) = 0;
    if(!real) real = (int(*)(const char*, char*, const char*))dlsym(RTLD_NEXT, "property_get");
    PropOv* ov = prop_ov_find(name);
    if(ov && value){
        int len = (int)strlen(ov->v);
        strncpy(value, ov->v, len + 1);
        if(prop_interesting(name)) lg("prop GET %s = %s (ov)\n", name, ov->v);
        return len;
    }
    int n = real ? real(name, value, def) : 0;
    if(prop_interesting(name)) lg("prop GET %s = %s (%d)\n", name, (n > 0 && value) ? value : "", n);
    return n;
}
extern "C" int property_set(const char* name, const char* value){
    static int (*real)(const char*, const char*) = 0;
    if(!real) real = (int(*)(const char*, const char*))dlsym(RTLD_NEXT, "property_set");
    if(prop_interesting(name)) lg("prop SET %s = %s\n", name, value ? value : "");
    prop_ov_set(name, value);
    return real ? real(name, value) : 0;
}
static void set_prop(const char* name, const char* val){
    typedef int (*set_t)(const char*, const char*);
    static set_t real = 0;
    if(!real) real = (set_t)dlsym(RTLD_NEXT, "property_set");
    if(!real) real = (set_t)dlsym(RTLD_NEXT, "__system_property_set");
    prop_ov_set(name, val);
    if(!real){ lg("prop cmd %s=%s (only override)\n", name, val ? val : ""); return; }
    int rc = real(name, val);
    lg("prop cmd %s=%s rc=%d\n", name, val ? val : "", rc);
}
/* 尽早加载只含规则行的预设（hidename:/showname:），必须在界面构建前生效 */
static void load_rules_early(void){
    int fd = (int)syscall(__NR_openat, AT_FDCWD, "tmp/ae5.preset", O_RDONLY, 0);
    if(fd < 0){ lg("rules: no preset\n"); return; }
    char b[1024];
    long n = syscall(__NR_read, fd, b, sizeof b - 1);
    syscall(__NR_close, fd);
    if(n <= 0) return;
    b[n] = 0;
    char* p = b;
    while(*p){
        char* nl = strchr(p, '\n');
        if(nl) *nl = 0;
        if(strncmp(p, "hidename:", 9) == 0){
            strncpy(g_hide_name, p + 9, sizeof(g_hide_name) - 1); g_hide_name[sizeof(g_hide_name)-1] = 0;
            lg("rules hidename=%s\n", g_hide_name);
        }
        if(strncmp(p, "showname:", 9) == 0){
            strncpy(g_show_name, p + 9, sizeof(g_show_name) - 1); g_show_name[sizeof(g_show_name)-1] = 0;
            lg("rules showname=%s\n", g_show_name);
        }
        if(!nl) break;
        p = nl + 1;
    }
}
extern "C" int __system_properties_init(void){
    static int done=0;
    if(!done){
        done=1;
        void* h=dlopen("libcutils.so",RTLD_NOW|RTLD_GLOBAL);
        if(!h) h=dlopen("/usr/local/lib/libcutils.so",RTLD_NOW|RTLD_GLOBAL);
        g_setf=(int(*)(const char*))dlsym(h?h:RTLD_DEFAULT,"__system_property_set_filename");
        g_real_init=dlsym(h?h:RTLD_DEFAULT,"__system_properties_init");
        g_area_init=(int(*)(void))dlsym(h?h:RTLD_DEFAULT,"__system_property_area_init");
        load_rules_early();
        unsetenv("LD_PRELOAD"); unsetenv("LD_PRELOAD_32");
        const char* p=getenv("DASHPROP");
        lg("propshack setf=%p init=%p area=%p DASHPROP=%s\n",(void*)g_setf,g_real_init,(void*)g_area_init,p?p:"-");
        if(g_setf && p) lg("set_filename rc=%d\n", g_setf(p));
        if(g_area_init) lg("area_init rc=%d\n", g_area_init());
    }
    if(g_real_init){ int r=((int(*)(void))g_real_init)(); static int once=0; if(!once){once=1; lg("real init rc=%d\n",r);} return r; }
    return 0;
}

/* ---------- 观测：谁把场景文字设成了单个大写字母（挡位字母 P/R/D/H） ----------
   QString 是一个指向 QStringData 的指针：{ ref(4), size(4), alloc(4), offset(4) }，
   字符数据在 +16+offset 处，UTF-16LE。这里只在大写单字母时打一行，附带返回地址，
   用来定位"倒挡 R 到底是哪段代码写进去的"。 */
/* 同款读取，但只认单个数字 —— 用来抓"速度数字写的是哪个图元" */
static int qt_str_single_digit(const void* qs, char* out){
    if(!qs) return 0;
    unsigned long d = *(const unsigned long*)qs;
    if(!d || (d & 3)) return 0;
    int size = 0, off = 0;
    if(!ae5_safe_read((void*)(d + 4), 4, &size)) return 0;
    if(size != 1) return 0;
    if(!ae5_safe_read((void*)(d + 12), 4, &off)) return 0;
    unsigned short u = 0;
    if(!ae5_safe_read((void*)(d + 16 + (unsigned)off), 2, &u)) return 0;
    if(u < '0' || u > '9') return 0;
    out[0] = (char)u; out[1] = 0;
    return 1;
}

/* 任意单字符（含数字），用来确认"速度数字/挡位字母"到底走哪类图元 */
static int qt_str_single_any(const void* qs, char* out){
    if(!qs) return 0;
    unsigned long d = *(const unsigned long*)qs;
    if(!d || (d & 3)) return 0;
    int size = 0, off = 0;
    if(!ae5_safe_read((void*)(d + 4), 4, &size)) return 0;
    if(size != 1) return 0;
    if(!ae5_safe_read((void*)(d + 12), 4, &off)) return 0;
    unsigned short u = 0;
    if(!ae5_safe_read((void*)(d + 16 + (unsigned)off), 2, &u)) return 0;
    if(u < 0x20 || u > 0x7e) return 0;
    out[0] = (char)u; out[1] = 0;
    return 1;
}

static int qt_str_single_upper(const void* qs, char* out){
    if(!qs) return 0;
    unsigned long d = *(const unsigned long*)qs;
    if(!d || (d & 3)) return 0;
    int size = 0, off = 0;
    if(!ae5_safe_read((void*)(d + 4), 4, &size)) return 0;
    if(size != 1) return 0;
    if(!ae5_safe_read((void*)(d + 12), 4, &off)) return 0;
    unsigned short u = 0;
    if(!ae5_safe_read((void*)(d + 16 + (unsigned)off), 2, &u)) return 0;    if(u < 'A' || u > 'Z') return 0;
    out[0] = (char)u; out[1] = 0;
    return 1;
}
extern "C" void _ZN17QGraphicsTextItem12setPlainTextERK7QString(void* self, const void* qs){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItem12setPlainTextERK7QString");
    g_qti_st++;
    if(self && !g_text_vtable){ void* vt = 0; if(ae5_safe_read(self, 4, &vt)) g_text_vtable = vt; }
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 400){ n++; void* ra = __builtin_return_address(0); Dl_info di;
            if(dladdr(ra, &di) && di.dli_fname)
                lg("GEARTXT setPlainText '%s' self=%p ra=%08lx caller=%s+0x%lx\n", c, self,
                   (unsigned long)ra, di.dli_fname, (unsigned long)((char*)ra - (char*)di.dli_fbase));
            else lg("GEARTXT setPlainText '%s' self=%p ra=%08lx caller=?\n", c, self, (unsigned long)ra); }
    }
    {   /* 数字单字符写入：抓"速度数字"落在哪个图元上，跟字母项对比指针 */
        char cd[2];
        if(qt_str_single_digit(qs, cd)){
            static int nd = 0;
            if(nd < 300){
                nd++;
                void* ra = __builtin_return_address(0); Dl_info di;
                if(dladdr(ra, &di) && di.dli_fname)
                    lg("DIGTXT '%s' self=%p caller=%s+0x%lx\n", cd, self, di.dli_fname,
                       (unsigned long)((char*)ra - (char*)di.dli_fbase));
                else lg("DIGTXT '%s' self=%p caller=?\n", cd, self);
            }
        }
    }
    if(real) real(self, qs);
    if(self && g_rsub_on && g_rletter_item && self == g_rletter_item){
        /* 同一个图元又被写成了数字（速度刷新）——在倒挡态下把它按回去，R 才不会被 0 顶掉 */
        char cd2[2];
        if(qt_str_single_digit(qs, cd2)){
            typedef void (*frm4_t)(void*, const char*, int);
            typedef void (*settxt4_t)(void*, const void*);
            frm4_t f4 = (frm4_t)qsym("_ZN7QString8fromUtf8EPKci");
            settxt4_t s4 = (settxt4_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
            if(f4 && s4){
                unsigned char qb4[16]; memset(qb4, 0, sizeof qb4);
                char r4[2]; r4[0] = (char)g_rsub_ch; r4[1] = 0;
                f4(qb4, r4, 1);
                s4(self, qb4);
                static int dn = 0;
                if(dn < 20){ dn++; lg("RSUB-KEEP digit '%s' -> '%c' self=%p\n", cd2, r4[0], self); }
            }
        }
    }
    if(self){
        /* 只认"单个大写字母"的写入（挡位字母独有的写法），留住那个活的图元指针 */
        char c1[2];
        if(qt_str_single_upper(qs, c1)){
            g_last_txt_self = self;
            g_last_txt_val[0] = c1[0]; g_last_txt_val[1] = 0;
            /* 想把字母换成 R：就在固件自己写字母的这一刻替换掉，用的就是它自己的活图元，不会踩野指针 */
            if(g_rsub_on && (c1[0] == 'H' || c1[0] == 'N' || c1[0] == 'P' || c1[0] == 'D' || c1[0] == 'R')){
                typedef void (*frm2_t)(void*, const char*, int);
                typedef void (*settxt2_t)(void*, const void*);
                frm2_t f8 = (frm2_t)qsym("_ZN7QString8fromUtf8EPKci");
                settxt2_t fs = (settxt2_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
                if(f8 && fs){
                    char s[2]; s[0] = (char)g_rsub_ch; s[1] = 0;
                    unsigned char qb[16]; memset(qb, 0, sizeof qb);
                    f8(qb, s, 1);
                    fs(self, qb);
                    g_rletter_item = self;
                    static int rn = 0;
                    if(rn < 30){ rn++; lg("RSUB-ON '%c'->'%c' self=%p\n", c1[0], s[0], self); }
                    if(g_rsub_vis){   /* 顺手把它顶到可见（就用固件刚传进来的活指针，最安全） */
                        typedef void (*setv3_t)(void*, int);
                        typedef void (*setz3_t)(void*, float);
                        setv3_t fv3 = (setv3_t)qsym("_ZN13QGraphicsItem10setVisibleEb");
                        setz3_t fz3 = (setz3_t)qsym("_ZN13QGraphicsItem10setZValueEf");
                        static int vn = 0;
                        if(fv3){ fv3((char*)self + 8, 1); if(vn < 10){ vn++; lg("RVISW show self=%p\n", self); } }
                        if(fz3) fz3((char*)self + 8, 900.0f);
                    }
                    {   /* 这个被改成 R 的图元到底落在屏幕哪儿 */
                        static void* rs_seen[8]; static int rs_n = 0;
                        int k = 0, seen = 0;
                        for(k = 0; k < rs_n; k++) if(rs_seen[k] == self){ seen = 1; break; }
                        if(!seen && rs_n < 8){
                            rs_seen[rs_n++] = self;
                            struct PRS { float x, y; };
                            typedef struct PRS (*pos_t2)(void*);
                            typedef int (*vis_t2)(void*);
                            pos_t2 fp2 = (pos_t2)qsym("_ZNK13QGraphicsItem3posEv");
                            vis_t2 fv2 = (vis_t2)qsym("_ZNK13QGraphicsItem9isVisibleEv");
                            if(!fv2) fv2 = (vis_t2)qsym("_ZN13QGraphicsItem9isVisibleEv");
                            if(fp2 && fv2){
                                struct PRS p2 = fp2((char*)self + 8);
                                typedef void* (*scn_t)(void*);
                                typedef void* (*par_t)(void*);
                                scn_t fsc = (scn_t)qsym("_ZNK13QGraphicsItem5sceneEv");
                                par_t fpa = (par_t)qsym("_ZNK13QGraphicsItem10parentItemEv");
                                lg("RSUBITEM self=%p vis=%d pos=%.0f,%.0f scene=%p parent=%p\n", self,
                                   fv2((char*)self + 8), p2.x, p2.y,
                                   fsc ? fsc((char*)self + 8) : (void*)1, fpa ? fpa((char*)self + 8) : 0);
                            } else lg("RSUBITEM self=%p sym-missing pos=%d vis=%d\n", self, fp2 != 0, fv2 != 0);
                        }
                    }
                    return;
                }
            }
            if(g_rletter_req && g_rletter_use_last &&
               (c1[0] == 'H' || c1[0] == 'N' || c1[0] == 'P' || c1[0] == 'D' || c1[0] == 'R')){
                int want = g_rletter_req;
                typedef void (*frm_t)(void*, const char*, int);
                typedef void (*settxt_t)(void*, const void*);
                frm_t f_utf8 = (frm_t)qsym("_ZN7QString8fromUtf8EPKci");
                settxt_t f_settxt = (settxt_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
                if(f_utf8 && f_settxt){
                    char s[2]; s[0] = (char)want; s[1] = 0;
                    unsigned char qsb[16]; memset(qsb, 0, sizeof qsb);
                    f_utf8(qsb, s, 1);
                    f_settxt(self, qsb);
                    g_rletter_req = 0;
                    g_rletter_item = self;
                    lg("RSUB '%c'->'%c' self=%p ra=%08lx\n", c1[0], s[0], self, (unsigned long)__builtin_return_address(0));
                    return;
                }
            }
            {   /* 每个 (图元,字母) 组合只记一次，看清固件到底往哪儿写了什么字 */
                static void* ss[24]; static char sc[24]; static int sn = 0;
                int i = 0, hit = 0;
                for(i = 0; i < sn; i++){ if(ss[i] == self && sc[i] == c1[0]){ hit = 1; break; } }
                if(!hit && sn < 24){
                    ss[sn] = self; sc[sn] = c1[0]; sn++;
                    lg("LETTER '%c' #%d self=%p ra=%08lx\n", c1[0], sn, self, (unsigned long)__builtin_return_address(0));
                    {   /* 这个字母图元到底在屏幕上什么位置、可见不可见 */
                        struct PF { float x, y; };
                        typedef struct PF (*pos_t)(void*);
                        typedef int (*vis_t)(void*);
                        pos_t fpos = (pos_t)qsym("_ZNK13QGraphicsItem3posEv");
                        vis_t fvis = (vis_t)qsym("_ZNK13QGraphicsItem9isVisibleEv");
                        if(!fvis) fvis = (vis_t)qsym("_ZN13QGraphicsItem9isVisibleEv");
                        if(fpos && fvis){
                            struct PF p = fpos((char*)self + 8);
                            lg("GITEM '%c' self=%p vis=%d pos=%.0f,%.0f\n", c1[0], self, fvis((char*)self + 8), p.x, p.y);
                        }
                    }
                }
            }
        }
    }
}
extern "C" void _ZN21QGraphicsSimpleTextItem7setTextERK7QString(void* self, const void* qs){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN21QGraphicsSimpleTextItem7setTextERK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 400){ n++; void* ra = __builtin_return_address(0); Dl_info di;
            if(dladdr(ra, &di) && di.dli_fname)
                lg("GEARTXT simple setText '%s' self=%p ra=%08lx caller=%s+0x%lx\n", c, self,
                   (unsigned long)ra, di.dli_fname, (unsigned long)((char*)ra - (char*)di.dli_fbase));
            else lg("GEARTXT simple setText '%s' self=%p ra=%08lx caller=?\n", c, self, (unsigned long)ra); }
    }
    if(real) real(self, qs);
}

extern "C" void _ZN17QGraphicsTextItemC1ERK7QString(void* self, const void* qs){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItemC1ERK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)) lg("GEARTXT ctor '%s' self=%p ra=%08lx\n", c, self, (unsigned long)__builtin_return_address(0));
    if(real) real(self, qs);
}
extern "C" void _ZN17QGraphicsTextItemC2ERK7QString(void* self, const void* qs){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItemC2ERK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)) lg("GEARTXT ctor2 '%s' self=%p ra=%08lx\n", c, self, (unsigned long)__builtin_return_address(0));
    if(real) real(self, qs);
}
extern "C" void _ZN21QGraphicsSimpleTextItemC1ERK7QStringP13QGraphicsItem(void* self, const void* qs, void* parent){
    static void (*real)(void*, const void*, void*) = 0;
    if(!real) real = (void(*)(void*, const void*, void*))dlsym(RTLD_NEXT, "_ZN21QGraphicsSimpleTextItemC1ERK7QStringP13QGraphicsItem");
    char c[2];
    if(qt_str_single_upper(qs, c)) lg("GEARTXT simple ctor '%s' self=%p ra=%08lx\n", c, self, (unsigned long)__builtin_return_address(0));
    if(real) real(self, qs, parent);
}

/* 更宽的观测：把任何"短字符串"的设置都打出来（含 HTML / 文档 / 标签），
   用于定位那些不走 QGraphicsTextItem::setPlainText 的场景文字。 */
static void qt_dump_short(const char* tag, const void* qs, void* self){
    if(!qs) return;
    unsigned long d = *(const unsigned long*)qs;
    if(!d || (d & 3)) return;
    int size = 0, off = 0;
    if(!ae5_safe_read((void*)(d + 4), 4, &size)) return;
    if(size <= 0 || size > 120) return;
    if(!ae5_safe_read((void*)(d + 12), 4, &off)) return;
    char buf[700]; int k = 0;
    for(int i = 0; i < size && k < 640; i++){
        unsigned short u = 0;
        if(!ae5_safe_read((void*)(d + 16 + (unsigned)off + i * 2), 2, &u)) break;
        if(u >= 32 && u < 127){ buf[k++] = (char)u; }
        else {   /* 非 ASCII 用 \uXXXX 存，日志里能还原真实文本 */
            const char* hx = "0123456789abcdef";
            buf[k++]='\\'; buf[k++]='u';
            buf[k++]=hx[(u>>12)&0xf]; buf[k++]=hx[(u>>8)&0xf];
            buf[k++]=hx[(u>>4)&0xf]; buf[k++]=hx[u&0xf];
        }
    }
    buf[k] = 0;
    lg("TXT %s '%s' self=%p ra=%08lx\n", tag, buf, self, (unsigned long)__builtin_return_address(0));
}
#define TXT_HOOK(fname, mangled, label)                                            \
extern "C" void mangled(void* self, const void* qs){                                \
    static void (*real)(void*, const void*) = 0;                                    \
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, #mangled);        \
    qt_dump_short(label, qs, self);                                                  \
    if(real) real(self, qs);                                                         \
}
TXT_HOOK(gt_setHtml, _ZN17QGraphicsTextItem7setHtmlERK7QString, "gtitem.setHtml")
TXT_HOOK(doc_setPlain, _ZN13QTextDocument12setPlainTextERK7QString, "doc.setPlainText")
TXT_HOOK(doc_setHtml, _ZN13QTextDocument7setHtmlERK7QString, "doc.setHtml")
TXT_HOOK(label_setText, _ZN6QLabel7setTextERK7QString, "label.setText")

/* QPainter::drawText 的重载（大字母可能是自定义 paint 里直接画的） */
extern "C" void _ZN8QPainter8drawTextERK7QPointFRK7QString(void* self, const void* pt, const void* qs){
    static void (*real)(void*, const void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*, const void*))dlsym(RTLD_NEXT, "_ZN8QPainter8drawTextERK7QPointFRK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 60){ n++; lg("DTXT drawText(ptf) '%s' ra=%08lx\n", c, (unsigned long)__builtin_return_address(0)); }
    }
    if(real) real(self, pt, qs);
}
extern "C" void _ZN8QPainter8drawTextERK5QRectRK7QString(void* self, const void* r, const void* qs){
    static void (*real)(void*, const void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*, const void*))dlsym(RTLD_NEXT, "_ZN8QPainter8drawTextERK5QRectRK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 60){ n++; lg("DTXT drawText(rect) '%s' ra=%08lx\n", c, (unsigned long)__builtin_return_address(0)); }
    }
    if(real) real(self, r, qs);
}
extern "C" void _ZN8QPainter8drawTextERK6QRectFRK7QString(void* self, const void* r, const void* qs){
    static void (*real)(void*, const void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*, const void*))dlsym(RTLD_NEXT, "_ZN8QPainter8drawTextERK6QRectFRK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 60){ n++; lg("DTXT drawText(rectf) '%s' ra=%08lx\n", c, (unsigned long)__builtin_return_address(0)); }
    }
    if(real) real(self, r, qs);
}
extern "C" void _ZN8QPainter8drawTextERK6QRectFiRK7QStringPS1_(void* self, const void* r, int flags, const void* qs, void* br){
    static void (*real)(void*, const void*, int, const void*, void*) = 0;
    if(!real) real = (void(*)(void*, const void*, int, const void*, void*))dlsym(RTLD_NEXT, "_ZN8QPainter8drawTextERK6QRectFiRK7QStringPS1_");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 60){ n++; lg("DTXT drawText(rectf,fl) '%s' ra=%08lx\n", c, (unsigned long)__builtin_return_address(0)); }
    }
    if(real) real(self, r, flags, qs, br);
}
extern "C" void _ZN8QPainter13drawStaticTextERK7QPointFRK11QStaticText(void* self, const void* pt, const void* st){
    static void (*real)(void*, const void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*, const void*))dlsym(RTLD_NEXT, "_ZN8QPainter13drawStaticTextERK7QPointFRK11QStaticText");
    static int n = 0;
    if(n < 40){ n++; lg("DTXT drawStaticText ra=%08lx\n", (unsigned long)__builtin_return_address(0)); }
    if(real) real(self, pt, st);
}
extern "C" void _ZN11QPainterPath7addTextERK7QPointFRK5QFontRK7QString(void* self, const void* pt, const void* fnt, const void* qs){
    static void (*real)(void*, const void*, const void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*, const void*, const void*))dlsym(RTLD_NEXT, "_ZN11QPainterPath7addTextERK7QPointFRK5QFontRK7QString");
    char c[2];
    if(qt_str_single_upper(qs, c)){
        static int n = 0;
        if(n < 60){ n++; lg("DTXT path.addText '%s' ra=%08lx\n", c, (unsigned long)__builtin_return_address(0)); }
    }
    if(real) real(self, pt, fnt, qs);
}

/* ---------- GUI 线程派发：把要动 Qt 图元的请求放到 paintEvent 里执行 ---------- */
static void gui_pending_rletter(void){
    int want = g_rletter_req; g_rletter_req = 0;
    int hide = g_rletter_hide; g_rletter_hide = 0;
    void* t = theme_instance();
    if(!t){ lg("rletter: no theme\n"); return; }
    typedef void (*setv_t)(void*, int);
    typedef void (*setz_t)(void*, float);
    typedef void (*settxt_t)(void*, const void*);
    typedef void (*frm_t)(void*, const char*, int);
    setv_t f_setv = (setv_t)qsym("_ZN13QGraphicsItem10setVisibleEb");
    setz_t f_setz = (setz_t)qsym("_ZN13QGraphicsItem10setZValueEf");
    settxt_t f_settxt = (settxt_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
    frm_t f_utf8 = (frm_t)qsym("_ZN7QString8fromUtf8EPKci");
    void* it = g_rletter_use_last
        ? (g_last_txt_self ? g_last_txt_self : (g_rletter_item ? g_rletter_item : *(void**)((char*)t + 0xc4)))
        : (*(void**)((char*)t + g_rletter_off));
    void* vp = 0;
    int okv = it && ae5_safe_read(it, 4, &vp) && (((unsigned)vp >> 20) >= 0x419u) && (((unsigned)vp >> 20) <= 0x41fu);
    lg("rletter(gui): pick=%p last_txt=%p val='%s' vp=%p okv=%d hide=%d\n", it, g_last_txt_self, g_last_txt_val, vp, okv, hide);
    if(!okv){ lg("rletter(gui): no item\n"); return; }
    if(hide){ if(f_setv) f_setv(it, 0); lg("rletter(gui): hide %p\n", it); return; }
    if(!f_settxt || !f_utf8){ lg("rletter(gui): missing fn\n"); return; }
    char s[2]; s[0] = (char)want; s[1] = 0;
    unsigned char qs[16]; memset(qs, 0, sizeof qs);
    f_utf8(qs, s, 1);
    f_settxt(it, qs);
    if(f_setv) f_setv(it, 1);
    if(f_setz) f_setz(it, 1000.0f);
    g_rletter_item = it;
    lg("rletter(gui): %p <- '%s'\n", it, s);
}
/* 常驻维护：让活字母项保持 'R' + 可见（节流 300ms，避免每帧重写把 CPU 拉满） */
static void gui_rvis_assert(void){
    if(!g_last_txt_self) return;
    unsigned long now = (unsigned long)clock();
    if(g_rvis_ms && now - g_rvis_ms < 300 / 10) return;   /* clock() 单位是 10ms */
    g_rvis_ms = now;
    void* it = g_last_txt_self;
    typedef void (*setv_t)(void*, int);
    typedef void (*setz_t)(void*, float);
    typedef void (*settxt_t)(void*, const void*);
    typedef void (*frm_t)(void*, const char*, int);
    setv_t f_setv = (setv_t)qsym("_ZN13QGraphicsItem10setVisibleEb");
    setz_t f_setz = (setz_t)qsym("_ZN13QGraphicsItem10setZValueEf");
    settxt_t f_settxt = (settxt_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
    frm_t f_utf8 = (frm_t)qsym("_ZN7QString8fromUtf8EPKci");
    if(!f_settxt || !f_utf8) return;
    char s[2]; s[0] = 'R'; s[1] = 0;
    unsigned char qb[16]; memset(qb, 0, sizeof qb);
    f_utf8(qb, s, 1);
    f_settxt(it, qb);
    if(f_setv) f_setv(it, 1);
    if(f_setz) f_setz(it, 900.0f);
}

/* ---------- 把当前 QGraphicsScene 里的文本项全列出来（谁在屏上、写了什么） ---------- */
static void qstr_utf8(void* q, char* buf, int n){
    buf[0] = 0;
    if(!q) return;
    typedef void (*u8_t)(void*, const void*);
    typedef const char* (*cd_t)(void*);
    static u8_t f8 = 0; static cd_t cd = 0;
    if(!f8){ f8 = (u8_t)qsym("_ZNK7QString6toUtf8Ev"); cd = (cd_t)qsym("_ZNK10QByteArray9constDataEv"); }
    if(!f8 || !cd) return;
    unsigned char ba[16]; memset(ba, 0, sizeof ba);
    f8(ba, q);
    const char* s = cd(ba);
    if(!s) return;
    int i = 0;
    for(; i < n - 1 && s[i]; i++) buf[i] = s[i];
    buf[i] = 0;
}
/* EasyConnect activity 收到 BACK 后，真正把 ActivityManager 切回主仪表 activity。
   仅把 g_ec_active 清 0 只会停掉视频层，固件窗口栈仍停在投屏 activity（黑底），
   必须调 ActivityManager::startActivity(主 activity) 才会重新显示仪表 UI。 */
static void ec_return_main(void){
    typedef void (*self_t)(void*);
    self_t selfn = (self_t)act_sym("_ZN14spappframework15ActivityManager4selfEv");
    if(!selfn) selfn = (self_t)dlsym(RTLD_DEFAULT, "_ZN14spappframework15ActivityManager4selfEv");
    if(!selfn){ lg("ECRET no ActivityManager::self\n"); return; }
    void* out[2] = {0, 0};
    selfn(out);
    void* obj = out[0];
    if(!obj){ lg("ECRET self null\n"); return; }
    void* impl = (void*)((char*)obj - 8);
    char mainn[128] = "";
    void* fmain = act_sym("_ZN14spappframework19ActivityManagerImpl15getMainActivityEv");
    if(!fmain) fmain = dlsym(RTLD_DEFAULT, "_ZN14spappframework19ActivityManagerImpl15getMainActivityEv");
    void* qd = qsym("_ZN7QStringD1Ev");
    if(fmain){
        unsigned char qm[16]; memset(qm, 0, sizeof qm);
        ((void(*)(void*, void*))fmain)(qm, impl);
        qstr_utf8(qm, mainn, sizeof mainn);
        if(qd) ((void(*)(void*))qd)(qm);
    }
    lg("ECRET main='%s'\n", mainn);
    const char* target = mainn[0] ? mainn : "dashclustor";
    typedef void (*qs_t)(void*, const char*);
    qs_t qc = (qs_t)qsym("_ZN7QStringC1EPKc");
    if(!qc){ lg("ECRET no QString ctor\n"); return; }
    unsigned char qs[16]; memset(qs, 0, sizeof qs);
    qc(qs, target);
    void** vt = *(void***)obj;
    void* fn = vt ? vt[2] : 0;
    if(fn){
        ((void(*)(void*, void*, int))fn)(obj, qs, 0);
        lg("ECRET startActivity('%s') called pid=%d\n", target, (int)syscall(__NR_getpid));
    } else {
        lg("ECRET no startActivity vt[2]\n");
    }
    if(qd) ((void(*)(void*))qd)(qs);
}
/* 从 mcu 线程不能直接调 ActivityManager（Qt 非线程安全，实测 SIGSEGV）。
   投一个自定义 QEvent 给主窗口 QObject，在 GUI 线程的 QObject::event 钩子里切回主 activity。 */
#define AE5_EV_ECMAIN 7777
static void ec_post_stop_gui(void){
    void* target = g_paint_widget;
    if(!target){ lg("ECRET no gui target\n"); return; }
    typedef void (*ev_ctor_t)(void*, int);
    ev_ctor_t ctor = (ev_ctor_t)qsym("_ZN6QEventC1ENS_4TypeE");
    typedef bool (*post_t)(void*, void*, int);
    post_t post = (post_t)qsym("_ZN16QCoreApplication9postEventEP7QObjectP6QEventi");
    typedef void* (*malloc_t)(unsigned long);
    malloc_t mfn = (malloc_t)dlsym(RTLD_DEFAULT, "malloc");
    unsigned char* ev = (unsigned char*)(ctor && post && mfn ? mfn(32) : 0);
    if(!ctor || !post || !ev){ lg("ECRET no QEvent/post (%p/%p/%p)\n", (void*)ctor, (void*)post, ev); return; }
    memset(ev, 0, 32);
    ctor(ev, AE5_EV_ECMAIN);
    bool ok = post(target, ev, 0);
    lg("ECRET post stop ev -> %p ok=%d\n", target, (int)ok);
}
extern "C" bool _ZN7QObject5eventEP6QEvent(void* self, void* ev){
    static bool (*real)(void*, void*) = 0;
    if(!real) real = (bool(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN7QObject5eventEP6QEvent");
    if(ev && *(unsigned short*)((char*)ev + 8) == AE5_EV_ECMAIN){
        lg("ECRET event gui pid=%d self=%p\n", (int)syscall(__NR_getpid), self);
        ec_return_main();
        return true;
    }
    return real ? real(self, ev) : false;
}
/* 弹窗正文是固件用样式表拼的： "color: %1; font-size: %2px; background-color: transparent;"
   %2 是点值字号换算出来的 px。这套 linuxfb 环境里换算系数被放大，字直接撑爆卡片。
   这里只做一件事：把这个 font-size 的 px 值钳到合理范围，文字本身仍然是固件给的。 */
static int g_fscap_local_unused = 0;   /* 占位，避免重复定义 */
extern "C" void _ZN7QWidget13setStyleSheetERK7QString(void* self, const void* qs){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN7QWidget13setStyleSheetERK7QString");
    if(!real){ return; }
    if(!qs){ real(self, qs); return; }
    char buf[400]; qstr_utf8((void*)qs, buf, sizeof buf);
    if(flog_on()){
        const char* c = self ? class_of(self) : 0;
        lg("FLOG qss class=%s '%s'\n", c ? c : "?", buf);
    }
    if(g_fscap <= 0){ real(self, qs); return; }
    char* f = strstr(buf, "font-size:");
    if(!f){ real(self, qs); return; }
    char* q = f + 10;
    while(*q == ' ') q++;
    int v = 0; while(*q >= '0' && *q <= '9'){ v = v * 10 + (*q - '0'); q++; }
    if(v <= g_fscap || *q != 'p'){ real(self, qs); return; }
    /* 重写：把 font-size:<v>px 换成 font-size:<cap>px */
    char nb[400]; int k = 0;
    int head = (int)(q - buf);
    /* 找到数字开始位置 */
    int ds = (int)(f - buf) + 10;
    while(ds < head && buf[ds] == ' ') ds++;
    for(int i = 0; i < ds && k < 380; i++) nb[k++] = buf[i];
    k += snprintf(nb + k, 40, "%d", g_fscap);
    for(int i = head; buf[i] && k < 380; i++) nb[k++] = buf[i];
    nb[k] = 0;
    typedef void (*fu_t)(void*, const char*, int);
    fu_t f8 = (fu_t)qsym("_ZN7QString8fromUtf8EPKci");
    if(!f8){ real(self, qs); return; }
    unsigned char nq[16]; memset(nq, 0, sizeof nq);
    f8(nq, nb, k);
    lg("FSCAP %dpx -> %dpx '%s'\n", v, g_fscap, nb);
    real(self, nq);
}
/* ---- QTimer::start(int) 钩子：仪表的数据刷新节奏由固件自己的定时器决定 ----
   现象：模拟器里跑起来，屏幕只有 4~5 次/秒的更新；但 qemu 只占 15% CPU、链路实测能跑
   60fps，说明卡的是固件里某个 200ms 级的 QTimer（数据刷新），不是我们的管线。
   这里只做两件事：把 interval 记下来（诊断）；tfast:1 时把 60~500ms 的定时器压到 60ms。
   绘制内容仍然 100% 由固件自己画。 */
static int g_tlog = 40;            /* 前 N 次 QTimer::start 打日志 */
extern "C" void _ZN6QTimer5startEi(void* self, int msec){
    static void (*real)(void*, int) = 0;
    if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN6QTimer5startEi");
    if(!real) return;
    if(g_tlog > 0 && msec >= 20 && msec <= 2000){
        g_tlog--;
        const char* c = self ? class_of(self) : 0;
        lg("QTIMER start %d ms class=%s fast=%d\n", msec, c ? c : "?", g_tfast);
    }
    if(g_tfast && msec >= 60 && msec <= 500) msec = 60;
    real(self, msec);
}
/* ---- QTextDocument 生命周期计数（诊断用）----
   假设：固件每次刷新骑行卡都把整份 QTextDocument 重建一遍（rt90 地址每帧都变），
   既慢（每帧全量 doLayout）又可能 UAF。这里只数 ctor/dtor 和 setDocument 的调用次数，
   每秒往 props.log 打一行 QTDOC，用 帧数/秒 对比就能坐实或推翻。 */
/* 实际用的是 QGraphicsTextItem 自己的 setPlainText / ctor（nm 里没有 setDocument 导入），
   所以真正要数的是这两条：ctor 多 → 每帧新建 item（连带新 QTextDocument，地址每帧都换）；
   setPlainText 多 → 每帧重灌文本（每次都会让 QTextDocument 全量 doLayout）。 */
extern "C" void _ZN17QGraphicsTextItemC1EP13QGraphicsItem(void* self, void* parent){
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItemC1EP13QGraphicsItem");
    g_qti_c++;
    if(real) real(self, parent);
}
static void* g_last_doc = 0;
/* 真·画笔次数：QGraphicsView::drawItems 是 libdca 自己 override 后转发给 Qt 基类的（nm 里
   是未定义导入），每次视图重绘必过这里。它和 fb 采样帧数一比，就知道「固件到底画了几次」，
   以及是不是我们后端的采样线程在丢帧。 */
extern "C" void _ZN13QGraphicsView9drawItemsEP8QPainteriPP13QGraphicsItemPK24QStyleOptionGraphicsItem
    (void* self, void* p, int n, void** items, const void* opts){
    typedef void (*real_t)(void*, void*, int, void**, const void*);
    static real_t real = 0;
    if(!real) real = (real_t)dlsym(RTLD_NEXT, "_ZN13QGraphicsView9drawItemsEP8QPainteriPP13QGraphicsItemPK24QStyleOptionGraphicsItem");
    g_di_n++;
    if(real) real(self, p, n, items, opts);
}
/* 固件没有用 QTimer::setInterval，只有 start(int)/start()/singleShot —— 若界面靠
   「singleShot(250, this, SLOT(...)) 自己递归续命」的链式定时器驱动，前面那个只拦
   start(int) 的钩子就完全看不到，这也解释了 tfast:1 为什么无效。这里把 singleShot 记下来。 */
extern "C" void _ZN6QTimer10singleShotEiPK7QObjectPKc(int ms, void* recv, const char* slot){
    static void (*real)(int, void*, const char*) = 0;
    if(!real) real = (void(*)(int, void*, const char*))dlsym(RTLD_NEXT, "_ZN6QTimer10singleShotEiPK7QObjectPKc");
    static int n = 0;
    if(ms >= 16 && ms <= 3000 && n < 300){
        n++;
        const char* c = recv ? class_of(recv) : 0;
        lg("SSHOT %d ms class=%s slot=%s\n", ms, c ? c : "?", slot ? slot : "?");
    }
    if(real) real(ms, recv, slot);
}
/* 谁在要重画：QWidget::update / repaint 是固件这边唯一能拦到的「请求重绘」入口。
   update 多、fb 帧少 → 卡在 Qt/QPA 下游；update 本身就少 → 固件自己就打这么点节奏。 */
extern "C" void _ZN7QWidget6updateEv(void* self){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZN7QWidget6updateEv");
    if(g_otaprog_req >= 0) ota_gui_apply_progress();
    g_upd_n++;
    if(real) real(self);
}
extern "C" void _ZN7QWidget7repaintEv(void* self){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZN7QWidget7repaintEv");
    if(g_otaprog_req >= 0) ota_gui_apply_progress();
    g_rp_n++;
    if(real) real(self);
}
/* 量一次绘制到底花了多久：QPainter::begin / end 之间的墙钟时间。
   若 一次begin-end 接近 300ms → 绘制本身在 qemu 里就是慢（软件光栅瓶颈）；
   若 只有几 ms → 慢在别处（等定时器/等数据），别把锅甩给绘制。 */
static struct timespec g_pt_t0;
static inline unsigned long now_us(void){
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long)(ts.tv_sec * 1000000UL + ts.tv_nsec / 1000);
}
extern "C" int _ZN7QPainter5beginEP12QPaintDevice(void* self, void* dev){
    static int (*real)(void*, void*) = 0;
    if(!real) real = (int(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN7QPainter5beginEP12QPaintDevice");
    int r = real ? real(self, dev) : 0;
    clock_gettime(CLOCK_MONOTONIC, &g_pt_t0);
    return r;
}
extern "C" void _ZN7QPainter3endEv(void* self){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZN7QPainter3endEv");
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long d = (unsigned long)((ts.tv_sec - g_pt_t0.tv_sec) * 1000000L + (ts.tv_nsec - g_pt_t0.tv_nsec) / 1000);
    if(d < 5000000UL){ g_pt_n++; g_pt_us += d; }
    if(real) real(self);
}
extern "C" void _ZN13QTextDocumentC2EP7QObject(void* self, void* parent){
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN13QTextDocumentC2EP7QObject");
    g_qdoc_c++;
    if(real) real(self, parent);
}
extern "C" void _ZN13QTextDocumentD2Ev(void* self){
    static void (*real)(void*) = 0;
    if(!real) real = (void(*)(void*))dlsym(RTLD_NEXT, "_ZN13QTextDocumentD2Ev");
    g_qdoc_d++;
    if(real) real(self);
}
extern "C" void _ZN17QGraphicsTextItem11setDocumentEP13QTextDocument(void* self, void* doc){
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItem11setDocumentEP13QTextDocument");
    g_setdoc++;
    if(doc != g_last_doc){
        g_last_doc = doc;
        if(g_qdoc_c < 4000) lg("SETDOC doc=%p\n", doc);
    }
    if(real) real(self, doc);
}

/* 弹窗正文是 QLabel，字被设成超大像素（真机同固件是正常大小，差在字体换算）。
   仪表本体全是 QGraphicsItem + QTextDocument，不走 QWidget::setFont，所以这里只钳 QLabel。 */
static int g_lblcap_unused = 26;   /* 见 g_lblcap（上面已定义） */
extern "C" void _ZN7QWidget7setFontERK5QFont(void* self, const void* qf){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN7QWidget7setFontERK5QFont");
    if(!real || !qf){ return; }
    const char* c = self ? class_of(self) : 0;
    /* 注：仪表本体的文字全是 QGraphicsTextItem/QTextDocument，不经过 QWidget::setFont，
       所以这里按 QLabel 一刀切也不会碰到仪表；弹窗的 QLabel 是独立顶层控件，没法按父窗口判断。 */
    typedef int (*gi_t)(void*);
    typedef void (*si_t)(void*, int);
    static gi_t fpx = 0, fpt = 0; static si_t spx = 0, spt = 0;
    if(!spx){
        fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv");
        fpt = (gi_t)qsym("_ZNK5QFont9pointSizeEv");
        spx = (si_t)qsym("_ZN5QFont12setPixelSizeEi");
        spt = (si_t)qsym("_ZN5QFont12setPointSizeEi");
    }
    struct QF { void* d; };
    struct QF f; f.d = *(void**)qf;          /* QFont 隐式共享：拷指针，改副本会自己 detach */
    int px = fpx ? fpx(&f) : -1;
    int pt = fpt ? fpt(&f) : -1;
    if(flog_on()) lg("FLOG setFont class=%s px=%d pt=%d\n", c ? c : "?", px, pt);
    if(g_lblcap > 0 && c && strcmp(c, "QLabel") == 0){
        if(px > g_lblcap && spx){
            spx(&f, g_lblcap);
            lg("LBLFONT px %d -> %d (pt=%d)\n", px, g_lblcap, pt);
            real(self, &f);
            return;
        }
        if(px <= 0 && pt > 12 && spt){
            spt(&f, 10);
            lg("LBLFONT pt %d -> 10\n", pt);
            real(self, &f);
            return;
        }
    }
    real(self, qf);
}
/* 字体诊断：QPainter::setFont 也记一笔（自定义 paintEvent 里画字走这条路，不经过 QWidget::setFont） */
extern "C" void _ZN8QPainter7setFontERK5QFont(void* self, const void* qf){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN8QPainter7setFontERK5QFont");
    if(!real) return;
    if(flog_on() && qf){
        typedef int (*gi_t)(void*);
        static gi_t fpx = 0, fpt = 0;
        if(!fpx){ fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv"); fpt = (gi_t)qsym("_ZNK5QFont9pointSizeEv"); }
        struct QF { void* d; };
        struct QF f; f.d = *(void**)qf;
        lg("FLOG painterFont px=%d pt=%d\n", fpx ? fpx(&f) : -1, fpt ? fpt(&f) : -1);
    }
    real(self, qf);
}
/* 字体诊断：记录 QFont::setPixelSize/setPointSize 的调用点和值（谁在设大字号） */
static void flog_caller(const char* tag, int v, void* ra){
    Dl_info di; const char* f = "?"; unsigned long off = 0;
    if(dladdr(ra, &di) && di.dli_fname){ f = di.dli_fname; off = (unsigned long)ra - (unsigned long)di.dli_fbase; }
    lg("FLOG %s %d %s+0x%lx\n", tag, v, f, off);
}
extern "C" void _ZN5QFont12setPixelSizeEi(void* self, int px){
    static void (*real)(void*, int) = 0;
    if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN5QFont12setPixelSizeEi");
    if(!real) return;
    if(flog_on()) flog_caller("font.px", px, __builtin_return_address(0));
    real(self, px);
}
extern "C" void _ZN5QFont12setPointSizeEi(void* self, int pt){
    static void (*real)(void*, int) = 0;
    if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN5QFont12setPointSizeEi");
    if(!real) return;
    if(flog_on()) flog_caller("font.pt", pt, __builtin_return_address(0));
    real(self, pt);
}
extern "C" void _ZN17QGraphicsTextItem7setFontERK5QFont(void* self, const void* qf){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN17QGraphicsTextItem7setFontERK5QFont");
    if(real) real(self, qf);
    if(flog_on() && qf){
        typedef int (*gi_t)(void*);
        static gi_t fpx = 0, fpt = 0;
        if(!fpx){ fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv"); fpt = (gi_t)qsym("_ZNK5QFont9pointSizeEv"); }
        struct QF { void* d; }; struct QF f; f.d = *(void**)qf;
        lg("FLOG gtitem.setFont self=%p px=%d pt=%d\n", self, fpx ? fpx(&f) : -1, fpt ? fpt(&f) : -1);
    }
}
extern "C" void _ZN23QGraphicsSimpleTextItem7setFontERK5QFont(void* self, const void* qf){
    static void (*real)(void*, const void*) = 0;
    if(!real) real = (void(*)(void*, const void*))dlsym(RTLD_NEXT, "_ZN23QGraphicsSimpleTextItem7setFontERK5QFont");
    if(real) real(self, qf);
    if(flog_on() && qf){
        typedef int (*gi_t)(void*);
        static gi_t fpx = 0, fpt = 0;
        if(!fpx){ fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv"); fpt = (gi_t)qsym("_ZNK5QFont9pointSizeEv"); }
        struct QF { void* d; }; struct QF f; f.d = *(void**)qf;
        lg("FLOG gsitem.setFont self=%p px=%d pt=%d\n", self, fpx ? fpx(&f) : -1, fpt ? fpt(&f) : -1);
    }
}
extern "C" void _ZN12QApplication7setFontERK5QFontPKc(const void* qf, const char* cls){
    static void (*real)(const void*, const char*) = 0;
    if(!real) real = (void(*)(const void*, const char*))dlsym(RTLD_NEXT, "_ZN12QApplication7setFontERK5QFontPKc");
    if(flog_on() && qf){
        typedef int (*gi_t)(void*);
        static gi_t fpx = 0, fpt = 0;
        if(!fpx){ fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv"); fpt = (gi_t)qsym("_ZNK5QFont9pointSizeEv"); }
        struct QF { void* d; }; struct QF f; f.d = *(void**)qf;
        lg("FLOG app.setFont cls=%s px=%d pt=%d\n", cls ? cls : "(null)", fpx ? fpx(&f) : -1, fpt ? fpt(&f) : -1);
    }
    if(real) real(qf, cls);
}
extern "C" void _ZN5QFontC1ERK7QStringiib(void* self, const void* fam, int pt, int weight, bool italic){
    static void (*real)(void*, const void*, int, int, bool) = 0;
    if(!real) real = (void(*)(void*, const void*, int, int, bool))dlsym(RTLD_NEXT, "_ZN5QFontC1ERK7QStringiib");
    if(real){
        /* 先按原样构造，再量一下最终 pixelSize（Qt 会用屏幕 DPI 从 pt 换算） */
        real(self, fam, pt, weight, italic);
        if(flog_on()){
            typedef int (*gi_t)(void*);
            gi_t fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv");
            Dl_info di; const char* fn = "?"; unsigned long off = 0;
            void* ra = __builtin_return_address(0);
            if(dladdr(ra, &di) && di.dli_fname){ fn = di.dli_fname; off = (unsigned long)ra - (unsigned long)di.dli_fbase; }
            lg("FLOG font.ctor pt=%d -> px=%d %s+0x%lx\n", pt, fpx ? fpx(self) : -1, fn, off);
        }
    }
}
extern "C" void _ZN5QFontC2ERK7QStringiib(void* self, const void* fam, int pt, int weight, bool italic){
    static void (*real)(void*, const void*, int, int, bool) = 0;
    if(!real) real = (void(*)(void*, const void*, int, int, bool))dlsym(RTLD_NEXT, "_ZN5QFontC2ERK7QStringiib");
    if(real){
        real(self, fam, pt, weight, italic);
        if(flog_on()){
            typedef int (*gi_t)(void*);
            gi_t fpx = (gi_t)qsym("_ZNK5QFont9pixelSizeEv");
            lg("FLOG font.ctor2 pt=%d -> px=%d\n", pt, fpx ? fpx(self) : -1);
        }
    }
}
/* GUI 线程：把顶层弹窗控件的类名/几何/可见性，以及里面 QLabel 的文本都打出来 */
static void gui_dlg_show(int idx){
    typedef void (*tlw_t)(void*);
    tlw_t tlw = (tlw_t)qsym("_ZN12QApplication15topLevelWidgetsEv");
    if(!tlw){ lg("dlgshow: no topLevelWidgets\n"); return; }
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    tlw(ql);
    void* d = *(void**)ql;
    if(!d){ lg("dlgshow: empty\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    lg("dlgshow idx=%d n=%d\n", idx, n);
    if(idx < 0 || idx >= n || idx > 32 || !arr[idx]){ lg("dlgshow: index out of range\n"); return; }
    void* w = arr[idx];
    const char* c = class_of(w);
    typedef void (*v_t)(void*);
    typedef int (*i_t)(void*);
    i_t fx = (i_t)qsym("_ZNK7QWidget1xEv"), fy = (i_t)qsym("_ZNK7QWidget1yEv");
    i_t fv = (i_t)qsym("_ZNK7QWidget9isVisibleEv");
    v_t fshow = (v_t)qsym("_ZN7QWidget4showEv");
    v_t fraise = (v_t)qsym("_ZN7QWidget5raiseEv");
    lg("dlgshow target[%d]=%p class=%s before vis=%d pos=%d,%d\n", idx, w, c ? c : "?",
       fv ? fv(w) : -1, fx ? fx(w) : -999, fy ? fy(w) : -999);
    if(fshow) fshow(w);
    if(fraise) fraise(w);
    lg("dlgshow after show/raise vis=%d pos=%d,%d\n",
       fv ? fv(w) : -1, fx ? fx(w) : -999, fy ? fy(w) : -999);
}

static void tree_dump2(void* o, int depth){
    if(!o || depth > 6) return;
    const char* c = class_of(o);
    typedef int (*i_t)(void*);
    i_t fv = (i_t)qsym("_ZNK7QWidget9isVisibleEv");
    i_t fx = (i_t)qsym("_ZNK7QWidget1xEv"), fy = (i_t)qsym("_ZNK7QWidget1yEv");
    char tb[160]; tb[0] = 0;
    if(c && strcmp(c, "QLabel") == 0){
        typedef void (*text_t)(void*, void*);
        text_t ftx = (text_t)qsym("_ZNK6QLabel4textEv");
        if(ftx){ unsigned char qs2[16]; memset(qs2, 0, sizeof qs2); ftx(qs2, o); qstr_utf8(qs2, tb, sizeof tb); }
    }
    lg("%*s%s %p vis=%d pos=%d,%d '%s'\n", depth * 2, "", c ? c : "?", o,
       fv ? fv(o) : -1, fx ? fx(o) : -999, fy ? fy(o) : -999, tb);
    void* d_ptr = *(void**)((char*)o + 4);   /* Qt5 QObject d_ptr 在 vptr 后 4 字节 */
    if(!d_ptr) return;
    void* d = *(void**)((char*)d_ptr + 12);  /* QObjectPrivate::children QList */
    if(!d) return;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    if(n < 0 || n > 2000) return;
    void** arr = qarr(d);
    for(int i = 0; i < n; i++) tree_dump2(arr[i], depth + 1);
}

static void gui_power_keepalive(void){
    /* 这个 Zeehomb 定制包的“实时功率数字”是一个独立顶层 QWidget（位置约 742,80），
     * 固件只创建不 show，导致主界面看不到功率数字。这里在骑行页绘制时兜底 show+raise；
     * 写在 QGraphicsView::paintEvent 里，只有主仪表视图在画（骑行页）才会执行。 */
    if(g_pow_auto_off) return;
    /* 必须在每一帧 paintEvent 都保证它可见：固件会周期性把它 hide 掉，限频会漏帧导致闪烁/抓不到。 */
    typedef void (*tlw_t)(void*);
    tlw_t tlw = (tlw_t)qsym("_ZN12QApplication15topLevelWidgetsEv");
    if(!tlw) return;
    typedef int (*i_t)(void*);
    i_t fx = (i_t)qsym("_ZNK7QWidget1xEv"), fy = (i_t)qsym("_ZNK7QWidget1yEv");
    i_t fv = (i_t)qsym("_ZNK7QWidget9isVisibleEv");
    typedef void (*v_t)(void*);
    v_t fshow = (v_t)qsym("_ZN7QWidget4showEv");
    v_t fraise = (v_t)qsym("_ZN7QWidget5raiseEv");
    if(!fx || !fy || !fv || !fshow) return;
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    tlw(ql);
    void* d = *(void**)ql;
    if(!d) return;
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    if(n < 0 || n > 32) return;
    void** arr = qarr(d);
    for(int i = 0; i < n; i++){
        void* w = arr[i];
        if(!w) continue;
        const char* c = class_of(w);
        if(!c || strcmp(c, "QWidget") != 0) continue;
        int x = fx(w), y = fy(w);
        /* 只认右侧功率数字层：独立 QWidget，x 在右半屏、y 在上半屏，避开主界面 QWidget(0,0) */
        if(x < 600 || x > 1000 || y < 0 || y > 300) continue;
        if(fv(w)) continue;
        fshow(w);
        if(fraise) fraise(w);
        if(!g_pow_shown_once){
            g_pow_shown_once = 1;
            lg("powkeep: show power widget %p pos=%d,%d\n", w, x, y);
        }
    }
}

static void gui_dlg_tree(int idx){
    (void)idx;
    typedef void (*tlw_t)(void*);
    tlw_t tlw = (tlw_t)qsym("_ZN12QApplication15topLevelWidgetsEv");
    if(!tlw){ lg("dlgtree: no topLevelWidgets\n"); return; }
    typedef int (*i_t)(void*);
    i_t fx = (i_t)qsym("_ZNK7QWidget1xEv"), fy = (i_t)qsym("_ZNK7QWidget1yEv");
    typedef void (*v_t)(void*);
    v_t dump = (v_t)qsym("_ZN7QObject14dumpObjectTreeEv");
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    tlw(ql);
    void* d = *(void**)ql;
    if(!d){ lg("dlgtree: empty\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    lg("dlgtree n=%d\n", n);
    for(int i = 0; i < n && i < 32; i++){
        void* w = arr[i];
        if(!w) continue;
        const char* c = class_of(w);
        int x = fx ? fx(w) : -999, y = fy ? fy(w) : -999;
        if(c && strcmp(c, "QWidget") == 0 && x == 742){
            lg("dlgtree target[%d]=%p pos=%d,%d dump=%p\n", i, w, x, y, (void*)dump);
            if(dump) dump(w);
        }
    }
    lg("dlgtree: done\n");
}

static void gui_dlg_dump(void){
    typedef void (*tlw_t)(void*);
    tlw_t tlw = (tlw_t)qsym("_ZN12QApplication15topLevelWidgetsEv");
    if(!tlw){ lg("DLG no topLevelWidgets\n"); return; }
    typedef int (*i_t)(void*);
    i_t fx = (i_t)qsym("_ZNK7QWidget1xEv"), fy = (i_t)qsym("_ZNK7QWidget1yEv");
    i_t fw = (i_t)qsym("_ZNK7QWidget5widthEv"), fh = (i_t)qsym("_ZNK7QWidget6heightEv");
    i_t fv = (i_t)qsym("_ZNK7QWidget9isVisibleEv");
    unsigned char ql[16]; memset(ql, 0, sizeof ql);
    tlw(ql);
    void* d = *(void**)ql;
    if(!d){ lg("DLG empty\n"); return; }
    struct QListD* ld = (struct QListD*)d;
    int n = ld->end - ld->begin;
    void** arr = qarr(d);
    lg("DLG n=%d\n", n);
    for(int i = 0; i < n && i < 16; i++){
        void* w = arr[i];
        if(!w) continue;
        const char* c = class_of(w);
        lg("DLG[%d] %s %p vis=%d geo=%d,%d %dx%d\n", i, c ? c : "?", w,
           fv ? fv(w) : -1, fx ? fx(w) : -1, fy ? fy(w) : -1, fw ? fw(w) : -1, fh ? fh(w) : -1);
        if(c && strcmp(c, "QLabel") == 0){
            /* 顶层 QLabel 就是弹窗正文：把它当前的字体点值/像素值和文本都打出来 */
            typedef void* (*font_t)(void*);
            typedef int (*sz_t)(void*);
            typedef void (*text_t)(void*, void*);
            font_t ff = (font_t)qsym("_ZNK7QWidget4fontEv");
            sz_t fp = (sz_t)qsym("_ZNK5QFont9pointSizeEv");
            sz_t fpx = (sz_t)qsym("_ZNK5QFont9pixelSizeEv");
            text_t ftx = (text_t)qsym("_ZNK6QLabel4textEv");
            void* qf = ff ? ff(w) : 0;
            char tb[200]; tb[0] = 0;
            if(ftx){ unsigned char qs2[16]; memset(qs2, 0, sizeof qs2); ftx(qs2, w); qstr_utf8(qs2, tb, sizeof tb); }
            lg("  LBL %p pt=%d px=%d font=%p '%s'\n", w,
               (qf && fp) ? fp(qf) : -1, (qf && fpx) ? fpx(qf) : -1, qf, tb);
        }
        /* 往下两层找 QLabel，把文本打出来 */
        void* dp = *(void**)w;
        if(!dp) continue;
        void* cd2 = *(void**)((char*)dp + 12);
        if(!cd2) continue;
        struct QListD* l2 = (struct QListD*)cd2;
        int n2 = l2->end - l2->begin;
        if(n2 < 0 || n2 > 200) continue;
        void** a2 = qarr(cd2);
        typedef void (*text_t)(void*, void*);
        text_t ftx = (text_t)qsym("_ZNK6QLabel4textEv");
        for(int j = 0; j < n2; j++){
            void* ch = a2[j];
            if(!ch) continue;
            const char* cc = class_of(ch);
            if(!cc) continue;
            if(strcmp(cc, "QLabel") == 0 && ftx){
                unsigned char qs2[16]; memset(qs2, 0, sizeof qs2);
                ftx(qs2, ch);
                char tb[256];
                qstr_utf8(qs2, tb, sizeof tb);
                /* 顺带把字号读出来：点值字号被 DPI 放大是这套环境里弹窗文字撑爆卡片的常见原因 */
                int pt = -1, px = -1;
                {
                    typedef void (*font_t)(void*, void*);
                    typedef int (*sz_t)(void*);
                    font_t ff = (font_t)qsym("_ZNK7QWidget4fontEv");
                    sz_t fp = (sz_t)qsym("_ZNK5QFont9pointSizeEv");
                    sz_t fpx = (sz_t)qsym("_ZNK5QFont9pixelSizeEv");
                    if(ff){
                        unsigned char qf[16]; memset(qf, 0, sizeof qf);
                        ff(qf, ch);
                        if(fp) pt = fp(qf);
                        if(fpx) px = fpx(qf);
                    }
                }
                lg("DLG[%d].lbl[%d] %p vis=%d pt=%d px=%d '%s'\n", i, j, ch, fv ? fv(ch) : -1, pt, px, tb);
            } else {
                lg("DLG[%d].kid[%d] %s %p\n", i, j, cc, ch);
            }
        }
    }
}
static void gui_scene_dump(void* view){
    typedef void* (*scene_t)(void*);
    scene_t fscene = (scene_t)qsym("_ZNK13QGraphicsView5sceneEv");
    if(!fscene){ lg("SITEM no scene()\n"); return; }
    void* sc = fscene(view);
    if(!sc){ lg("SITEM no scene\n"); return; }
    typedef void (*items_t)(void*, void*, int);
    items_t fitems = (items_t)qsym("_ZNK14QGraphicsScene5itemsEN2Qt8SortOrderE");
    if(!fitems){ lg("SITEM no items()\n"); return; }
    unsigned long ql[4] = {0, 0, 0, 0};
    fitems(ql, sc, 0);                 /* sret：QList<QGraphicsItem*> 由 r0 指向 */
    void* d = (void*)ql[0];
    if(!d){ lg("SITEM empty list\n"); return; }
    int begin = 0, end = 0;
    if(!ae5_safe_read((char*)d + 8, 4, &begin)) return;
    if(!ae5_safe_read((char*)d + 12, 4, &end)) return;
    lg("SITEM scene=%p n=%d vtable=%p\n", sc, end - begin, g_text_vtable);
    int i = 0;
    for(i = begin; i < end && i - begin < 120; i++){
        void* it = 0;
        if(!ae5_safe_read((char*)d + 16 + (unsigned)i * 4, 4, &it) || !it) continue;
        void* vt = 0;
        if(!ae5_safe_read(it, 4, &vt)) continue;
        if(vt != g_text_vtable) continue;
        struct PST { float x, y; }; 
        typedef struct PST (*pos_t4)(void*);
        typedef int (*vis_t4)(void*);
        typedef void (*tp_t4)(void*, const void*);
        typedef void (*dtr_t4)(void*);
        pos_t4 fp = (pos_t4)qsym("_ZNK13QGraphicsItem3posEv");
        vis_t4 fv = (vis_t4)qsym("_ZNK13QGraphicsItem9isVisibleEv");
        if(!fv) fv = (vis_t4)qsym("_ZN13QGraphicsItem9isVisibleEv");
        tp_t4 ftp = (tp_t4)qsym("_ZNK17QGraphicsTextItem11toPlainTextEv");
        char txt[64]; txt[0] = 0;
        if(ftp){
            unsigned long qb[4] = {0, 0, 0, 0};
            ftp(qb, it);
            qs_ascii(qb, txt, sizeof txt - 1);
            dtr_t4 fd = (dtr_t4)qsym("_ZN7QStringD1Ev");
            if(fd) fd(qb);
        }
        struct PST p; p.x = p.y = 0;
        if(fp) p = fp((char*)it + 8);
        lg("SITEM self=%p vis=%d pos=%.0f,%.0f txt='%s'\n", it, fv ? fv((char*)it + 8) : -1, p.x, p.y, txt);
    }
}

/* ---------- QPainter::drawText：卡片上的数字/字母若是自绘，会从这里过 ---------- */
extern "C" void _ZN8QPainter8drawTextERK6QRectFiRK7QStringP5QRect(void* self, const void* rc, int flags, const void* qs, void* br){
    static void (*real)(void*, const void*, int, const void*, void*) = 0;
    if(!real) real = (void(*)(void*, const void*, int, const void*, void*))dlsym(RTLD_NEXT, "_ZN8QPainter8drawTextERK6QRectFiRK7QStringP5QRect");
    char t[32]; qs_ascii(qs, t, sizeof t - 1);
    if(t[0]){
        static int n = 0;
        if(n < 200){
            n++;
            void* ra = __builtin_return_address(0); Dl_info di;
            if(dladdr(ra, &di) && di.dli_fname)
                lg("DTXT-R '%.12s' caller=%s+0x%lx\n", t, di.dli_fname, (unsigned long)((char*)ra - (char*)di.dli_fbase));
            else lg("DTXT-R '%.12s' caller=?\n", t);
        }
    }
    if(real) real(self, rc, flags, qs, br);
}

/* ---------- 直接接管 BaseTheme::updateViewSpeed(int)：它把车速写进 this+0xB4 的文本项 ----------
   固件每次刷新车速都会覆盖这个图元；倒挡态下我们在它写完之后立刻改回 'R'，
   这样就不会再出现"R 和 0 来回闪"的竞态。 */
/* 倒挡规则：真车只在车速为 0 时能进倒挡，有速度就保持不住。
   v 是固件自己这一拍要显示的车速（0.1km/h 已经过换算，就是屏上的数）。 */
static void rev_gate_and_paint(void* self, int v, const char* tag){
    g_last_speed = v;
    if(g_rev_state && v != 0){
        g_rev_state = 0;
        g_rev_show = 0;            /* 让固件把卡片换回普通速度卡 */
        lg("REV 脱落[%s] v=%d（车速不为 0 进不了/保不住倒挡）\n", tag, v);
    }
    if(g_rsub_on && !g_rev_state && v == 0){
        g_rev_state = 1;
        g_rev_show = 3;            /* 3 = 固件自己的倒挡卡（大 R + 小车速 + km/h） */
        lg("REV 进入[%s] v=0 -> 倒挡态\n", tag);
    }
    if(!g_rsub_on && g_rev_state){
        g_rev_state = 0;
        g_rev_show = 0;
        lg("REV 释放[%s] -> 退出倒挡\n", tag);
    }
    /* 具体画卡交给 GUI 线程（INFOobj_show 必须走 GUI 线程），这里只置请求 */
}
/* 在 GUI 线程里让固件自己渲染倒挡卡 / 普通速度卡 */
static void rev_apply_show(void* self){
    if(g_rev_show < 0) return;
    int want = g_rev_show; g_rev_show = -1;
    void* t = self ? self : theme_instance();
    void* fn = qsym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
    if(!fn) fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
    if(!t || !fn){ lg("REV show=%d: no theme/fn (%p/%p)\n", want, t, fn); g_rev_show = want; return; }
    ((void(*)(void*, int))fn)(t, want);
    int prev = g_rev_shown; g_rev_shown = want;
    if(want != prev || want == 3) lg("REV show=%d theme=%p -> 固件画卡\n", want, t);
    if(want == 0 && prev == 3){   /* 恢复普通卡后把车速数字重新画一遍 */
        void* us = act_sym("_ZN9BaseTheme15updateViewSpeedEi");
        if(us) ((void(*)(void*, int))us)(t, g_last_speed);
    }
}
extern "C" void _ZN9BaseTheme15updateViewSpeedEi(void* self, int v){
    static void (*real)(void*, int) = 0;
    if(!real){
        real = (void(*)(void*, int))act_sym("_ZN9BaseTheme15updateViewSpeedEi");
        if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN9BaseTheme15updateViewSpeedEi");
    }
    if(real) real(self, v);
    rev_gate_and_paint(self, v, "Base");
}
/* DashTheme04 有自己的 updateViewSpeed 覆盖，屏上那张卡很可能走的是这条 */
extern "C" void _ZN11DashTheme0415updateViewSpeedEi(void* self, int v){
    static void (*real)(void*, int) = 0;
    if(!real){
        real = (void(*)(void*, int))act_sym("_ZN11DashTheme0415updateViewSpeedEi");
        if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN11DashTheme0415updateViewSpeedEi");
        lg("SPD Dash04 real=%p\n", (void*)real);
    }
    if(real) real(self, v);
    { static int lastv = -99999;
      if(v != lastv){ lastv = v; lg("SPD04 chg v=%d self=%p\n", v, self); } }
    rev_gate_and_paint(self, v, "D04");
}

static int g_paint_n = 0;
static void gui_item_probe(void* it, const char* tag);
extern "C" void _ZN13QGraphicsView10paintEventEP11QPaintEvent(void* self, void* ev){
    static void (*real)(void*, void*) = 0;
    if(!real) real = (void(*)(void*, void*))dlsym(RTLD_NEXT, "_ZN13QGraphicsView10paintEventEP11QPaintEvent");
    if(self) g_paint_widget = self;
    if(g_rev_req >= 0 || g_hslot_req || g_info_req >= 0 || g_revtest_req >= 0 || g_info4_req >= 0 || g_slot4_req || g_show4_req || g_rlet4_req || g_t4set_req || g_vgx_req >= 0 || g_ec_req || g_ota_req || g_otaprog_req >= 0 || g_ota_top > 0) gui_pending_qt();
    if((g_rletter_req || g_rletter_hide) && !g_rletter_use_last) gui_pending_rletter();
    if(g_rvis_on) gui_rvis_assert();
    if(g_sitems_req){ g_sitems_req = 0; gui_scene_dump(self); }
    if(g_dlg_req){ g_dlg_req = 0; gui_dlg_dump(); }
    if(g_dlg_show_idx >= 0){ int _di = g_dlg_show_idx; g_dlg_show_idx = -1; gui_dlg_show(_di); }
    if(g_dlg_tree_idx >= 0){ int _ti = g_dlg_tree_idx; g_dlg_tree_idx = -1; gui_dlg_tree(_ti); }
    gui_power_keepalive();
    if(g_repall_req){   /* 弹窗关掉后残留的半透明像素：整窗 update 一次把它盖掉 */
        g_repall_req = 0;
        typedef void (*u_t)(void*);
        u_t fu = (u_t)qsym("_ZN7QWidget6updateEv");
        if(fu){ fu(self); lg("REPALL view update=%p\n", self); }
    }
    if(++g_paint_n == 200) lg("paint hook alive n=%d\n", g_paint_n);
    /* 倒挡：进/出都由固件自己 INFOobj_show 画卡（3=倒挡卡，0=普通速度卡）。
       固件自己的 updateViewSpeed / updateViewGear 会把卡片重排回普通布局，
       所以按住期间每帧重新让固件画一次倒挡卡；松开后画一次普通卡即可。 */
    if(g_rev_state) g_rev_show = 3;
    else if(g_rev_shown == 3) g_rev_show = 0;
    if(g_rev_show >= 0) rev_apply_show(0);
    /* 注意：别在 paintEvent 里去读 theme+0xB4 那个图元（pos/toPlainText 会崩在
       QGraphicsItem::pos，已实测 SIG 11），要看文本只能在 updateViewSpeed 钩子里读。 */
    if(g_rev_redraw){   /* 松开 BACK：让固件自己的 updateViewSpeed 把车速数字写回去 */
        g_rev_redraw = 0;
        void* t = theme_instance();
        void* fn = act_sym("_ZN9BaseTheme15updateViewSpeedEi");
        if(t && fn){ lg("REV redraw v=%d theme=%p\n", g_last_speed, t); ((void(*)(void*, int))fn)(t, g_last_speed); }
        else lg("REV redraw: no theme/fn theme=%p fn=%p\n", t, fn);
    }
    if(real) real(self, ev);
}
/* GUI 线程里可以安全读图元状态了：打印待写图元的文本/可见/层级/坐标 */
static void gui_item_probe(void* it, const char* tag){
    typedef void (*tp_t)(void*, void*);
    typedef int (*vis_t)(void*);
    typedef float (*z_t)(void*);
    typedef void (*pos_t)(void*, void*);
    tp_t f_tp = (tp_t)qsym("_ZNK17QGraphicsTextItem11toPlainTextEv");
    vis_t f_vis = (vis_t)qsym("_ZNK13QGraphicsItem9isVisibleEv");
    z_t f_z = (z_t)qsym("_ZNK13QGraphicsItem6zValueEv");
    pos_t f_pos = (pos_t)qsym("_ZNK13QGraphicsItem3posEv");
    char txt[40]; txt[0] = 0;
    if(f_tp){
        unsigned char qs[16]; memset(qs, 0, sizeof qs);
        f_tp(qs, it);
        unsigned long d = *(unsigned long*)qs;
        if(d && !(d & 3)){
            int size = 0, off = 0;
            if(ae5_safe_read((void*)(d + 4), 4, &size) && size > 0 && size < 20 && ae5_safe_read((void*)(d + 12), 4, &off)){
                int k = 0;
                for(int i = 0; i < size && k < 32; i++){
                    unsigned short u = 0;
                    if(!ae5_safe_read((void*)(d + 16 + (unsigned)off + i * 2), 2, &u)) break;
                    txt[k++] = (u >= 32 && u < 127) ? (char)u : '?';
                }
                txt[k] = 0;
            }
        }
    }
    int vis = f_vis ? f_vis(it) : -1;
    float z = f_z ? f_z(it) : -999.0f;
    double px = -999, py = -999;
    if(f_pos){ double p[2] = {0, 0}; f_pos(p, it); px = p[0]; py = p[1]; }
    lg("ITEM %s %p txt='%s' vis=%d z=%.1f pos=%.0f,%.0f\n", tag, it, txt, vis, z, px, py);
}
static void gui_item_probe2(void* it, const char* tag){
    typedef int (*vis_t)(void*);
    typedef float (*z_t)(void*);
    vis_t f_vis = (vis_t)qsym("_ZNK13QGraphicsItem9isVisibleEv");
    z_t f_z = (z_t)qsym("_ZNK13QGraphicsItem6zValueEv");
    lg("PROBE %s %p vis_fn=%p z_fn=%p\n", tag, it, (void*)f_vis, (void*)f_z);
    if(f_vis){ int v = f_vis(it); lg("PROBE %s vis=%d\n", tag, v); }
    if(f_z){ float z = f_z(it); lg("PROBE %s z=%d/1000\n", tag, (int)(z * 1000.0f)); }
}

static void ota_gui_apply_progress(void){
    int v = g_otaprog_req;
    if(v < 0) return;
    g_otaprog_req = -1;
    if(v > 100) v = 100;
    void* uw = find_widget_class("Upgrade");
    if(!uw){
        uw = find_widget_class("SystemUpgrade");
        lg("otaprog(gui): no Upgrade widget (fallback SystemUpgrade=%p)\n", uw);
        if(!uw) return;
    }
    void* fn = act_sym("_ZN7Upgrade15upgradeProgressEi");
    if(!fn) fn = qsym("_ZN7Upgrade15upgradeProgressEi");
    if(!fn){ lg("otaprog(gui): no upgradeProgress sym\n"); return; }
    *(int*)((char*)uw + 0xa0) = 1;   /* 固件里 Upgrade::paintEvent 看到 1 就画「升级中」页 */
    lg("otaprog(gui): Upgrade=%p set %d\n", uw, v);
    ((void(*)(void*, int))fn)(uw, v);
}

static void gui_pending_qt(void){
    if(g_ota_req){
        int v = g_ota_req;
        void* t = theme_instance();
        void* fn = act_sym("_ZN11DashTheme0121slot_startPhoneAppOtaEi");
        if(!fn) fn = qsym("_ZN11DashTheme0121slot_startPhoneAppOtaEi");
        if(t && fn){
            g_ota_req = 0;
            lg("otashow(gui): theme=%p fn=%p v=%d\n", t, fn, v);
            ((void(*)(void*, int))fn)(t, v);
            void* uw = find_widget_class("Upgrade");
            if(!uw) uw = find_widget_class("SystemUpgrade");
            lg("otashow(gui): after call Upgrade=%p\n", uw);
            if(uw){
                void* sf = qsym("_ZN7QWidget4showEv");
                if(sf) ((void(*)(void*))sf)(uw);
                g_ota_top = 30;
            } else {
                g_ota_req = v;   /* 仪表界面还没建好，下个重绘再试 */
            }
        } else {
            lg("otashow(gui): theme/fn not ready (%p/%p)，下次重试\n", t, fn);
        }
    }
    ota_gui_apply_progress();
    if(g_ota_top > 0){
        /* 后续几帧持续把 Upgrade 置顶，盖住仪表外框/状态栏等兄弟控件 */
        void* uw = find_widget_class("Upgrade");
        if(!uw) uw = find_widget_class("SystemUpgrade");
        if(uw){
            void* rf = qsym("_ZN7QWidget5raiseEv");
            if(rf) ((void(*)(void*))rf)(uw);
        }
        g_ota_top--;
    }
    if(g_rev_req >= 0){
        int v = g_rev_req; g_rev_req = -1;
        void* t = theme_instance();
        if(t){
            void* fn = act_sym("_ZN11DashTheme0419updateReverseAssistEi");
            if(!fn) fn = qsym("_ZN11DashTheme0419updateReverseAssistEi");
            if(fn){ lg("rev(gui) call %d theme=%p fn=%p info2b4=%d\n", v, t, fn, g_force_gear); ((void(*)(void*, int))fn)(t, v); }
            else lg("rev(gui): no symbol\n");
        } else lg("rev(gui): no theme\n");
    }
    if(g_revtest_req >= 0){
        int v = g_revtest_req; g_revtest_req = -1;
        void* t = theme_instance();
        void* fn = qsym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        if(!fn) fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        int b4a = 0, c4a = 0, b4b = 0, c4b = 0;
        if(t){ ae5_safe_read((char*)t + 0xb4, 4, &b4a); ae5_safe_read((char*)t + 0xc4, 4, &c4a); }
        lg("REVTEST t=%p fn=%p gear=%d before: b4=%p c4=%p\n", t, fn, v, (void*)b4a, (void*)c4a);
        if(t && fn){
            ((void(*)(void*, int))fn)(t, v);
            ae5_safe_read((char*)t + 0xb4, 4, &b4b);
            ae5_safe_read((char*)t + 0xc4, 4, &c4b);
            lg("REVTEST after: b4=%p c4=%p (b4 same=%d c4 same=%d)\n",
               (void*)b4b, (void*)c4b, b4a == b4b, c4a == c4b);
        }
    }
    if(g_info_req >= 0){
        int v = g_info_req; g_info_req = -1;
        void* t = theme_instance();
        void* fn = qsym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        if(!fn) fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        if(t && fn){
            int g584 = -1; ae5_safe_read((char*)t + 0x584, 4, &g584);
            lg("info(gui) call gear=%d theme=%p fn=%p theme[0x584]=%d\n", v, t, fn, g584);
            ((void(*)(void*, int))fn)(t, v);
            void* it = 0;
            if(ae5_safe_read((char*)t + 0xc4, 4, &it) && it) gui_item_probe(it, "info-after");
        } else lg("info(gui): no theme/fn (%p/%p)\n", t, fn);
    }
    if(g_info4_req >= 0){
        int v = g_info4_req; g_info4_req = -1;
        void* w = find_dash_widget();
        void* g4 = act_sym("_ZN11DashTheme0411getInstanceEP7QWidget");
        if(!g4) g4 = qsym("_ZN11DashTheme0411getInstanceEP7QWidget");
        void* t4 = (w && g4) ? ((void*(*)(void*))g4)(w) : 0;
        void* fn = qsym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        if(!fn) fn = act_sym("_ZN13platformtheme12INFOobj_showE12DashGearInfo");
        if(t4 && fn){
            int g584 = -1, it = 0;
            ae5_safe_read((char*)t4 + 0x584, 4, &g584);
            ae5_safe_read((char*)t4 + 0xc4, 4, &it);
            lg("info4(gui) call gear=%d t4=%p fn=%p t4[0x584]=%d t4[0xc4]=%p\n", v, t4, fn, g584, (void*)it);
            ((void(*)(void*, int))fn)(t4, v);
            lg("info4(gui) returned ok\n");
            ae5_safe_read((char*)t4 + 0xc4, 4, &it);
            if(it) gui_item_probe((void*)((char*)it + 8), "info4-after");
        } else lg("info4(gui): no w/g4/t4/fn (%p %p %p %p)\n", w, g4, t4, fn);
    }
    if(g_ec_req){
        g_ec_req = 0;
        typedef void (*self_t)(void*);
        self_t selfn = (self_t)act_sym("_ZN14spappframework15ActivityManager4selfEv");
        if(!selfn) selfn = (self_t)dlsym(RTLD_DEFAULT, "_ZN14spappframework15ActivityManager4selfEv");
        if(selfn){
            void* out[2] = {0, 0};
            selfn(out);
            void* obj = out[0];
            if(obj){
                typedef void (*qs_t)(void*, const char*);
                qs_t qc = (qs_t)qsym("_ZN7QStringC1EPKc");
                void* qd = qsym("_ZN7QStringD1Ev");
                unsigned char qs[16]; memset(qs, 0, sizeof qs);
                if(qc) qc(qs, "cfeasyconnect");
                typedef int (*chk_t)(void*, void*);
                chk_t chk = (chk_t)act_sym("_ZN14spappframework19ActivityManagerImpl18checkActivityExistERK7QString");
                int ex = chk ? chk((void*)((char*)obj - 8), qs) : 1;
                if(ex){
                    void** vt = *(void***)obj;
                    void* fn = vt ? vt[2] : 0;
                    if(fn && qc){
                        ((void(*)(void*, void*, int))fn)(obj, qs, 0);
                        lg("ECSTART startActivity(cfeasyconnect) called pid=%d\n", (int)syscall(__NR_getpid));
                        g_ec_active = 1;
                        ecstate_write(1);
                    }
                    g_ec_pending = 0;
                } else {
                    if(!g_ec_pending) lg("ECSTART cfeasyconnect not loaded yet, will retry\n");
                    g_ec_pending = 1;
                    g_ec_last_try = fb_now_ms();
                }
                if(qd) ((void(*)(void*))qd)(qs);
            }
        }
    }
    if(g_vgx_req >= 0){
        int v = g_vgx_req; g_vgx_req = -1;
        void* t = theme_instance();
        void* fn = act_sym("_ZN13platformtheme14updateViewGearEi");
        if(!fn) fn = qsym("_ZN13platformtheme14updateViewGearEi");
        int it = 0, g584 = -1;
        if(t){ ae5_safe_read((char*)t + 0xc4, 4, &it); ae5_safe_read((char*)t + 0x584, 4, &g584); }
        lg("vgx fn=%p theme=%p [0xc4]=%p [0x584]=%d v=%d\n", fn, t, (void*)it, g584, v);
        if(t && fn){ ((void(*)(void*, int))fn)(t, v); lg("vgx done\n"); }
    }
    if((g_slot4_req || g_show4_req || g_rlet4_req || g_t4set_req)){
        int do_slot = g_slot4_req, do_show = g_show4_req;
        g_slot4_req = g_show4_req = 0;
        void* w = find_dash_widget();
        void* g4 = act_sym("_ZN11DashTheme0411getInstanceEP7QWidget");
        if(!g4) g4 = qsym("_ZN11DashTheme0411getInstanceEP7QWidget");
        void* t4 = (w && g4) ? ((void*(*)(void*))g4)(w) : 0;
        if(!t4){ lg("t4: no instance (%p %p)\n", w, g4); }
        else {
            int it0 = 0; ae5_safe_read((char*)t4 + 0xc4, 4, &it0);
            lg("t4=%p [0xc4]=%p slot=%d show=%d set=%d\n", t4, (void*)it0, do_slot, do_show, g_t4set_req);
            if(g_t4set_req){
                g_t4set_req = 0;
                int before = 0; ae5_safe_read((char*)t4 + g_t4set_off, 4, &before);
                *(int*)((char*)t4 + g_t4set_off) = g_t4set_val;
                int after = 0; ae5_safe_read((char*)t4 + g_t4set_off, 4, &after);
                lg("t4set [+0x%x] %d -> %d\n", g_t4set_off, before, after);
            }
            if(do_show){
                void* f = act_sym("_ZN9BaseTheme12showViewGearEv");
                if(!f) f = qsym("_ZN9BaseTheme12showViewGearEv");
                if(f){ lg("show4 call %p\n", f); ((void(*)(void*))f)(t4); lg("show4 done\n"); }
                else lg("show4: no sym\n");
            }
            if(do_slot){
                void* f = act_sym("_ZN11DashTheme0419slot_updateViewGearEv");
                if(!f) f = qsym("_ZN11DashTheme0419slot_updateViewGearEv");
                if(f){ lg("slot4 call %p\n", f); ((void(*)(void*))f)(t4); lg("slot4 done\n"); }
                else lg("slot4: no sym\n");
            }
            if(g_rlet4_req){
                char ch = (char)g_rlet4_req; g_rlet4_req = 0;
                int itx = 0; ae5_safe_read((char*)t4 + 0xc4, 4, &itx);
                typedef void (*settxt_t)(void*, const void*);
                typedef void (*frm_t)(void*, const char*, int);
                settxt_t f_settxt = (settxt_t)qsym("_ZN17QGraphicsTextItem12setPlainTextERK7QString");
                frm_t f_utf8 = (frm_t)qsym("_ZN7QString8fromUtf8EPKci");
                if(itx && f_settxt && f_utf8){
                    char s[2]; s[0] = ch; s[1] = 0;
                    unsigned char qs[16]; memset(qs, 0, sizeof qs);
                    f_utf8(qs, s, 1);
                    f_settxt((void*)itx, qs);
                    lg("rlet4: %p <- '%s'\n", (void*)itx, s);
                } else lg("rlet4: no item/fn (%p %p %p)\n", (void*)itx, f_settxt, f_utf8);
            }
            int it2 = 0; ae5_safe_read((char*)t4 + 0xc4, 4, &it2);
            if(it2) gui_item_probe((void*)((char*)it2 + 8), "t4-after");
        }
    }
    if(g_hslot_req){
        g_hslot_req = 0;
        void* t = theme_instance();
        if(t){
            void* fn = act_sym("_ZN11DashTheme0419slot_updateViewGearEv");
            if(!fn) fn = qsym("_ZN11DashTheme0419slot_updateViewGearEv");
            if(fn){ lg("hslot(gui) call theme=%p fn=%p h5=%d\n", t, fn, g_force_h);
                lg("geom 0x7c=%p 0xb4=%p 0xbc=%p 0xc4=%p 0xd4=%p 0x1e0=%p\n",
                   *(void**)((char*)t + 0x7c), *(void**)((char*)t + 0xb4), *(void**)((char*)t + 0xbc),
                   *(void**)((char*)t + 0xc4), *(void**)((char*)t + 0xd4), *(void**)((char*)t + 0x1e0));
                ((void(*)(void*))fn)(t); }
            else lg("hslot(gui): no symbol\n");
        } else lg("hslot(gui): no theme\n");
    }
}
static void gui_item_pos(void* it, const char* tag){
    typedef void (*pos_t)(void*, void*);
    typedef void (*tp_t)(void*, void*);
    pos_t f_pos = (pos_t)qsym("_ZNK13QGraphicsItem3posEv");
    tp_t f_tp = (tp_t)qsym("_ZNK17QGraphicsTextItem11toPlainTextEv");
    lg("POS %s %p f_pos=%p f_tp=%p\n", tag, it, (void*)f_pos, (void*)f_tp);
    if(f_tp){
        unsigned char qs[16]; memset(qs, 0, sizeof qs);
        f_tp(qs, it);
        unsigned long d = *(unsigned long*)qs;
        char txt[40]; txt[0] = 0;
        if(d && !(d & 3)){
            int size = 0, off = 0, k = 0;
            if(ae5_safe_read((void*)(d + 4), 4, &size) && size > 0 && size < 20 && ae5_safe_read((void*)(d + 12), 4, &off)){
                for(int i = 0; i < size && k < 32; i++){
                    unsigned short u = 0;
                    if(!ae5_safe_read((void*)(d + 16 + (unsigned)off + i * 2), 2, &u)) break;
                    txt[k++] = (u >= 32 && u < 127) ? (char)u : '?';
                }
            }
            txt[k] = 0;
        }
        lg("POS %s txt='%s'\n", tag, txt);
    }
    if(f_pos){ double p[2] = {0, 0}; f_pos(p, it); lg("POS %s xy=%.0f,%.0f\n", tag, p[0], p[1]); }
}

/* ---------- 观察固件自己的倒挡相关信号（只记录，不改行为） ---------- */
extern "C" void _ZN12MCUCOMModule40MCUCOM_SIGNAL_USE_REVERSE_IN_READY_STATEEi(void* self, int v){
    static void (*real)(void*, int) = 0;
    if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN12MCUCOMModule40MCUCOM_SIGNAL_USE_REVERSE_IN_READY_STATEEi");
    lg("SIG use_reverse_in_ready=%d ra=%08lx\n", v, (unsigned long)__builtin_return_address(0));
    if(real) real(self, v);
}
extern "C" void _ZN12MCUCOMModule39MCUCOM_SIGNAL_LAMP_REVERSE_ASSIST_POWEREi(void* self, int v){
    static void (*real)(void*, int) = 0;
    if(!real) real = (void(*)(void*, int))dlsym(RTLD_NEXT, "_ZN12MCUCOMModule39MCUCOM_SIGNAL_LAMP_REVERSE_ASSIST_POWEREi");
    static int last = -12345;
    if(v != last){ last = v; lg("SIG lamp_reverse_assist_power=%d ra=%08lx\n", v, (unsigned long)__builtin_return_address(0)); }
    if(real) real(self, v);
}
