#define _GNU_SOURCE
#include <signal.h>
#include <setjmp.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/syscall.h>
#include <stdlib.h>

static int L=-1;
/* ==== 容错读：探测指针时若踩到未映射地址，直接长跳回来，不要带走进程 ==== */
static sigjmp_buf g_probe_jb;
static volatile sig_atomic_t g_probe_active = 0;
extern "C" int ae5_safe_read(void* addr, unsigned n, void* dst){
    if(sigsetjmp(g_probe_jb, 1) != 0) return 0;
    g_probe_active = 1;
    {
        unsigned char* s = (unsigned char*)addr;
        unsigned char* d = (unsigned char*)dst;
        for(unsigned i = 0; i < n; i++) d[i] = s[i];
    }
    g_probe_active = 0;
    return 1;
}
static int (*g_fr_lookup)(unsigned, unsigned*) = 0;
static unsigned long (*g_lyt_get)(void) = 0;
static int (*g_tid_get)(void) = 0;
static int (*g_mt_lookup)(unsigned, unsigned*) = 0;
static void logf_(const char* fmt, ...){
    if(L<0){
        /* tmp/ 是应用自己管理的目录，重启会被清空 —— 崩溃现场会跟着一起消失。
           用 AE5_LOGDIR 指到 tmp 外面（例如 /root/ae5/logs），restart 也留得住。 */
        const char* d = getenv("AE5_LOGDIR");
        char p[256];
        if(d && d[0]) snprintf(p, sizeof p, "%s/segv.log", d);
        else snprintf(p, sizeof p, "tmp/segv.log");
        L=(int)syscall(__NR_openat,AT_FDCWD,p,O_WRONLY|O_CREAT|O_APPEND,0644);
    }
    if(L<0) return;
    char b[512]; va_list ap; va_start(ap,fmt); int n=vsnprintf(b,sizeof b,fmt,ap); va_end(ap);
    if(n>0) syscall(__NR_write,L,b,n);
}
static void sym(void* pc, char* out, int n){
    Dl_info di; out[0]=0;
    if(pc && dladdr(pc,&di) && di.dli_sname) snprintf(out,n,"%s+%p",di.dli_sname,(void*)((char*)pc-(char*)di.dli_saddr));
}
static void handler(int sig, siginfo_t* si, void* uc_){
    if(g_probe_active){ g_probe_active = 0; siglongjmp(g_probe_jb, 1); }
    logf_("=== SIG %d ===\n", sig);
    if(si){
        unsigned* w=(unsigned*)si;
        logf_("siginfo:");
        for(int i=0;i<10;i++) logf_(" %08x", w[i]);
        logf_("\n");
    }
    unsigned* u=(unsigned*)uc_;
    {   unsigned pc=u[23], lr=u[22], sp=u[21];
        Dl_info d1,d2; char*n1="",*n2="",*f1="",*f2=""; void*b1=0,*b2=0;
        if(pc&&dladdr((void*)pc,&d1)){n1=(char*)d1.dli_sname;f1=(char*)d1.dli_fname;b1=d1.dli_fbase;}
        if(lr&&dladdr((void*)lr,&d2)){n2=(char*)d2.dli_sname;f2=(char*)d2.dli_fname;b2=d2.dli_fbase;}
        logf_("PC=%08x %s+%x in %s base=%x\n",pc,n1?n1:"?",n1?pc-(unsigned)b1:0,f1?f1:"?",(unsigned)b1);
        logf_("LR=%08x %s+%x in %s base=%x\n",lr,n2?n2:"?",n2?lr-(unsigned)b2:0,f2?f2:"?",(unsigned)b2);
        logf_("SP=%08x\n",sp);
        /* 原始栈字：不过滤。恢复 begin 需要知道 sret / 返回地址的真实偏移，
           只看"像代码指针"的字会漏掉关键项。 */
        {
            char b[400]; int o = 0;
            for(int i = 0; i < 40 && o < 380; i++)
                o += snprintf(b + o, sizeof(b) - o, "%08x ", ((unsigned*)sp)[i]);
            logf_("RAW %s\n", b);
        }
        for(int i=0;i<96;i++){
            unsigned v=((unsigned*)sp)[i];
            if(v<0x40000000u||v>0x50000000u) continue;
            Dl_info d; if(dladdr((void*)v,&d)&&d.dli_fname)
                logf_("  stk+%03x %08x %s+%x %s\n",i*4,v,d.dli_sname?d.dli_sname:"-",d.dli_sname?v-(unsigned)d.dli_fbase:0,d.dli_fname);
        }
    }
    /* ==== 精确恢复：begin(NULL) 当空迭代器返回 ====
       崩点固定是 PC=0x41b28a7c（docHandle 的 ldr r0,[r0,#4]）、LR=0x41b266ab（begin+0xd）。
       此时 begin 的序言 `push {r0,r1,r2,r4,r5,r6,r7,lr}` 已经把自己的栈帧建好：
         sp+0x00 = r0 = sret(iterator 缓冲区)
         sp+0x1c = 存下来的 lr = begin 的返回地址
       所以可以就地"假装 begin 正常返回了一个空 iterator"：
         sret 清 20 字节 -> SP 抬到调用者的 -> PC 设回调用者的返回地址 -> r0 = sret。
       完全不碰代码页，也不依赖 PLT（DSO 内部直接 bl 也拦得住）。 */
    if(sig == 11){
        unsigned pc0 = u[23], lr0 = u[22], sp0 = u[21];
        /* 注意：LR 是带 Thumb 位 1 的地址（begin+0xd = 0x41b266ab），
           比较前必须把 bit0 清掉再比 ...aa，否则永远不相等。 */
        if((pc0 & ~1u) == 0x41b28a7cu && (lr0 & ~1u) == 0x41b266aau){
            unsigned sret = ((unsigned*)sp0)[0];
            unsigned ret  = ((unsigned*)sp0)[7];   /* sp+0x1c */
            static __thread int nres = 0;
            logf_("RESUME? pc=%08x lr=%08x sp=%08x sret=%08x ret=%08x n=%d\n", pc0, lr0, sp0, sret, ret, nres);
            if(sret && ret && nres < 500){
                nres++;
                for(int i = 0; i < 5; i++) ((unsigned*)sret)[i] = 0;   /* 20 字节空 iterator */
                u[8]  = sret;          /* r0 = sret */
                u[21] = sp0 + 0x20;    /* SP 抬回调用者 */
                u[23] = ret | 1u;      /* PC = begin 的返回地址 */
                logf_("RESUME begin(NULL): sret=%08x ret=%08x -> 空 iterator\n", sret, ret);
                return;
            }
        }
    }
    /* ==== 0x3f442c78（栈上 this）生死检查 ==== */
    {
        unsigned thisv = ((unsigned*)u[21])[1];
        unsigned sp2 = u[21];
        (void)sp2;
        static char mbuf[32768];
        int mf = (int)syscall(__NR_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY, 0);
        int mn = mf >= 0 ? (int)syscall(__NR_read, mf, mbuf, sizeof(mbuf)-1) : -1;
        if(mf >= 0) syscall(__NR_close, mf);
        if(mn > 0) mbuf[mn] = 0; else mn = 0;
        char* line = 0; char* prevline = 0; char* nextline = 0;
        for(int i = 0; i < mn; ){
            int j = i; while(j < mn && mbuf[j] != '\n') j++;
            if(j < mn) mbuf[j] = 0;
            unsigned a = 0, b = 0; char* p = mbuf + i;
            while(*p && *p != '-'){ char c = *p; a = a*16 + (c>='0'&&c<='9' ? c-'0' : (c>='a'&&c<='f' ? c-'a'+10 : 0)); p++; }
            if(*p == '-'){ p++; while(*p && *p != ' '){ char c = *p; b = b*16 + (c>='0'&&c<='9' ? c-'0' : (c>='a'&&c<='f' ? c-'a'+10 : 0)); p++; } }
            if(thisv >= a && thisv < b) line = mbuf + i;
            else if(!line) prevline = mbuf + i;
            else if(line && !nextline) nextline = mbuf + i;
            i = j + 1;
        }
        logf_("CHK this=%08x maps=%s\n", thisv, line ? line : "(none)");
        if(line){ logf_("CHK maps_prev=%s\n", prevline ? prevline : "(none)"); logf_("CHK maps_next=%s\n", nextline ? nextline : "(none)"); }
        if(g_fr_lookup){ unsigned lr2 = 0; int hit = g_fr_lookup(thisv, &lr2); logf_("CHK freering_hit=%d free_lr=%08x\n", hit, lr2); }
        if(g_mt_lookup){ unsigned mo[5]={0,0,0,0,0}; int mh = g_mt_lookup(thisv, mo); if(mh) logf_("CHK mt seq=%u kind=%u addr=%08x len=%08x lr=%08x\n", mo[0], mo[4], mo[1], mo[2], mo[3]); else logf_("CHK mt none\n"); }
        if(g_lyt_get){
            unsigned long lyt = g_lyt_get();
            int tidnow = (int)syscall(__NR_gettid);
            logf_("CHK tid=%d dltid=%d layout=%08lx\n", tidnow, g_tid_get ? g_tid_get() : -1, lyt);
            if(lyt){
                unsigned lp2 = *(unsigned*)(lyt + 4);
                unsigned pv2 = lp2 ? *(unsigned*)(lp2 + 0x4c) : 0;
                unsigned rt2 = pv2 ? *(unsigned*)(pv2 + 0x90) : 0;
                logf_("CHK layout_d=%08x priv=%08x rt90=%08x this=%08x same=%d\n", lp2,pv2,rt2,thisv,(rt2==thisv)?1:0);
                if(pv2){ unsigned pf0=*(unsigned*)(pv2); unsigned pf48=*(unsigned*)(pv2+0x48); unsigned pf110=*(unsigned*)(pv2+0x110); unsigned ldoc=lp2?*(unsigned*)(lp2+0x48):0; logf_("CHK priv_fields p0=%08x p48=%08x p110=%08x ldoc=%08x docmatch=%d\n", pf0, pf48, pf110, ldoc, (pf48==ldoc)?1:0); }
            }
        }
        int mm = (int)syscall(__NR_openat, AT_FDCWD, "/proc/self/mem", O_RDONLY, 0);
        unsigned vp = 0, dp = 0; long r1v = -1, r2v = -1;
        if(mm >= 0){
            r1v = syscall(__NR_pread64, mm, &vp, 4, (long)thisv);
            r2v = syscall(__NR_pread64, mm, &dp, 4, (long)(thisv + 4));
            syscall(__NR_close, mm);
        }
        logf_("CHK vptr=%08x (pread=%ld) dptr=%08x (pread=%ld)\n", vp, r1v, dp, r2v);
        if(dp){
            char* line2 = 0;
            for(int i = 0; i < mn; ){
                int j = i; while(j < mn && mbuf[j] != '\n') j++;
                unsigned a = 0, b = 0; char* p = mbuf + i;
                while(*p && *p != '-'){ char c = *p; a = a*16 + (c>='0'&&c<='9' ? c-'0' : (c>='a'&&c<='f' ? c-'a'+10 : 0)); p++; }
                if(*p == '-'){ p++; while(*p && *p != ' '){ char c = *p; b = b*16 + (c>='0'&&c<='9' ? c-'0' : (c>='a'&&c<='f' ? c-'a'+10 : 0)); p++; } }
                if(dp >= a && dp < b) line2 = mbuf + i;
                i = j + 1;
            }
            logf_("CHK dptr_maps=%s\n", line2 ? line2 : "(none)");
        }
    }
    /* ==== 零扰动崩溃点定位：ucontext 全寄存器 + 栈 256 字 + 7 个 begin 调用返回地址 ==== */
    {
        unsigned sp2 = u[21], lr2 = u[22], pc2 = u[23];
        static const unsigned K7[7] = {0x41b2ba55u,0x41b2c4f9u,0x41b3702du,0x41b372d9u,0x41b38ec3u,0x41b3a8e3u,0x41b3b97du};
        logf_("REGS r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x\n",
              u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15],u[16],u[17],u[18],u[19],u[20]);
        logf_("REGSP=%08x REGLR=%08x REGPC=%08x si_addr=%08x\n", sp2, lr2, pc2, si ? (unsigned)(unsigned long)si->si_addr : 0u);
        for(int i = 0; i < 256; i++){
            unsigned v = ((unsigned*)sp2)[i];
            int hit = -1;
            for(int k = 0; k < 7; k++) if(v == K7[k]) hit = k;
            logf_("STK %08x: %08x%s\n", sp2 + i*4, v, hit >= 0 ? "  <== BEGIN_CALLER" : "");
        }
    }
    for(int r=0;r<16;r++){
        logf_("uc[%02d]", r*4);
        for(int i=0;i<8;i++) logf_(" %08x", u[r*8+i]);
        logf_("\n");
    }
    /* 故障隔离：libapis 的 WiFi 后台线程在拿不到服务时会空 this 解引用(addr=0x8)。
       只让这个线程退出，不要带走整个 UI 进程。 */
    {
        unsigned pc = u[23];
        Dl_info d;
        if(si && (unsigned long)si->si_addr == 0x8UL && pc && dladdr((void*)pc,&d) && d.dli_fname
           && strstr(d.dli_fname, "libapis")){
            logf_("isolating wifi worker thread at %s\n", d.dli_fname);
            syscall(__NR_exit, 0);      /* 只结束当前线程 */
        }
    }
    syscall(__NR_rt_sigaction, sig, 0, 0, 8);
    syscall(__NR_exit_group, 139);
    for(;;);
}
static void dummy_handler(int s){ (void)s; }
static struct sigaction ours;
__attribute__((constructor)) static void init(void){
    g_fr_lookup = (int(*)(unsigned, unsigned*))dlsym(RTLD_DEFAULT, "ae5_freering_lookup");
    g_lyt_get = (unsigned long(*)(void))dlsym(RTLD_DEFAULT, "ae5_get_last_layout");
    g_tid_get = (int(*)(void))dlsym(RTLD_DEFAULT, "ae5_get_tid_dl");
    g_mt_lookup = (int(*)(unsigned, unsigned*))dlsym(RTLD_DEFAULT, "ae5_mtrack_lookup");
    memset(&ours,0,sizeof ours);
    ours.sa_sigaction=handler; ours.sa_flags=SA_SIGINFO|SA_ONSTACK;
    sigemptyset(&ours.sa_mask);
    logf_("=== segv installed ===\n");
    int (*rs)(int,const struct sigaction*,struct sigaction*)=(int(*)(int,const struct sigaction*,struct sigaction*))dlsym(RTLD_NEXT,"sigaction");
    if(rs){ int rc=rs(SIGSEGV,&ours,0); logf_("install rc=%d\n",rc); }
    /* SIGABRT 也要接管：glibc 的 malloc 检出堆元数据被写坏时会 abort，
       那一刻的栈才是"谁在 free/哪块被写坏"的第一手证据。SIGBUS 同理。 */
    if(rs){ rs(SIGABRT,&ours,0); rs(SIGBUS,&ours,0); logf_("install abort/bus done\n"); }
}
int sigaction(int sig, const struct sigaction* act, struct sigaction* old){
    static int (*real)(int,const struct sigaction*,struct sigaction*);
    if(!real) real=(int(*)(int,const struct sigaction*,struct sigaction*))dlsym(RTLD_NEXT,"sigaction");
    if(sig==SIGSEGV||sig==SIGBUS||sig==SIGABRT){
        logf_("app tried sigaction(%d) -> ignored\n", sig);
        if(old) *old=ours;
        return 0;
    }
    return real?real(sig,act,old):-1;
}
sighandler_t signal(int sig, sighandler_t h){
    if(sig==SIGSEGV||sig==SIGBUS||sig==SIGABRT){
        logf_("app tried signal(%d) -> ignored\n", sig);
        return dummy_handler;
    }
    static sighandler_t (*real)(int,sighandler_t);
    if(!real) real=(sighandler_t(*)(int,sighandler_t))dlsym(RTLD_NEXT,"signal");
    return real?real(sig,h):SIG_ERR;
}
