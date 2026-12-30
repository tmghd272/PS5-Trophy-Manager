/* Trophy Manager payload by TMGHD272.
 * Based on PS5 Suite by Manos (GPL-3.0).
 * App connection: TCP 9113. Web panel: 2727.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>
#include <errno.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/ptrace.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <time.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <sys/wait.h>
#include <signal.h>
#include <setjmp.h>
#include <poll.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <sys/ioctl.h>
#include <strings.h>
#include <sqlite3.h>
#include <sys/syscall.h>
#include <dlfcn.h>

// Sony PS5 kernel functions for hardware monitoring
// IMPORTANT: keep this extern list restricted to symbols PROVEN to resolve at
// runtime in every loader context (etaHEN/elfldr). Extra imports that exist in
// the stub .so but NOT in the runtime libkernel variant kill the ELF at load.
extern int  sceKernelGetCpuTemperature(int *temperature);

// ============================================================================
// KERNEL DYNLIB RESOLUTION (dump_installer method)
// Uses kernel_dynlib_handle + kernel_dynlib_resolve with NIDs instead of
// dlopen/dlsym which doesn't work reliably on PS5 for Sony libraries.
// ============================================================================
#include <ps5/kernel.h>
#include <ps5/nid.h>
#include <ps5/mdbg.h>
#include <dlfcn.h>

// AppInstUtil NIDs (from dump_installer)
#define NID_APPINSTUTIL_INSTALLTITLEDIR  "Wudg3Xe3heE"

// Extended System Info NIDs — resolved at RUNTIME from the loaded kernel
// module. They cannot be extern-linked: symbols present in the stub .so but
// absent from the runtime libkernel variant make the ELF fail to launch.
#define NID_KERNEL_GETCPUTEMPERATURE     "qiL4fFObAxM"   // verification anchor
#define NID_KERNEL_LOADSTARTMODULE       "wzvqT4UqKX8"
#define NID_KERNEL_GETCPUUSAGEALL        "ToISj0q68Qg"
#define NID_KERNEL_GETCPUUSAGE           "ssmH9nMYO4o"
#define NID_KERNEL_AVAILABLEDIRECTMEMORYSIZE "C0f7TJcbfac"
#define NID_KERNEL_AVAILABLEFLEXIBLEMEMORYSIZE "aNz11fnnzi4"
#define NID_KERNEL_GETSYSTEMSWVERSION    "Mv1zUObHvXI"
#define NID_KERNEL_GETPRODUCTCODE        "pyAyDVpDOhw"
#define NID_KERNEL_GETPRODUCTSTR         "tlLu+KqzgDY"
#define NID_KERNEL_ICCGETHWINFO          "C+i9gJY4A1I"
#define NID_KERNEL_ICCGETTHERMALALERT    "zEmi6zvei2k"
#define NID_KERNEL_ICCGETPOWEROPERATINGTIME "PA6ZwQM5tNQ"
#define NID_KERNEL_ICCGETPOWERNUMBEROFBOOTSHUTDOWN "tCQzG0iC8zw"
#define NID_KERNEL_HWGETBDDRIVEINFO      "3B8820wLyCk"
#define NID_KERNEL_ICCGETBDPOWERSTATE    "zLEuSU+hl-w"
#define NID_KERNEL_GETMODULELIST         "IuxnUuXk6Bg"
#define NID_KERNEL_GETMODULEINFO         "kUpgrXIrz7Q"

// Sony service symbols — resolved via kernel_dynlib (dump_installer method)
// This is more reliable than static linking because it works even when the
// loader doesn't resolve all NEEDED deps.
extern int sceAppInstUtilInitialize(void);
extern int sceAppInstUtilAppInstallAll(void *reserved);

// ============================================================================
// PKG Install structures (from ps5upload/etaHEN DPI)
// ============================================================================
#define PKG_SCENARIOID_SIZE 3
#define PKG_CONTENTID_SIZE  0x30
#define PKG_LANGUAGE_SIZE   8

typedef char pkg_scenario_id_t[PKG_SCENARIOID_SIZE];
typedef char pkg_language_t[PKG_LANGUAGE_SIZE];
typedef char pkg_content_id_t[PKG_CONTENTID_SIZE];

// ============================================================================
// AppInstUtil function pointers (resolved via kernel_dynlib for reliability)
static int (*g_sceAppInstUtilAppInstallTitleDir)(const char*, const char*, void*) = NULL;
static int g_appinstutil_resolved = 0;
static pthread_mutex_t g_appinstutil_lock = PTHREAD_MUTEX_INITIALIZER;

// SystemService externs (linked)
extern int sceLncUtilInitialize(void);
extern int sceLncUtilLaunchApp(const char *title_id, char *argv, void *param);
extern int sceSystemServiceLaunchApp(const char *title_id, const char **argv, void *opts);

// UserService externs (linked)
extern int sceUserServiceInitialize(void *priority);
extern int sceUserServiceGetForegroundUser(int *user_id);
extern int sceUserServiceGetUserName(int user_id, char *userName, size_t size);

// Extended System Info function pointers (resolved at runtime from the kernel
// module loaded in our process — see find_kernel_module_handle).
static int (*g_sceKernelGetCpuUsageAll)(int*, int) = NULL;
static int (*g_sceKernelGetCpuUsage)(int, int*) = NULL;
// Real Orbis signatures (verified against ps5-hwinfo/shadPS4):
//   int  sceKernelGetCpuUsage(void *proc_stats_out, int32_t *count_inout)
//   int  sceKernelGetThreadName(uint32_t tid, char *out)
//   u64  sceKernelGetDirectMemorySize(void)
//   int  sceKernelAvailableDirectMemorySize(u64 start, u64 end, u64 align,
//                                           u64 *physOut, u64 *sizeOut)
static int (*g_sceKernelGetCpuUsageList)(void*, int32_t*) = NULL;
static int (*g_sceKernelGetThreadName)(uint32_t, char*) = NULL;
static uint64_t (*g_sceKernelGetDirectMemorySizeReal)(void) = NULL;
// int sceKernelGetPageTableStats(int vm, int type, int *total, int *free)
// int sceKernelConfiguredFlexibleMemorySize(u64 *out)  (or u64 fn(void))
static int (*g_sceKernelGetPageTableStats)(int, int, int*, int*) = NULL;
static uint64_t (*g_sceKernelConfiguredFlexibleMemorySize)(void) = NULL;
static size_t (*g_sceKernelAvailableDirectMemorySize)(void) = NULL;
static size_t (*g_sceKernelAvailableFlexibleMemorySize)(void) = NULL;
static int (*g_sceKernelGetSystemSwVersion)(char*, size_t) = NULL;
static int (*g_sceKernelGetProductCode)(char*, size_t) = NULL;
static int (*g_sceKernelGetProductStr)(char*, size_t) = NULL;
static int (*g_sceKernelIccGetHwInfo)(void*, size_t) = NULL;
static int (*g_sceKernelIccGetThermalAlert)(int*) = NULL;
static int (*g_sceKernelIccGetPowerOperatingTime)(uint64_t*) = NULL;
static int (*g_sceKernelIccGetPowerNumberOfBootShutdown)(uint32_t*, uint32_t*) = NULL;
static int (*g_sceKernelHwGetBdDriveInfo)(void*, size_t) = NULL;
static int (*g_sceKernelIccGetBDPowerState)(int*) = NULL;
static int (*g_sceKernelGetModuleList)(uint32_t*, size_t, size_t*) = NULL;
static int (*g_sceKernelGetModuleInfo)(uint32_t, void*, size_t) = NULL;
static int (*g_get_module_info_list)(int, void*, size_t*) = NULL;
static int (*g_sceKernelLoadStartModule)(const char*, size_t, const void*, uint32_t, void*, int*) = NULL;
static int g_extendedinfo_resolved = 0;
static pthread_mutex_t g_extendedinfo_lock = PTHREAD_MUTEX_INITIALIZER;

// ============================================================================
// Crash-surviving trace: every mount/dispatch stage is emitted as a raw UDP
// broadcast datagram (port 9871) AND appended to /data/trophy_manager/logs/trace.log
// via write() — no malloc, no stdio, no locks. Async-signal-safe: even if the
// process wedges in kernel IPC or dies mid-malloc, the last emitted line
// pinpoints where it happened.
// ============================================================================
static int  g_dbg_sock = -1;
static int  g_dbg_fd   = -1;
static struct sockaddr_in g_dbg_bcast;

static void dbg_raw(const char *msg, int len) {
    if (g_dbg_sock >= 0)
        sendto(g_dbg_sock, msg, len, 0,
               (struct sockaddr *)&g_dbg_bcast, sizeof(g_dbg_bcast));
    if (g_dbg_fd >= 0) {
        ssize_t w = write(g_dbg_fd, msg, len); (void)w;
    }
}

static void dbg_log(const char *msg) { dbg_raw(msg, (int)strlen(msg)); }

// msg + unsigned value, manual formatting (no snprintf/malloc — handler-safe)
static void dbg_kv(const char *msg, unsigned long v) {
    char buf[96]; int i = 0;
    while (*msg && i < 80) buf[i++] = *msg++;
    if (v == 0) { buf[i++] = '0'; }
    char tmp[24]; int t = 0;
    while (v) { tmp[t++] = (char)('0' + (v % 10)); v /= 10; }
    while (t) buf[i++] = tmp[--t];
    buf[i++] = '\n';
    dbg_raw(buf, i);
}

// msg + hex value — pointer/fault-address formatting
static void dbg_kx(const char *msg, unsigned long v) {
    char buf[96]; int i = 0;
    while (*msg && i < 80) buf[i++] = *msg++;
    if (v == 0) { buf[i++] = '0'; }
    char tmp[20]; int t = 0;
    while (v) { int d = (int)(v & 0xF); tmp[t++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
    while (t) buf[i++] = tmp[--t];
    buf[i++] = '\n';
    dbg_raw(buf, i);
}

static void dbg_init(void) {
    g_dbg_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_dbg_sock >= 0) {
        int one = 1;
        setsockopt(g_dbg_sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
        memset(&g_dbg_bcast, 0, sizeof(g_dbg_bcast));
        g_dbg_bcast.sin_family = AF_INET;
        g_dbg_bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        g_dbg_bcast.sin_port = htons(9871);
    }
    g_dbg_fd = open("/data/trophy_manager/logs/trace.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    dbg_log("== trace start ==\n");
}

// ============================================================================
// Kernel-RPC serialization: kernel_dynlib_* talks to the kernel over a shared
// RPC pipe pair. Two threads interleaving requests on it corrupt the stream
// and the payload wedges. EVERY dynlib call goes through these wrappers.
// ============================================================================
static pthread_mutex_t g_krpc_lock = PTHREAD_MUTEX_INITIALIZER;

static int krpc_dynlib_handle(pid_t pid, const char *basename, uint32_t *handle) {
    pthread_mutex_lock(&g_krpc_lock);
    int r = kernel_dynlib_handle(pid, basename, handle);
    pthread_mutex_unlock(&g_krpc_lock);
    return r;
}

static intptr_t krpc_dynlib_resolve(pid_t pid, uint32_t handle, const char *nid) {
    pthread_mutex_lock(&g_krpc_lock);
    intptr_t p = kernel_dynlib_resolve(pid, handle, nid);
    pthread_mutex_unlock(&g_krpc_lock);
    return p;
}

static intptr_t krpc_dynlib_dlsym(pid_t pid, uint32_t handle, const char *sym) {
    pthread_mutex_lock(&g_krpc_lock);
    intptr_t p = kernel_dynlib_dlsym(pid, handle, sym);
    pthread_mutex_unlock(&g_krpc_lock);
    return p;
}

// A dynlib resolve returns a PS5 kernel error code (0x8xxxxxxx, ~2GB) instead
// of NULL when the NID isn't exported. Storing that into a function pointer
// makes `if (fp)` pass, and calling it SIGSEGVs the WHOLE payload process —
// even inside a watchdog thread. Validate against the module's own mapbase:
// a real symbol must lie inside the resolved module's mapped image.
static void *krpc_resolve_sym(pid_t pid, uint32_t handle, const char *nid) {
    intptr_t p = krpc_dynlib_resolve(pid, handle, nid);
    if (p <= 0) return NULL;

    pthread_mutex_lock(&g_krpc_lock);
    intptr_t base = kernel_dynlib_mapbase_addr(pid, handle);
    pthread_mutex_unlock(&g_krpc_lock);
    if (base <= 0) {
        // No mapbase available — fall back to rejecting kernel-errno-shaped
        // values and anything outside plausible user VA space.
        if (p < 0x100000000 || p > 0x7FFFFFFFFFFF) return NULL;
        return (void *)p;
    }
    // Modules are < 32 MB; reject anything not inside [base, base+32MB).
    if (p < base || p >= base + 0x2000000) return NULL;
    return (void *)p;
}

// Same validation for a resolve/dlsym result we already hold: reject the
// kernel-errno-shaped values (0x8xxxxxxx, ~2GB) that pass naive range checks
// and SIGSEGV the whole payload when called. Returns the usable pointer or 0.
static intptr_t krpc_ptr_ok(pid_t pid, uint32_t handle, intptr_t p) {
    if (p <= 0) return 0;
    pthread_mutex_lock(&g_krpc_lock);
    intptr_t base = kernel_dynlib_mapbase_addr(pid, handle);
    pthread_mutex_unlock(&g_krpc_lock);
    if (base > 0)
        return (p >= base && p < base + 0x2000000) ? p : 0;
    return (p >= 0x100000000 && p <= 0x7FFFFFFFFFFF) ? p : 0;
}

// dlsym-by-name with the same kernel-errno protection as krpc_resolve_sym.
static void *krpc_dlsym_checked(pid_t pid, uint32_t handle, const char *sym) {
    return (void *)(uintptr_t)krpc_ptr_ok(pid, handle,
        krpc_dynlib_dlsym(pid, handle, sym));
}

// Resolve a symbol by NAME in a remote process, trying NID first (covers
// NID-only exports like libSceNpUniversalDataSystem) then falling back to
// dlsym-by-name (covers debug/string exports like SystemDebugUnlockTrophy).
static intptr_t krpc_resolve_by_name(pid_t pid, uint32_t handle, const char *sym) {
    char nid[12];
    nid_encode(sym, nid);
    void *p = krpc_resolve_sym(pid, handle, nid);
    if (p) return (intptr_t)p;
    return (intptr_t)krpc_dlsym_checked(pid, handle, sym);
}

// Find the handle of the kernel module loaded in THIS process.
// libkernel is typically handle 0x2001 (websrv pt_resolve uses 0x1/0x2001).
// Verification: resolve sceKernelGetCpuTemperature's NID and compare with the
// address our extern import already resolved to — a match proves the handle.
// Keeps the probe list TINY: every resolve is a kernel-RPC round-trip, so a
// big scan here freezes the payload for seconds.
static uint32_t find_kernel_module_handle(void) {
    pid_t pid = getpid();
    intptr_t anchor = (intptr_t)&sceKernelGetCpuTemperature;

    static const uint32_t known[] = { 0x2001, 0x1, 0x2, 0x0 };
    for (unsigned i = 0; i < sizeof(known)/sizeof(known[0]); i++) {
        if (krpc_dynlib_resolve(pid, known[i], NID_KERNEL_GETCPUTEMPERATURE) == anchor)
            return known[i];
    }

    static const char *names[] = {
        "libkernel_web.sprx", "libkernel_web", "libkernel.sprx",
        "libkernel", "libkernel_sys.sprx", "libkernel_sys", NULL
    };
    uint32_t first_ok = 0;
    for (int i = 0; names[i]; i++) {
        uint32_t h = 0;
        if (krpc_dynlib_handle(pid, names[i], &h) != 0 || h == 0)
            continue;
        if (!first_ok) first_ok = h;
        if (krpc_dynlib_resolve(pid, h, NID_KERNEL_GETCPUTEMPERATURE) == anchor)
            return h;
    }
    return first_ok;
}

static void resolve_extendedinfo_functions(void);
void send_progress_message(const char *msg);

// ----------------------------------------------------------------------------
// Watchdog crash containment for DIRECT function pointers.
// A resolved pointer with the wrong ABI can SEGV inside a worker thread — a
// fatal signal would kill the WHOLE process, so every risky worker arms a
// siglongjmp landing pad and the handler bounces faulting threads back
// (marked crashed) instead of dying.
// ----------------------------------------------------------------------------
static __thread sigjmp_buf t_wdg_jmp;
static __thread volatile int t_wdg_armed = 0;

static void wdg_fault_handler(int sig, siginfo_t *info, void *uap) {
    (void)uap;
    dbg_kv("CRASH sig=", sig);   // async-safe: raw write/UDP only
    if (info) {
        dbg_kx("  addr=0x", (unsigned long)info->si_addr);
        dbg_kv("  code=", (unsigned long)info->si_code);
    }
    dbg_kx("  tid=0x", (unsigned long)pthread_self());
    if (t_wdg_armed) {
        t_wdg_armed = 0;
        siglongjmp(t_wdg_jmp, sig);
    }
    // Not a watchdog worker — restore default behavior and re-raise.
    signal(sig, SIG_DFL);
    raise(sig);
}

static void wdg_install_handler(void) {
    static volatile int installed = 0;
    if (__atomic_exchange_n(&installed, 1, __ATOMIC_SEQ_CST)) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = wdg_fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
}

#define WDG_RESULT_CRASHED (-3)

// Resolve the extended kernel info functions from the loaded kernel module.
// Must run BEFORE any Sce-module load attempt, because get_module_handle
// relies on g_sceKernelLoadStartModule resolved here.
static void resolve_extendedinfo_functions(void) {
    if (g_extendedinfo_resolved) return;
    pthread_mutex_lock(&g_extendedinfo_lock);
    if (g_extendedinfo_resolved) {
        pthread_mutex_unlock(&g_extendedinfo_lock);
        return;
    }

    uint32_t h = find_kernel_module_handle();
    if (h != 0) {
        g_sceKernelLoadStartModule = (int (*)(const char*, size_t, const void*, uint32_t, void*, int*))
            (uintptr_t)krpc_resolve_sym(getpid(), h, NID_KERNEL_LOADSTARTMODULE);
        // Helper macro isn't available yet; resolve each symbol below.
        // Try NID first, then dlsym by name (some modules export plain names),
        // across both the found kernel module and libkernel_sys.
#define XRES(field, type, nid, sym) \
        do { \
            field = (type)(uintptr_t)krpc_resolve_sym(getpid(), h, nid); \
            uint32_t hs = 0; \
            int have_sys = (krpc_dynlib_handle(getpid(), "libkernel_sys.sprx", &hs) == 0 && hs); \
            if (!field && have_sys) \
                field = (type)(uintptr_t)krpc_resolve_sym(getpid(), hs, nid); \
            if (!field) { \
                intptr_t p = krpc_dynlib_dlsym(getpid(), h, sym); \
                uint32_t hh = h; \
                if (p <= 0 && have_sys) { p = krpc_dynlib_dlsym(getpid(), hs, sym); hh = hs; } \
                if ((p = krpc_ptr_ok(getpid(), hh, p))) \
                    field = (type)(uintptr_t)p; \
            } \
        } while (0)
        XRES(g_sceKernelGetCpuUsageAll, int (*)(int*, int), NID_KERNEL_GETCPUUSAGEALL, "sceKernelGetCpuUsageAll");
        XRES(g_sceKernelGetCpuUsage, int (*)(int, int*), NID_KERNEL_GETCPUUSAGE, "sceKernelGetCpuUsage");
        // Compute NIDs at runtime via nid_encode() for symbols whose NID
        // isn't in our table (nid_encode is linked into every payload).
        {
            char nbuf[12];
            nid_encode("sceKernelGetThreadName", nbuf);
            XRES(g_sceKernelGetThreadName, int (*)(uint32_t, char*), nbuf, "sceKernelGetThreadName");
            nid_encode("sceKernelGetCpuUsage", nbuf);
            XRES(g_sceKernelGetCpuUsageList, int (*)(void*, int32_t*), nbuf, "sceKernelGetCpuUsage");
            nid_encode("sceKernelGetDirectMemorySize", nbuf);
            XRES(g_sceKernelGetDirectMemorySizeReal, uint64_t (*)(void), nbuf, "sceKernelGetDirectMemorySize");
            // Memory APIs: libkernel_web versions are stubs that return
            // 0/ENOMEM for our process type — prefer libkernel_sys.
            uint32_t hs2 = 0;
            if (krpc_dynlib_handle(getpid(), "libkernel_sys.sprx", &hs2) == 0 && hs2) {
                nid_encode("sceKernelGetDirectMemorySize", nbuf);
                void *p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelGetDirectMemorySizeReal = (uint64_t (*)(void))p;
                nid_encode("sceKernelAvailableDirectMemorySize", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelAvailableDirectMemorySize = (size_t (*)(void))p;
                nid_encode("sceKernelAvailableFlexibleMemorySize", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelAvailableFlexibleMemorySize = (size_t (*)(void))p;
                nid_encode("sceKernelGetModuleList", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelGetModuleList = (int (*)(uint32_t*, size_t, size_t*))p;
                nid_encode("sceKernelGetModuleInfo", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelGetModuleInfo = (int (*)(uint32_t, void*, size_t))p;
                nid_encode("sceKernelGetPageTableStats", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelGetPageTableStats = (int (*)(int, int, int*, int*))p;
                nid_encode("sceKernelConfiguredFlexibleMemorySize", nbuf);
                p = krpc_resolve_sym(getpid(), hs2, nbuf);
                if (p) g_sceKernelConfiguredFlexibleMemorySize = (uint64_t (*)(void))p;
                // get_page_table_stats / get_module_info_list are plain-name
                // exports (not NID)
                intptr_t gp = krpc_dynlib_dlsym(getpid(), hs2, "get_page_table_stats");
                if (gp > 0) {
                    intptr_t mb = kernel_dynlib_mapbase_addr(getpid(), hs2);
                    if (mb > 0 && gp >= mb && gp < mb + 0x2000000)
                        g_sceKernelGetPageTableStats = (int (*)(int,int,int*,int*))gp;
                }
                gp = krpc_dynlib_dlsym(getpid(), hs2, "get_module_info_list");
                if (gp > 0) {
                    intptr_t mb = kernel_dynlib_mapbase_addr(getpid(), hs2);
                    if (mb > 0 && gp >= mb && gp < mb + 0x2000000)
                        g_get_module_info_list = (int (*)(int, void*, size_t*))gp;
                }
            }
        }
        XRES(g_sceKernelAvailableDirectMemorySize, size_t (*)(void), NID_KERNEL_AVAILABLEDIRECTMEMORYSIZE, "sceKernelAvailableDirectMemorySize");
        XRES(g_sceKernelAvailableFlexibleMemorySize, size_t (*)(void), NID_KERNEL_AVAILABLEFLEXIBLEMEMORYSIZE, "sceKernelAvailableFlexibleMemorySize");
        XRES(g_sceKernelGetSystemSwVersion, int (*)(char*, size_t), NID_KERNEL_GETSYSTEMSWVERSION, "sceKernelGetSystemSwVersion");
        XRES(g_sceKernelGetProductCode, int (*)(char*, size_t), NID_KERNEL_GETPRODUCTCODE, "sceKernelGetProductCode");
        XRES(g_sceKernelGetProductStr, int (*)(char*, size_t), NID_KERNEL_GETPRODUCTSTR, "sceKernelGetProductStr");
        XRES(g_sceKernelIccGetHwInfo, int (*)(void*, size_t), NID_KERNEL_ICCGETHWINFO, "sceKernelIccGetHwInfo");
        XRES(g_sceKernelIccGetThermalAlert, int (*)(int*), NID_KERNEL_ICCGETTHERMALALERT, "sceKernelIccGetThermalAlert");
        XRES(g_sceKernelIccGetPowerOperatingTime, int (*)(uint64_t*), NID_KERNEL_ICCGETPOWEROPERATINGTIME, "sceKernelIccGetPowerOperatingTime");
        XRES(g_sceKernelIccGetPowerNumberOfBootShutdown, int (*)(uint32_t*, uint32_t*), NID_KERNEL_ICCGETPOWERNUMBEROFBOOTSHUTDOWN, "sceKernelIccGetPowerNumberOfBootShutdown");
        XRES(g_sceKernelHwGetBdDriveInfo, int (*)(void*, size_t), NID_KERNEL_HWGETBDDRIVEINFO, "sceKernelHwGetBdDriveInfo");
        XRES(g_sceKernelIccGetBDPowerState, int (*)(int*), NID_KERNEL_ICCGETBDPOWERSTATE, "sceKernelIccGetBDPowerState");
        XRES(g_sceKernelGetModuleList, int (*)(uint32_t*, size_t, size_t*), NID_KERNEL_GETMODULELIST, "sceKernelGetModuleList");
        XRES(g_sceKernelGetModuleInfo, int (*)(uint32_t, void*, size_t), NID_KERNEL_GETMODULEINFO, "sceKernelGetModuleInfo");
#undef XRES
    }

    g_extendedinfo_resolved = 1;
    pthread_mutex_unlock(&g_extendedinfo_lock);
}

// ============================================================================
// Service functions are statically linked — no runtime module loading at all.
// ============================================================================
#define WDG_TIMEOUT_MS 10000
static int wdg_fn_call(void *fn, void *a, void *b, void *c, void *d, int timeout_ms);
static pid_t proc_find_name(const char *comm);

// Protocol responses (defined early — the PKG-install/fan handlers below
// must frame their replies; a bare send() desyncs the client for 120s)
#define RESP_OK 0x01
#define RESP_ERROR 0x02
#define RESP_DATA 0x03
#define RESP_READY 0x04
#define RESP_PROGRESS 0x05
void send_response(int sock, uint8_t response, const void *data, uint32_t data_len);
static ssize_t send_all(int sock, const void *buf, size_t len);
static void progress_socket_clear(int sock);

// ============================================================================
// AppInstUtil Resolution (dump_installer method by EchoStretch)
// Uses kernel_dynlib_handle + kernel_dynlib_resolve with NIDs instead of
// static linking, which is more reliable across different loaders.
// ============================================================================
static void resolve_appinstutil(void) {
    pthread_mutex_lock(&g_appinstutil_lock);
    if (g_appinstutil_resolved) {
        pthread_mutex_unlock(&g_appinstutil_lock);
        return;
    }
    
    uint32_t handle = 0;
    if (!krpc_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle)) {
        g_sceAppInstUtilAppInstallTitleDir =
            (int (*)(const char*, const char*, void*))
            krpc_resolve_sym(-1, handle, NID_APPINSTUTIL_INSTALLTITLEDIR);
    }
    
    g_appinstutil_resolved = 1;
    pthread_mutex_unlock(&g_appinstutil_lock);
}

// Forward declaration (defined later in file)
void send_notification(const char *msg);
void send_notification_pretty(const char *body, const char *sub);

// ----------------------------------------------------------------------------
// Generic watchdog for DIRECT function pointers (kernel syscalls like
// nmount/unmount that are already linked into our ELF). Crash containment
// machinery (t_wdg_jmp / wdg_fault_handler / wdg_install_handler) is defined
// further up so the early module-load trampoline can use it too.
// ----------------------------------------------------------------------------

typedef struct {
    void *fn;
    void *args[4];
    int   done;
    int   result;
} wdg_fn_t;

static void *wdg_fn_trampoline(void *arg) {
    wdg_fn_t *c = (wdg_fn_t *)arg;
    int (*fn4)(void *, void *, void *, void *) =
        (int (*)(void *, void *, void *, void *))c->fn;
    if (sigsetjmp(t_wdg_jmp, 1) == 0) {
        t_wdg_armed = 1;
        c->result = fn4(c->args[0], c->args[1], c->args[2], c->args[3]);
        t_wdg_armed = 0;
    } else {
        t_wdg_armed = 0;
        c->result = WDG_RESULT_CRASHED;
    }
    __atomic_store_n(&c->done, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

// Dead-function registry: once a guarded call times out, its worker stays
// parked inside the kernel IPC forever. Re-calling it on the next refresh
// would just leak another thread AND block for the full timeout again —
// and these calls either answer in a few ms or never, so a function that
// timed out once is marked dead and skipped instantly from then on.
#define WDG_DEAD_MAX 32
static void *g_wdg_dead[WDG_DEAD_MAX];
static volatile int g_wdg_dead_count = 0;

static int wdg_is_dead(void *fn) {
    int n = g_wdg_dead_count;
    if (n > WDG_DEAD_MAX) n = WDG_DEAD_MAX;
    for (int i = 0; i < n; i++)
        if (g_wdg_dead[i] == fn) return 1;
    return 0;
}

static void wdg_mark_dead(void *fn) {
    int i = __atomic_fetch_add(&g_wdg_dead_count, 1, __ATOMIC_SEQ_CST);
    if (i < WDG_DEAD_MAX) g_wdg_dead[i] = fn;
}

static int wdg_fn_call(void *fn, void *a, void *b, void *c, void *d, int timeout_ms) {
    wdg_install_handler();
    if (wdg_is_dead(fn)) return -2;
    wdg_fn_t *call = (wdg_fn_t *)malloc(sizeof(wdg_fn_t));
    if (!call) return -2;
    call->fn = fn;
    call->args[0] = a; call->args[1] = b; call->args[2] = c; call->args[3] = d;
    call->done = 0;
    call->result = -2;

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t tid;
    int rc = pthread_create(&tid, &at, wdg_fn_trampoline, call);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        free(call);
        return -2;
    }

    int waited = 0;
    while (waited < timeout_ms) {
        if (__atomic_load_n(&call->done, __ATOMIC_SEQ_CST)) {
            int res = call->result;
            free(call);
            if (res == WDG_RESULT_CRASHED) wdg_mark_dead(fn);
            return res;
        }
        struct timespec ms20 = { 0, 20 * 1000 * 1000 };
        nanosleep(&ms20, NULL);
        waited += 20;
    }
    wdg_mark_dead(fn);
    dbg_kv("wdg PARKED timeout_ms=", (unsigned long)timeout_ms);
    return -2;   // timed out — leak the 40-byte state, worker keeps running
}

// Service IPC stays watchdog-guarded: a stalled call burns one worker thread,
// never the server. Symbols are statically linked externs.
// Whole launch sequence on ONE watchdog thread — matches v6 semantics where
// UserService/LncUtil init + launch all ran on the caller's thread (the libs
// can keep thread-local IPC state).
typedef struct {
    const char *title_id;
    int fg_user;
    int ret, ret_null, ret_sys;
    int killed_appid, ret_retry;
} launch_work_t;

// app_id of a currently running game (CUSA/PPSA title), 0 if none.
// title_filter NULL = any game; otherwise the matching title only.
static int find_running_game_app(const char *title_filter);
static void resolve_appmgr_functions(void);
static int (*g_sceLncUtilKillApp)(int);   // real def in the app-manager block

static int launch_work(launch_work_t *w) {
    // Daemon IPC was presumed dead under kstuff, but the AppInstUtil path
    // (Initialize/AppInstallAll/AppUnInstall) proved responsive — try the
    // launch sequence under the watchdog either way.
    resolve_appmgr_functions();
    sceUserServiceInitialize(NULL);
    sceLncUtilInitialize();
    w->fg_user = 0;
    sceUserServiceGetForegroundUser(&w->fg_user);

    // Already running? Report success without touching the foreground app.
    int same = find_running_game_app(w->title_id);
    if (same > 0) { w->ret = same; return 0; }

    char lnc_param[1024];
    memset(lnc_param, 0, sizeof(lnc_param));
    *(uint32_t *)(lnc_param + 0x00) = sizeof(lnc_param);  // size
    *(int32_t  *)(lnc_param + 0x04) = w->fg_user;         // user_id
    *(uint32_t *)(lnc_param + 0x08) = 0;                  // app_opt
    *(uint64_t *)(lnc_param + 0x10) = 0;                  // crash_report
    *(uint64_t *)(lnc_param + 0x18) = 0;                  // check_flag

    w->ret = sceLncUtilLaunchApp(w->title_id, NULL, lnc_param);
    w->ret_null = 0;
    w->ret_sys  = 0;
    if (w->ret < 0) {
        w->ret_null = sceLncUtilLaunchApp(w->title_id, NULL, NULL);
        if (w->ret_null >= 0) w->ret = w->ret_null;
    }
    if (w->ret < 0) {
        w->ret_sys = sceSystemServiceLaunchApp(w->title_id, NULL, NULL);
        if (w->ret_sys == 0) w->ret = 0;
    }
    // The daemon often reports an error yet still performs the launch
    // asynchronously (observed on 13.60: 0x80940010 returned while the game
    // started seconds later). Poll for the target's eboot.bin before giving
    // up or killing anything.
    if (w->ret < 0) {
        for (int i = 0; i < 80; i++) {
            int appid = find_running_game_app(w->title_id);
            if (appid > 0) { w->ret = appid; w->ret_sys = 1; break; }
            usleep(100 * 1000);
        }
    }
    // Still nothing and another game holds the foreground: close it (what the
    // console itself does after "close game?") and retry once.
    if (w->ret < 0) {
        int victim = find_running_game_app(NULL);
        if (victim > 0 && g_sceLncUtilKillApp) {
            w->killed_appid = victim;
            g_sceLncUtilKillApp(victim);
            for (int i = 0; i < 40 && find_running_game_app(NULL) > 0; i++)
                usleep(100 * 1000);
            w->ret_retry = sceLncUtilLaunchApp(w->title_id, NULL, lnc_param);
            if (w->ret_retry < 0)
                w->ret_retry = sceLncUtilLaunchApp(w->title_id, NULL, NULL);
            if (w->ret_retry >= 0) { w->ret = w->ret_retry; }
            else {
                for (int i = 0; i < 60; i++) {
                    int appid = find_running_game_app(w->title_id);
                    if (appid > 0) { w->ret = appid; break; }
                    usleep(100 * 1000);
                }
            }
        }
    }
    return 0;   // completion marker for wdg_fn_call
}

#include <sys/_iovec.h>
#include <sys/param.h>
#include <sys/uio.h>
#include <limits.h>

#define SERVER_PORT 9113
static int g_bound_port = SERVER_PORT;   // actual port (fallback when 9113 is wedged)
#define BUFFER_SIZE (16 * 1024 * 1024)  // 16MB for maximum throughput - matches socket buffers
#define MAX_PATH 2048

// Per-file mutex hash map to prevent corruption during parallel uploads to SAME file
// Different files can write in parallel without blocking each other
typedef struct file_mutex_entry {
    char path[MAX_PATH];
    pthread_mutex_t mutex;
    int ref_count;
    struct file_mutex_entry *next;
} file_mutex_entry_t;

static file_mutex_entry_t *g_file_mutexes = NULL;
static pthread_mutex_t g_mutex_map_lock = PTHREAD_MUTEX_INITIALIZER;

// Get or create mutex for a specific file path
pthread_mutex_t* get_file_mutex(const char *path) {
    pthread_mutex_lock(&g_mutex_map_lock);
    
    // Search for existing mutex
    file_mutex_entry_t *entry = g_file_mutexes;
    while (entry) {
        if (strcmp(entry->path, path) == 0) {
            entry->ref_count++;
            pthread_mutex_unlock(&g_mutex_map_lock);
            return &entry->mutex;
        }
        entry = entry->next;
    }
    
    // Create new mutex for this file
    entry = (file_mutex_entry_t*)malloc(sizeof(file_mutex_entry_t));
    if (!entry) {
        pthread_mutex_unlock(&g_mutex_map_lock);
        return NULL;
    }
    
    strncpy(entry->path, path, sizeof(entry->path) - 1);
    entry->path[sizeof(entry->path) - 1] = '\0';
    pthread_mutex_init(&entry->mutex, NULL);
    entry->ref_count = 1;
    entry->next = g_file_mutexes;
    g_file_mutexes = entry;
    
    pthread_mutex_unlock(&g_mutex_map_lock);
    return &entry->mutex;
}

// Release mutex reference
void release_file_mutex(const char *path) {
    pthread_mutex_lock(&g_mutex_map_lock);
    
    file_mutex_entry_t **ptr = &g_file_mutexes;
    while (*ptr) {
        if (strcmp((*ptr)->path, path) == 0) {
            (*ptr)->ref_count--;
            if ((*ptr)->ref_count == 0) {
                file_mutex_entry_t *to_free = *ptr;
                *ptr = (*ptr)->next;
                pthread_mutex_destroy(&to_free->mutex);
                free(to_free);
            }
            break;
        }
        ptr = &(*ptr)->next;
    }
    
    pthread_mutex_unlock(&g_mutex_map_lock);
}

// Protocol commands
#define CMD_PING 0x01
#define CMD_LIST_DIR 0x03
#define CMD_DELETE_FILE 0x05
#define CMD_START_UPLOAD 0x10
#define CMD_UPLOAD_CHUNK 0x11
#define CMD_END_UPLOAD 0x12
#define CMD_DOWNLOAD_FILE 0x13
#define CMD_GET_RUNNING_APPS 0x36
#define CMD_KILL_APP 0x37
#define CMD_LAUNCH_GAME 0x44

// Payload self-update: the running server pushes a newer ELF to the local
// payload loader (elfldr raw-socket protocol — identical to what the PC
// client does during deploy). The spawned instance sweeps every stale
// "payload*" process and binds the port — no explicit handoff needed.
#define UPDATE_MARKER      "/data/trophy_manager/state/update/update.marker"
// Trophy viewer (NpTrophy V2) — read-only for now: lists every registered
// trophy set and ships the raw tropconf/tropmeta JSON + TRPTITLE.DAT so the
// client can render names/tiers/timestamps.
#define CMD_TROPHY_LIST    0x80  // → RESP_DATA framed blob (see handle_trophy_list)
#define CMD_TROPHY_UNLOCK  0x82  // "unlock:<id|all>" / "lock:<id>" via trophy daemon
#define CMD_TROPHY_ICON    0x81  // "NPWR|entry.png" → RESP_DATA raw PNG bytes

// Remote Play — service enable + PIN pairing (sceRegMgr + libSceRemoteplay,
// resolved at runtime). See the REMOTE PLAY section above handle_remoteplay.

#define CMD_SHUTDOWN 0xFF

// Check whether the peer address of a connected socket is a loopback one.
// Used to gate the CMD_SHUTDOWN kill switch to the console itself.
static bool is_local_connection(int sock) {
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    if (getpeername(sock, (struct sockaddr*)&ss, &slen) != 0)
        return false;
    if (ss.ss_family == AF_INET) {
        struct sockaddr_in *in4 = (struct sockaddr_in*)&ss;
        uint32_t addr = ntohl(in4->sin_addr.s_addr);
        return (addr >> 24) == 127;  // 127.0.0.0/8
    }
    if (ss.ss_family == AF_INET6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6*)&ss;
        return IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr);
    }
    return false;
}

// Forward declaration
void send_progress_message(const char *msg);
static void payload_restore_privileges(void);   // defined in main() section

// The background delete/mount threads report progress over the socket of the
// client that started them. g_client_sock is guarded by g_progress_mutex and
// ownership is transferred with claim/release so a recycled fd is never
// written to by a stale thread.
static int g_client_sock = 0;
static pthread_mutex_t g_progress_mutex = PTHREAD_MUTEX_INITIALIZER;

static void progress_socket_clear(int sock) {
    pthread_mutex_lock(&g_progress_mutex);
    if (g_client_sock == sock) g_client_sock = 0;
    pthread_mutex_unlock(&g_progress_mutex);
}

// Kernel notification request — 3120-byte buffer, message at offset 45.
// When byte 44 (use_icon_uri) is set, the URI at offset 1069 supplies the
// icon, e.g. "cxml://psnotification/tex_icon_system" (PS4-Notify layout).
typedef struct notify_request {
    int32_t type;             // 0x00 = 0
    int32_t unk1[3];          // 0x04..0x0F
    int32_t target_id;        // 0x10 = -1 → all users
    int32_t unk2[5];          // 0x14..0x27
    int32_t unk3;             // 0x28 = 0
    uint8_t use_icon_uri;     // 0x2C
    char    message[3075];    // 0x2D — icon URI goes at absolute offset 1069
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);

void send_notification_ex(const char *msg, const char *icon_uri) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    req.target_id = -1;
    strncpy(req.message, msg, sizeof(req.message) - 1);
    if (icon_uri) {
        req.use_icon_uri = 1;
        // icon URI lives at absolute offset 1069 (inside the message region)
        strncpy(req.message + (1069 - 45), icon_uri,
                sizeof(req.message) - (1069 - 45) - 1);
    }
    dbg_log("notify> kernel call\n");
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
    dbg_log("notify< ok\n");
}

void send_notification(const char *msg) {
    send_notification_ex(msg, NULL);
}

// ============================================================================
// Rich system notifications (the "pretty" right-side banner, etaHEN-style)
// ============================================================================
//
// sceKernelSendNotificationRequest only produces the small "Debug:" toast on
// the left. The nice banner is sceNotificationSend(userId, isLogged, json)
// from libSceNotification — resolved at RUNTIME so the ELF never depends on
// the module being present. Falls back to the debug toast when unavailable.

#include "icon_data.h"   // g_trophy_icon_png / g_trophy_icon_png_len (trophy icon)

// Notification icons resolve under /user/data — the notification daemon
// cannot read /data (proven working path from the JB notification archive).
// NOTE: the notification daemon caches icons by URL — bump the filename when
// the icon changes or the old image keeps showing from cache.
#define TM_ICON_PATH "/user/data/trophy_manager/icon.png"  // same folder as /data/trophy_manager
#define SCE_NOTIF_SYSTEM_USER 0xFE

static int (*g_sceNotificationSend)(int, int, const char*);
static int g_notif_tried = 0;

static void resolve_sce_notif(void) {
    if (g_notif_tried) return;
    g_notif_tried = 1;
    static const char *paths[] = {
        "libSceNotification.sprx",
        "/system/common/lib/libSceNotification.sprx",
        "/system/vsh/libSceNotification.sprx",
        "/preinst2/common/lib/libSceNotification.sprx",
        "/preinst2/vsh/libSceNotification.sprx",
        NULL
    };
    for (int i = 0; paths[i]; i++) {
        void *h = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            g_sceNotificationSend = (int (*)(int,int,const char*))
                dlsym(h, "sceNotificationSend");
            if (g_sceNotificationSend) return;
        }
    }
    // kernel_dynlib fallback (module may be loaded under another context)
    uint32_t mod = 0;
    if (krpc_dynlib_handle(getpid(), "libSceNotification.sprx", &mod) == 0 && mod) {
        char nid[12];
        nid_encode("sceNotificationSend", nid);
        void *vp = krpc_resolve_sym(getpid(), mod, nid);
        if (vp) g_sceNotificationSend = (int (*)(int,int,const char*))vp;
    }
}

// Drop the embedded icon so the notification service can
// reach it by file URL (rewritten each boot — it's ~700 bytes).
static void install_icon(void) {
    FILE *f = fopen(TM_ICON_PATH, "wb");
    if (f) { fwrite(g_trophy_icon_png, 1, g_trophy_icon_png_len, f); fclose(f); }
}

// ---- Home-screen tile → embedded Web UI ------------------------------------
// Payload Manager style: an "app launcher" shortcut — just param.json +
// icon0.png under /user/app/<id>/sce_sys, NO eboot.bin. The param's
// applicationCategoryType=0x10000 marks it an app launcher and deeplinkUri
// points at our embedded web UI, so tapping the tile opens the browser to
// http://127.0.0.1:<webui> — the live menu. register_title() (daemon IPC)
// registers it → the home screen notifies itself (tile appears, no UI kill).
#define WEBUI_TILE_DIR   "/user/app/PSUI00001"
#define WEBUI_TILE_TITLE "PSUI00001"
// Same method as ps5-payload-manager (itsPLK, GPL-3.0): the console's own
// installer adds the tile, so the home screen is told about it.
extern int sceAppInstUtilTerminate(void);
#define TILE_MARK "/data/trophy_manager/state/tile.txt"

static int tile_install_work(const char *param_json) {
    int rc = sceAppInstUtilInitialize();
    if (rc) return rc;
    mkdir(WEBUI_TILE_DIR, 0755);
    mkdir(WEBUI_TILE_DIR "/sce_sys", 0755);
    rc = -1;
    FILE *f = fopen(WEBUI_TILE_DIR "/sce_sys/param.json", "w");
    FILE *g = fopen(WEBUI_TILE_DIR "/sce_sys/icon0.png", "wb");
    int wrote = f && g && fputs(param_json, f) >= 0 &&
                fwrite(g_trophy_icon_png, 1, g_trophy_icon_png_len, g) == g_trophy_icon_png_len;
    if (f && fclose(f) != 0) wrote = 0;
    if (g && fclose(g) != 0) wrote = 0;
    if (wrote) {
        resolve_appinstutil();
        rc = g_sceAppInstUtilAppInstallTitleDir
                 ? g_sceAppInstUtilAppInstallTitleDir(WEBUI_TILE_TITLE, "/user/app/", 0)
                 : sceAppInstUtilAppInstallAll(0);
    }
    sceAppInstUtilTerminate();
    return rc;
}

static void install_webui_tile(int port) {
    char param_json[512], seen[512] = "";
    snprintf(param_json, sizeof(param_json),
        "{\"titleId\":\"" WEBUI_TILE_TITLE "\","
        "\"applicationCategoryType\":65536,"
        "\"deeplinkUri\":\"http://127.0.0.1:%d/\","
        "\"localizedParameters\":{\"defaultLanguage\":\"en-US\","
        "\"en-US\":{\"titleName\":\"Trophy Manager\"}}}", port);
    FILE *m = fopen(TILE_MARK, "r");
    if (m) { size_t n = fread(seen, 1, sizeof(seen) - 1, m); seen[n] = 0; fclose(m); }
    struct stat st;
    if (!strcmp(seen, param_json) && stat(WEBUI_TILE_DIR "/sce_sys/param.json", &st) == 0)
        return;   // already installed
    int rc = wdg_fn_call((void*)tile_install_work, param_json, NULL, NULL, NULL, 30000);
    char msg[64];
    snprintf(msg, sizeof(msg), "tile install rc=0x%X", rc);
    send_progress_message(msg);
    if (rc != 0) { send_notification("Trophy Manager: home screen tile not added"); return; }
    m = fopen(TILE_MARK, "w");
    if (m) { fputs(param_json, m); fclose(m); }
}

void send_notification_pretty(const char *body, const char *sub) {
    resolve_sce_notif();
    char fallback[256];
    if (!g_sceNotificationSend) {
        snprintf(fallback, sizeof(fallback), "%s\n%s", body, sub);
        send_notification(fallback);
        return;
    }
    time_t now = time(NULL);
    struct tm tmv;
    gmtime_r(&now, &tmv);
    char ts[40];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S.000Z", &tmv);
    char json[2048];
    snprintf(json, sizeof(json),
        "{\"rawData\":{"
        "\"viewTemplateType\":\"InteractiveToastTemplateB\","
        "\"channelType\":\"Downloads\","
        "\"useCaseId\":\"IDC\","
        "\"toastOverwriteType\":\"No\","
        "\"isImmediate\":true,"
        "\"priority\":100,"
        "\"viewData\":{"
        "\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":\"%s\",\"iconSize\":\"Square\"}},"
        "\"message\":{\"body\":\"%s\"},"
        "\"subMessage\":{\"body\":\"%s\"}"
        "},"
        "\"platformViews\":{\"previewDisabled\":{\"viewData\":{"
        "\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":\"%s\",\"iconSize\":\"Square\"}},"
        "\"message\":{\"body\":\"%s\"}"
        "}}}"
        "},"
        "\"createdDateTime\":\"%s\","
        "\"localNotificationId\":\"%ld\"}",
        TM_ICON_PATH, body, sub, TM_ICON_PATH, body, ts, (long)now);
    if (g_sceNotificationSend(SCE_NOTIF_SYSTEM_USER, 1, json) != 0) {
        snprintf(fallback, sizeof(fallback), "%s\n%s", body, sub);
        send_notification(fallback);
    }
}

// ---------------- COPY DIRECTORY ----------------
// One reusable 2MB buffer shared by copy_dir() and copy_sce_sys_to_appmeta()
// (was malloc/free per file) 
static char* g_copy_buf = NULL;

// Copy a single file (dump_installer style)
static int copy_file(const char* src, const char* dst) {
    struct stat st;
    if (stat(src, &st) != 0 || !S_ISREG(st.st_mode)) return -1;

    int fd_in = open(src, O_RDONLY);
    if (fd_in < 0) return -1;
    
    int fd_out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode | 0600);
    if (fd_out < 0) { 
        close(fd_in); 
        return -1; 
    }

    if (!g_copy_buf) {
        g_copy_buf = (char*)malloc(2097152);
    }
    
    if (!g_copy_buf) {
        close(fd_in);
        close(fd_out);
        return -1;
    }

    size_t copied = 0;
    ssize_t n;
    while ((n = read(fd_in, g_copy_buf, 2097152)) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(fd_out, g_copy_buf + off, (size_t)(n - off));
            if (w <= 0) break;
            off += w;
            copied += w;
        }
        if (off < n) break;
    }

    close(fd_in);
    close(fd_out);

    return (copied == (size_t)st.st_size) ? 0 : -1;
}

// Register/unregister a title directly in app.db — used ONLY when etaHEN is
// absent (daemon IPC would wedge). Watchdog-guarded like every risky call.
typedef struct { int mode; char title_id[16]; char game_path[PATH_MAX]; int rc; }
    appdb_job_t;

// ---------------- SFO READER FOR PS4 ----------------
typedef struct {
    uint16_t key_offset;
    uint16_t type;
    uint32_t size;
    uint32_t max_size;
    uint32_t data_offset;
} sfo_entry_t;

// ============================================================================
// GAME MOUNTING FUNCTIONS - END
// ============================================================================

typedef struct {
    int sock;
    int upload_fd;  // File descriptor for direct write (faster than FILE*)
    pthread_mutex_t *file_mutex;  // Per-file mutex
    char upload_path[MAX_PATH];
    uint64_t upload_size;
    uint64_t upload_received;
    uint64_t current_offset;  // Current write offset for pwrite() - set by START_UPLOAD
    // Shell session
    FILE *shell_pipe;
    pid_t shell_pid;
    bool shell_active;
    char shell_cwd[MAX_PATH];
    bool upload_aborted;  // Set when a chunk write fails - server then rejects further chunks
    uint8_t *dl_buf;  // Per-session download buffer (lazy-allocated, 16MB)
} client_session_t;

// Cap concurrent client sessions: each thread allocates an 8MB command
// buffer, so unbounded connection storms could exhaust PS5 memory. The
// desktop client uses up to 24 parallel uploads, so the cap sits above that
// (same worst-case memory as v6.0) and only rejects real connection floods.
#define MAX_CLIENT_SESSIONS 96  // 28 task conns + up to 16 chunk workers + UI needs headroom
static int g_active_sessions = 0;

// Reliable send - loops until all bytes are sent or error
static ssize_t send_all(int sock, const void *buf, size_t len) {
    const uint8_t *ptr = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, ptr + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += n;
    }
    return (ssize_t)sent;
}

// Send response - combined header+data in single send for speed
void send_response(int sock, uint8_t response, const void *data, uint32_t data_len) {
    // Combine header and data into single buffer for single send()
    size_t total_len = 5 + data_len;
    uint8_t *combined = malloc(total_len);
    if (!combined) {
        // Fallback to separate sends
        uint8_t header[5];
        header[0] = response;
        memcpy(header + 1, &data_len, 4);
        send_all(sock, header, 5);
        if (data && data_len > 0) {
            send_all(sock, data, data_len);
        }
        return;
    }
    
    combined[0] = response;
    memcpy(combined + 1, &data_len, 4);
    if (data && data_len > 0) {
        memcpy(combined + 5, data, data_len);
    }
    
    send_all(sock, combined, total_len);
    free(combined);
}

// Send OK response
void send_ok(int sock, const char *msg) {
    uint32_t len = msg ? strlen(msg) : 0;
    send_response(sock, RESP_OK, msg, len);
}

// Send error response
void send_error(int sock, const char *msg) {
    uint32_t len = msg ? strlen(msg) : 0;
    send_response(sock, RESP_ERROR, msg, len);
}

// Normalize path by removing double slashes
void normalize_path(char *path) {
    char *src = path;
    char *dst = path;
    int prev_slash = 0;
    
    while (*src) {
        if (*src == '/') {
            if (!prev_slash) {
                *dst++ = *src;
            }
            prev_slash = 1;
        } else {
            *dst++ = *src;
            prev_slash = 0;
        }
        src++;
    }
    *dst = '\0';
}

// Recursive directory creation
int mkdir_recursive(const char *path) {
    char tmp[MAX_PATH];
    char *p = NULL;
    size_t len;

    snprintf(tmp, sizeof(tmp), "%s", path);
    normalize_path(tmp);  // Remove any double slashes
    len = strlen(tmp);
    if (tmp[len - 1] == '/') {
        tmp[len - 1] = 0;
    }

    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
                return -1;
            }
            chmod(tmp, 0777);
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
        return -1;
    }
    chmod(tmp, 0777);
    return 0;
}

// Send progress message to client (thread-safe)
// The client sockets run with NO send timeout (infinite) for bulk transfers —
// so a blocking send_all() here could hold g_progress_mutex forever when the
// client died mid-operation. poll() first: if the socket is not writable
// within 300 ms, drop this message and detach the socket so later messages
// stop trying instantly.
void send_progress_message(const char *msg) {
    dbg_log("prog> "); dbg_log(msg); dbg_log("\n");
    pthread_mutex_lock(&g_progress_mutex);
    int s = g_client_sock;
    if (s > 0) {
        struct pollfd pfd;
        pfd.fd = s;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, 300) == 1 && (pfd.revents & POLLOUT)) {
            uint8_t header[5];
            header[0] = RESP_PROGRESS;
            uint32_t len = strlen(msg) + 1;
            memcpy(header + 1, &len, 4);
            if (send_all(s, header, 5) < 0 || send_all(s, msg, len) < 0)
                g_client_sock = 0;
        } else {
            g_client_sock = 0;   // dead or wedged — stop blocking on it
        }
    }
    pthread_mutex_unlock(&g_progress_mutex);
}

// Handle PING
void handle_ping(client_session_t *session) {
    send_ok(session->sock, "PONG");
}

#include <sys/disk.h>

// Handle LIST_DIR - Optimized version using d_type only (no stat for dirs)
static int tm_path_ok(const char *p, int write);

void handle_list_dir(client_session_t *session, const char *path) {
    if (!tm_path_ok(path, 0)) { send_error(session->sock, "path not allowed"); return; }
    char norm_path[MAX_PATH];
    snprintf(norm_path, sizeof(norm_path), "%s", path);
    normalize_path(norm_path);
    
    DIR *dir = opendir(norm_path);
    if (!dir) {
        int32_t count = 0;
        send_response(session->sock, RESP_DATA, &count, 4);
        return;
    }
    
    // Start at 256KB and GROW if a directory needs more room instead of
    // silently truncating the listing (directories with many/long names).
    size_t buf_size = 256 * 1024;
    uint8_t *buffer = malloc(buf_size);
    if (!buffer) {
        closedir(dir);
        int32_t count = 0;
        send_response(session->sock, RESP_DATA, &count, 4);
        return;
    }
    
    uint8_t *ptr = buffer + 4;
    int32_t entry_count = 0;
    
    struct dirent *entry;
    char full_path[MAX_PATH];
    
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        
        uint16_t name_len = (uint16_t)strlen(entry->d_name);
        size_t needed = 1 + 2 + name_len + 8 + 8 + 4;
        
        if ((size_t)(ptr - buffer) + needed > buf_size) {
            // Try to grow the buffer (up to 32MB) rather than dropping entries
            if (buf_size >= 32 * 1024 * 1024) {
                break;  // Absurdly large directory - hard cap reached
            }
            size_t used = (size_t)(ptr - buffer);
            size_t new_size = buf_size * 2;
            uint8_t *grown = realloc(buffer, new_size);
            if (!grown) break;
            buffer = grown;
            buf_size = new_size;
            ptr = buffer + used;
        }
        
        // Determine type and get file size + permission bits
        uint8_t type = 0;
        uint64_t size = 0;
        uint64_t timestamp = 0;
        uint32_t mode = 0777;
        
        snprintf(full_path, sizeof(full_path), "%s/%s", norm_path, entry->d_name);
        struct stat st;
        int stat_ok = (stat(full_path, &st) == 0);
        
        if (entry->d_type == DT_DIR) {
            type = 1;
        } else if (entry->d_type == DT_UNKNOWN) {
            // d_type not supported on this filesystem - use stat() as fallback
            if (stat_ok && S_ISDIR(st.st_mode)) type = 1;
        }
        if (stat_ok) {
            if (type == 0) size = st.st_size;
            timestamp = st.st_mtime;
            mode = (uint32_t)(st.st_mode & 0777);
        }
        
        *ptr++ = type;
        memcpy(ptr, &name_len, 2);
        ptr += 2;
        memcpy(ptr, entry->d_name, name_len);
        ptr += name_len;
        memcpy(ptr, &size, 8);
        ptr += 8;
        memcpy(ptr, &timestamp, 8);
        ptr += 8;
        memcpy(ptr, &mode, 4);
        ptr += 4;
        
        entry_count++;
    }
    
    closedir(dir);
    memcpy(buffer, &entry_count, 4);
    send_response(session->sock, RESP_DATA, buffer, (uint32_t)(ptr - buffer));
    free(buffer);
}

// Handle DELETE_FILE
// The network file commands only reach what the trophy app uses.
static int tm_path_ok(const char *p, int write) {
    if (p[0] != '/' || strstr(p, "/..")) return 0;
    if (!strncmp(p, "/user/home/", 11)) {
        if (!write) return 1;
        const char *s = p + 11;
        if (strspn(s, "0123456789abcdefABCDEF") != 8 || s[8] != '/') return 0;
        s += 9;
        return !strncmp(s, "trophy/", 7) || !strncmp(s, "trophy2/", 8) ||
               !strncmp(s, "np_uds/", 7) || !strncmp(s, "trophy_ui/", 10);
    }
    if (write) return 0;
    static const char *const roots[] = { "/user/home", "/user/app", "/user/trophy", "/user/trophy2",
        "/mnt/ext0/user/app", "/mnt/ext1/user/app", "/system_data/priv", "/data/trophy_manager" };
    for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        size_t n = strlen(roots[i]);
        if (!strncmp(p, roots[i], n) && (!p[n] || p[n] == '/')) return 1;
    }
    return 0;
}

void handle_delete_file(client_session_t *session, const char *path) {
    char normalized_path[MAX_PATH];
    snprintf(normalized_path, sizeof(normalized_path), "%s", path);
    normalize_path(normalized_path);
    
    if (!tm_path_ok(normalized_path, 1)) { send_error(session->sock, "path not allowed"); return; }
    if (unlink(normalized_path) == 0) {
        send_ok(session->sock, "File deleted");
    } else {
        send_error(session->sock, "Failed to delete file");
    }
}

// Handle START_UPLOAD (with optional chunk offset for parallel upload)
void handle_start_upload(client_session_t *session, const uint8_t *data, uint32_t data_len) {
    if (session->upload_fd >= 0) {
        close(session->upload_fd);
        session->upload_fd = -1;
        // Release previous file mutex to prevent leak
        if (session->file_mutex) {
            release_file_mutex(session->upload_path);
            session->file_mutex = NULL;
        }
    }
    
    // Parse path, size, and optional offset
    const char *path = (const char *)data;
    uint32_t path_len = strlen(path);
    if (path_len + 9 > data_len) {
        send_error(session->sock, "Invalid upload request");
        return;
    }
    
    // Normalize path to remove double slashes
    char norm_path[MAX_PATH];
    snprintf(norm_path, sizeof(norm_path), "%s", path);
    normalize_path(norm_path);
    if (!tm_path_ok(norm_path, 1)) { send_error(session->sock, "path not allowed"); return; }
    
    uint64_t file_size;
    memcpy(&file_size, data + path_len + 1, 8);
    
    // Check for optional offset (for chunked parallel upload)
    uint64_t chunk_offset = 0;
    if (path_len + 17 <= data_len) {
        memcpy(&chunk_offset, data + path_len + 9, 8);
    }
    
    // Create parent directories
    char parent[MAX_PATH];
    strncpy(parent, norm_path, sizeof(parent) - 1);
    parent[sizeof(parent) - 1] = '\0';
    char *last_slash = strrchr(parent, '/');
    if (last_slash) {
        *last_slash = '\0';
        mkdir_recursive(parent);
    }
    
    // Get per-file mutex for this specific file
    session->file_mutex = get_file_mutex(norm_path);
    if (!session->file_mutex) {
        send_error(session->sock, "Cannot allocate file mutex");
        return;
    }
    
    // CRITICAL: Lock mutex BEFORE opening file to prevent race condition
    // when multiple threads try to create the same file simultaneously
    pthread_mutex_lock(session->file_mutex);
    
    // Open file for writing using direct syscalls (faster than FILE*)
    // For chunked uploads, we need to pre-allocate the file on first chunk
    if (chunk_offset > 0) {
        // Subsequent chunk: open existing file
        session->upload_fd = open(norm_path, O_WRONLY);
        if (session->upload_fd >= 0) {
            // Seek to chunk offset
            lseek(session->upload_fd, chunk_offset, SEEK_SET);
        }
    } else {
        // First chunk or small file: create new file
        session->upload_fd = open(norm_path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
        if (session->upload_fd >= 0 && file_size > 100 * 1024 * 1024) {
            // Large file - pre-allocate full size for chunked upload
            if (lseek(session->upload_fd, file_size - 1, SEEK_SET) < 0 || write(session->upload_fd, "", 1) != 1) {
                // Pre-allocation failed - likely disk full
                close(session->upload_fd);
                session->upload_fd = -1;
                pthread_mutex_unlock(session->file_mutex);
                release_file_mutex(norm_path);
                session->file_mutex = NULL;
                unlink(norm_path); // Remove partial file
                send_error(session->sock, "Disk full - cannot pre-allocate file");
                return;
            }
            
            // Seek back to beginning
            lseek(session->upload_fd, 0, SEEK_SET);
        }
    }
    
    pthread_mutex_unlock(session->file_mutex);
    
    if (session->upload_fd < 0) {
        int err = errno;
        release_file_mutex(norm_path);
        session->file_mutex = NULL;
        char ebuf[128];
        snprintf(ebuf, sizeof(ebuf), "Cannot create file: errno=%d (%s)", err, strerror(err));
        send_error(session->sock, ebuf);
        return;
    }
    
    strncpy(session->upload_path, norm_path, sizeof(session->upload_path) - 1);    session->upload_size = file_size;
    session->upload_received = chunk_offset;
    session->current_offset = chunk_offset;  // Set write offset for pwrite()
    session->upload_aborted = false;
    
    // Increase socket receive buffer for this upload session
    int huge_buf = 16 * 1024 * 1024; // 16MB receive buffer - matches download optimization
    setsockopt(session->sock, SOL_SOCKET, SO_RCVBUF, &huge_buf, sizeof(huge_buf));
    
    send_response(session->sock, RESP_READY, NULL, 0);
}

// Handle UPLOAD_CHUNK
void handle_upload_chunk(client_session_t *session, const uint8_t *data, uint32_t data_len) {
    if (session->upload_fd < 0 || !session->file_mutex) {
        send_error(session->sock, "No upload in progress");
        return;
    }
    
    // After a failed write we are desynced (the client already pushed bytes
    // it thinks we consumed). Fail fast and hard-close the connection so both
    // sides resynchronize with a fresh socket instead of garbage.
    if (session->upload_aborted) {
        send_error(session->sock, "Upload aborted (previous write failed)");
        close(session->sock);
        session->sock = -1;
        return;
    }
    
    // Use pwrite() for TRUE PARALLEL WRITES - no mutex needed!
    // pwrite() is thread-safe and writes to specific offset without moving file position
    // This allows multiple connections to write different chunks simultaneously
    ssize_t written = pwrite(session->upload_fd, data, data_len, session->current_offset);
    
    if (written != data_len) {
        int err = errno;
        char ebuf[128];
        snprintf(ebuf, sizeof(ebuf), "Write failed: errno=%d (%s)", err, strerror(err));
        send_error(session->sock, ebuf);
        close(session->upload_fd);
        session->upload_fd = -1;
        release_file_mutex(session->upload_path);
        session->file_mutex = NULL;
        session->upload_aborted = true;
        return;
    }
    
    // Update current offset for next write
    session->current_offset += written;
    
    // Update total received bytes for progress tracking
    session->upload_received += written;
    
    // No response - zero blocking for maximum speed
}

// Handle END_UPLOAD
void handle_end_upload(client_session_t *session) {
    if (session->upload_fd < 0) {
        send_error(session->sock, "No upload in progress");
        return;
    }
    
    // Direct close syscall (no buffering to flush)
    close(session->upload_fd);
    session->upload_fd = -1;
    
    if (session->file_mutex) {
        release_file_mutex(session->upload_path);
        session->file_mutex = NULL;
    }
    
    chmod(session->upload_path, 0777);
    
    send_ok(session->sock, "Upload complete");
}

// Handle DOWNLOAD_FILE
void handle_download_file(client_session_t *session, const char *path) {
    char norm_path[MAX_PATH];
    snprintf(norm_path, sizeof(norm_path), "%s", path);
    normalize_path(norm_path);
    
    if (!tm_path_ok(norm_path, 0)) { send_error(session->sock, "path not allowed"); return; }
    int fd = open(norm_path, O_RDONLY);
    if (fd < 0) {
        send_error(session->sock, "Cannot open file");
        return;
    }
    
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        send_error(session->sock, "Cannot stat file");
        return;
    }
    
    // Send file size first
    uint64_t file_size = st.st_size;
    send_response(session->sock, RESP_DATA, &file_size, sizeof(file_size));
    
    // Manual read/write loop for maximum sustained throughput
    // FreeBSD sendfile has TCP congestion issues with large files
    // Per-session 16MB buffer — the old static shared buffer caused data
    // corruption when two clients downloaded simultaneously.
    if (!session->dl_buf) {
        session->dl_buf = malloc(BUFFER_SIZE);
        if (!session->dl_buf) {
            close(fd);
            send_error(session->sock, "Out of memory");
            return;
        }
    }

    ssize_t n;
    while ((n = read(fd, session->dl_buf, BUFFER_SIZE)) > 0) {
        ssize_t sent = 0;
        while (sent < n) {
            ssize_t s = send(session->sock, session->dl_buf + sent, n - sent, 0);
            if (s <= 0) {
                close(fd);
                return;
            }
            sent += s;
        }
    }
    
    close(fd);
}

// ============================================================================
// SAVE MANAGER (garlic-savemgr style, adapted for the suite protocol)
//
// Scans individual save IMAGE files (not just title dirs), mounts them
// DECRYPTED at SAVE_MNT via sceFsMountSaveData so the regular file commands
// (LIST_DIR / DOWNLOAD / UPLOAD / DELETE / RENAME) can browse and edit the
// plaintext contents, then unmounts — the modified image is written back to
// its original location.
//
// sceFs* symbols are resolved at RUNTIME (dlopen, kernel_dynlib fallback)
// because libSceFsInternalForVsh isn't guaranteed to be a resolvable NEEDED
// dep under every loader — hard-linking it would kill the ELF under
// restrictive loaders.
// ============================================================================
#define SAVE_MNT        "/data/trophy_manager/state/mnt"
#define SAVE_LOCAL_DIR  "/data/trophy_manager/save_files"
#define PFS_DECRYPT_KEK 0xc0845302
#define SAVE_KEYBUF_LEN 0x200

typedef struct { uint8_t reserved; char *budgetid; } save_mount_opt_t;

static int (*g_sceFsInitMountSaveDataOpt)(save_mount_opt_t*) = NULL;
static int (*g_sceFsInitUmountSaveDataOpt)(save_mount_opt_t*) = NULL;
static int (*g_sceFsMountSaveData)(save_mount_opt_t*, const char*, const char*, void*) = NULL;
static int (*g_sceFsUmountSaveData)(save_mount_opt_t*, const char*, void*, int) = NULL;
static int (*g_sceFsInitMountGamePkgOpt)(save_mount_opt_t*) = NULL;
static int (*g_sceFsMountGamePkg)(save_mount_opt_t*, const char*, const char*, void*) = NULL;
static int (*g_sceFsInitMountDownloadDataOpt)(save_mount_opt_t*) = NULL;
static int (*g_sceFsMountDownloadData)(save_mount_opt_t*, const char*, const char*, void*) = NULL;
static int g_savefs_resolved = 0;

static pthread_mutex_t g_save_mtx = PTHREAD_MUTEX_INITIALIZER;
static int  g_save_mounted = 0;
static int  g_save_is_ps4 = 0;
static char g_save_src[PATH_MAX] = {0};     // original image path
static char g_save_local[PATH_MAX] = {0};   // image actually mounted (staging copy under /data)
static save_mount_opt_t g_save_mopt;
static uint8_t *g_save_keybuf = NULL;       // heap — survives parked wdg workers

static int resolve_savefs(void) {
    if (g_savefs_resolved)
        return g_sceFsMountSaveData != NULL && g_sceFsUmountSaveData != NULL;

    // Try dlopen first — loads the module if absent and gives plain dlsym.
    static const char *paths[] = {
        "/system/vsh/libSceFsInternalForVsh.sprx",
        "/system/common/lib/libSceFsInternalForVsh.sprx",
        "/preinst2/vsh/libSceFsInternalForVsh.sprx",
        "/preinst2/common/lib/libSceFsInternalForVsh.sprx",
        "libSceFsInternalForVsh.sprx",
        NULL
    };
    void *h = NULL;
    const char *used = NULL;
    for (int i = 0; paths[i] && !h; i++) {
        h = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
        if (h) used = paths[i];
    }
    if (h) {
        g_sceFsInitMountSaveDataOpt  = (int (*)(save_mount_opt_t*))dlsym(h, "sceFsInitMountSaveDataOpt");
        g_sceFsInitUmountSaveDataOpt = (int (*)(save_mount_opt_t*))dlsym(h, "sceFsInitUmountSaveDataOpt");
        g_sceFsMountSaveData         = (int (*)(save_mount_opt_t*, const char*, const char*, void*))dlsym(h, "sceFsMountSaveData");
        g_sceFsUmountSaveData        = (int (*)(save_mount_opt_t*, const char*, void*, int))dlsym(h, "sceFsUmountSaveData");
        g_sceFsInitMountGamePkgOpt   = (int (*)(save_mount_opt_t*))dlsym(h, "sceFsInitMountGamePkgOpt");
        g_sceFsMountGamePkg          = (int (*)(save_mount_opt_t*, const char*, const char*, void*))dlsym(h, "sceFsMountGamePkg");
        g_sceFsMountDownloadData     = (int (*)(save_mount_opt_t*, const char*, const char*, void*))dlsym(h, "sceFsMountDownloadData");
        g_sceFsInitMountDownloadDataOpt = (int (*)(save_mount_opt_t*))dlsym(h, "sceFsInitMountDownloadDataOpt");
    }

    // Fallback: module may already be loaded in our process under a different
    // loader context — find its handle and resolve by NID (nid_encode works
    // for any symbol name).
    if (!g_sceFsMountSaveData) {
        uint32_t mod = 0;
        if (krpc_dynlib_handle(getpid(), "libSceFsInternalForVsh.sprx", &mod) == 0 && mod) {
            char nid[12];
            void *vp;
            nid_encode("sceFsInitMountSaveDataOpt", nid);
            vp = krpc_resolve_sym(getpid(), mod, nid);
            if (vp) g_sceFsInitMountSaveDataOpt = (void*)vp;
            nid_encode("sceFsInitUmountSaveDataOpt", nid);
            vp = krpc_resolve_sym(getpid(), mod, nid);
            if (vp) g_sceFsInitUmountSaveDataOpt = (void*)vp;
            nid_encode("sceFsMountSaveData", nid);
            vp = krpc_resolve_sym(getpid(), mod, nid);
            if (vp) g_sceFsMountSaveData = (void*)vp;
            nid_encode("sceFsUmountSaveData", nid);
            vp = krpc_resolve_sym(getpid(), mod, nid);
            if (vp) g_sceFsUmountSaveData = (void*)vp;
        }
    }

    g_savefs_resolved = 1;
    (void)used;
    return g_sceFsMountSaveData && g_sceFsInitMountSaveDataOpt &&
           g_sceFsUmountSaveData && g_sceFsInitUmountSaveDataOpt;
}

// Read 0x60 bytes at `off` from `path` into dst. Returns 0 on success.
static int save_pread60(const char *path, off_t off, uint8_t *dst) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = pread(fd, dst, 0x60, off);
    close(fd);
    return n == 0x60 ? 0 : -1;
}

// Decrypt the 0x20-byte PFS key: caller has placed the encrypted blob at
// keybuf+0x20; after the ioctl the key sits at keybuf+0x60.
// Heap buffer — the ioctl writes beyond the declared struct bounds on some
// FWs and would smash a stack frame.
static int save_decrypt_key(uint8_t *keybuf) {
    int fd = open("/dev/pfsmgr", O_RDWR);
    if (fd < 0) return -1;
    int r = ioctl(fd, PFS_DECRYPT_KEK, keybuf);
    close(fd);
    return r;
}

// Core mount. Runs under g_save_mtx. Returns 0 or -1 with g_save_err filled.
static char g_save_err[256] = {0};
static int save_mount_internal(const char *src) {
    g_save_err[0] = 0;
    if (g_save_mounted) { snprintf(g_save_err, sizeof(g_save_err), "Another save is already mounted at %s", SAVE_MNT); return -1; }

    // Stale mountpoint from a previous run? Clear it first.
    {
        struct stat ma, mb;
        if (stat(SAVE_MNT, &ma) == 0 && stat("/data", &mb) == 0 && ma.st_dev != mb.st_dev) {
            resolve_savefs();
            if (g_sceFsUmountSaveData && g_sceFsInitUmountSaveDataOpt) {
                save_mount_opt_t uopt;
                memset(&uopt, 0, sizeof(uopt));
                g_sceFsInitUmountSaveDataOpt(&uopt);
                signal(SIGPIPE, SIG_DFL);
                // Sealed-image fs calls are gated on the save-manager authid
                // (garlic keeps it for the whole lifecycle).
                pid_t me = getpid();
                uint64_t oa = kernel_get_ucred_authid(me);
                if (oa) kernel_set_ucred_authid(me, 0x4800000000000010ULL);
                wdg_fn_call((void*)g_sceFsUmountSaveData, &uopt, (void*)SAVE_MNT, NULL, NULL, 20000);
                if (oa) kernel_set_ucred_authid(me, oa);
                sync();
            }
        }
    }

    if (!resolve_savefs()) {
        snprintf(g_save_err, sizeof(g_save_err), "libSceFsInternalForVsh not available on this system");
        return -1;
    }

    // PS4 image detection (garlic: first byte 0x01 => PS4 sealed-key format)
    int fd = open(src, O_RDONLY);
    if (fd < 0) { snprintf(g_save_err, sizeof(g_save_err), "Cannot open %s", src); return -1; }
    uint8_t b0 = 0;
    if (read(fd, &b0, 1) != 1) { close(fd); snprintf(g_save_err, sizeof(g_save_err), "Empty save image"); return -1; }
    close(fd);
    int is_ps4 = (b0 == 0x01);

    // Stage the image under /data when it lives elsewhere — mounting straight
    // from savedata_prospero fails with EPIPE on several FWs (garlic does the
    // same copy dance).
    const char *base = strrchr(src, '/');
    base = base ? base + 1 : src;
    // PS4 sealed saves pair sdimg_<name> with a <name>.bin companion — the
    // `sdimg_` prefix is NOT part of the .bin filename (garlic layout,
    // verified on hardware: sdimg_Default-cv1-sv7 ↔ Default-cv1-sv7.bin).
    const char *savename = !strncmp(base, "sdimg_", 6) ? base + 6 : base;
    const char *local = src;
    char staged[PATH_MAX];
    if (strncmp(src, "/data/", 6) != 0) {
        mkdir(SAVE_LOCAL_DIR, 0755);
        snprintf(staged, sizeof(staged), "%s/%s", SAVE_LOCAL_DIR, base);
        if (copy_file(src, staged) != 0) {
            snprintf(g_save_err, sizeof(g_save_err), "Failed to stage save to %s", staged);
            return -1;
        }
        chmod(staged, 0755);
        // PS4 companion sealed-key file rides along under its real name
        if (is_ps4) {
            char bin_src[PATH_MAX], bin_dst[PATH_MAX];
            int dlen = (int)(base - src);  // includes trailing '/'
            if (dlen > 0 && dlen < (int)sizeof(bin_src) - 1) {
                memcpy(bin_src, src, dlen);
                snprintf(bin_src + dlen, sizeof(bin_src) - dlen, "%s.bin", savename);
                snprintf(bin_dst, sizeof(bin_dst), "%s/%s.bin", SAVE_LOCAL_DIR, savename);
                struct stat bst;
                if (stat(bin_src, &bst) == 0)
                    copy_file(bin_src, bin_dst);
            }
        }
        local = staged;
    }

    if (!g_save_keybuf) g_save_keybuf = calloc(1, SAVE_KEYBUF_LEN);
    if (!g_save_keybuf) { snprintf(g_save_err, sizeof(g_save_err), "Out of memory"); return -1; }
    memset(g_save_keybuf, 0, SAVE_KEYBUF_LEN);

    // Encrypted key blob -> keybuf+0x00 (the pfsmgr ioctl reads input at 0
    // and writes the 0x20-byte key at +0x60 — garlic's exact layout).
    if (is_ps4) {
        char bin_path[PATH_MAX];
        if (local == src) {   // already under /data — companion sits beside it
            int dlen = (int)(base - src);  // includes trailing '/'
            if (dlen <= 0 || dlen >= (int)sizeof(bin_path) - 1) {
                snprintf(g_save_err, sizeof(g_save_err), "Bad PS4 save path");
                return -1;
            }
            memcpy(bin_path, src, dlen);
            snprintf(bin_path + dlen, sizeof(bin_path) - dlen, "%s.bin", savename);
        } else {
            snprintf(bin_path, sizeof(bin_path), "%s/%s.bin", SAVE_LOCAL_DIR, savename);
        }
        if (save_pread60(bin_path, 0, g_save_keybuf) != 0) {
            if (local != src) unlink(local);
            snprintf(g_save_err, sizeof(g_save_err), "Missing/unreadable PS4 sealed key: %s", bin_path);
            return -1;
        }
    } else {
        if (save_pread60(local, 0x800, g_save_keybuf) != 0) {
            if (local != src) unlink(local);
            snprintf(g_save_err, sizeof(g_save_err), "Cannot read key blob at offset 0x800");
            return -1;
        }
    }

    if (save_decrypt_key(g_save_keybuf) != 0) {
        if (local != src) unlink(local);
        snprintf(g_save_err, sizeof(g_save_err), "pfsmgr key decryption failed (/dev/pfsmgr unavailable?)");
        return -1;
    }
    uint8_t *key = g_save_keybuf + 0x60;

    // Mount — garlic runs the ENTIRE mount→umount lifecycle under the
    // save-manager authid (0x4800000000000010): the kernel gates both the
    // mount AND the sealed write-back at umount on that credential. Running
    // the umount under our ShellCore authid produced invalidly-sealed images
    // on hardware (saves wiped by the OS integrity check). Swap it in for the
    // call, restore immediately after — and do the same at umount time.
    memset(&g_save_mopt, 0, sizeof(g_save_mopt));
    g_sceFsInitMountSaveDataOpt(&g_save_mopt);
    g_save_mopt.budgetid = "system";

    mkdir(SAVE_MNT, 0777);
    signal(SIGPIPE, SIG_DFL);   // mount may raise SIGPIPE — don't die on it

    pid_t me = getpid();
    uint64_t old_authid = kernel_get_ucred_authid(me);
    if (old_authid) kernel_set_ucred_authid(me, 0x4800000000000010ULL);
    send_progress_message("save: calling sceFsMountSaveData");
    int r = wdg_fn_call((void*)g_sceFsMountSaveData, &g_save_mopt, (void*)local,
                        (void*)SAVE_MNT, key, 45000);
    if (old_authid) kernel_set_ucred_authid(me, old_authid);
    if (r < 0 && r != -2 && old_authid) {
        // Fallback for FWs that reject the save-mgr creds on mount.
        send_progress_message("save: retrying under default creds");
        r = wdg_fn_call((void*)g_sceFsMountSaveData, &g_save_mopt, (void*)local,
                        (void*)SAVE_MNT, key, 45000);
    }

    // Positive return = mount handle (success); negative = error. Verify the
    // mountpoint is really on a different fs — a small positive ret can also
    // be a kernel errno on some FWs.
    if (r >= 0) {
        struct stat ma, mb;
        if (stat(SAVE_MNT, &ma) == 0 && stat("/data", &mb) == 0 && ma.st_dev == mb.st_dev)
            r = -1;   // not actually mounted
    }
    if (r < 0) {
        if (local != src) unlink(local);
        snprintf(g_save_err, sizeof(g_save_err), "sceFsMountSaveData failed: %d (local=%s)", r, local);
        return -1;
    }

    g_save_mounted = 1;
    g_save_is_ps4 = is_ps4;
    snprintf(g_save_src, sizeof(g_save_src), "%s", src);
    snprintf(g_save_local, sizeof(g_save_local), "%s", local);
    return 0;
}

// discard=1 → unmount and THROW AWAY the staged image (read-only sessions
// like backup/browse: the original sealed file is never rewritten).
static int save_umount_internal(int discard) {
    g_save_err[0] = 0;
    int had_state = g_save_mounted;
    if (!had_state) {
        // Best-effort: something may still be mounted at SAVE_MNT from a
        // previous run. Check it's actually a mountpoint by probing dev.
        struct stat a, b;
        if (stat(SAVE_MNT, &a) != 0 || stat("/data", &b) != 0 || a.st_dev == b.st_dev) {
            snprintf(g_save_err, sizeof(g_save_err), "No save is mounted");
            return -1;
        }
    }
    if (!resolve_savefs()) {
        snprintf(g_save_err, sizeof(g_save_err), "libSceFsInternalForVsh not available");
        return -1;
    }

    save_mount_opt_t uopt;
    memset(&uopt, 0, sizeof(uopt));
    g_sceFsInitUmountSaveDataOpt(&uopt);
    signal(SIGPIPE, SIG_DFL);
    // The sealed write-back is gated on the save-manager authid, same as the
    // mount — garlic never drops it for the session. Swap in for the call.
    pid_t me = getpid();
    uint64_t old_authid = kernel_get_ucred_authid(me);
    if (old_authid) kernel_set_ucred_authid(me, 0x4800000000000010ULL);
    int r = wdg_fn_call((void*)g_sceFsUmountSaveData, &uopt, (void*)SAVE_MNT, NULL, NULL, 45000);
    if (old_authid) kernel_set_ucred_authid(me, old_authid);
    sync();

    if (r < 0) {
        // NEVER copy a possibly half-flushed staged image over the original
        // (a timed-out umount can still be writing it in the background).
        // Keep the mounted state so the user can retry the unmount.
        snprintf(g_save_err, sizeof(g_save_err),
                 "sceFsUmountSaveData failed (%d) — save left untouched, still mounted; retry unmount", r);
        return r;
    }

    if (had_state && !discard && strcmp(g_save_local, g_save_src) != 0) {
        // Write the (possibly modified) staged image back over the original —
        // ATOMICALLY: copy to a sibling temp, verify size (PFS images are
        // fixed-size), sync, then rename over the original. A mid-copy
        // failure can never truncate the real save.
        struct stat ss, os;
        if (stat(g_save_local, &ss) == 0 && stat(g_save_src, &os) == 0 &&
            S_ISREG(ss.st_mode) && ss.st_size == os.st_size) {
            char tmp[PATH_MAX];
            snprintf(tmp, sizeof(tmp), "%s.wb", g_save_src);
            if (copy_file(g_save_local, tmp) == 0) {
                sync();
                if (rename(tmp, g_save_src) != 0) {
                    unlink(tmp);
                    snprintf(g_save_err, sizeof(g_save_err),
                             "Unmounted but write-back rename failed — original kept (%s)", g_save_src);
                }
            } else {
                unlink(tmp);
                snprintf(g_save_err, sizeof(g_save_err),
                         "Unmounted but write-back failed (%s -> %s) — original kept", g_save_local, g_save_src);
            }
        } else {
            snprintf(g_save_err, sizeof(g_save_err),
                     "Staged image missing/size mismatch — original untouched (%s)", g_save_src);
        }
    }

    // Drop the staged scratch files — they're copies, safe to unlink now.
    if (had_state && g_save_local[0] && strcmp(g_save_local, g_save_src) != 0)
        unlink(g_save_local);
    if (had_state && g_save_is_ps4) {
        const char *base = strrchr(g_save_local, '/');
        const char *sname = base ? base + 1 : g_save_local;
        if (!strncmp(sname, "sdimg_", 6)) sname += 6;
        char leftover[PATH_MAX];
        snprintf(leftover, sizeof(leftover), "%s/%s.bin", SAVE_LOCAL_DIR, sname);
        unlink(leftover);
    }
    rmdir(SAVE_MNT);

    g_save_mounted = 0;
    g_save_src[0] = g_save_local[0] = 0;
    g_save_is_ps4 = 0;
    return r;
}

// Waits up to 3 s for an attached process to stop. 0 = stopped. On failure it
// asks again, so the process can still be let go of.
static int mem_wait_stop(pid_t pid) {
    for (int round = 0; round < 2; round++) {
        for (int w = 0; w < 3000; w++) {
            int r = waitpid(pid, NULL, WNOHANG);
            if (r == pid) return round;
            if (r < 0 && errno != EINTR) return -1;
            usleep(1000);
        }
        kill(pid, SIGSTOP);
    }
    return -1;
}

static void mem_detach(pid_t pid) { ptrace(PT_DETACH, pid, 0, 0); }

// ============================================================================
// APP MANAGER v2 — real per-app info + suspend/resume/kill/coredump.
// Sony APIs resolved at RUNTIME by NID on already-loaded modules: a missing
// export degrades the feature instead of breaking ELF launch. LncUtil calls
// are daemon IPC → they go through wdg_fn_call (kernel-IPC wedge protection)
// behind the etahen_present() gate, same as install/launch.
// ============================================================================

typedef struct {
    uint32_t app_id;
    uint64_t unknown1;
    uint32_t app_type;
    char     title_id[10];
    char     unknown2[0x3c];
} app_info_t;

static int (*g_sceKernelGetAppInfo)(pid_t, app_info_t*) = NULL;
static int (*g_sceLncUtilSuspendApp)(int, uint32_t, void*) = NULL;
static int (*g_sceLncUtilResumeApp)(int, uint32_t, void*) = NULL;
static int (*g_sceLncUtilIsAppSuspended)(int) = NULL;
static int (*g_sceLncUtilKillApp)(int) = NULL;
static int (*g_sceLncUtilForceKillApp)(int) = NULL;
static int (*g_sceLncUtilKickCoredumpOnlyProcMem)(int) = NULL;
static int (*g_sceSystemServiceRequestReboot)(int) = NULL;
static int (*g_sceSystemStateMgrTurnOff)(int) = NULL;
static int (*g_sceShellCoreUtilRequestShutdown)(int) = NULL;
static int (*g_sceSystemServiceRequestPowerOff)(int) = NULL;
static int g_appmgr_resolved = 0;
static pthread_mutex_t g_appmgr_lock = PTHREAD_MUTEX_INITIALIZER;

static void resolve_appmgr_functions(void) {
    if (g_appmgr_resolved) return;
    pthread_mutex_lock(&g_appmgr_lock);
    if (g_appmgr_resolved) { pthread_mutex_unlock(&g_appmgr_lock); return; }

    char nid[12];
    // pid → app mapping lives in libkernel_sys (the _web variant stubs it)
    uint32_t kh = find_kernel_module_handle();
    {
        uint32_t hs = 0;
        if (krpc_dynlib_handle(getpid(), "libkernel_sys.sprx", &hs) == 0 && hs)
            kh = hs;
    }
    if (kh) {
        nid_encode("sceKernelGetAppInfo", nid);
        void *p = krpc_resolve_sym(getpid(), kh, nid);
        if (p) g_sceKernelGetAppInfo = (int (*)(pid_t, app_info_t*))p;
    }

    // libSceSystemService is already NEEDED by this ELF (LaunchApp import)
    // → the module is loaded; resolve only, never load.
    uint32_t sh = 0;
    static const char *svc_names[] = {
        "libSceSystemService.sprx", "libSceSystemService",
        "libSceSystemServiceCore.sprx", NULL
    };
    for (int i = 0; svc_names[i] && !sh; i++)
        if (krpc_dynlib_handle(getpid(), svc_names[i], &sh) != 0) sh = 0;
    if (sh) {
#define SVC_RES(field, name, type)                                          \
        do {                                                                \
            nid_encode(name, nid);                                          \
            void *p_ = krpc_resolve_sym(getpid(), sh, nid);                 \
            if (p_) field = (type)p_;                                       \
        } while (0)
        SVC_RES(g_sceLncUtilSuspendApp, "sceLncUtilSuspendApp", int (*)(int, uint32_t, void*));
        SVC_RES(g_sceLncUtilResumeApp, "sceLncUtilResumeApp", int (*)(int, uint32_t, void*));
        SVC_RES(g_sceLncUtilIsAppSuspended, "sceLncUtilIsAppSuspended", int (*)(int));
        SVC_RES(g_sceLncUtilKillApp, "sceLncUtilKillApp", int (*)(int));
        SVC_RES(g_sceLncUtilForceKillApp, "sceLncUtilForceKillApp", int (*)(int));
        SVC_RES(g_sceLncUtilKickCoredumpOnlyProcMem, "sceLncUtilKickCoredumpOnlyProcMem", int (*)(int));
        SVC_RES(g_sceSystemServiceRequestReboot, "sceSystemServiceRequestReboot", int (*)(int));
        SVC_RES(g_sceSystemStateMgrTurnOff, "sceSystemStateMgrTurnOff", int (*)(int));
        SVC_RES(g_sceShellCoreUtilRequestShutdown, "sceShellCoreUtilRequestShutdown", int (*)(int));
        SVC_RES(g_sceSystemServiceRequestPowerOff, "sceSystemServiceRequestPowerOff", int (*)(int));
#undef SVC_RES
    }

    g_appmgr_resolved = 1;
    pthread_mutex_unlock(&g_appmgr_lock);
}

// Daemon-IPC call wrapper: 3 args max, watchdog-contained. Proven to answer
// under kstuff too (AppInstUtil/LncUtil IPC reached the daemons fine).
static int lnc_call3(void *fn, int a, uint32_t b, void *c) {
    if (!fn) return -1000;
    return wdg_fn_call(fn, (void*)(intptr_t)a, (void*)(uintptr_t)b, c, NULL, 15000);
}

// Per-process CPU% computed from ki_runtime deltas between list calls —
// ki_pctcpu is not populated by the Orbis scheduler (always 0), but
// ki_runtime (µs of CPU consumed, all threads) works: cpu% = Δruntime/Δwall.
typedef struct { pid_t pid; uint64_t runtime_us; } applist_cpu_t;

// GetAppInfo results don't change while a process lives — cache keyed on
// pid+start-time (guards against pid reuse) so repeat refreshes stay fast.
typedef struct {
    pid_t    pid;
    long     start_sec;
    app_info_t info;
} appinfo_cache_t;
static appinfo_cache_t g_appinfo_cache[512];
static int g_appinfo_cache_n = 0;
static int g_appinfo_cache_head = 0;

static int appinfo_lookup(pid_t pid, long start_sec, app_info_t *out) {
    if (!g_sceKernelGetAppInfo) return -1;
    for (int i = 0; i < g_appinfo_cache_n; i++) {
        if (g_appinfo_cache[i].pid == pid &&
            g_appinfo_cache[i].start_sec == start_sec) {
            *out = g_appinfo_cache[i].info;
            return 0;
        }
    }
    app_info_t ai;
    memset(&ai, 0, sizeof(ai));
    int ok = (g_sceKernelGetAppInfo(pid, &ai) == 0);
    if (!ok) ai.app_id = 0xFFFFFFFFu;   // negative-cache marker — still cached
    int slot = (g_appinfo_cache_n < 512)
        ? g_appinfo_cache_n++
        : (g_appinfo_cache_head++ % 512);
    g_appinfo_cache[slot].pid = pid;
    g_appinfo_cache[slot].start_sec = start_sec;
    g_appinfo_cache[slot].info = ai;
    *out = ai;
    return ok ? 0 : -1;
}

// app_id of a currently running game (CUSA/PPSA title), 0 if none.
// title_filter NULL = any game; otherwise the matching title only.
static int find_running_game_app(const char *title_filter) {
    resolve_appmgr_functions();
    if (!g_sceKernelGetAppInfo) return 0;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return 0;
    len += len / 2 + 4096;
    uint8_t *buf = malloc(len);
    if (!buf) return 0;
    int found = 0;
    if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
        for (uint8_t *p = buf; p < buf + len; ) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            p += ki->ki_structsize;
            // Only real games run as eboot.bin — system daemons (SceCdlgApp,
            // ShellUI...) carry numeric title_ids too and must never match.
            if (strcmp(ki->ki_comm, "eboot.bin") != 0) continue;
            app_info_t ai;
            if (appinfo_lookup(ki->ki_pid, ki->ki_start.tv_sec, &ai) != 0)
                continue;
            if (ai.app_id == 0xFFFFFFFFu || ai.app_id == 0) continue;
            ai.title_id[9] = '\0';
            if (title_filter) {
                // title_id may be "PPSA10737" or just the numeric tail "10737"
                const char *tail = strlen(title_filter) > 5
                    ? title_filter + strlen(title_filter) - 5 : title_filter;
                if (strcmp(ai.title_id, title_filter) != 0 &&
                    strcmp(ai.title_id, tail) != 0)
                    continue;
            }
            found = (int)ai.app_id;
            break;
        }
    }
    free(buf);
    return found;
}

static int running_game_tid(pid_t pid, char tid[16], char *diag, size_t dsz);
static int title_has_process(const char *title_id);

// Asks the system to close a title and waits for its processes to end. 0 = closed.
static int close_title(const char *title_id) {
    resolve_appmgr_functions();
    if (!g_sceKernelGetAppInfo) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
        size_t len = 0;
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
        len += len / 2 + 4096;
        uint8_t *buf = malloc(len);
        if (!buf) return -1;
        int appid = 0;
        if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
            for (uint8_t *p = buf; p < buf + len && appid <= 0; ) {
                struct kinfo_proc *ki = (struct kinfo_proc *)p;
                if (ki->ki_structsize <= 0) break;
                p += ki->ki_structsize;
                char tid[16], diag[64];
                app_info_t ai;
                if (running_game_tid(ki->ki_pid, tid, diag, sizeof(diag)) != 0 || strcmp(tid, title_id)) continue;
                if (g_sceKernelGetAppInfo(ki->ki_pid, &ai) == 0) appid = (int)ai.app_id;
            }
        }
        free(buf);
        if (appid <= 0) return title_has_process(title_id) == 0 ? 0 : -1;
        // a normal close first, so the game can write its data; force only if it stays
        lnc_call3((void*)(attempt ? g_sceLncUtilForceKillApp : g_sceLncUtilKillApp), appid, 0, NULL);
        for (int w = 0; w < 40; w++) {
            if (title_has_process(title_id) == 0) return 0;
            usleep(200000);
        }
    }
    return -1;
}

// FreeBSD md(4): attach a file as vnode-backed block device via /dev/mdctl,
// then the pfs driver can consume it (it demands a block dev — ENOTBLK on files).
// PS5 ABI (from SceShellCore disasm): ioctl 0xC1C06D00, 0x1c0-byte struct,
// version=0, type=2 (MD_VNODE), sectorsize=0x200, options=0x04 (AUTOUNIT).
struct ps5_md_ioctl {
    unsigned  md_version;     // 0x00
    unsigned  md_unit;        // 0x04
    int       md_type;        // 0x08  (2 = vnode)
    char     *md_file;        // 0x10
    long long md_mediasize;   // 0x18
    unsigned  md_sectorsize;  // 0x20
    unsigned  md_options;     // 0x24
    uint64_t  md_base;        // 0x28
    int       md_fwheads;     // 0x30
    int       md_fwsectors;   // 0x34
    int       md_pad[97];     // 0x38..0x1bc
};

// ============================================================================
// SHELLCORE REMOTE PAD BRIDGE — libScePad refuses payload processes (no UI
// session: every scePadOpen returns 0x809B0081). SceShellCore owns the pad
// session, so we borrow its address space: PT_ATTACH, resolve libScePad inside
// the remote process through kernel RPC, hijack the stopped thread for a
// bounded remote call (pushed fake return address -> int3 gadget -> SIGTRAP),
// then restore its registers and copy results back with PT_IO. Same technique
// as the HID-Dumper payload. The pad handle lives inside ShellCore — it is
// acquired once, cached, never closed.
// ============================================================================
// Remote memory goes through the kernel RPC copy primitives — PT_IO and
// mdbg writes are both denied against system processes, but the kernel's
// own proc_copyin/copyout work under the debugger authid.
static int rpc_read(pid_t pid, intptr_t addr, void *buf, size_t len) {
    pthread_mutex_lock(&g_krpc_lock);
    int r = kernel_proc_copyout(pid, addr, buf, len);
    pthread_mutex_unlock(&g_krpc_lock);
    return r;
}
static int rpc_write(pid_t pid, intptr_t addr, const void *buf, size_t len) {
    pthread_mutex_lock(&g_krpc_lock);
    int r = kernel_proc_copyin(pid, buf, addr, len);
    pthread_mutex_unlock(&g_krpc_lock);
    return r;
}

static pid_t proc_find_name(const char *comm) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    // Second sysctl races new processes — pad the buffer and retry once.
    for (int attempt = 0; attempt < 2; attempt++) {
        size_t len = 0;
        if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) {
            dbg_kv("pfn: sysctl size failed errno=", (unsigned long)errno);
            return -2;
        }
        len += len / 2 + 4096;
        uint8_t *buf = malloc(len);
        if (!buf) return -2;
        pid_t found = -1;
        if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
            for (uint8_t *p = buf; p < buf + len; ) {
                struct kinfo_proc *ki = (struct kinfo_proc *)p;
                if (ki->ki_structsize <= 0) break;
                // Match process comm OR the Orbis tdname field (offset 447)
                // — SceShellCore identifies by tdname on some firmwares.
                const char *td = ki->ki_structsize > 447
                    ? (const char *)p + 447 : "";
                if (!strcmp(ki->ki_comm, comm) || !strcmp(td, comm)) {
                    found = ki->ki_pid;
                    break;
                }
                p += ki->ki_structsize;
            }
            free(buf);
            return found;
        }
        free(buf);
        if (errno != ENOMEM) {
            dbg_kv("pfn: sysctl fill failed errno=", (unsigned long)errno);
            return -2;
        }
    }
    dbg_log("pfn: ENOMEM after retry\n");
    return -2;
}

typedef struct {
    volatile int dead;  // a call timed out — stop issuing remote calls
    pid_t pid;
    struct reg bak;
    uint8_t bak_guard[512];  // kernel reg dump may exceed our struct reg
    intptr_t int3;      // remote int3 gadget address
    intptr_t scratch;   // remote scratch buffer (deep below the stopped frame)
    int limit_ms;               // wait per remote call; 0 = 3 s
} rpc_sess_t;

static char g_scp_dbg[200];

// Any 0xcc byte inside executable text works as an int3 gadget — compilers pad
// between functions with int3, so the first hit is usually a few hundred
// bytes past the seed.
static intptr_t rpc_find_int3(pid_t pid, intptr_t seed) {
    uint8_t buf[4096];
    for (intptr_t a = seed; a < seed + 0x40000; a += (intptr_t)sizeof(buf)) {
        if (rpc_read(pid, a, buf, sizeof(buf)) != 0) break;
        uint8_t *p = memchr(buf, 0xcc, sizeof(buf));
        if (p) return a + (p - buf);
    }
    return 0;
}

static int rpc_attach(rpc_sess_t *s, pid_t pid, intptr_t int3_seed) {
    memset(s, 0, sizeof(*s));
    s->pid = pid;
    if (ptrace(PT_ATTACH, pid, 0, 0) != 0) return -(0x100 + errno);
    if (mem_wait_stop(pid) != 0) { mem_detach(pid); return -0x200; }
    if (ptrace(PT_GETREGS, pid, (caddr_t)&s->bak, 0) != 0) {
        mem_detach(pid);
        return -(0x300 + errno);
    }
    s->scratch = s->bak.r_rsp - 0x8000;  // remote stack, below any live frame
    s->int3 = rpc_find_int3(pid, int3_seed);
    if (!s->int3) {
        uint8_t tbuf[64];
        int got = rpc_read(pid, int3_seed, tbuf, sizeof(tbuf));
        snprintf(g_scp_dbg + strlen(g_scp_dbg),
                 sizeof(g_scp_dbg) - strlen(g_scp_dbg),
                 " rsp=%lx io=%d", (long)s->bak.r_rsp, got);
        mem_detach(pid);
        return -3;
    }
    return 0;
}

// Bounded remote call: write an int3 return address under the stopped thread's
// stack pointer, run the function, wait for the trap (<=3s), restore the
// thread exactly as we found it. Between calls the process stays attached and
// stopped, so rpc_call is cheap to repeat.
__attribute__((noinline))
static long rpc_call(rpc_sess_t *s, intptr_t fn,
                     long a1, long a2, long a3, long a4, long a5, long a6) {
    if (s->dead) {
        snprintf(g_scp_dbg + strlen(g_scp_dbg),
                 sizeof(g_scp_dbg) - strlen(g_scp_dbg),
                 " PREDEAD fn=%lx d=%d", (long)fn, s->dead);
        return -0x7777;
    }
    s->dead = 1;  // re-purposed as stage marker until the call completes
    uint64_t retaddr = (uint64_t)s->int3;
    int wrc = rpc_write(s->pid, s->bak.r_rsp - 8, &retaddr, 8);
    if (wrc != 0) {
        snprintf(g_scp_dbg + strlen(g_scp_dbg),
                 sizeof(g_scp_dbg) - strlen(g_scp_dbg),
                 " wrc=%d@%lx", wrc, (long)(s->bak.r_rsp - 8));
        return -0x1001;
    }
    struct reg j = s->bak;
    j.r_rip = fn;
    j.r_rsp = s->bak.r_rsp - 8;
    j.r_rdi = a1; j.r_rsi = a2; j.r_rdx = a3;
    j.r_rcx = a4; j.r_r8 = a5; j.r_r9 = a6;
    if (ptrace(PT_SETREGS, s->pid, (caddr_t)&j, 0) != 0) { s->dead = 2; return -0x1002; }
    if (ptrace(PT_CONTINUE, s->pid, (caddr_t)1, 0) != 0) { s->dead = 3; return -0x1003; }
    s->dead = 4;  // continued — waiting for the trap now

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        int st = 0;
        if (waitpid(s->pid, &st, WNOHANG) == s->pid && WIFSTOPPED(st)) {
            struct reg cur;
            memset(&cur, 0, sizeof(cur));
            ptrace(PT_GETREGS, s->pid, (caddr_t)&cur, 0);
            snprintf(g_scp_dbg + strlen(g_scp_dbg),
                     sizeof(g_scp_dbg) - strlen(g_scp_dbg),
                     " ev=%d@%lx rax=%lx", WSTOPSIG(st), (long)cur.r_rip,
                     (long)cur.r_rax);
            if (WSTOPSIG(st) == SIGTRAP && cur.r_rip == s->int3 + 1) {
                long rax = (long)cur.r_rax;
                ptrace(PT_SETREGS, s->pid, (caddr_t)&s->bak, 0);
                s->dead = 0;
                return rax;
            }
            // Some other thread event — swallow it and keep waiting.
            ptrace(PT_CONTINUE, s->pid, (caddr_t)1, 0);
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        if ((t1.tv_sec - t0.tv_sec) * 1000 +
            (t1.tv_nsec - t0.tv_nsec) / 1000000 > (s->limit_ms ? s->limit_ms : 3000)) {
            // The remote call blocked (lock contention inside ShellCore).
            // Force-stop, restore the hijacked thread, then RESUME the
            // process — a timed-out call must never leave the game SIGSTOP'd
            // (frozen). The waitpid is bounded so a missed stop can't hang
            // this payload either.
            kill(s->pid, SIGSTOP);
            int st2 = 0;
            for (int w = 0; w < 200 &&
                 waitpid(s->pid, &st2, WNOHANG) != s->pid; w++)
                usleep(1000);
            FILE *lf = fopen("/data/trophy_manager/logs/unlock.log", "a");
            if (lf) {
                struct reg at; memset(&at, 0, sizeof(at));
                ptrace(PT_GETREGS, s->pid, (caddr_t)&at, 0);
                fprintf(lf, "blocked call: fn=%lx rip=%lx rsp=%lx thread_rip=%lx limit=%d\n",
                        (long)fn, (long)at.r_rip, (long)at.r_rsp,
                        (long)s->bak.r_rip, s->limit_ms);
                fclose(lf);
            }
            ptrace(PT_SETREGS, s->pid, (caddr_t)&s->bak, 0);
            ptrace(PT_CONTINUE, s->pid, (caddr_t)1, 0);
            return -0x1004;
        }
        usleep(1000);
    }
}

static void rpc_detach(rpc_sess_t *s) {
    if (s->dead == 4) {   // call timed out: the game is running, stop it first
        kill(s->pid, SIGSTOP);
        for (int w = 0; w < 500 && waitpid(s->pid, NULL, WNOHANG) != s->pid; w++)
            usleep(1000);
    }
    ptrace(PT_SETREGS, s->pid, (caddr_t)&s->bak, 0);
    mem_detach(s->pid);
}

// Effects run as a detached thread that keeps rewriting the state: the
// dynamic-LED ioctls only carry static levels, so animations are driven in
// software. It also re-asserts periodically in case ShellUI reclaims the LED.
typedef struct { const char *name; int mode; int period_ms;
                 uint8_t lvl[3]; uint8_t lvl2[3]; } led_fx_t;

// resolve_icc() issues kernel RPCs that can park — run it plus the call
// inside a watchdog worker so the command thread never blocks here.
typedef struct { char sub[32]; char opt[1050]; int v, v2, v3; int rc;
                 char probe[1024]; } icc_work_t;

// ---- sceRegMgr (dlsym'd; libSceRegMgr may arrive via ShellCore IPC rather
// than as a loadable dep, so RTLD_DEFAULT is tried before the dlopen paths) ----
typedef int (*regmgr_get_int_fn)(uint32_t, int *);
typedef int (*regmgr_set_int_fn)(uint32_t, int);
typedef int (*regmgr_get_str_fn)(uint32_t, char *, int);
typedef int (*regmgr_get_bin_fn)(uint32_t, void *, size_t);

// ---- libSceRemoteplay (optional SPRX → dlopen once, dlsym per symbol) ----
// Arities verified on hardware by ps5upload against linkdev / ps5-remoteplay-
// get-pin / ActRemoteLink — a wrong prototype is a wild write, not an error.
typedef int (*rp_init_fn)(void *, size_t);
typedef int (*rp_gen_pin_fn)(uint32_t *);
typedef int (*rp_confirm_fn)(uint32_t *, uint32_t *);
typedef int (*rp_notify_err_fn)(int);

// ---- work functions (run inside wdg workers; caller holds nothing) ----
typedef struct {
    char sub[24];
    char opt[64];
    char out[4096];
    char notify[96];
    int rc;
} rp_work_t;

// Handle LAUNCH_GAME - Launch an installed/mounted game by title ID
void handle_launch_game(client_session_t *session, const char *title_id) {
    if (!title_id || strlen(title_id) == 0) {
        send_error(session->sock, "No title ID provided");
        return;
    }
    
    // Validate title ID (CUSA/PPSA + 5 digits)
    if ((strncmp(title_id, "CUSA", 4) != 0 &&
         strncmp(title_id, "PPSA", 4) != 0) ||
        strlen(title_id) != 9) {
        send_error(session->sock, "Invalid title ID format");
        return;
    }
    
    // One guarded call runs the whole init+launch sequence on a single worker
    // thread (v6 same-thread semantics) — a stalled service call burns the
    // worker, never the session. The job lives in static storage: if the
    // launch IPC parks the worker past the watchdog window it may still write
    // results — stack memory here would be long dead. title_id is copied in
    // so it stays valid even after the session buffer is gone.
    static launch_work_t w;
    static char w_title_id[16];
    memset(&w, 0, sizeof(w));
    snprintf(w_title_id, sizeof(w_title_id), "%s", title_id);
    w.title_id = w_title_id;
    int wrc = wdg_fn_call((void*)launch_work, &w, NULL, NULL, NULL, 30000);
    int ret = (wrc == 0) ? w.ret : -100 - wrc;

    char msg[512];
    if (ret >= 0) {
        snprintf(msg, sizeof(msg), "Launched %s (app_id=%d)%s",
                 title_id, ret,
                 w.killed_appid > 0 ? " — closed running game" : "");
        send_ok(session->sock, msg);
    } else {
        snprintf(msg, sizeof(msg),
                 "Launch failed. fg_user=0x%x  lnc_param=0x%x  lnc_null=0x%x  sys=0x%x  retry=0x%x  killed=%d",
                 w.fg_user, ret, w.ret_null, w.ret_sys, w.ret_retry,
                 w.killed_appid);
        send_error(session->sock, msg);
    }
}

// Fire-and-forget unregister: the home screen reads its icon list from the
// app.db registry (populated by AppInstallAll at mount time), NOT from the
// filesystem — deleting /user/app alone leaves a dead icon forever.
// sceAppInstUtilAppUnInstall is the only call that removes the registry row,
// but it can block ~10s while ShellCore commits, so it runs on its own
// detached thread: the unmount returns immediately and the icon disappears
// whenever the registry answers. The call itself still goes through
// wdg_fn_call so a faulting IPC is contained to one leaked worker.
typedef struct { char title_id[16]; } unreg_job_t;

// ---- CPU usage via sceKernelGetCpuUsage -------------------------------
// Verified ABI (ps5-hwinfo): fills an array of proc_stats_t
//   { u32 pid; u32 tid; i64 user_sec; i64 user_usec; i64 sys_sec; i64 sys_usec }
// Per-core busy% is computed from the kernel's per-CPU idle threads
// (named "SceIdleCpuN"): busy% = 100 * (1 - idle_delta / wall_delta).
typedef struct { int64_t tv_sec, tv_usec; } orbis_tv_t;
typedef struct {
    uint32_t pid, tid;
    orbis_tv_t user, sys;
} cpu_proc_stat_t;   // 40 bytes

// Handle GET_RUNNING_APPS - Get list of running applications
static int running_game_tid(pid_t pid, char tid[16], char *diag, size_t dsz);

// A game's sandbox folder can stay behind after it closes, so ask for a live process.
// 1 = running, 0 = not running, -1 = processes could not be checked.
static int title_has_process(const char *title_id) {
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
    len += len / 2 + 4096;
    uint8_t *buf = malloc(len);
    if (!buf) return -1;
    int found = -1;
    if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
        for (uint8_t *p = buf; p < buf + len && found != 1; ) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            p += ki->ki_structsize;
            char tid[16], diag[64];
            if (running_game_tid(ki->ki_pid, tid, diag, sizeof(diag)) != 0) continue;
            found = strcmp(tid, title_id) == 0;
        }
    }
    free(buf);
    return found;
}

void handle_get_running_apps(client_session_t *session) {
    char *response = malloc(16384);
    if (!response) {
        send_error(session->sock, "Out of memory");
        return;
    }
    
    int off = 0;
    
    // Scan /mnt/sandbox for running apps
    DIR *d = opendir("/mnt/sandbox");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && off < 15000) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            
            // Extract title ID from sandbox name (format: PPSA12345_000 or CUSA12345_000)
            char title_id[16] = "";
            if ((strncmp(e->d_name, "PPSA", 4) == 0 || strncmp(e->d_name, "CUSA", 4) == 0) &&
                strlen(e->d_name) >= 9) {
                strncpy(title_id, e->d_name, 9);
                title_id[9] = '\0';
            } else {
                continue;
            }
            
            if (title_has_process(title_id) == 0) continue;

            // Format: pid=X|name=Y|title_id=Z|app_id=W
            off += snprintf(response + off, 16384 - off,
                "pid=0|name=%s|title_id=%s|app_id=0\n", e->d_name, title_id);
        }
        closedir(d);
    }
    
    if (off == 0) {
        strcpy(response, "No apps running\n");
        off = strlen(response);
    }
    
    send_response(session->sock, RESP_DATA, response, off);
    free(response);
}

// Handle KILL_APP - Kill a running application
static int close_title(const char *title_id);

void handle_kill_app(client_session_t *session, const char *title_id) {
    char id[10] = "";
    if (title_id) strncpy(id, title_id, 9);
    if (strlen(id) != 9) { send_error(session->sock, "No title ID provided"); return; }
    if (close_title(id) != 0) { send_error(session->sock, "Could not close the game"); return; }
    send_ok(session->sock, "Closed");
}

// ============================================================================
// TROPHY VIEWER (NpTrophy V2) — read-only listing of registered trophy sets.
// On-device layout (verified):
//   /user/trophy2/nobackup/conf/<NPWR>/TROPHY.UCP        per-set archive
//   /system_data/priv/appmeta/<TID>/trophy2/npbind.dat   embeds "NPWRxxxxx_00"
//   /user/app/<TID>/sce_sys/trophy2/npbind.dat           fallback map source
//   /user/home/<uid>/trophy2/nobackup/data/<NPWR>/TRPTITLE.DAT  per-user state
// ============================================================================

static uint32_t rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t rd64be(const uint8_t *p) {
    return ((uint64_t)rd32be(p) << 32) | rd32be(p + 4);
}

// Extract one entry from a UCP archive. name == NULL → no-op; prefix mode via
// ucp_extract_prefix. Returns malloc'd blob (caller frees) or -1.
static int ucp_extract(const char *path, const char *name, uint8_t **out, size_t *out_sz) {
    *out = NULL; *out_sz = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t hdr[0x40];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || rd32be(hdr) != 0xB228C60A) {
        fclose(f); return -1;
    }
    uint32_t n = rd32be(hdr + 0x10), toc = rd32be(hdr + 0x14);
    if (n > 4096 || toc < 0x40 || toc > 0x1000000) { fclose(f); return -1; }
    for (uint32_t i = 0; i < n; i++) {
        uint8_t e[0x40];
        if (fseek(f, (long)(toc + 0x20 + i * 0x40), SEEK_SET) != 0) break;
        if (fread(e, 1, 0x40, f) != 0x40) break;
        char nm[0x21];
        memcpy(nm, e, 0x20); nm[0x20] = 0;
        if (strcmp(nm, name) != 0) continue;
        uint64_t fo = rd64be(e + 0x20), fs = rd64be(e + 0x28);
        if (fs == 0 || fs > 16u * 1024 * 1024) { fclose(f); return -1; }
        uint8_t *b = (uint8_t *)malloc((size_t)fs + 1);
        if (!b) { fclose(f); return -1; }
        if (fseek(f, (long)fo, SEEK_SET) != 0 || fread(b, 1, (size_t)fs, f) != fs) {
            free(b); fclose(f); return -1;
        }
        fclose(f);
        b[fs] = 0;
        *out = b; *out_sz = (size_t)fs;
        return 0;
    }
    fclose(f);
    return -1;
}

// First entry whose name starts with `prefix` (e.g. "tropmeta_" when the
// preferred language file is absent).
static int ucp_extract_prefix(const char *path, const char *prefix,
                              uint8_t **out, size_t *out_sz, char *found_name, size_t fn_sz) {
    *out = NULL; *out_sz = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t hdr[0x40];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) || rd32be(hdr) != 0xB228C60A) {
        fclose(f); return -1;
    }
    uint32_t n = rd32be(hdr + 0x10), toc = rd32be(hdr + 0x14);
    if (n > 4096 || toc < 0x40 || toc > 0x1000000) { fclose(f); return -1; }
    for (uint32_t i = 0; i < n; i++) {
        uint8_t e[0x40];
        if (fseek(f, (long)(toc + 0x20 + i * 0x40), SEEK_SET) != 0) break;
        if (fread(e, 1, 0x40, f) != 0x40) break;
        char nm[0x21];
        memcpy(nm, e, 0x20); nm[0x20] = 0;
        if (strncmp(nm, prefix, strlen(prefix)) != 0) continue;
        uint64_t fo = rd64be(e + 0x20), fs = rd64be(e + 0x28);
        if (fs == 0 || fs > 16u * 1024 * 1024) { fclose(f); return -1; }
        uint8_t *b = (uint8_t *)malloc((size_t)fs + 1);
        if (!b) { fclose(f); return -1; }
        if (fseek(f, (long)fo, SEEK_SET) != 0 || fread(b, 1, (size_t)fs, f) != fs) {
            free(b); fclose(f); return -1;
        }
        fclose(f);
        b[fs] = 0;
        if (found_name && fn_sz) snprintf(found_name, fn_sz, "%s", nm);
        *out = b; *out_sz = (size_t)fs;
        return 0;
    }
    fclose(f);
    return -1;
}

// Pull "NPWRxxxxx_00" out of an npbind.dat blob. Returns 1 if found.
static int npbind_npwr(const char *path, char out[16]) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint8_t buf[4096];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    for (size_t i = 0; i + 12 <= n; i++) {
        if (!memcmp(buf + i, "NPWR", 4)) {
            memcpy(out, buf + i, 12);
            out[12] = 0;
            return 1;
        }
    }
    return 0;
}

// NPWR → title_id map built from npbind.dat files (appmeta + live game dirs).
typedef struct { char npwr[24]; char tid[16]; } npwr_map_t;
static int build_npwr_map(npwr_map_t *map, int max) {
    int count = 0;
    const char *roots[] = {
        "/system_data/priv/appmeta",
        "/user/app",
        NULL
    };
    for (int r = 0; roots[r] && count < max; r++) {
        DIR *d = opendir(roots[r]);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d)) && count < max) {
            if (e->d_name[0] == '.') continue;
            char p[PATH_MAX];
            snprintf(p, sizeof(p), "%s/%s/trophy2/npbind.dat", roots[r], e->d_name);
            char npwr[24];
            if (npbind_npwr(p, npwr)) {
                snprintf(map[count].npwr, sizeof(map[count].npwr), "%s", npwr);
                snprintf(map[count].tid, sizeof(map[count].tid), "%s", e->d_name);
                count++;
            }
        }
        closedir(d);
    }
    return count;
}

static const char *npwr_to_tid(npwr_map_t *map, int n, const char *npwr) {
    for (int i = 0; i < n; i++)
        if (!strcmp(map[i].npwr, npwr)) return map[i].tid;
    return "";
}

// access() lies in this sandboxed runtime — stat() is the reliable probe.
static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// Locate the TROPHY.UCP for an NPWR id. Prefers the registered conf copy;
// falls back to the installed appmeta copy, then the live game dir.
static int find_trophy_ucp(const char *npwr, const char *tid, char *out, size_t out_sz) {
    snprintf(out, out_sz, "/user/trophy2/nobackup/conf/%s/TROPHY.UCP", npwr);
    if (file_exists(out)) return 0;
    if (tid && *tid) {
        snprintf(out, out_sz, "/system_data/priv/appmeta/%s/trophy2/trophy00.ucp", tid);
        if (file_exists(out)) return 0;
        snprintf(out, out_sz, "/user/app/%s/sce_sys/trophy2/trophy00.ucp", tid);
        if (file_exists(out)) return 0;
    }
    return -1;
}

// Read a whole file (cap 1 MB) into malloc'd buffer — TRPTITLE.DAT is ~10-20KB.
static int read_whole_file(const char *path, uint8_t **out, size_t *out_sz) {
    *out = NULL; *out_sz = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 1024 * 1024) { fclose(f); return -1; }
    rewind(f);
    uint8_t *b = (uint8_t *)malloc((size_t)sz);
    if (!b) { fclose(f); return -1; }
    if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); fclose(f); return -1; }
    fclose(f);
    *out = b; *out_sz = (size_t)sz;
    return 0;
}

// Response body layout (all integers little-endian, network order of our
// protocol):
//   u16 count
//   per set: u8 npwrLen|npwr, u8 tidLen|tid, u8 uidLen|uid, u8 nameLen|uname,
//            u32 confLen|tropconf.json, u32 metaLen|tropmeta.json,
//            u32 trpLen|TRPTITLE.DAT (0 if the user never registered it)
static int trophy_npwr_ok(const char *n);
void handle_trophy_list(client_session_t *session) {
    // Collect NPWR ids that actually have a conf archive (registered sets).
    DIR *conf = opendir("/user/trophy2/nobackup/conf");
    if (!conf) { send_error(session->sock, "No trophy storage found"); return; }
    dbg_log("tl conf open\n");

    npwr_map_t map[96];
    int mapn = build_npwr_map(map, 96);
    dbg_kv("tl mapn=", (unsigned long)mapn);

    // Worst case per set: ~600KB (ucp blobs + trptitle) — 256 sets cap.
    size_t cap = 48u * 1024 * 1024;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) { closedir(conf); send_error(session->sock, "Out of memory"); return; }
    size_t off = 2;   // count backfilled at the end
    int count = 0;

    struct dirent *e;
    while ((e = readdir(conf)) && count < 256) {
        dbg_log("tl ent "); dbg_log(e->d_name); dbg_log("\n");
        if (!trophy_npwr_ok(e->d_name)) continue;   // skips renamed or stray folders
        const char *npwr = e->d_name;

        char ucp_path[PATH_MAX];
        snprintf(ucp_path, sizeof(ucp_path),
                 "/user/trophy2/nobackup/conf/%s/TROPHY.UCP", npwr);
        if (!file_exists(ucp_path)) {
            const char *tid0 = npwr_to_tid(map, mapn, npwr);
            if (find_trophy_ucp(npwr, tid0, ucp_path, sizeof(ucp_path)) != 0) {
                dbg_log("tl skip ucp\n"); continue;
            }
        }
        const char *tid = npwr_to_tid(map, mapn, npwr);

        uint8_t *cf = NULL, *mt = NULL; size_t cfs = 0, mts = 0;
        if (ucp_extract(ucp_path, "tropconf.json", &cf, &cfs) != 0) {
            dbg_log("tl skip conf\n"); continue;
        }

        // Language pick: conf's defaultLanguage → tropmeta_<lang>.json, else
        // en-US, else first tropmeta_* present.
        char meta_name[64] = "tropmeta_en-US.json";
        const char *dl = cf ? strstr((const char *)cf, "\"defaultLanguage\":\"") : NULL;
        if (dl) {
            dl += 18;
            const char *end = strchr(dl, '"');
            if (end && end - dl < 16)
                snprintf(meta_name, sizeof(meta_name), "tropmeta_%.*s.json", (int)(end - dl), dl);
        }
        if (ucp_extract(ucp_path, meta_name, &mt, &mts) != 0) {
            if (strcmp(meta_name, "tropmeta_en-US.json") != 0)
                ucp_extract(ucp_path, "tropmeta_en-US.json", &mt, &mts);
            if (!mt)
                ucp_extract_prefix(ucp_path, "tropmeta_", &mt, &mts, NULL, 0);
        }

        // Per-user unlock state — emit one set entry per uid that has
        // TRPTITLE.DAT, so the client can show/filter by profile.
        int emitted = 0;
        DIR *home = opendir("/user/home");
        if (home) {
            struct dirent *he;
            while ((he = readdir(home)) && count < 256) {
                if (he->d_name[0] == '.') continue;
                char tp[PATH_MAX];
                snprintf(tp, sizeof(tp),
                         "/user/home/%s/trophy2/nobackup/data/%s/TRPTITLE.DAT",
                         he->d_name, npwr);
                uint8_t *trp = NULL; size_t trp_sz = 0;
                if (read_whole_file(tp, &trp, &trp_sz) != 0) continue;

                // Resolve the hex uid to the profile display name — the
                // client shows this instead of the opaque hex string.
                // UserService is daemon IPC → watchdog-wrapped; a wedged
                // call leaks one worker instead of hanging the list reply.
                char uname[32] = {0};
                {
                    static int usvc_init_tried = 0;
                    if (!usvc_init_tried) {
                        usvc_init_tried = 1;
                        wdg_fn_call((void*)sceUserServiceInitialize, NULL, NULL,
                                    NULL, NULL, 10000);
                    }
                    unsigned long uid_n = strtoul(he->d_name, NULL, 16);
                    if (uid_n)
                        wdg_fn_call((void*)sceUserServiceGetUserName,
                                    (void*)(intptr_t)uid_n, uname,
                                    (void*)(uintptr_t)sizeof(uname), NULL, 5000);
                    uname[sizeof(uname) - 1] = 0;
                }

                size_t need = 1 + strlen(npwr) + 1 + strlen(tid) + 1 + strlen(he->d_name)
                            + 1 + strlen(uname)
                            + 4 + cfs + 4 + mts + 4 + trp_sz;
                if (off + need >= cap) { free(trp); break; }

                buf[off++] = (uint8_t)strlen(npwr); memcpy(buf + off, npwr, strlen(npwr)); off += strlen(npwr);
                buf[off++] = (uint8_t)strlen(tid);  memcpy(buf + off, tid, strlen(tid));   off += strlen(tid);
                buf[off++] = (uint8_t)strlen(he->d_name); memcpy(buf + off, he->d_name, strlen(he->d_name)); off += strlen(he->d_name);
                buf[off++] = (uint8_t)strlen(uname); memcpy(buf + off, uname, strlen(uname)); off += strlen(uname);
                uint32_t l;
                l = (uint32_t)cfs;    memcpy(buf + off, &l, 4); off += 4; memcpy(buf + off, cf, cfs);  off += cfs;
                l = (uint32_t)mts;    memcpy(buf + off, &l, 4); off += 4; if (mt) { memcpy(buf + off, mt, mts); off += mts; }
                l = (uint32_t)trp_sz; memcpy(buf + off, &l, 4); off += 4; memcpy(buf + off, trp, trp_sz); off += trp_sz;
                free(trp);
                count++;
                emitted++;
            }
            closedir(home);
        }
        if (emitted == 0 && count < 256) {
            size_t need = 1 + strlen(npwr) + 1 + strlen(tid) + 1 + 1
                        + 4 + cfs + 4 + mts + 4;
            if (off + need < cap) {
                buf[off++] = (uint8_t)strlen(npwr); memcpy(buf + off, npwr, strlen(npwr)); off += strlen(npwr);
                buf[off++] = (uint8_t)strlen(tid);  memcpy(buf + off, tid, strlen(tid));   off += strlen(tid);
                buf[off++] = 0;
                buf[off++] = 0;
                uint32_t l;
                l = (uint32_t)cfs; memcpy(buf + off, &l, 4); off += 4; memcpy(buf + off, cf, cfs); off += cfs;
                l = (uint32_t)mts; memcpy(buf + off, &l, 4); off += 4; if (mt) { memcpy(buf + off, mt, mts); off += mts; }
                l = 0;             memcpy(buf + off, &l, 4); off += 4;
                count++;
            }
        }
        free(cf); free(mt);
    }
    closedir(conf);

    uint16_t c16 = (uint16_t)count;
    memcpy(buf, &c16, 2);
    dbg_kv("tl count=", (unsigned long)count);
    dbg_kv("tl bytes=", (unsigned long)off);
    send_response(session->sock, RESP_DATA, buf, (uint32_t)off);
    free(buf);
}

// "NPWR|entry.png" — raw PNG bytes from the set's UCP (icons on demand).
void handle_trophy_icon(client_session_t *session, const char *arg) {
    if (!arg || !*arg) { send_error(session->sock, "Usage: NPWR|file.png"); return; }
    char npwr[24] = {0};
    const char *bar = strchr(arg, '|');
    if (!bar || bar - arg >= 23) { send_error(session->sock, "Usage: NPWR|file.png"); return; }
    memcpy(npwr, arg, bar - arg);
    const char *entry = bar + 1;
    // Path traversal guard — entry names are flat PNG filenames only.
    if (strchr(entry, '/') || strstr(entry, "..") || !*entry) {
        send_error(session->sock, "Bad entry name");
        return;
    }
    char ucp_path[PATH_MAX];
    if (find_trophy_ucp(npwr, "", ucp_path, sizeof(ucp_path)) != 0) {
        send_error(session->sock, "Trophy set not found");
        return;
    }
    uint8_t *png = NULL; size_t sz = 0;
    if (ucp_extract(ucp_path, entry, &png, &sz) != 0) {
        // Localized icon variants (icon0_ja-JP.png etc.) — fall back to the
        // first icon0* entry when the exact name misses.
        if (strncmp(entry, "icon0", 5) == 0 &&
            ucp_extract_prefix(ucp_path, "icon0", &png, &sz, NULL, 0) != 0) {
            send_error(session->sock, "Icon not found in archive");
            return;
        } else if (strncmp(entry, "icon0", 5) != 0) {
            send_error(session->sock, "Icon not found in archive");
            return;
        }
    }
    send_response(session->sock, RESP_DATA, png, (uint32_t)sz);
    free(png);
}

// ============================================================================
// TROPHY UNLOCK (CMD 0x82) — "unlock:<id|all>" / "lock:<id>"
// Routes through the trophy daemon's own debug API
// (sceNpTrophy2SystemDebugUnlockTrophy → IPMI unlock job) so TRPTITLE.DAT is
// updated by Sony's code path — correct mask, timestamps and section hashes.
//
// The daemon binds the npCommunicationId from the CALLING process, so the
// target game must be RUNNING: we borrow its address space with the same
// PT_ATTACH/register-hijack remote-call machinery as the ShellCore pad borrow.
// ============================================================================
// Marker libs that flag a trophy-capable game process. Newer-SDK titles
// (Onimusha WotS, Pragmata) never map libSceNpTrophy2 — their trophy flow runs
// purely through libSceNpUniversalDataSystem — so UDS must qualify too.
static const char *g_trp_marker_libs[] = {
    "libSceNpTrophy2.sprx", "libSceNpTrophy.sprx",
    "libSceNpUniversalDataSystem.sprx", NULL
};
static pid_t trp_proc_marker(pid_t p, uint32_t *tr2h_out, const char **mark) {
    for (int i = 0; g_trp_marker_libs[i]; i++) {
        uint32_t h = 0;
        if (krpc_dynlib_handle(p, g_trp_marker_libs[i], &h) == 0 && h) {
            if (i == 0) *tr2h_out = h;    // keep the NpTrophy2 handle semantics
            if (mark) *mark = g_trp_marker_libs[i];
            return 1;
        }
    }
    return 0;
}
static int trp_find_trophy_proc(uint32_t *tr2h_out, char *diag, size_t dsz) {
    if (diag) diag[0] = 0;
    *tr2h_out = 0;
    // Prefer the game executable names.
    static const char *names[] = { "eboot.bin", "eboot", NULL };
    for (int i = 0; names[i]; i++) {
        pid_t p = proc_find_name(names[i]);
        if (p > 0) {
            const char *mark = NULL;
            if (trp_proc_marker(p, tr2h_out, &mark)) {
                if (diag) snprintf(diag + strlen(diag), dsz - strlen(diag),
                                   " via:%s", mark);
                return p;
            }
            if (diag) snprintf(diag + strlen(diag), dsz - strlen(diag),
                               " eboot:%d(noLib)", (int)p);
        }
    }
    // Walk all processes; collect every candidate, prefer an eboot-like comm.
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
    uint8_t *buf = malloc(len);
    pid_t found = -1;
    if (buf && sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
        size_t sz = ((struct kinfo_proc *)buf)->ki_structsize;
        for (uint8_t *p = buf; p < buf + len && sz; p += sz) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_pid == getpid() || ki->ki_pid <= 0) continue;
            const char *mark = NULL;
            if (trp_proc_marker(ki->ki_pid, tr2h_out, &mark)) {
                if (diag && strlen(diag) < dsz - 48)
                    snprintf(diag + strlen(diag), dsz - strlen(diag),
                             " %d:%s(%s)", (int)ki->ki_pid, ki->ki_comm, mark);
                if (found < 0) found = ki->ki_pid;
                if (ki->ki_comm[0] && strstr(ki->ki_comm, "eboot")) {
                    found = ki->ki_pid;
                    trp_proc_marker(ki->ki_pid, tr2h_out, NULL);
                    break;
                }
            }
        }
    }
    free(buf);
    return found;
}

// Async libSceNpTrophy unlock job. Every NP API call below can wedge inside
// kernel IPC (module load, daemon roundtrip) — they must NEVER run on the
// command thread. The worker writes progress to a shared buffer so a hung
// worker still shows exactly which step blocked.
struct nplib_job {
    volatile int running;
    volatile int step;
    volatile int done;
    int single;                 // -1 = all
    char commid[16];            // optional explicit commId ("" = auto)
    char buf[3072];
    volatile int len;
};
static struct nplib_job g_nplib;
static pthread_mutex_t g_nplib_lock = PTHREAD_MUTEX_INITIALIZER;

static void nplib_log(const char *fmt, ...) {
    if (g_nplib.len >= (int)sizeof(g_nplib.buf) - 160) return;
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(g_nplib.buf + g_nplib.len, sizeof(g_nplib.buf) - g_nplib.len, fmt, ap);
    va_end(ap);
    if (n > 0) g_nplib.len += n;
}

static void *nplib_worker(void *unused) {
    (void)unused;
    pid_t me = getpid();
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);

    // crash pad: a bad signature/segv bounces back here instead of killing
    // the whole payload process.
    wdg_install_handler();
    if (sigsetjmp(t_wdg_jmp, 1) != 0) {
        t_wdg_armed = 0;
        nplib_log("CRASHED at step %d\n", g_nplib.step);
        kernel_set_ucred_authid(me, oa);
        g_nplib.done = 1;
        return NULL;
    }
    t_wdg_armed = 1;

    // hoisted so nplib_out cleanup is safe from every goto
    int (*pGetRunning)(int, void*) = NULL;
    int (*pCreateCtx)(int*, const void*, void*, int) = NULL;
    int (*pCreateHnd)(int*) = NULL;
    int (*pRegister)(int, int, int, int) = NULL;
    int (*pGameInfo)(int, int, void*, int) = NULL;
    int (*pUnlock)(int, int, int, int*) = NULL;
    int (*pDestroyH)(int) = NULL;
    int (*pDestroyC)(int) = NULL;
    int ctx = -1, hnd = -1;

    // --- step 1: resolve helpers. NEVER call sceKernelLoadStartModule — it
    // wedges the whole process in kernel IPC (see get_module_handle note). ---
    g_nplib.step = 1;
    resolve_extendedinfo_functions();
    uint32_t kh = find_kernel_module_handle();
    int (*pKDlsym)(int, const char*, void*) = NULL;
    if (kh) {
        char nb[12]; nid_encode("sceKernelDlsym", nb);
        pKDlsym = (void*)krpc_resolve_sym(me, kh, nb);
        if (!pKDlsym) pKDlsym = (void*)krpc_dlsym_checked(me, kh, "sceKernelDlsym");
    }
    int (*pSysmodLoad)(int) = NULL;
    int (*pSysmodHandle)(int, int*) = NULL;
    uint32_t smh = 0;
    if (krpc_dynlib_handle(me, "libSceSysmodule.sprx", &smh) == 0 && smh) {
        pSysmodLoad   = (void*)krpc_dlsym_checked(me, smh, "sceSysmoduleLoadModuleInternal");
        pSysmodHandle = (void*)krpc_dlsym_checked(me, smh, "sceSysmoduleGetModuleHandleInternal");
    }
    nplib_log("kh=%u dlsym=%p sysmod(load=%p geth=%p) modlist=%p modinfo=%p\n",
              kh, (void*)pKDlsym, (void*)pSysmodLoad, (void*)pSysmodHandle,
              (void*)g_sceKernelGetModuleList, (void*)g_sceKernelGetModuleInfo);

    // --- step 2: sysmodule loads ONLY (LoadStartModule wedges the process) ---
    g_nplib.step = 2;
    int smh22 = 0, smh20 = 0;
    if (pSysmodLoad) {
        int rc;
        rc = pSysmodLoad(0x80000022);
        nplib_log("sysmodLoad(0x80000022)=0x%x\n", rc);
        if (rc == 0 && pSysmodHandle) pSysmodHandle(0x80000022, &smh22);
        rc = pSysmodLoad(0x80000020);
        nplib_log("sysmodLoad(0x80000020)=0x%x\n", rc);
        if (rc == 0 && pSysmodHandle) pSysmodHandle(0x80000020, &smh20);
    }

    // --- step 2b: find dynlib handles. GetModuleList/GetModuleInfo are direct
    // in-process syscalls (no RPC channel) — safe after sysmodule load. ---
    uint32_t th = 0, th1 = 0, th2 = 0;
    if (g_sceKernelGetModuleList && g_sceKernelGetModuleInfo) {
        uint32_t hs[256]; size_t cnt = 0;
        int lrc = g_sceKernelGetModuleList(hs, 256, &cnt);
        nplib_log("GetModuleList rc=%d cnt=%zu\n", lrc, cnt);
        if (lrc == 0) {
            for (size_t i = 0; i < cnt && i < 256; i++) {
                unsigned char mi[0x200]; memset(mi, 0, sizeof(mi));
                *(uint64_t*)mi = sizeof(mi);
                if (g_sceKernelGetModuleInfo(hs[i], mi, sizeof(mi)) != 0) continue;
                const char *nm = (const char*)mi + 8;
                nplib_log("  mod h=%u '%s'\n", hs[i], nm);
                if (strstr(nm, "Trophy2")) { if (!th2) th2 = hs[i]; }
                else if (strstr(nm, "Trophy") || strstr(nm, "trophy")) { if (!th1) th1 = hs[i]; }
            }
        }
    }
    // walk own vmmap — sysmodule-loaded libs appear as file-backed regions
    {
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, me };
        size_t vsize = 0;
        if (sysctl(mib, 4, NULL, &vsize, NULL, 0) == 0 && vsize) {
            char *vb = malloc(vsize + vsize / 4);
            if (vb) {
                size_t vs2 = vsize + vsize / 4;
                if (sysctl(mib, 4, vb, &vs2, NULL, 0) == 0) {
                    for (char *pp = vb; pp + sizeof(int) <= vb + vs2; ) {
                        struct kinfo_vmentry *kv = (struct kinfo_vmentry *)pp;
                        if (kv->kve_structsize <= 0) break;
                        pp += kv->kve_structsize;
                        if (kv->kve_path[0])
                            nplib_log("  vmmap %llx-%llx '%s' p=%x\n",
                                (unsigned long long)kv->kve_start,
                                (unsigned long long)kv->kve_end,
                                kv->kve_path, kv->kve_protection);
                    }
                }
                free(vb);
            }
        }
    }
    if (!th1) krpc_dynlib_handle(me, "libSceNpTrophy.sprx", &th1);
    if (!th2) krpc_dynlib_handle(me, "libSceNpTrophy2.sprx", &th2);
    nplib_log("handles: trophy=%u trophy2=%u\n", th1, th2);

    // --- step 2c: probe exports via sceKernelDlsym (direct, in-process) ---
    // Candidates: dynlib handles AND the raw sysmodule handles — the kernel
    // dlsym may accept the sysmodule handle namespace directly.
    const char *fam = NULL;
    int cand_h[4] = { (int)th1, (int)th2, smh22, smh20 };
    const char *cand_tag[4] = { "trophy", "trophy2", "sm22", "sm20" };
    if (pKDlsym) {
        for (int i = 0; i < 4; i++) {
            if (!cand_h[i]) continue;
            void *pp = NULL;
            int drc = pKDlsym(cand_h[i], "sceNpTrophyCreateContext", &pp);
            nplib_log("dlsym %s(%d,CreateCtx)=0x%x p=%p\n", cand_tag[i], cand_h[i], drc, pp);
            if (!pp) {
                drc = pKDlsym(cand_h[i], "sceNpTrophy2CreateContext", &pp);
                nplib_log("dlsym %s(%d,2CreateCtx)=0x%x p=%p\n", cand_tag[i], cand_h[i], drc, pp);
                if (pp) { th = cand_h[i]; fam = "sceNpTrophy2"; }
            } else { th = cand_h[i]; fam = "sceNpTrophy"; }
            if (fam) break;
        }
    }
    // last resort: krpc dlsym on the handles we found
    if (!fam) {
        for (int i = 0; i < 4; i++) {
            if (!cand_h[i]) continue;
            intptr_t p1 = (intptr_t)krpc_dlsym_checked(me, cand_h[i], "sceNpTrophyCreateContext");
            intptr_t p2 = (intptr_t)krpc_dlsym_checked(me, cand_h[i], "sceNpTrophy2CreateContext");
            nplib_log("krpc probe %s(h=%d): v1=%lx v2=%lx\n", cand_tag[i], cand_h[i], (long)p1, (long)p2);
            if (p1) { th = cand_h[i]; fam = "sceNpTrophy"; break; }
            if (p2) { th = cand_h[i]; fam = "sceNpTrophy2"; break; }
        }
    }
    nplib_log("th=%u fam=%s\n", th, fam ? fam : "none");
    if (!th || !fam) goto nplib_out;

    // --- step 3: resolve the exports in the detected family ---

    g_nplib.step = 3;
    char sn[96];
    #define NPSYM(field, suffix, proto) do { \
        snprintf(sn, sizeof(sn), "%s%s", fam, suffix); \
        void *pp_ = NULL; \
        int drc_ = pKDlsym ? pKDlsym((int)th, sn, &pp_) : -1; \
        if (!pp_) pp_ = krpc_dlsym_checked(me, th, sn); \
        field = (proto)pp_; \
        nplib_log("  %s rc=%d p=%p\n", sn, drc_, pp_); \
    } while (0)
    NPSYM(pGetRunning, "IntGetRunningTitle", int(*)(int,void*));
    NPSYM(pCreateCtx, "CreateContext", int(*)(int*,const void*,void*,int));
    NPSYM(pCreateHnd, "CreateHandle", int(*)(int*));
    NPSYM(pRegister,  "RegisterContext", int(*)(int,int,int,int));
    NPSYM(pGameInfo,  "GetGameInfo", int(*)(int,int,void*,int));
    NPSYM(pUnlock,    "UnlockTrophy", int(*)(int,int,int,int*));
    NPSYM(pDestroyH,  "DestroyHandle", int(*)(int));
    NPSYM(pDestroyC,  "DestroyContext", int(*)(int));
    #undef NPSYM
    nplib_log("getrun=%p cctx=%p chnd=%p reg=%p ginfo=%p unl=%p dh=%p dc=%p\n",
              (void*)pGetRunning, (void*)pCreateCtx, (void*)pCreateHnd,
              (void*)pRegister, (void*)pGameInfo, (void*)pUnlock,
              (void*)pDestroyH, (void*)pDestroyC);
    if (!pCreateCtx || !pCreateHnd || !pRegister || !pUnlock) goto nplib_out;

    // --- step 4: commId ---
    g_nplib.step = 4;
    unsigned char commid[12];
    memset(commid, 0, sizeof(commid));
    if (g_nplib.commid[0]) {
        size_t cl = strlen(g_nplib.commid);
        memcpy(commid, g_nplib.commid, cl > 11 ? 11 : cl);
        nplib_log("commId='%s' (explicit)\n", g_nplib.commid);
    } else {
        int grc = pGetRunning ? pGetRunning(0, commid) : -1;
        nplib_log("GetRunningTitle=0x%x comm='%.9s' num=%u\n", grc, commid, commid[10]);
        if (grc || !commid[0]) goto nplib_out;
    }

    // --- step 5: context + handle + register ---
    g_nplib.step = 5;
    unsigned char unk[0xa0]; memset(unk, 0, sizeof(unk));
    int rc = pCreateCtx(&ctx, commid, unk, 0);
    nplib_log("CreateContext=0x%x ctx=%d\n", rc, ctx);
    if (rc) goto nplib_out;
    rc = pCreateHnd(&hnd);
    nplib_log("CreateHandle=0x%x hnd=%d\n", rc, hnd);
    if (rc) goto nplib_out;
    rc = pRegister(ctx, hnd, 0, 0);
    nplib_log("RegisterContext=0x%x\n", rc);
    // 0x80553921 = already registered — context still usable, continue.

    // --- step 6: unlock ---
    g_nplib.step = 6;
    int first2 = g_nplib.single, last2 = g_nplib.single;
    if (g_nplib.single < 0) {
        unsigned char gi[0x4a0]; memset(gi, 0, sizeof(gi));
        *(uint32_t*)gi = sizeof(gi);
        int grc2 = pGameInfo ? pGameInfo(ctx, hnd, gi, 0) : -1;
        int count = grc2 == 0 ? (int)*(uint32_t*)(gi + 0xc) : 0;
        nplib_log("GetGameInfo=0x%x count=%d title='%.40s'\n", grc2, count, gi + 0x20);
        first2 = 0; last2 = (count > 0 && count <= 128) ? count - 1 : 127;
    }
    int ok = 0, already = 0, err = 0;
    for (int id = first2; id <= last2; id++) {
        int plat = -1;
        int urc = pUnlock(ctx, hnd, id, &plat);
        if (urc == 0) { ok++; nplib_log("  [%d] UNLOCKED plat=%d\n", id, plat); }
        else if (urc == (int)0x80551611) already++;
        else if (urc == (int)0x80551606) { }
        else { err++; nplib_log("  [%d] rc=0x%x\n", id, urc); }
    }
    nplib_log("done: %d unlocked, %d already, %d err\n", ok, already, err);

nplib_out:
    t_wdg_armed = 0;
    if (pDestroyH && hnd >= 0) pDestroyH(hnd);
    if (pDestroyC && ctx >= 0) pDestroyC(ctx);
    kernel_set_ucred_authid(me, oa);
    g_nplib.done = 1;
    return NULL;
}

// Bounded substring find — no memmem() in this libc.
static const char *memfind(const char *h, const char *hend, const char *nd) {
    size_t nl = strlen(nd);
    if (!nl) return h;
    for (; h && h + nl <= hend; h++)
        if (!memcmp(h, nd, nl)) return h;
    return NULL;
}

// Per-trophy unlock plan. The event that unlocks a trophy is resolved from
// the game's own stats_extraction.json — NOT hardcoded: Astro Bot feeds
// progressive trophies from custom COUNT__* events with a uint64 "counter"
// property, while Little Nightmares uses _UnlockTrophy/_UpdateTrophyProgress.
// evkind: 0=_UnlockTrophy, 1=_UpdateTrophyProgress, 2=custom event, -1 unknown
typedef struct {
    int id, prog, target, statid, gid;
    int evkind, evval;           // evval: rule's condition value (-1=none)
    char evname[64], evprop[64];
    char evprop2[64], evstr[64]; // condition property / non-numeric value
    int type1, type2;            // 1=int64 2=uint32 3=uint64 4=string 0=int32
    int counter;                 // event also declares "counterBase"
} trop_ent_t;

// Scan the "trophies" array. Each entry that carries an "unlockCondition" is
// a trophy (group records share the "id" key but lack it). Returns count or -1.
static int tropconf_parse(const uint8_t *j, size_t n, trop_ent_t *out, int cap) {
    const char *end = (const char *)j + n;
    const char *s = memfind((const char *)j, end, "\"trophies\"");
    if (!s) return -1;
    int cnt = 0;
    while (cnt < cap && (s = memfind(s, end, "\"id\":\"")) != NULL) {
        const char *q = s + 6;
        const char *nx = memfind(q, end, "\"id\":\"");
        const char *lim = nx ? nx : end;
        if (!memfind(q, lim, "\"unlockCondition\"")) { s = q; continue; }
        out[cnt].id = atoi(q);
        out[cnt].prog = memfind(q, lim, "\"progressive\":true") != NULL;
        out[cnt].target = 1;
        out[cnt].statid = -1;
        const char *tv = memfind(q, lim, "\"targetValue\":\"");
        if (tv) { int t = atoi(tv + 15); if (t > 0) out[cnt].target = t; }
        const char *si = memfind(q, lim, "\"udsStatId\":\"");
        if (si) out[cnt].statid = atoi(si + 13);
        out[cnt].gid = 0;
        const char *gi = memfind(q, lim, "\"groupId\":\"");
        if (gi) out[cnt].gid = atoi(gi + 11);
        out[cnt].evkind = -1; out[cnt].evval = -1;
        out[cnt].evname[0] = 0; out[cnt].evprop[0] = 0;
        cnt++;
        s = q;
    }
    return cnt;
}

// stats_extraction.json: locate the rule that feeds stat `sid` — a rule's
// action.output.statId == sid — and return its condition.eventName plus the
// action.input property path (e.g. "counter" from "$.counter"). Prefers the
// standard trophy events over custom ones, skips reset/clear rules.
// Returns 1 on hit.
// Last  "key": "$.name"  inside [from, to) -> name.
static void uds_path_prop(const char *from, const char *to, const char *key,
                          char *out, size_t osz) {
    const char *found = NULL;
    for (const char *m = memfind(from, to, key); m;
         m = memfind(m + 1, to, key)) {
        const char *v = m + strlen(key);
        while (v < to && (*v == ' ' || *v == ':')) v++;
        if (v + 2 < to && v[0] == '"' && v[1] == '$' && v[2] == '.')
            found = v + 3;
    }
    out[0] = 0;
    if (!found) return;
    const char *pe = memchr(found, '"', to - found);
    if (pe && (size_t)(pe - found) < osz) {
        memcpy(out, found, pe - found); out[pe - found] = 0;
    }
}

// stats_extraction.json: the rule feeding stat `sid`. A rule can need TWO
// properties: the one it reads ("input") and the one its condition tests
// ("path" + "value"). Both must be in the event or the rule never matches.
static int udsrule_for_stat(const uint8_t *j, size_t n, int sid,
                            trop_ent_t *t) {
    const char *end = (const char *)j + n;
    const char *s = (const char *)j;
    int best = -1;
    while ((s = memfind(s, end, "\"statId\"")) != NULL) {
        const char *q = s + 8;
        while (q < end && (*q == ' ' || *q == ':')) q++;
        if (atoi(q) != sid) { s = q; continue; }
        const char *rs = (const char *)j;
        for (const char *m = memfind(rs, s, "\"ruleId\""); m;
             m = memfind(m + 1, s, "\"ruleId\""))
            rs = m;
        const char *ev = NULL;
        for (const char *m = memfind(rs, s, "\"eventName\""); m;
             m = memfind(m + 1, s, "\"eventName\"")) {
            const char *v = m + 11;
            while (v < end && (*v == ' ' || *v == ':')) v++;
            if (v < end && *v == '"') ev = v + 1;
        }
        if (!ev) { s = q; continue; }
        const char *ne = memchr(ev, '"', end - ev);
        if (!ne || ne - ev >= 64) { s = q; continue; }
        char en[64]; memcpy(en, ev, ne - ev); en[ne - ev] = 0;
        if (!strcmp(en, "reset") || strstr(en, "Reset") || strstr(en, "_reset")) {
            s = q; continue;
        }
        int k = !strcmp(en, "_UnlockTrophy") ? 0
              : !strcmp(en, "_UpdateTrophyProgress") ? 1
              : (strstr(en, "eset") || strstr(en, "lear")) ? 3 : 2;
        if (best >= 0 && best <= k) { s = q; continue; }
        best = k;

        char in[64], cond[64], str[64] = "";
        uds_path_prop(rs, s, "\"input\"", in, sizeof(in));
        uds_path_prop(rs, s, "\"path\"", cond, sizeof(cond));
        long cv = -1;
        for (const char *m = memfind(rs, s, "\"value\""); m;
             m = memfind(m + 1, s, "\"value\"")) {
            const char *v = m + 7;
            while (v < s && (*v == ' ' || *v == ':')) v++;
            if (v >= s) continue;
            if (*v == '"') {
                const char *a = v + 1, *d = a;
                if (*d == '-') d++;
                const char *d0 = d;
                while (d < s && *d >= '0' && *d <= '9') d++;
                if (d > d0 && d < s && *d == '"') { cv = atol(a); str[0] = 0; }
                else {
                    const char *e = memchr(a, '"', s - a);
                    if (e && e - a < 64) {
                        memcpy(str, a, e - a); str[e - a] = 0; cv = -1;
                    }
                }
            } else if (*v == '-' || (*v >= '0' && *v <= '9')) {
                cv = atol(v); str[0] = 0;
            }
        }
        snprintf(t->evname, sizeof(t->evname), "%s", en);
        if (in[0] && cond[0] && strcmp(in, cond)) {
            snprintf(t->evprop, sizeof(t->evprop), "%s", in);
            snprintf(t->evprop2, sizeof(t->evprop2), "%s", cond);
        } else {
            snprintf(t->evprop, sizeof(t->evprop), "%s", in[0] ? in : cond);
            t->evprop2[0] = 0;
        }
        snprintf(t->evstr, sizeof(t->evstr), "%s", str);
        t->evval = (int)cv;
        t->evkind = k > 2 ? 2 : k;
        s = q;
    }
    return best >= 0;
}

// events_definition.json: declared type of property `prop` of event `ev`.
// The daemon validates the value type against this, so the setter must match.
static int udsprop_type(const uint8_t *j, size_t n,
                        const char *ev, const char *prop) {
    const char *end = (const char *)j + n;
    char nk[96];
    snprintf(nk, sizeof(nk), "\"%s\"", ev);
    const char *e = memfind((const char *)j, end, nk);
    if (!e) return 0;
    snprintf(nk, sizeof(nk), "\"$.%s\"", prop);
    const char *pp = memfind(e, end, nk);
    if (!pp) return 0;
    const char *lim = pp + 200 < end ? pp + 200 : end;
    const char *dt = memfind(pp, lim, "\"dataType\"");
    if (!dt) return 0;
    const char *de = dt + 40 < end ? dt + 40 : end;
    if (memfind(dt, de, "uint64")) return 3;
    if (memfind(dt, de, "uint32")) return 2;
    if (memfind(dt, de, "int64")) return 1;
    if (memfind(dt, de, "string") || memfind(dt, de, "String")) return 4;
    return 0;
}

// Does event `ev` declare a "counterBase" property?
static int udsevent_has_counterbase(const uint8_t *j, size_t n,
                                    const char *ev) {
    const char *end = (const char *)j + n;
    char nk[96];
    snprintf(nk, sizeof(nk), "\"%s\"", ev);
    const char *e = memfind((const char *)j, end, nk);
    if (!e) return 0;
    const char *nx = memfind(e + strlen(nk), end, "\"eventName\"");
    return memfind(e, nx ? nx : end, "\"$.counterBase\"") != NULL;
}

// pid → title_id via sceKernelGetAppInfo. The field offset varies across
// app_info layouts — find the "AAAA#####" pattern (PPSA/CUSA/NPXS…) inside
// the returned struct instead of trusting a fixed offset.
static int running_game_tid(pid_t pid, char tid[16], char *diag, size_t dsz) {
    resolve_appmgr_functions();
    if (!g_sceKernelGetAppInfo) {
        snprintf(diag, dsz, "noGetAppInfo"); return -1;
    }
    app_info_t ai; memset(&ai, 0, sizeof(ai));
    int grc = g_sceKernelGetAppInfo(pid, &ai);
    tid[0] = 0;
    const uint8_t *raw = (const uint8_t *)&ai;
    for (size_t i = 0; i + 9 <= sizeof(ai) && !tid[0]; i++) {
        int ok = 1;
        for (int k = 0; k < 4; k++)
            if (raw[i + k] < 'A' || raw[i + k] > 'Z') { ok = 0; break; }
        if (!ok) continue;
        for (int k = 4; k < 9; k++)
            if (raw[i + k] < '0' || raw[i + k] > '9') { ok = 0; break; }
        if (ok) { memcpy(tid, raw + i, 9); tid[9] = 0; }
    }
    if (grc != 0 || !tid[0]) {
        snprintf(diag, dsz, "appinfo rc=%d raw='%.24s'", grc, (const char *)raw);
        return -1;
    }
    return 0;
}

// The running game's tropconf.json: tid → npbind.dat → NPWR → registered
// TROPHY.UCP (appmeta/user-app fallbacks).
static int running_game_tropconf(pid_t pid, uint8_t **out, size_t *out_sz,
                                 char *diag, size_t dsz) {
    *out = NULL; *out_sz = 0;
    char tid[16];
    if (running_game_tid(pid, tid, diag, dsz) != 0) return -1;
    char npwr[24] = {0}, pb[PATH_MAX];
    snprintf(pb, sizeof(pb), "/system_data/priv/appmeta/%s/trophy2/npbind.dat", tid);
    if (!npbind_npwr(pb, npwr)) {
        snprintf(pb, sizeof(pb), "/user/app/%s/sce_sys/trophy2/npbind.dat", tid);
        npbind_npwr(pb, npwr);
    }
    char ucp[PATH_MAX];
    if (find_trophy_ucp(npwr, tid, ucp, sizeof(ucp)) != 0) {
        snprintf(diag, dsz, "noUCP tid=%s npwr=%s", tid, npwr); return -1;
    }
    int rc = ucp_extract(ucp, "tropconf.json", out, out_sz);
    if (rc != 0) snprintf(diag, dsz, "ucp=%s noTropconf", ucp);
    else snprintf(diag, dsz, "ucp=%s sz=%zu", ucp, *out_sz);
    return rc;
}

// The running game's uds00.ucp member (stats_extraction.json etc.) —
// /user/app/<tid>/sce_sys/uds/ or the appmeta copy. First-gen UDS titles
// (Astro's Playroom PPSA01325) ship NO uds00.ucp on disk — the daemon keeps
// the registered schema package at /user/np_uds/nobackup/conf/<NPWR>/uds.ucp,
// reached via tid → npbind.dat → NPWR.
static int running_game_uds_member(pid_t pid, const char *name,
                                   uint8_t **out, size_t *out_sz) {
    *out = NULL; *out_sz = 0;
    char tid[16], diag[64];
    if (running_game_tid(pid, tid, diag, sizeof(diag)) != 0) return -1;
    char ucp[PATH_MAX];
    snprintf(ucp, sizeof(ucp), "/system_data/priv/appmeta/%s/uds/uds00.ucp", tid);
    if (!file_exists(ucp))
        snprintf(ucp, sizeof(ucp), "/user/app/%s/sce_sys/uds/uds00.ucp", tid);
    if (!file_exists(ucp)) {
        char npwr[24] = {0}, pb[PATH_MAX];
        snprintf(pb, sizeof(pb), "/system_data/priv/appmeta/%s/trophy2/npbind.dat", tid);
        if (!npbind_npwr(pb, npwr)) {
            snprintf(pb, sizeof(pb), "/user/app/%s/sce_sys/trophy2/npbind.dat", tid);
            npbind_npwr(pb, npwr);
        }
        if (!npwr[0]) {
            snprintf(pb, sizeof(pb), "/system_data/priv/appmeta/%s/uds/npbind.dat", tid);
            npbind_npwr(pb, npwr);
        }
        if (npwr[0])
            snprintf(ucp, sizeof(ucp),
                     "/user/np_uds/nobackup/conf/%s/uds.ucp", npwr);
        if (!npwr[0] || !file_exists(ucp)) return -1;
    }
    return ucp_extract(ucp, name, out, out_sz);
}

// PostEvent signature probe. On 13.60+ option 1 is the stat-extraction
// signature; on FW 5.50 option 1 is rejected with 0x80553102 (invalid
// argument) and option 0 — the journaled 7.6.0 signature — is the one that
// awards. Try 1 first, fall back to 0; *opt_out reports which one worked
// (-1 if both failed).
static long uds_post_try(rpc_sess_t *s, intptr_t f_post, int32_t c, int32_t h,
                         long ev, int *opt_out) {
    static const int opts[2] = { 1, 0 };
    long rp = -1;
    *opt_out = -1;
    for (int i = 0; i < 2 && (int32_t)rp < 0 && !s->dead; i++) {
        rp = rpc_call(s, f_post, c, h, ev, opts[i], 0, 0);
        if ((int32_t)rp >= 0) *opt_out = opts[i];
    }
    return rp;
}

// Query the daemon's own unlock state for one trophy via the borrowed
// Trophy2 pair (GetTrophyInfo). Returns 1 = unlocked, 0 = locked,
// -1 = query impossible (no pair / call failed).
static int t2_query_unlocked(rpc_sess_t *s, pid_t pid, intptr_t f_tti,
                             int32_t tctx, int32_t thnd, int tid) {
    if (f_tti <= 0 || tctx <= 0 || thnd <= 0) return -1;
    long rt = rpc_call(s, f_tti, tctx, thnd, tid,
                       s->scratch + 0x400, s->scratch + 0xa00, 0);
    if ((int32_t)rt < 0) return -1;
    uint32_t un = 0;
    rpc_read(pid, s->scratch + 0xa04, &un, 4);
    return un != 0;
}

// ---------------------------------------------------------------------------
// Before the first unlock or reset of a set, each profile's state is saved as
// the "auto" backup, next to its other backups (see webpanel.h).
// ---------------------------------------------------------------------------
#ifndef TROPHY_HOME_ROOT
#define TROPHY_HOME_ROOT "/user/home"
#endif
// NPWRxxxxx_xx only — the id comes off the network and is used in paths.
static int trophy_npwr_ok(const char *n) {
    if (strncmp(n, "NPWR", 4)) return 0;
    size_t l = strlen(n);
    if (l < 9 || l > 20) return 0;
    for (size_t i = 4; i < l; i++)
        if (!((n[i] >= '0' && n[i] <= '9') || n[i] == '_')) return 0;
    return 1;
}

// Copy via tmp + rename, keeping owner and mode. 0 = ok.
static int trophy_copy(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) return -1;
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.tmp", dst);
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(tmp, "wb");
    if (!out) { fclose(in); return -1; }
    char buf[8192]; size_t r; int ok = 1;
    while ((r = fread(buf, 1, sizeof(buf), in)) > 0)
        if (fwrite(buf, 1, r, out) != r) { ok = 0; break; }
    if (ferror(in)) ok = 0;
    fclose(in);
    if (fclose(out) != 0) ok = 0;
    if (ok) {
        if (chown(tmp, st.st_uid, st.st_gid) != 0) { /* best effort */ }
        chmod(tmp, st.st_mode & 0777);
        if (rename(tmp, dst) != 0) ok = 0;
    }
    if (!ok) unlink(tmp);
    return ok ? 0 : -1;
}

static int tm_save_auto(const char *npwr, const char *uid);   // webpanel.h

// Keeps an existing backup (the oldest state). Returns 0 ok, -1 failed.
static int trophy_backup(const char *npwr) {
    if (!trophy_npwr_ok(npwr)) return -1;
    DIR *home = opendir(TROPHY_HOME_ROOT);
    if (!home) return -1;
    int failed = 0, covered = 0;
    struct dirent *e;
    while ((e = readdir(home))) {
        if (e->d_name[0] == '.' || strlen(e->d_name) != 8) continue;
        int r = tm_save_auto(npwr, e->d_name);
        if (r < 0) failed = 1;
        else if (r > 0) covered++;
    }
    closedir(home);
    return (failed || !covered) ? -1 : 0;
}

// One UDS session in the game process → per-trophy events. want_all posts
// every entry in the game's tropconf (each with its own event type/target);
// a single id uses its tropconf entry, or — if the config can't be read —
// both event shapes in turn (the extractor only applies the rule whose
// eventName matches that trophy's stat, so the unmatched post is a no-op).
// Setter matching a property's declared type (see udsprop_type).
static intptr_t uds_setter(int type, intptr_t i32, intptr_t i64,
                           intptr_t u32, intptr_t u64) {
    if (type == 3 && u64 > 0) return u64;
    if (type == 2 && u32 > 0) return u32;
    if (type == 1 && i64 > 0) return i64;
    return i32;
}

static int trp_row_unlocked(const uint8_t *d, size_t len, int tid);

static void uds_trophy_unlock(client_session_t *session, int want_all, int want_id) {
    pid_t me = getpid();
    time_t t_start = time(NULL);
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    char cand[256]; uint32_t th = 0;
    pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
    if (pid <= 0) {
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock, "no trophy-capable game running — launch the title first");
        return;
    }
    uint32_t uh = 0;
    krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
    // NID-based resolution (krpc_resolve_by_name) — NID-only exports like
    // libSceNpUniversalDataSystem are invisible to dlsym-by-name.
    intptr_t f_init = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemInitialize") : 0;
    intptr_t f_cctx = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateContext") : 0;
    intptr_t f_chnd = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateHandle") : 0;
    intptr_t f_reg  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemRegisterContext") : 0;
    intptr_t f_cev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateEvent") : 0;
    intptr_t f_si3  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt32") : 0;
    if (f_si3 <= 0 && uh)
        f_si3 = krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt64");
    intptr_t f_post = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent") : 0;
    intptr_t f_dev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyEvent") : 0;
    intptr_t f_dh   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyHandle") : 0;
    intptr_t f_dc   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyContext") : 0;
    intptr_t f_si64 = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt64") : 0;
    intptr_t f_ss = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetString") : 0;
    intptr_t f_su64 = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetUInt64") : 0;
    intptr_t f_su32 = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetUInt32") : 0;
    // NP callback pump — the daemon only processes the posted event queue /
    // delivers trophy notifications when the game-side NP runtime is pumped
    // (verified against a working trophy unlocker, which pumps
    // sceNpCheckCallback around RegisterContext and after every post).
    intptr_t f_chk = 0;
    {
        const char *npmods[] = { "libSceNpManager.sprx", "libSceNpUtility.sprx",
                                 "libSceNp.sprx", NULL };
        for (int i = 0; npmods[i] && !f_chk; i++) {
            uint32_t nh = 0;
            if (krpc_dynlib_handle(pid, npmods[i], &nh) == 0 && nh)
                f_chk = krpc_resolve_by_name(pid, nh, "sceNpCheckCallback");
        }
    }
    if (!uh || f_cctx <= 0 || f_chnd <= 0 || f_cev <= 0 || f_si3 <= 0 || f_post <= 0) {
        kernel_set_ucred_authid(me, oa);
        char errmsg[512];
        snprintf(errmsg, sizeof(errmsg),
            "UDS resolve failed: uh=%u init=%lx cctx=%lx chnd=%lx reg=%lx cev=%lx si3=%lx post=%lx",
            uh, (long)f_init, (long)f_cctx, (long)f_chnd, (long)f_reg,
            (long)f_cev, (long)f_si3, (long)f_post);
        send_error(session->sock, errmsg);
        return;
    }
    rpc_sess_t s;
    if (rpc_attach(&s, pid, f_cctx) != 0 || s.dead) {
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock, "remote attach to game process failed");
        return;
    }
    // foreground user — the trophy profile the events must credit
    uint32_t uid = 0;
    uint32_t ush = 0;
    if (krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) == 0 && ush) {
        intptr_t f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        if (f_fg && !s.dead) {
            rpc_call(&s, f_fg, s.scratch + 0x40, 0, 0, 0, 0, 0);
            rpc_read(pid, s.scratch + 0x40, &uid, 4);
        }
    }
    if (!uid) {
        DIR *home = opendir("/user/home");
        if (home) {
            struct dirent *he;
            while ((he = readdir(home))) {
                if (he->d_name[0] == '.') continue;
                uid = (uint32_t)strtoul(he->d_name, NULL, 16);
                if (uid) break;
            }
            closedir(home);
        }
    }
    // Borrow the game's own registered UDS ctx/hnd from the singleton table
    // BEFORE creating our fresh ctx/hnd — otherwise CreateHandle pollutes
    // the table and the scan picks up our handle instead of the game's.
    int32_t game_ctx = 0, game_hnd = 0;
    int game_hnd_minted = 0;
    intptr_t ubase = f_post - 0x9c90;
    intptr_t singleton = 0;
    if (ubase > 0 && !s.dead) rpc_read(pid, ubase + 0x24088, &singleton, 8);
    if (singleton && !s.dead) {
        for (intptr_t sl = singleton + 0x28; sl <= singleton + 0x160 && !game_ctx; sl += 8) {
            intptr_t node = 0; rpc_read(pid, sl, &node, 8);
            if (!node) continue;
            int32_t cid = 0; uint8_t act = 0;
            rpc_read(pid, node + 8, &cid, 4); rpc_read(pid, node + 0x14, &act, 1);
            if (cid > 0 && act) game_ctx = cid;
        }
        for (intptr_t sl = singleton + 0x8; sl <= singleton + 0x800 && !game_hnd; sl += 8) {
            intptr_t node = 0; rpc_read(pid, sl, &node, 8);
            if (!node || (node & 0xf) || node < 0x100000 || (uintptr_t)node > 0x800000000000ULL) continue;
            int32_t cid = 0; uint8_t act = 0;
            rpc_read(pid, node + 8, &cid, 4); rpc_read(pid, node + 0x14, &act, 1);
            if (cid >= 0x20000 && cid < 0x40000 && act) game_hnd = cid;
        }
        if (game_ctx > 0 && game_hnd <= 0 && !s.dead) {
            int32_t fh = 0;
            rpc_call(&s, f_chnd, s.scratch + 0x50, 0, 0, 0, 0, 0);
            rpc_read(pid, s.scratch + 0x50, &fh, 4);
            if (fh > 0 && f_reg > 0) {
                rpc_call(&s, f_reg, game_ctx, fh, 0, 0, 0, 0);
                game_hnd = fh;
                game_hnd_minted = 1;
            }
        }
    }
    // Create a fresh UDS context+handle as fallback and for journal flush.
    int32_t ctx = 0, hnd = 0;
    long rc_cc = -1, rc_ch = -1, rc_reg = -1;
    if (!s.dead) rc_cc = rpc_call(&s, f_cctx, s.scratch, uid, 0, 0, 0, 0);
    if (!s.dead) rpc_read(pid, s.scratch, &ctx, 4);
    if (!s.dead) rc_ch = rpc_call(&s, f_chnd, s.scratch + 8, 0, 0, 0, 0, 0);
    if (!s.dead) rpc_read(pid, s.scratch + 8, &hnd, 4);
    if (ctx > 0 && hnd > 0 && f_reg > 0 && !s.dead)
        rc_reg = rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0);
    if (ctx <= 0 || hnd <= 0 || s.dead) {
        if (hnd > 0 && f_dh > 0 && !s.dead) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (ctx > 0 && f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        if (game_hnd_minted && game_hnd > 0 && f_dh > 0 && !s.dead)
            rpc_call(&s, f_dh, game_hnd, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock, "UDS context/handle setup failed in game process");
        return;
    }
    // event name + property key strings, staged in the remote scratch page
    intptr_t st_unl = s.scratch + 0x100, st_tid = s.scratch + 0x120;
    intptr_t st_upg = s.scratch + 0x160, st_tpg = s.scratch + 0x180;
    rpc_write(pid, st_unl, "_UnlockTrophy", 14);
    rpc_write(pid, st_tid, "_trophy_id", 11);
    rpc_write(pid, st_upg, "_UpdateTrophyProgress", 22);
    rpc_write(pid, st_tpg, "_trophy_progress", 17);

    // Work list: the running game's own tropconf decides event type+target.
    trop_ent_t *plan = (trop_ent_t *)malloc(256 * sizeof(trop_ent_t));
    trop_ent_t *work = (trop_ent_t *)malloc(260 * sizeof(trop_ent_t));
    if (!plan || !work) {
        free(plan); free(work);
        if (f_dh > 0) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (f_dc > 0) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock, "out of memory");
        return;
    }
    char conf_diag[256] = "n/a";
    int np = -1;
    uint8_t *cf = NULL; size_t cfs = 0;
    if (running_game_tropconf(pid, &cf, &cfs, conf_diag, sizeof(conf_diag)) == 0)
        np = tropconf_parse(cf, cfs, plan, 256);
    if (cf) free(cf);
    if (want_all && np <= 0) {
        free(plan); free(work);
        if (f_dh > 0) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (f_dc > 0) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock,
            "cannot read the running game's trophy config — unlock-all needs it");
        return;
    }

    int nw = 0;
    if (want_all) { memcpy(work, plan, np * sizeof(trop_ent_t)); nw = np; }
    else {
        work[0].id = want_id; work[0].prog = -1; work[0].target = 1;
        work[0].statid = -1; work[0].gid = 0; work[0].evkind = -1;
        work[0].evval = -1;
        work[0].evname[0] = 0; work[0].evprop[0] = 0;
        work[0].evprop2[0] = 0; work[0].evstr[0] = 0;
        work[0].type1 = work[0].type2 = work[0].counter = 0;
        if (np > 0)
            for (int i = 0; i < np; i++)
                if (plan[i].id == want_id) { work[0] = plan[i]; break; }
        nw = 1;
    }
    free(plan);

    // Resolve each trophy's real extractor event from the game's own
    // stats_extraction.json (uds00.ucp): udsStatId → eventName + input prop.
    // Games differ — Astro Bot feeds progressive trophies from COUNT__*
    // counter events, LNEE from _UnlockTrophy/_UpdateTrophyProgress. No rule
    // → fall back to the conf's progressive flag, or both standard events.
    uint8_t *xj = NULL, *ej = NULL; size_t xn = 0, ejn = 0;
    running_game_uds_member(pid, "stats_extraction.json", &xj, &xn);
    running_game_uds_member(pid, "events_definition.json", &ej, &ejn);
    for (int i = 0; i < nw; i++) {
        work[i].evkind = -1; work[i].evval = -1;
        work[i].evprop2[0] = 0; work[i].evstr[0] = 0;
        work[i].type1 = work[i].type2 = work[i].counter = 0;
        if (work[i].statid >= 0 && xj &&
            udsrule_for_stat(xj, xn, work[i].statid, &work[i]) && ej) {
            if (work[i].evprop[0])
                work[i].type1 = udsprop_type(ej, ejn, work[i].evname,
                                             work[i].evprop);
            if (work[i].evprop2[0])
                work[i].type2 = udsprop_type(ej, ejn, work[i].evname,
                                             work[i].evprop2);
            work[i].counter = udsevent_has_counterbase(ej, ejn, work[i].evname);
        }
        if (work[i].evkind < 0 && work[i].prog >= 0)
            work[i].evkind = work[i].prog;
    }
    if (xj) free(xj); if (ej) free(ej);

    // The daemon extracts custom events at activity boundaries, not on
    // every sceNpCheckCallback pump — so post a synthetic activityEnd to
    // trigger the extraction pass.  This now includes COUNT-* events: their
    // stats use "latest" aggregation, and since the counter fix posts the
    // trophy's target value, the re-evaluation MEETS the threshold instead
    // of clearing it (the old counter=0 posts made activityEnd wipe edits —
    // that is no longer the case).
    int need_extract = 0;
    for (int i = 0; i < nw; i++)
        if (work[i].evkind == 2)
            need_extract = 1;

    intptr_t st_dev = s.scratch + 0x1a0;   // custom event name (per entry)
    intptr_t st_dpp = s.scratch + 0x1e0;   // custom property name

    char r2[6144];
    int o2 = snprintf(r2, sizeof(r2), "pid=%d ctx=%d hnd=%d gc=%d gh=%d cc=%lx ch=%lx reg=%lx plan=%d conf=%s",
                      (int)pid, ctx, hnd, game_ctx, game_hnd, rc_cc, rc_ch, rc_reg, np, conf_diag);
    // NPWR id of the running set — lifted from the tropconf path embedded
    // in conf_diag ("ucp=/user/trophy2/nobackup/conf/NPWR24170_00/TROPHY.UCP").
    char npwr[24] = "";
    {
        const char *nps = strstr(conf_diag, "NPWR");
        if (nps) {
            size_t nl = 0;
            while (nps[nl] && nps[nl] != '/' && nps[nl] != ' ' &&
                   nl < sizeof(npwr) - 1)
                nl++;
            memcpy(npwr, nps, nl); npwr[nl] = 0;
        }
    }
    int backed_up = trophy_backup(npwr) == 0;
    if (want_all && !backed_up) {
        free(work);
        if (f_dh > 0 && !s.dead) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        if (game_hnd_minted && f_dh > 0 && !s.dead)
            rpc_call(&s, f_dh, game_hnd, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_error(session->sock, "trophy backup failed — nothing was unlocked");
        return;
    }
    o2 += snprintf(r2 + o2, sizeof(r2) - o2, " backup=%s", backed_up ? "ok" : "NONE");
    int ok = 0, fail = 0;
    s.limit_ms = 8000;
    int req_ids[260], req_gid[260];
    uint8_t layer[260];
    memset(layer, 0, sizeof(layer));
    int nreq = 0;
    // Open OUR OWN activity on the game's ctx (unique id "trophymg") so the
    // custom stat events (COUNT-*) are counted by the extraction: stat-based
    // trophies need their events inside an activity, otherwise the daemon
    // drops them at commit (the 41/49 wall — the 8 COUNT ones never persist).
    // A distinct activityId is CRITICAL: posting activityEnd with the game's
    // own id closed its real activity and killed the session; ours is new.
    intptr_t st_act = s.scratch + 0x1c0, st_aid = s.scratch + 0x1d0;
    if (f_ss > 0 && game_ctx > 0 && game_hnd > 0 && !s.dead) {
        rpc_write(pid, st_act, "activityStart", 14);
        rpc_write(pid, st_aid, "activityId", 11);
        uint64_t aev = 0;
        rpc_call(&s, f_cev, st_act, 0, s.scratch + 0x1e8, s.scratch + 0x1f0, 0, 0);
        rpc_read(pid, s.scratch + 0x1e8, &aev, 8);
        uint64_t apobj = 0;
        rpc_read(pid, s.scratch + 0x1f0, &apobj, 8);
        if (!apobj) apobj = aev;
        if (aev && !s.dead) {
            intptr_t vid = s.scratch + 0x1f8;
            rpc_write(pid, vid, "trophymg", 9);
            rpc_call(&s, f_ss, (long)apobj, st_aid, vid, 0, 0, 0);
            int aopt = -1;
            uds_post_try(&s, f_post, game_ctx, game_hnd, (long)aev, &aopt);
            if (f_dev > 0) rpc_call(&s, f_dev, (long)aev, 0, 0, 0, 0, 0);
        }
    }
    // unlock-all leaves what is already unlocked alone
    uint8_t *have = NULL; size_t have_len = 0;
    if (want_all && npwr[0]) {
        char tp[192];
        snprintf(tp, sizeof(tp), "/user/home/%08x/trophy2/nobackup/data/%s/TRPTITLE.DAT", (unsigned)uid, npwr);
        FILE *hf = fopen(tp, "rb");
        if (hf) {
            have = malloc(1024 * 1024);
            if (have) have_len = fread(have, 1, 1024 * 1024, hf);
            fclose(hf);
        }
    }
    for (int i = 0; i < nw && !s.dead; i++) {
        int id = work[i].id, target = work[i].target;
        int posted = 0;
        if (nreq < 260) { req_ids[nreq] = id; req_gid[nreq] = work[i].gid; nreq++; }
        if (trp_row_unlocked(have, have_len, id)) {
            if (nreq > 0) layer[nreq - 1] = 4;
            continue;
        }
        // Verified live: custom counter events update the stat but the
        // daemon does NOT award the trophy from them (progress row only),
        // and _UnlockTrophy is ignored for progressive:true trophies.
        // _UpdateTrophyProgress(progress=target) is the designed award path
        // for progress-based trophies, so it is always attempted too.
        int kinds[4]; int natt = 0;
        if (work[i].evkind == 0) { kinds[natt++] = 0; kinds[natt++] = 1; }
        else if (work[i].evkind > 0) { kinds[natt++] = work[i].evkind; kinds[natt++] = 1; kinds[natt++] = 0; }
        else { kinds[natt++] = 0; kinds[natt++] = 1; }
        for (int t = 0; t < natt && !s.dead; t++) {
            int k = kinds[t];
            intptr_t nev = (k == 1) ? st_upg : st_unl;
            if (k == 2) {
                rpc_write(pid, st_dev, work[i].evname,
                          strlen(work[i].evname) + 1);
                nev = st_dev;
            }
            uint64_t ev = 0, pobj = 0;
            rpc_call(&s, f_cev, nev, 0,
                     s.scratch + 0x10, s.scratch + 0x60, 0, 0);
            rpc_read(pid, s.scratch + 0x10, &ev, 8);
            rpc_read(pid, s.scratch + 0x60, &pobj, 8);
            if (!pobj) pobj = ev;
            if (!ev || s.dead) {
                o2 += snprintf(r2 + o2, sizeof(r2) - o2, " [id%d cev-fail]", id);
                break;
            }
            const char *knm = k == 2 ? work[i].evname
                            : (k == 1 ? "prog" : "unlock");
            if (k == 2) {
                // Same event shape as the released PS5-Suite payload.
                const trop_ent_t *w = &work[i];
                intptr_t wide = f_su64 > 0 ? f_su64
                              : (f_si64 > 0 ? f_si64 : f_si3);
                intptr_t set1 = uds_setter(w->type1, f_si3, f_si64, f_su32, f_su64);
                intptr_t set2 = uds_setter(w->type2, f_si3, f_si64, f_su32, f_su64);
                intptr_t st_str = s.scratch + 0x300, st_p2 = s.scratch + 0x360;
                intptr_t st_cb = s.scratch + 0x3c0;
                long pv;
                if (w->evprop2[0]) {
                    // condition property gets its required value ...
                    rpc_write(pid, st_p2, w->evprop2, strlen(w->evprop2) + 1);
                    if (w->type2 == 4 && f_ss > 0 && w->evstr[0]) {
                        rpc_write(pid, st_str, w->evstr, strlen(w->evstr) + 1);
                        rpc_call(&s, f_ss, (long)pobj, st_p2, st_str, 0, 0, 0);
                    } else {
                        rpc_call(&s, set2, (long)pobj, st_p2,
                                 w->evval > 0 ? w->evval : 0, 0, 0, 0);
                    }
                    // ... and the input property carries the progress.
                    pv = target > 100 ? target : 100;
                } else {
                    pv = w->evval > 0 ? w->evval : (target > 1 ? target : 1);
                }
                if (w->evprop[0]) {
                    rpc_write(pid, st_dpp, w->evprop, strlen(w->evprop) + 1);
                    if (!w->evprop2[0] && w->type1 == 4 && f_ss > 0 && w->evstr[0]) {
                        rpc_write(pid, st_str, w->evstr, strlen(w->evstr) + 1);
                        rpc_call(&s, f_ss, (long)pobj, st_dpp, st_str, 0, 0, 0);
                    } else {
                        rpc_call(&s, set1, (long)pobj, st_dpp, pv, 0, 0, 0);
                    }
                }
                if (w->counter && strcmp(w->evprop, "counterBase")) {
                    rpc_write(pid, st_cb, "counterBase", 12);
                    rpc_call(&s, wide, (long)pobj, st_cb, 0, 0, 0, 0);
                }
                if (o2 < (int)sizeof(r2) - 300)
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                        " {p=%.20s/%d c=%.20s/%d v=%d s=%.16s cb=%d n=%ld}",
                        w->evprop, w->type1, w->evprop2, w->type2, w->evval,
                        w->evstr, w->counter, pv);
            } else {
                rpc_call(&s, f_si3, (long)pobj, st_tid, id, 0, 0, 0);
                if (k == 1)
                    rpc_call(&s, f_si3, (long)pobj, st_tpg,
                             target > 0 ? target : 255, 0, 0, 0);
            }
            // Post under the game's borrowed ctx first (daemon-bound); fall
            // back to a fresh per-post handle on our private ctx, then the
            // registered handle.  Each pair is probed with options=1 then
            // options=0 (see uds_post_try — FW 5.50 only accepts option 0).
            long rp = -1;
            int used_opt = -1;
            int32_t phnd = 0;
            if (game_ctx > 0 && game_hnd > 0 && !s.dead)
                rp = uds_post_try(&s, f_post, game_ctx, game_hnd,
                                  (long)ev, &used_opt);
            if ((int32_t)rp < 0 && !s.dead) {
                rpc_call(&s, f_chnd, s.scratch + 0x18, 0, 0, 0, 0, 0);
                if (!s.dead) rpc_read(pid, s.scratch + 0x18, &phnd, 4);
                if (phnd > 0 && !s.dead)
                    rp = uds_post_try(&s, f_post, ctx, phnd,
                                      (long)ev, &used_opt);
            }
            if ((int32_t)rp < 0 && hnd > 0 && !s.dead)
                rp = uds_post_try(&s, f_post, ctx, hnd, (long)ev, &used_opt);
            if (phnd > 0 && f_dh > 0 && !s.dead)
                rpc_call(&s, f_dh, phnd, 0, 0, 0, 0, 0);
            if (f_dev > 0 && !s.dead) rpc_call(&s, f_dev, (long)ev, 0, 0, 0, 0, 0);
            if ((int32_t)rp >= 0) posted = 1;
            if (o2 < (int)sizeof(r2) - 200) {
                if (used_opt >= 0)
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                   " [id%d %.28s=%lx(o%d)]", id, knm, rp,
                                   used_opt);
                else
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                   " [id%d %.28s=%lx]", id, knm, rp);
            }
            // Pump NP callbacks after each post — the daemon only processes
            // the event queue when the game-side NP runtime is pumped.
            if (posted && f_chk > 0 && !s.dead)
                rpc_call(&s, f_chk, 0, 0, 0, 0, 0, 0);
        }
        if (posted) { ok++; layer[i] = 1; }
        else fail++;
        // Pause between trophies with the game RUNNING: held stopped, the
        // whole pause shows up as a freeze. A fresh attach can land on a
        // different stack, so the scratch strings are written again.
        if (nw > 1 && i < nw - 1 && !s.dead) {
            rpc_detach(&s);
            usleep(200000);
            if (rpc_attach(&s, pid, f_cctx) != 0) { s.dead = 1; }
            else {
                st_unl = s.scratch + 0x100; st_tid = s.scratch + 0x120;
                st_upg = s.scratch + 0x160; st_tpg = s.scratch + 0x180;
                st_dev = s.scratch + 0x1a0; st_dpp = s.scratch + 0x1e0;
                st_act = s.scratch + 0x1c0; st_aid = s.scratch + 0x1d0;
                rpc_write(pid, st_unl, "_UnlockTrophy", 14);
                rpc_write(pid, st_tid, "_trophy_id", 11);
                rpc_write(pid, st_upg, "_UpdateTrophyProgress", 22);
                rpc_write(pid, st_tpg, "_trophy_progress", 17);
                s.limit_ms = 8000;
            }
        }
    }
    free(work);
    // Close OUR activity (same unique id "trophymg") — commits the stat
    // extraction pass for the COUNT events posted inside it. The game's own
    // activity is untouched (different id), so its session stays healthy.
    if (f_ss > 0 && game_ctx > 0 && game_hnd > 0 && !s.dead) {
        rpc_write(pid, st_act, "activityEnd", 12);
        uint64_t aev = 0;
        rpc_call(&s, f_cev, st_act, 0, s.scratch + 0x1e8, s.scratch + 0x1f0, 0, 0);
        rpc_read(pid, s.scratch + 0x1e8, &aev, 8);
        uint64_t apobj = 0;
        rpc_read(pid, s.scratch + 0x1f0, &apobj, 8);
        if (!apobj) apobj = aev;
        if (aev && !s.dead) {
            intptr_t vid = s.scratch + 0x1f8;
            rpc_write(pid, st_aid, "activityId", 11);
            rpc_write(pid, vid, "trophymg", 9);
            rpc_call(&s, f_ss, (long)apobj, st_aid, vid, 0, 0, 0);
            intptr_t v_out = s.scratch + 0x200, k_out = s.scratch + 0x208;
            rpc_write(pid, k_out, "outcome", 8);
            rpc_write(pid, v_out, "completed", 10);
            rpc_call(&s, f_ss, (long)apobj, k_out, v_out, 0, 0, 0);
            int aopt = -1;
            uds_post_try(&s, f_post, game_ctx, game_hnd, (long)aev, &aopt);
            if (f_dev > 0) rpc_call(&s, f_dev, (long)aev, 0, 0, 0, 0, 0);
        }
    }
    (void)need_extract;
    // Detach so the game keeps running while the daemon extracts the posted
    // events — the game pumps sceNpCheckCallback on its own threads, and a
    // frozen process can't receive the trophy notification. Re-attach only
    // for the verification poll + cleanup.
    rpc_detach(&s);
    if (ok > 0) usleep(2500000);
    memset(&s, 0, sizeof(s));
    if (rpc_attach(&s, pid, f_cctx) != 0) s.dead = 1;
    if (f_chk > 0 && !s.dead)
        for (int i = 0; i < 4 && !s.dead; i++) {
            if (rpc_call(&s, f_chk, 0, 0, 0, 0, 0, 0) < 0) break;
        }
    // The Trophy2 verification cascade is DISABLED: it runs a per-trophy
    // GetTrophyInfo query + debug-unlock + netsync probe (~3 rpc calls per
    // trophy), each of which can sit in the ShellCore lock for up to 3 s.
    // For unlock:all that is ~150 calls = many minutes with the game held
    // suspended — the client read times out (IO error) and the queued
    // trophy toasts only fire once the game finally detaches. The event
    // posts above are the real award path (trophies persist); this whole
    // block is diagnostic/fallback overhead that the debug op never
    // succeeds at anyway (0x80553908). Skip it — just detach and report.
    int t2_verified = 0;
    if (0 && !s.dead) {
        uint32_t t2h = 0;
        intptr_t f_tcc = 0, f_tch = 0, f_trg = 0, f_tgi = 0, f_tti = 0;
        if (krpc_dynlib_handle(pid, "libSceNpTrophy2.sprx", &t2h) == 0 && t2h) {
            f_tcc = krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateContext");
            f_tch = krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateHandle");
            f_trg = krpc_resolve_by_name(pid, t2h, "sceNpTrophy2RegisterContext");
            f_tgi = krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetGameInfo");
            f_tti = krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetTrophyInfo");
        }
        intptr_t f_tdh = t2h
            ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2DestroyHandle") : 0;
        intptr_t f_nst = t2h
            ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemNetSyncTitles") : 0;
        intptr_t f_cns = t2h
            ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemCheckNetSyncTitles") : 0;
        intptr_t f_t2du = t2h
            ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDebugUnlockTrophy") : 0;
        if (f_tcc > 0 && f_tch > 0 && f_trg > 0 && f_tgi > 0) {
            // A foreign Trophy2 ctx can never register (the game holds the
            // title binding — every label fails 0x8055391a). Borrow the game's
            // own registered pair from the libSceNpTrophy2 singleton instead —
            // verified 13.60 layout: singleton ptr at lib_base+0x18080, ctx
            // nodes at singleton+0x158..+0x250, hnd nodes at +0x38..+0x130,
            // node+0x08 = id, node+0x14 = active.
            int32_t tctx = -1, thnd = -1;
            intptr_t tbl = 0;
            rpc_read(pid, (f_tcc - 0x150) + 0x18080, &tbl, 8);
            for (intptr_t o = 0x158; tbl && o <= 0x250; o += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + o, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { tctx = cid; break; }
            }
            for (intptr_t o = 0x38; tbl && o <= 0x130; o += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + o, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { thnd = cid; break; }
            }
            // The ctx is the session binding; op handles are throwaway —
            // mint one when the game's table has none.
            int minted = 0;
            if (tctx > 0 && thnd <= 0 && f_tch > 0 && !s.dead) {
                rpc_call(&s, f_tch, s.scratch + 0x28, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x28, &thnd, 4);
                minted = thnd > 0;
            }
            if (o2 < (int)sizeof(r2) - 200)
                o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                               " t2tbl=%lx,ctx=%d,hnd=%d,du=%lx",
                               (long)tbl, tctx, thnd, (long)f_t2du);
            // Verified cascade — the daemon's own state decides, not our
            // assumptions: (1) query which requested trophies already read
            // as unlocked, (2) debug-unlock the rest via IPMI, (3) re-query.
            if (tctx > 0 && thnd > 0 && f_tti > 0) {
                t2_verified = 1;
                for (int i = 0; i < nreq && !s.dead; i++) {
                    int q = t2_query_unlocked(&s, pid, f_tti, tctx, thnd,
                                              req_ids[i]);
                    if (q == 1) layer[i] = layer[i] == 1 ? 1 : 4;
                    else if (q == 0) layer[i] = 0;
                }
            }
            long rg = -1;
            if (tctx > 0 && thnd > 0 && !s.dead)
                rg = rpc_call(&s, f_tgi, tctx, thnd,
                              s.scratch + 0x200, s.scratch + 0x300, 0, 0);
            if (tctx > 0 && thnd > 0 && !s.dead) {
                uint32_t unlocked = 0;
                rpc_read(pid, s.scratch + 0x300, &unlocked, 4);
                if (o2 < (int)sizeof(r2) - 200)
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                   " t2[g=%lx,unl=%u]", rg, unlocked);
            }
            // Trophy2 debug unlock — IPMI to SceShellCore, persists through
            // game restart because the daemon writes its own persistent db.
            // Without verification (t2_verified=0) every id is attempted —
            // the debug op is a no-op on already-unlocked trophies.
            int ndunl = 0, ndutry = 0;
            if (tctx > 0 && thnd > 0 && f_t2du > 0 && !s.dead) {
                int32_t prm[16];
                memset(prm, 0, sizeof(prm));
                prm[0] = 2;
                for (int i = 0; i < nreq && !s.dead; i++) {
                    if (t2_verified && layer[i] != 0) continue;
                    prm[1] = req_ids[i];
                    rpc_write(pid, s.scratch + 0x80, prm, sizeof(prm));
                    long ru = rpc_call(&s, f_t2du, tctx, thnd,
                                       s.scratch + 0x80, 0, 0, 0);
                    ndutry++;
                    if ((int32_t)ru >= 0) ndunl++;
                    else if (o2 < (int)sizeof(r2) - 80)
                        o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                       " [du%d=%lx]", req_ids[i], ru);
                }
            }
            // Re-query after the debug pass — only verified unlocks count.
            if (t2_verified && !s.dead)
                for (int i = 0; i < nreq && !s.dead; i++) {
                    if (layer[i] != 0) continue;
                    if (t2_query_unlocked(&s, pid, f_tti, tctx, thnd,
                                          req_ids[i]) == 1)
                        layer[i] = 2;
                }
            if (o2 < (int)sizeof(r2) - 200)
                o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                               " du=%d/%d", ndunl, ndutry);
            // Probe the daemon-side sync triggers on the borrowed pair.
            if (tctx > 0 && thnd > 0 && !s.dead) {
                if (!s.dead && o2 < (int)sizeof(r2) - 300) {
                    if (f_cns > 0)
                        o2 += snprintf(r2 + o2, sizeof(r2) - o2, " cns=%lx",
                            rpc_call(&s, f_cns, tctx, thnd, 0, 0, 0, 0));
                    if (f_nst > 0)
                        o2 += snprintf(r2 + o2, sizeof(r2) - o2, " nst=%lx",
                            rpc_call(&s, f_nst, tctx, thnd, 0, 0, 0, 0));
                }
                // Never destroy the borrowed pair — it belongs to the game.
                if (minted && f_tdh > 0)
                    rpc_call(&s, f_tdh, thnd, 0, 0, 0, 0, 0);
            } else if (o2 < (int)sizeof(r2) - 200) {
                o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                               " t2ctx-fail(%d,%d)", tctx, thnd);
            }
        }
    }
    // Clean up the minted handle we bound to the game's ctx (if any).
    if (game_hnd_minted && game_hnd > 0 && f_dh > 0 && !s.dead)
        rpc_call(&s, f_dh, game_hnd, 0, 0, 0, 0, 0);
    // Destroy our fresh context+handle — this triggers the daemon's journal
    // flush and extraction pass.
    if (hnd > 0 && f_dh > 0 && !s.dead) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
    if (ctx > 0 && f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
    rpc_detach(&s);
    // Deferred file-level unlock is DISABLED: writing TRPTITLE.DAT by hand
    // leaves it internally inconsistent (no hash/state rebuild), the daemon
    // detects it, drops into a degraded state (GetGameInfo → 0x80553998) and
    // stops firing awards/toasts for the whole title. Posts only from here.
    (void)req_ids; (void)req_gid;
    kernel_set_ucred_authid(me, oa);
    int n_post = 0, n_du = 0, n_file = 0, n_alr = 0, n_stuck = 0;
    char stuck[160] = ""; int so = 0;
    for (int i = 0; i < nreq; i++) {
        if (layer[i] == 1) n_post++;
        else if (layer[i] == 2) n_du++;
        else if (layer[i] == 3) n_file++;
        else if (layer[i] == 4) n_alr++;
        else {
            n_stuck++;
            if (so < (int)sizeof(stuck) - 12)
                so += snprintf(stuck + so, sizeof(stuck) - so, "%s%d",
                               so ? "," : "", req_ids[i]);
        }
    }
    free(have);
    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                   " ok=%d fail=%d dead=%d | post=%d du=%d file=%d"
                   " already=%d stuck=%d[%s]",
                   ok, fail, s.dead, n_post, n_du, n_file, n_alr,
                   n_stuck, stuck);
    // Persistence probe: the daemon flushes the UDS stat store
    // (/user/home/<uid>/np_uds/nobackup/stats/<NPWR>/stats.dat) — if its
    // mtime moved past the unlock start, the session stats reached disk and
    // the unlocks survive the game-exit re-evaluation (the ASTRO BOT wipe
    // happened because stats.dat stayed at its old mtime with zero values).
    {
        char sp[PATH_MAX];
        struct stat st;
        snprintf(sp, sizeof(sp),
                 "/user/home/%08x/np_uds/nobackup/stats/%s/stats.dat",
                 uid, npwr);
        if (uid && npwr[0] && stat(sp, &st) == 0)
            o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                           " statsflush=%ld", (long)(st.st_mtime - t_start));
    }
    send_response(session->sock, RESP_DATA, r2, (uint32_t)o2);
}

// ---------------------------------------------------------------------------
// TROPHY LOCK — revert an unlocked trophy by editing TRPTITLE.DAT in place.
// Unlike unlock (daemon-bound UDS events), this is a pure file rewrite:
//   - clear bit <id> in the global unlock bitmask
//   - clear bit <id> in every 0x700 group-mask record where it is set
//   - zero the 0x800 per-trophy row flag (body+0x04) and timestamp (+0x10)
// Wire format: "lock:<npwr>:<id>". The client knows the set's NPWR, so no
// running game is required. The trophy daemon may hold the file cached — a
// home-screen/game refresh may be needed for the UI to reflect the change.
// ---------------------------------------------------------------------------
static int trp_is_rec(const uint8_t *d, size_t len, size_t o,
                      uint8_t type_hi, uint8_t sz_lo) {
    return o + 8 <= len && d[o] == 0 && d[o + 1] == 0 &&
           d[o + 2] == type_hi && d[o + 3] == 0 &&
           d[o + 4] == 0 && d[o + 5] == 0 && d[o + 6] == 0 && d[o + 7] == sz_lo;
}

static uint32_t trp_u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

// Returns 0 on successful rewrite, -1 on parse failure, -2 on I/O failure,
// 1 if the file parsed but the trophy was already locked.
__attribute__((unused))
// 1 if the trophy file already marks this trophy unlocked.
static int trp_row_unlocked(const uint8_t *d, size_t len, int tid) {
    for (size_t o = 0x800; d && o + 0x10 + 0x18 <= len; o += 4)
        if (trp_is_rec(d, len, o, 8, 0x50) && (int)trp_u32be(d + o + 0x10) == tid)
            return (int)(trp_u32be(d + o + 0x14) & 1);
    return 0;
}

// Reset a title's trophy set to 0%: DELETE its persistent data files so the
// daemon recreates them fresh on the next title load. The previous approach —
// editing TRPTITLE.DAT — corrupted the database: TRPTITLE is a generated
// OUTPUT file the daemon rebuilds from the UDS stat store, so bit-editing it
// desynced the real state and the daemon wiped/rebuilt the set (the game had
// to be reopened to recover). Deleting stats.dat + TRPTITLE.DAT makes the
// daemon rebuild a clean empty set — a true 0%, no corruption.
static void trophy_lock(client_session_t *session, const char *npwr, int tid) {
    (void)tid;   // clean reset removes the whole set, not a single trophy
    char resp[1024];
    int off = snprintf(resp, sizeof(resp), "reset %s (clean delete → daemon rebuilds at 0%%)", npwr);
    int removed = 0, errors = 0;

    DIR *home = opendir("/user/home");
    if (!home) { send_error(session->sock, "cannot open /user/home"); return; }
    struct dirent *e;
    while ((e = readdir(home))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        const char *u = e->d_name;
        // The title's real persistent state — the UDS stat store + the
        // generated TRPTITLE. Delete both so the daemon rebuilds a clean set.
        static const char *paths[][2] = {
            { "/user/home/%s/np_uds/nobackup/stats/%s/stats.dat", "stats.dat" },
            { "/user/home/%s/np_uds/nobackup/data/%s/events.dat", "events.dat" },
            { "/user/home/%s/trophy2/nobackup/data/%s/TRPTITLE.DAT", "TRPTITLE" },
        };
        int hit = 0;
        for (int i = 0; i < 3; i++) {
            char path[PATH_MAX];
            snprintf(path, sizeof(path), paths[i][0], u, npwr);
            if (unlink(path) == 0) { hit = 1; removed++; }
        }
        if (hit) off += snprintf(resp + off, sizeof(resp) - off, "\n  %s: reset", u);
    }
    closedir(home);

    if (!removed && !errors) {
        send_error(session->sock, "no trophy data for this set (never registered?)");
        return;
    }
    off += snprintf(resp + off, sizeof(resp) - off,
                    "\n=> %d files removed, %d failed — reopen the game; the daemon rebuilds a clean 0%% set", removed, errors);
    if (removed) send_notification("Trophy set reset — reopen the game; the daemon rebuilds a clean 0% set");
    send_response(session->sock, RESP_DATA, resp, (uint32_t)off);
}

// Restore and reset edit files directly, so no game may be running: the
// trophy daemon would overwrite them from its cache.
static int trophy_game_running(void) {
    pid_t me = getpid();
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    uint32_t th = 0; char cd[128];
    pid_t g = trp_find_trophy_proc(&th, cd, sizeof(cd));
    kernel_set_ucred_authid(me, oa);
    return g > 0;
}

// SceNpTrophyDetails / SceNpTrophyData (libSceNpTrophy)
typedef struct { uint64_t size; int32_t id, grade, group; uint8_t hidden, pad[3];
                 char name[128]; char desc[1024]; } np_details_t;
typedef struct { uint64_t size; int32_t id; uint8_t unlocked, pad[3]; uint64_t tick; } np_data_t;

// ============================================================================
// PS4 titles: libSceNpTrophy, called INSIDE the running game so the game's own
// NP title id applies. "list" reads names and states; otherwise unlocks.
// ============================================================================
#define PS4_LIST_MAX (256 * 1024)

static void ps4_clean(char *t, size_t n) {   // no separators inside a field
    t[n - 1] = 0;
    for (; *t; t++) if (*t == '|' || *t == '\n' || *t == '\r') *t = ' ';
}

// Section names for the groups seen in a list, as "G|id|name" lines. A running
// game takes (context, handle) and keeps the title @0x20 behind a size field; the
// system wrapper takes (handle, context) and starts {int id; char name[128]}.
static int ps4_group_names(rpc_sess_t *s, pid_t pid, intptr_t fn, int32_t a, int32_t b,
                           intptr_t at_det, intptr_t at_data, int title, const uint8_t *seen, char *out, int n) {
    int want = 0, got = 0;
    long rc = 0;
    for (int g = 0; g < 100; g++) want += seen[g];
    if (!want) return n;                        // base game only
    for (int g = 0; fn > 0 && g < 100 && !s->dead && n < PS4_LIST_MAX - 400; g++) {
        if (!seen[g]) continue;
        uint8_t det[0x4a0] = {0};               
        uint64_t size = sizeof(det), data[5] = { 40, 0, 0, 0, 0 };
        if (title == 0x20) memcpy(det, &size, 8);
        rpc_write(pid, at_det, det, sizeof(det));
        rpc_write(pid, at_data, data, sizeof(data));
        rc = rpc_call(s, fn, a, b, g, at_det, at_data, 0);
        if ((int32_t)rc) continue;
        rpc_read(pid, at_det, det, sizeof(det));
        ps4_clean((char *)det + title, 128);
        if (!det[title]) continue;
        n += snprintf(out + n, PS4_LIST_MAX - n, "G|%d|%s\n", g, (char *)det + title);
        got++;
    }
    if (n < PS4_LIST_MAX - 120)
        n += snprintf(out + n, PS4_LIST_MAX - n, "D|group names: %d of %d, function %s, last 0x%x\n",
                      got, want, fn > 0 ? "found" : "missing", (uint32_t)rc);
    return n;
}

static void ps4_trophy(client_session_t *session, int list, int want /* -1 = all */,
                       int label, int expect /* trophies in the wanted set, 0 = any */) {
    pid_t me = getpid();
    uint64_t old_authid = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    char err[1024] = "", cand[256], scan[640] = "";
    char *out = NULL;
    int n = 0;
    uint32_t tr2h = 0, th = 0, ush = 0;
    pid_t pid = trp_find_trophy_proc(&tr2h, cand, sizeof(cand));
    if (pid <= 0 || krpc_dynlib_handle(pid, "libSceNpTrophy.sprx", &th) || !th) {
        snprintf(err, sizeof(err), "no running PS4 game with the trophy library%s", cand);
        goto done;
    }
#define SYM(v, name) intptr_t v = (intptr_t)krpc_dlsym_checked(pid, th, "sceNpTrophy" name)
    SYM(f_cctx, "CreateContext");     SYM(f_chnd, "CreateHandle");
    SYM(f_reg, "RegisterContext");    SYM(f_game, "GetGameInfo");
    SYM(f_info, "GetTrophyInfo");     SYM(f_unl, "UnlockTrophy");
    SYM(f_dh, "DestroyHandle");       SYM(f_dc, "DestroyContext");
    SYM(f_state, "GetTrophyUnlockState");
    SYM(f_grp, "GetGroupInfo");
#undef SYM
    intptr_t f_fg = 0;
    if (!krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) && ush)
        f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
    if (f_cctx <= 0 || f_chnd <= 0 || f_reg <= 0 || f_game <= 0 || f_info <= 0 || f_unl <= 0 || f_fg <= 0) {
        snprintf(err, sizeof(err), "trophy functions not found in the game");
        goto done;
    }
    out = malloc(PS4_LIST_MAX);
    if (!out) { snprintf(err, sizeof(err), "out of memory"); goto done; }

    rpc_sess_t s;
    if (rpc_attach(&s, pid, f_cctx) != 0) { snprintf(err, sizeof(err), "could not attach to the game"); goto done; }
    intptr_t at_gdata = s.scratch + 0xc00, at_int = s.scratch, at_game = s.scratch + 0x100, at_det = s.scratch + 0x600,
             at_data = s.scratch + 0xb00;
    uint32_t uid = 0;
    int32_t ctx = 0, hnd = 0, made_ctx = 0, count = 0;
    rpc_call(&s, f_fg, at_int, 0, 0, 0, 0, 0);
    rpc_read(pid, at_int, &uid, 4);
    long rc = rpc_call(&s, f_chnd, at_int, 0, 0, 0, 0, 0);
    long hrc = rc;
    if ((int32_t)rc == 0) rpc_read(pid, at_int, &hnd, 4);
    rc = rpc_call(&s, f_cctx, at_int, uid, label, 0, 0, 0);
    if ((int32_t)rc == 0) {
        rpc_read(pid, at_int, &ctx, 4);
        made_ctx = 1;
        rc = rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0);
    }
    uint8_t game[0x4a0];
    uint64_t size = sizeof(game);
    memset(game, 0, sizeof(game));
    memcpy(game, &size, 8);
    rpc_write(pid, at_game, game, sizeof(game));
    uint64_t gdata[4] = { 32, 0, 0, 0 };      // SceNpTrophyGameData
    rpc_write(pid, at_gdata, gdata, sizeof(gdata));
    long grc = made_ctx ? rpc_call(&s, f_game, ctx, hnd, at_game, at_gdata, 0, 0) : -1;
    int32_t got = 0;
    if ((int32_t)grc == 0 && expect > 0) {   // a game can have several sets
        rpc_read(pid, at_game + 0x0c, &got, 4);
        if (got != expect) {
            grc = -1;
            if (f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        }
    }
    if ((int32_t)grc != 0) {                 // the game already owns the context
        made_ctx = 0;
        ctx = 0;
        // Read the game's session number from the library's own table:
        // [CreateContext + 0x2F4E0] -> manager; 64 slots from manager + 0x160;
        // slot object: +0x08 id, +0x14 active, +0x30 kind (0 = context), +0x34 user.
        intptr_t mgr = 0;
        int live = 0;
        rpc_read(pid, f_cctx + 0x2F4E0, &mgr, 8);
        for (int i = 0; mgr && i < 64 && !s.dead; i++) {
            intptr_t node = 0;
            uint8_t o[0x40];
            if (rpc_read(pid, mgr + 0x160 + i * 8, &node, 8) || !node || rpc_read(pid, node, o, sizeof(o))) continue;
            int32_t id, kind; uint32_t user;
            memcpy(&id, o + 0x08, 4); memcpy(&kind, o + 0x30, 4); memcpy(&user, o + 0x34, 4);
            if (!o[0x14] || kind != 0) continue;
            live++;
            grc = rpc_call(&s, f_game, id, hnd, at_game, at_gdata, 0, 0);
            if ((int32_t)grc != 0) {          // opened by the game but not registered
                rpc_call(&s, f_reg, id, hnd, 0, 0, 0, 0);
                grc = rpc_call(&s, f_game, id, hnd, at_game, at_gdata, 0, 0);
            }
            if ((int32_t)grc == 0 && expect > 0) {
                rpc_read(pid, at_game + 0x0c, &got, 4);
                if (got != expect) continue;   // another set of this game
            }
            if ((int32_t)grc == 0) { ctx = id; break; }
            snprintf(scan + strlen(scan), sizeof(scan) - strlen(scan),
                     " [slot %d id 0x%x user %x gave 0x%x]", i, id, user, (uint32_t)grc);
            if (strlen(scan) > 500) break;
        }
        if (!ctx) grc = -1;
        if (!ctx) snprintf(scan + strlen(scan), sizeof(scan) - strlen(scan),
                           " manager=%lx sessions=%d", (long)mgr, live);
    }
    if ((int32_t)grc == 0) {
        rpc_read(pid, at_game + 0x0c, &count, 4);
        if (count < 0 || count > 128) count = 128;
        // lock states: the dedicated call, checked against the game's own total
        uint32_t flags[4] = {0}, fcount = 0, total = 0;
        long src = -1;
        int set_bits = 0;
        rpc_read(pid, at_gdata + 8, &total, 4);
        if (f_state > 0) {
            intptr_t at_flags = s.scratch + 0xd00, at_fc = s.scratch + 0xd20;
            rpc_write(pid, at_flags, flags, sizeof(flags));
            rpc_write(pid, at_fc, &fcount, 4);
            src = rpc_call(&s, f_state, ctx, hnd, at_flags, at_fc, 0, 0);
            rpc_read(pid, at_flags, flags, sizeof(flags));
            rpc_read(pid, at_fc, &fcount, 4);
            for (int b = 0; b < 128; b++) set_bits += (flags[b / 32] >> (b % 32)) & 1;
        }
        if (list) n = snprintf(out, PS4_LIST_MAX, "NPLIST\n");
        char raw[200] = "";
        int ok = 0, had = 0, failed = 0;
        long last = 0;
        s.limit_ms = 20000;          // an unlock can take far longer than a read
        uint8_t seen[100] = {0};
        for (int id = 0; id < count && !s.dead; id++) {
            if (list) {
                static np_details_t d;
                np_data_t st;
                memset(&d, 0, sizeof(d)); memset(&st, 0, sizeof(st));
                d.size = sizeof(d); st.size = sizeof(st);
                rpc_write(pid, at_det, &d, sizeof(d));
                rpc_write(pid, at_data, &st, sizeof(st));
                if ((int32_t)rpc_call(&s, f_info, ctx, hnd, id, at_det, at_data, 0)) continue;
                rpc_read(pid, at_det, &d, sizeof(d));
                rpc_read(pid, at_data, &st, sizeof(st));
                if (id < 3) {                // raw SceNpTrophyData, for the log
                    const uint8_t *r = (const uint8_t *)&st;
                    snprintf(raw + strlen(raw), sizeof(raw) - strlen(raw), " %d:", id);
                    for (int b = 8; b < 24; b++)
                        snprintf(raw + strlen(raw), sizeof(raw) - strlen(raw), "%02x", r[b]);
                }
                if ((int32_t)src == 0) st.unlocked = (flags[id / 32] >> (id % 32)) & 1;
                ps4_clean(d.name, sizeof(d.name)); ps4_clean(d.desc, sizeof(d.desc));
                if (d.group >= 0 && d.group < 100) seen[d.group] = 1;
                if (n < PS4_LIST_MAX - 1400)
                    n += snprintf(out + n, PS4_LIST_MAX - n, "T|%d|%d|%d|%d|%d|%s|%s|%llu\n",
                                  id, st.unlocked, d.grade, d.hidden, d.group, d.name, d.desc,
                                  (unsigned long long)st.tick);
            } else if (want < 0 || want == id) {
                if ((int32_t)src == 0 && (flags[id / 32] >> (id % 32)) & 1) { had++; continue; }
                last = rpc_call(&s, f_unl, ctx, hnd, id, at_int, 0, 0);
                if ((int32_t)last == 0) ok++;
                else if ((uint32_t)last == 0x80551611u) had++;
                else failed++;
            }
        }
        if (list && !s.dead)
            n = ps4_group_names(&s, pid, f_grp, ctx, hnd, at_det, at_data, 0x20, seen, out, n);
        if (list && n < PS4_LIST_MAX - 400)
            n += snprintf(out + n, PS4_LIST_MAX - n,
                "D|game says %u of %d unlocked; state call 0x%x gave %d [%08x %08x] count %u; raw%s\n",
                total, count, (uint32_t)src, set_bits, flags[0], flags[1], fcount, raw);
        // Count what is really still locked: the platinum unlocks by itself after the last one.
        if (!list && want < 0 && (int32_t)src == 0 && !s.dead) {
            intptr_t at_flags = s.scratch + 0xd00, at_fc = s.scratch + 0xd20;
            uint32_t after[4] = {0};
            rpc_write(pid, at_flags, after, sizeof(after));
            if ((int32_t)rpc_call(&s, f_state, ctx, hnd, at_flags, at_fc, 0, 0) == 0) {
                rpc_read(pid, at_flags, after, sizeof(after));
                failed = 0;
                for (int id = 0; id < count; id++) failed += !((after[id / 32] >> (id % 32)) & 1);
                ok = count - had - failed;
            }
        }
        if (!list)
            n = snprintf(out, PS4_LIST_MAX, "%d unlocked, %d already unlocked, %d still locked (last 0x%x)",
                         ok, had, failed, (uint32_t)last);
    } else {
        snprintf(err, sizeof(err), "trophy library refused: user=%x handle=%d(0x%x) context=0x%x info=0x%x scan:%s",
                 uid, hnd, (uint32_t)hrc, (uint32_t)rc, (uint32_t)grc, scan);
    }
    if (hnd > 0 && f_dh > 0 && !s.dead) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
    if (made_ctx && f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
    if (s.dead) snprintf(err, sizeof(err), "the game stopped answering");
    rpc_detach(&s);
done:
    kernel_set_ucred_authid(me, old_authid);
    if (err[0]) send_error(session->sock, err);
    else send_response(session->sock, RESP_DATA, out, (uint32_t)n);
    free(out);
}

// ============================================================================
// PS4 lock/unlock through libSceNpTrophy's System debug calls: the set is named
// directly, so no file is touched and the game's own context is not needed.
// Call names and signatures follow AniketosHEN 2.x trophy_tools.cpp (GPL-3.0).
// Note the order here: handle first, context second.
// ============================================================================
typedef struct { char id[33]; char name[128], desc[1024], icon[128]; uint32_t platforms, groups;
                 int32_t trophies, platinum, gold, silver, bronze; uint8_t has_group; } sys_title_t;
typedef struct { int32_t id, group; char name[128], desc[1024], icon[128]; int32_t grade; uint8_t hidden; } sys_trophy_t;

// unlock: 1 unlock, 0 lock, 2 read the set (names and states, no game session needed)
// Read-only hunt for where the console keeps the online trophy list: names
// (never contents) of files holding the text, or written in the last 10 minutes.
typedef struct { char *out; size_t on, max; const char *text; size_t len;
                 time_t start; int files, stopped; uint8_t *buf; } findrun_t;

static int find_in_file(findrun_t *f, const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return 0;
    size_t kept = 0, chunk = 256 * 1024;
    int hit = 0;
    for (ssize_t got; !hit && (got = read(fd, f->buf + kept, chunk)) > 0; ) {
        size_t have = kept + got;
        for (size_t i = 0; !hit && i < have; i++) {
            // plain text, or the same letters two bytes apart (UTF-16)
            for (int step = 1; !hit && step <= 2; step++) {
                size_t k = 0;
                while (k < f->len && i + k * step < have &&
                       tolower(f->buf[i + k * step]) == tolower((unsigned char)f->text[k])) k++;
                if (k == f->len) hit = step;
            }
        }
        kept = have < 64 ? have : 64;
        memmove(f->buf, f->buf + have - kept, kept);
    }
    close(fd);
    return hit;
}

static void find_walk(findrun_t *f, const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; !f->stopped && (e = readdir(d)); ) {
        const char *n = e->d_name;
        if (!strcmp(n, ".") || !strcmp(n, "..")) continue;
        if (!strcmp(n, "app") || !strcmp(n, "patch") || !strcmp(n, "addcont") || !strcmp(n, "savedata")) continue;
        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", dir, n);
        if (lstat(path, &st)) continue;
        if (time(NULL) - f->start > 90) { f->stopped = 1; break; }
        if (S_ISDIR(st.st_mode)) { if (depth < 9) find_walk(f, path, depth + 1); continue; }
        if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 32 * 1024 * 1024) continue;
        f->files++;
        int hit = find_in_file(f, path);
        int fresh = f->start - st.st_mtime < 600;
        if ((hit || fresh) && f->on + PATH_MAX + 80 < f->max)
            f->on += snprintf(f->out + f->on, f->max - f->on, "%s %lld bytes, %lld s old  %s\n",
                              hit ? "MATCH" : "new  ", (long long)st.st_size,
                              (long long)(f->start - st.st_mtime), path);
    }
    closedir(d);
}

static void find_text(client_session_t *session, const char *text) {
    findrun_t f = { .max = 200 * 1024, .text = text, .len = strlen(text), .start = time(NULL) };
    f.out = malloc(f.max);
    f.buf = malloc(256 * 1024 + 64);
    if (!f.out || !f.buf || f.len < 4 || f.len > 60) {
        send_error(session->sock, "search not started");
    } else {
        f.on = snprintf(f.out, f.max, "FOUND\n");
        static const char *roots[] = { "/user", "/system_data", "/system_tmp", "/mnt/sandbox" };
        for (int i = 0; i < 4; i++) find_walk(&f, roots[i], 0);
        f.on += snprintf(f.out + f.on, f.max - f.on, "%d files checked%s\n", f.files,
                         f.stopped ? " (stopped at 90 s)" : "");
        send_response(session->sock, RESP_DATA, f.out, f.on);
    }
    free(f.out);
    free(f.buf);
}

// TEST: opens a COPY of a PS4 game's sealed trophy image and reports what is
// inside (names, sizes, contents). The console's own file is only read.
#define TRPM_DIR "/data/trophy_manager/state/mounttest"

// TEST: blanks one trophy's unlock date in a PS4 trophy image. The edit is made
// on a copy, the copy is reopened to check it, and only then replaces the
// original. Returns the date found, or -1. blank=0 only reads.
static int64_t trpm_row_date(int tid, int write, uint64_t value) {
    FILE *f = fopen(SAVE_MNT "/TRPTITLE.DAT", write ? "r+b" : "rb");
    if (!f) return -1;
    static uint8_t d[1 << 18];
    size_t n = fread(d, 1, sizeof(d), f);
    int64_t ts = -1;
    static const uint8_t sig[8] = { 0, 0, 8, 0, 0, 0, 0, 0x50 };
    for (size_t o = 0; o + 0x60 <= n; o += 16) {
        if (memcmp(d + o, sig, 8) || trp_u32be(d + o + 16) != (uint32_t)tid || !(trp_u32be(d + o + 20) & 1)) continue;
        ts = 0;
        for (int i = 0; i < 8; i++) ts = (ts << 8) | d[o + 32 + i];
        if (write) {
            uint8_t be[8];
            for (int i = 0; i < 8; i++) be[i] = (uint8_t)(value >> (56 - 8 * i));
            if (fseek(f, (long)(o + 32), SEEK_SET) || fwrite(be, 1, 8, f) != 8) ts = -1;
            uint8_t second[8];
            uint64_t copy = 0;
            if (!fseek(f, (long)(o + 48), SEEK_SET) && fread(second, 1, 8, f) == 8)
                for (int i = 0; i < 8; i++) copy = copy << 8 | second[i];
            if (ts > 0 && copy == (uint64_t)ts &&
                (fseek(f, (long)(o + 48), SEEK_SET) || fwrite(be, 1, 8, f) != 8)) ts = -1;
        }
        break;
    }
    if (fclose(f) != 0) ts = -1;
    return ts;
}
// TRPTRANS.DAT keeps its own unlock time in each trophy's transaction record.
// Sets it to value (0 only checks). Returns the records matched, -1 on failure.
static int trpm_trans_date(int tid, uint64_t value) {
    FILE *f = fopen(SAVE_MNT "/TRPTRANS.DAT", value ? "r+b" : "rb");
    if (!f) return errno == ENOENT ? 0 : -1;
    static uint8_t d[1 << 18];
    size_t n = fread(d, 1, sizeof(d), f);
    int found = n < sizeof(d) ? 0 : -1;
    static const uint8_t sig[8] = { 0, 0, 2, 0, 0, 0, 0, 0xa0 };
    for (size_t o = 0; found >= 0 && o + 0xb0 <= n; o += 16) {
        // title id at 0x30, trophy id at 0x40, unlock time at 0x50
        if (memcmp(d + o, sig, 8) || !d[o + 0x30] || trp_u32be(d + o + 0x40) != (uint32_t)tid) continue;
        if (value) {
            uint8_t be[8];
            for (int i = 0; i < 8; i++) be[i] = (uint8_t)(value >> (56 - 8 * i));
            if (fseek(f, (long)(o + 0x50), SEEK_SET) || fwrite(be, 1, 8, f) != 8) { found = -1; break; }
        }
        found++;
    }
    if (fclose(f) != 0) found = -1;
    return found;
}
// base 0 blanks the date. Otherwise the i-th listed trophy gets base + i * step
// (microseconds since 0001-01-01 UTC).
// Seconds added to one trophy's date, by id: "id+seconds" in the id list.
static uint64_t g_date_off[512];

static void trp_write_date(client_session_t *session, const char *arg, uint64_t base, uint64_t step) {
    char npwr[13] = "", uid[9] = "", list[2400] = ""; int ids[128], n = 0;
    memset(g_date_off, 0, sizeof(g_date_off));
    if (sscanf(arg, "%12[A-Z0-9_]:%8[0-9a-fA-F]:%2399[0-9,+]", npwr, uid, list) == 3)
        for (char *s = list, *end; *s && n < 128; s = *end ? end + 1 : end) {
            long v = strtol(s, &end, 10);
            if (end == s || v < 0 || v > 127) { n = 0; break; }
            if (*end == '+') g_date_off[v] = strtoull(end + 1, &end, 10) * 1000000ULL;
            ids[n++] = (int)v;
        }
    if (!n || !trophy_npwr_ok(npwr)) {
        send_error(session->sock, "use probe:trpblank:<npwr>:<userid>:<id,id,...>"); return;
    }
    uint64_t want[128];
    for (int i = 0; i < n; i++) want[i] = base ? base + (uint64_t)i * step + g_date_off[ids[i]] : 0;
    char img[PATH_MAX], key[PATH_MAX], keep[PATH_MAX], p[PATH_MAX], msg[400];
    struct stat st;
    snprintf(img, sizeof(img), "/user/home/%s/trophy/data/%s/trophy.img", uid, npwr);
    snprintf(key, sizeof(key), "/user/home/%s/trophy/data/%s/sealedkey", uid, npwr);
    // a first-time copy of the untouched files, never overwritten
    mkdir(TRPM_DIR, 0777);
    snprintf(keep, sizeof(keep), "/data/trophy_manager/state/before_blank_%s_%s", npwr, uid);
    mkdir(keep, 0777);
    snprintf(p, sizeof(p), "%s/trophy.img", keep);
    if (stat(img, &st) != 0 || (access(p, F_OK) != 0 && copy_file(img, p) != 0)) { send_error(session->sock, "could not keep a copy of the image, nothing changed"); return; }
    snprintf(p, sizeof(p), "%s/sealedkey", keep);
    if (access(p, F_OK) != 0 && copy_file(key, p) != 0) { send_error(session->sock, "could not keep a copy of the key, nothing changed"); return; }
    if (copy_file(img, TRPM_DIR "/trophy.img") != 0 || copy_file(key, TRPM_DIR "/trophy.img.bin") != 0) { send_error(session->sock, "could not copy the image, nothing changed"); return; }

    const char *fail = NULL; int done = 0, in_trans = 0;
    pthread_mutex_lock(&g_save_mtx);
    if (save_mount_internal(TRPM_DIR "/trophy.img") != 0) fail = "image not opened";
    else {
        for (int i = 0; i < n && !fail; i++) {     // locked or already blank ones are skipped
            int64_t old = trpm_row_date(ids[i], 0, 0);
            if (old < 0 || (!base && !old)) ids[i] = -1;
            else if (trpm_row_date(ids[i], 1, want[i]) != old) fail = "edit failed";
            else done++;
            if (base && !fail && ids[i] >= 0) {
                int r = trpm_trans_date(ids[i], want[i]);
                if (r < 0) fail = "transaction file edit failed";
                else if (r) in_trans++;
            }
        }
        sync();
        if (save_umount_internal(1) != 0) fail = "copy not closed";
        else if (!fail && !done) fail = base ? "nothing there is unlocked" : "nothing there has a date to remove";
    }
    if (!fail) {                                   // reopen and check the copy
        if (save_mount_internal(TRPM_DIR "/trophy.img") != 0) fail = "edited copy does not open";
        else {
            for (int i = 0; i < n; i++)
                if (ids[i] >= 0 && trpm_row_date(ids[i], 0, 0) != (int64_t)want[i]) fail = "edit did not stick";
            if (save_umount_internal(1) != 0) fail = "copy not closed";
        }
    }
    pthread_mutex_unlock(&g_save_mtx);
    if (!fail) {
        snprintf(p, sizeof(p), "%s.tm_new", img);
        if (copy_file(TRPM_DIR "/trophy.img", p) != 0) fail = "could not write beside the original";
        else {
            chown(p, st.st_uid, st.st_gid); chmod(p, st.st_mode & 07777);
            if (rename(p, img) != 0) fail = "could not replace the original";
        }
        if (fail) unlink(p);
        sync();
    }
    if (fail) {
        snprintf(msg, sizeof(msg), "%s (%s). Your trophy file was not changed.", fail, g_save_err);
        send_error(session->sock, msg);
    } else {
        if (base) snprintf(msg, sizeof(msg), "DONE %d date(s) set, %d also in TRPTRANS. Untouched copy kept in %s", done, in_trans, keep);
        else snprintf(msg, sizeof(msg), "DONE %d date(s) removed. Untouched copy kept in %s", done, keep);
        send_response(session->sock, RESP_DATA, msg, (uint32_t)strlen(msg));
    }
}

// PS5 TRPTITLE.DAT: 0x40 header, then 0x400 data blocks each followed by their
// SHA-256. Blanks trophy unlock dates and renews the block checksums.
static void tm_sha256(const uint8_t *m, size_t len, uint8_t out[32]) {   // len: multiple of 64
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    uint8_t pad[64] = { 0x80 };
    for (int i = 0; i < 8; i++) pad[56 + i] = (uint8_t)(((uint64_t)len * 8) >> (56 - 8 * i));
    for (size_t off = 0; off <= len; off += 64) {
        const uint8_t *p = off < len ? m + off : pad;
        uint32_t w[64], v[8];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
#define TM_R(x,n) ((x) >> (n) | (x) << (32 - (n)))
        for (int i = 16; i < 64; i++)
            w[i] = w[i-16] + w[i-7] + (TM_R(w[i-15],7) ^ TM_R(w[i-15],18) ^ w[i-15] >> 3) + (TM_R(w[i-2],17) ^ TM_R(w[i-2],19) ^ w[i-2] >> 10);
        memcpy(v, h, sizeof(v));
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = v[7] + (TM_R(v[4],6) ^ TM_R(v[4],11) ^ TM_R(v[4],25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K[i] + w[i];
            uint32_t t2 = (TM_R(v[0],2) ^ TM_R(v[0],13) ^ TM_R(v[0],22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
            memmove(v + 1, v, 7 * sizeof(v[0])); v[4] += t1; v[0] = t1 + t2;
        }
#undef TM_R
        for (int i = 0; i < 8; i++) h[i] += v[i];
    }
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}
// stats.dat holds the unlock times too, in the same block layout as TRPTITLE.
// Each old time found there is changed to the new one. Trophies sharing one old
// time are matched to its records in id order, platinum last, from the end.
// Returns the trophies matched, or -1 with stats.dat unchanged.
static int tm_stats_date5(const char *uid, const char *npwr, const char *keep, const uint8_t *title,
                          size_t tlen, const int *ids, int n, uint64_t base, uint64_t step) {
    static uint8_t raw[1 << 22], data[1 << 22];
    static const uint8_t sig[8] = { 0, 0, 8, 0, 0, 0, 0, 0x50 };
    static uint64_t old_t[512], new_t[512];
    static int tid[512], used[512];
    char path[PATH_MAX], p[PATH_MAX]; struct stat st; uint8_t hash[32];
    snprintf(path, sizeof(path), "/user/home/%s/np_uds/nobackup/stats/%s/stats.dat", uid, npwr);
    if (stat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t len = fread(raw, 1, sizeof(raw), f); fclose(f);
    if (len < 0x460 || len >= sizeof(raw) || memcmp(raw, "USPD", 4) || (len - 0x40) % 0x420) return -1;
    size_t blocks = (len - 0x40) / 0x420;
    for (size_t b = 0; b < blocks; b++) {          // unused blocks are all zero
        const uint8_t *blk = raw + 0x40 + b * 0x420;
        memcpy(data + b * 0x400, blk, 0x400);
        size_t z = 0; while (z < 0x420 && !blk[z]) z++;
        if (z == 0x420) continue;
        tm_sha256(blk, 0x400, hash);
        if (memcmp(hash, blk + 0x400, 32)) return -1;
    }
    int m = 0;                                     // every unlocked trophy
    for (size_t o = 0; o + 0x60 <= tlen && m < 512; o += 16) {
        if (memcmp(title + o, sig, 8) || !(trp_u32be(title + o + 20) & 1)) continue;
        tid[m] = (int)trp_u32be(title + o + 16);
        old_t[m] = new_t[m] = 0; used[m] = 0;
        for (int i = 0; i < 8; i++) old_t[m] = old_t[m] << 8 | title[o + 32 + i];
        for (int i = 0; i < n; i++) if (ids[i] == tid[m]) { new_t[m] = base + (uint64_t)i * step + g_date_off[ids[i]]; break; }
        m++;
    }
    int matched = 0;
    for (size_t o = blocks * 0x400; o >= 16; ) {   // backwards
        o -= 16;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | data[o + i];
        if (!v) continue;
        int pick = -1, shared = 0; uint64_t latest = 0;
        for (int k = 0; k < m; k++) {
            if (old_t[k] != v) continue;
            shared = 1;
            if (new_t[k] > latest) latest = new_t[k];
            if (!used[k] && (pick < 0 || (tid[k] ? tid[k] : 1000) > (tid[pick] ? tid[pick] : 1000))) pick = k;
        }
        if (!shared) continue;
        // no trophy left for this copy (a "last updated" field): the latest new time
        uint64_t ts = pick < 0 ? latest : new_t[pick];
        if (pick >= 0) { used[pick] = 1; if (ts) matched++; }
        if (!ts) continue;
        for (int i = 0; i < 8; i++) {
            size_t x = o + i;
            raw[0x40 + x / 0x400 * 0x420 + x % 0x400] = (uint8_t)(ts >> (56 - 8 * i));
        }
    }
    if (!matched) return 0;
    for (size_t b = 0; b < blocks; b++) {          // only changed blocks get a new checksum
        uint8_t *blk = raw + 0x40 + b * 0x420;
        if (memcmp(blk, data + b * 0x400, 0x400)) tm_sha256(blk, 0x400, blk + 0x400);
    }
    snprintf(p, sizeof(p), "%s/stats.dat", keep);
    if (access(p, F_OK) != 0 && copy_file(path, p) != 0) return -1;
    snprintf(p, sizeof(p), "%s.tm_new", path);
    f = fopen(p, "wb");
    int ok = f && fwrite(raw, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    if (ok) { chown(p, st.st_uid, st.st_gid); chmod(p, st.st_mode & 07777); ok = rename(p, path) == 0; }
    if (!ok) { unlink(p); return -1; }
    return matched;
}
static void trp_write_date5(client_session_t *session, const char *arg, uint64_t base, uint64_t step) {
    char npwr[13] = "", uid[9] = "", list[2400] = ""; int ids[128], n = 0, done = 0;
    memset(g_date_off, 0, sizeof(g_date_off));
    if (sscanf(arg, "%12[A-Z0-9_]:%8[0-9a-fA-F]:%2399[0-9,+]", npwr, uid, list) == 3)
        for (char *s = list, *end; *s && n < 128; s = *end ? end + 1 : end) {
            long v = strtol(s, &end, 10);
            if (end == s || v < 0 || v > 511) { n = 0; break; }
            if (*end == '+') g_date_off[v] = strtoull(end + 1, &end, 10) * 1000000ULL;
            ids[n++] = (int)v;
        }
    if (!n || !trophy_npwr_ok(npwr)) { send_error(session->sock, "use probe:trpblank5:<npwr>:<userid>:<id,id,...>"); return; }
    static uint8_t raw[1 << 20], data[1 << 20];
    char path[PATH_MAX], keep[PATH_MAX], p[PATH_MAX], msg[400];
    struct stat st; uint8_t hash[32]; size_t len = 0, blocks = 0;
    snprintf(path, sizeof(path), "/user/home/%s/trophy2/nobackup/data/%s/TRPTITLE.DAT", uid, npwr);
    FILE *f = fopen(path, "rb");
    if (f) { len = fread(raw, 1, sizeof(raw), f); fclose(f); }
    if (stat(path, &st) != 0 || len < 0x460 || len >= sizeof(raw) || memcmp(raw, "T2PD", 4) || (len - 0x40) % 0x420) {
        send_error(session->sock, "trophy file not found or not as expected, nothing changed"); return;
    }
    blocks = (len - 0x40) / 0x420;
    for (size_t b = 0; b < blocks; b++) {          // every checksum must match first
        const uint8_t *blk = raw + 0x40 + b * 0x420;
        tm_sha256(blk, 0x400, hash);
        if (memcmp(hash, blk + 0x400, 32)) { send_error(session->sock, "checksum not as expected, nothing changed"); return; }
        memcpy(data + b * 0x400, blk, 0x400);
    }
    static const uint8_t sig[8] = { 0, 0, 8, 0, 0, 0, 0, 0x50 };
    uint64_t old_latest = 0, new_latest = 0;       // newest unlock before and after
    for (size_t o = 0; o + 0x60 <= blocks * 0x400; o += 16) {
        if (memcmp(data + o, sig, 8) || !(trp_u32be(data + o + 20) & 1)) continue;
        int at = -1;
        for (int i = 0; i < n; i++) if (trp_u32be(data + o + 16) == (uint32_t)ids[i]) { at = i; break; }
        uint64_t old = 0;
        for (int i = 0; i < 8; i++) old = old << 8 | data[o + 32 + i];
        uint64_t now = at < 0 ? old : base ? base + (uint64_t)at * step + g_date_off[ids[at]] : 0;
        if (old > old_latest) old_latest = old;
        if (now > new_latest) new_latest = now;
        if (at < 0 || (!base && !old)) continue;
        uint64_t ts = base ? base + (uint64_t)at * step + g_date_off[ids[at]] : 0;
        for (int i = 0; i < 8; i++) {
            size_t x = o + 32 + i, y = o + 48 + i;
            uint8_t b = (uint8_t)(ts >> (56 - 8 * i));
            raw[0x40 + x / 0x400 * 0x420 + x % 0x400] = b;
            raw[0x40 + y / 0x400 * 0x420 + y % 0x400] = b;
        }
        done++;
    }
    if (!done) { send_error(session->sock, base ? "nothing there is unlocked" : "nothing there has a date to remove"); return; }
    // records outside the trophy rows that hold the "latest unlock" time
    for (size_t o = 0; base && old_latest && o + 8 <= blocks * 0x400; o += 8) {
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | data[o + i];
        if (v != old_latest) continue;
        int in_row = 0;
        for (size_t r = o - o % 16; !in_row; r -= 16) {
            if (o - r >= 0x70) break;
            in_row = r + 24 <= blocks * 0x400 && !memcmp(data + r, sig, 8) && (trp_u32be(data + r + 20) & 1);
            if (!r) break;
        }
        for (int i = 0; !in_row && i < 8; i++) {
            size_t x = o + i;
            raw[0x40 + x / 0x400 * 0x420 + x % 0x400] = (uint8_t)(new_latest >> (56 - 8 * i));
        }
    }
    for (size_t b = 0; b < blocks; b++) {
        uint8_t *blk = raw + 0x40 + b * 0x420;
        tm_sha256(blk, 0x400, blk + 0x400);
    }
    // a first-time copy of the untouched file, never overwritten
    snprintf(keep, sizeof(keep), "/data/trophy_manager/state/before_blank_%s_%s", npwr, uid);
    mkdir(keep, 0777);
    snprintf(p, sizeof(p), "%s/TRPTITLE.DAT", keep);
    if (access(p, F_OK) != 0 && copy_file(path, p) != 0) { send_error(session->sock, "could not keep a copy, nothing changed"); return; }
    int in_stats = 0;                              // Set date only; Remove date leaves it
    if (base && (in_stats = tm_stats_date5(uid, npwr, keep, data, blocks * 0x400, ids, n, base, step)) < 0) {
        send_error(session->sock, "stats file not as expected, nothing changed"); return;
    }
    snprintf(p, sizeof(p), "%s.tm_new", path);
    f = fopen(p, "wb");
    int ok = f && fwrite(raw, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    if (ok) { chown(p, st.st_uid, st.st_gid); chmod(p, st.st_mode & 07777); ok = rename(p, path) == 0; }
    if (!ok) { unlink(p); send_error(session->sock, "could not write the file, nothing changed"); return; }
    sync();
    if (base) snprintf(msg, sizeof(msg), "DONE %d date(s) set, %d also in stats. Untouched copy kept in %s", done, in_stats, keep);
    else snprintf(msg, sizeof(msg), "DONE %d date(s) removed. Untouched copy kept in %s", done, keep);
    send_response(session->sock, RESP_DATA, msg, (uint32_t)strlen(msg));
}

static int tm_states4(uint32_t user, const char *npwr, int8_t *state, uint64_t *when);   // webpanel.h

static void ps4_system(client_session_t *session, const char *arg, int unlock, uint32_t who) {
    char *out = NULL; int on = 0;
    char set[33] = "", err[256] = "", msg[256] = "", cand[256];
    int want = -1;                              // -1 = whole set
    const char *colon = strchr(arg, ':');
    if (!colon || colon - arg != 12 || strncmp(arg, "NPWR", 4)) {
        send_error(session->sock, "bad trophy set id"); return;
    }
    memcpy(set, arg, 12);
    if (strcmp(colon + 1, "all")) want = atoi(colon + 1);
    if (want > 127) { send_error(session->sock, "bad trophy id"); return; }

    // read before attaching to any process
    int8_t file_state[128]; uint64_t file_when[128];
    int from_file = unlock == 2 && !tm_states4(who, set, file_state, file_when);

    static const uint8_t caps_all[16] = {
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff };
    static const uint8_t attrs_shellcore[32] = {     // as used for the PS5 path
        0x00,0x00,0x00,0x80,0x00,0x40,0x00,0x40,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x80,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x08,
        0x00,0x40,0xff,0xff,0x00,0x00,0x00,0xf0 };
    pid_t me = getpid();
    uint64_t my_authid = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    uint32_t tr2h = 0, th = 0, ush = 0;
    struct timespec t0, t1, t2;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = -1;
    int have = 0, failed = 0;
    uint32_t data_rc = 0;
    if (unlock == 2) {                   // reading works without a game: borrow the UI
        pid = proc_find_name("SceShellUI");
        have = pid > 0 && !krpc_dynlib_handle(pid, "libSceNpTrophy.sprx", &th) && th;
    }
    if (!have) {
        th = 0;
        pid = trp_find_trophy_proc(&tr2h, cand, sizeof(cand));
        have = pid > 0 && !krpc_dynlib_handle(pid, "libSceNpTrophy.sprx", &th) && th;
    }
    if (!have) {
        snprintf(err, sizeof(err), unlock == 2 ? "no process has the PS4 trophy library loaded (ui pid %d)"
                                               : "start a PS4 game first", (int)pid);
        goto done;
    }
#define SYM(v, name) intptr_t v = (intptr_t)krpc_dlsym_checked(pid, th, "sceNpTrophy" name)
    SYM(f_chnd, "SystemCreateHandle");  SYM(f_dh, "SystemDestroyHandle");
    SYM(f_cctx, "SystemCreateContext"); SYM(f_dc, "SystemDestroyContext");
    SYM(f_lock, "SystemWrapDebugLockTrophy");
    SYM(f_unl, "SystemWrapDebugUnlockTrophy");
    SYM(f_data, "SystemWrapGetTrophyData");
    SYM(f_tdet, "SystemWrapGetTitleDetails"); SYM(f_det, "SystemWrapGetTrophyDetails");
    SYM(f_grp, "SystemWrapGetGroupDetails");
#undef SYM
    intptr_t f_op = unlock == 2 ? f_det : unlock ? f_unl : f_lock, f_fg = 0;
    if (!krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) && ush)
        f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
    if (f_chnd <= 0 || f_cctx <= 0 || f_op <= 0 || f_fg <= 0) {
        snprintf(err, sizeof(err), "system trophy functions missing: handle=%d context=%d %s=%d user=%d",
                 f_chnd > 0, f_cctx > 0, unlock == 2 ? "read" : unlock ? "unlock" : "lock", f_op > 0, f_fg > 0);
        goto done;
    }
    // the daemon checks the caller: lend the game ShellCore's rights, then give them back
    uint64_t old_authid = kernel_get_ucred_authid(pid);
    uint8_t old_caps[16], old_attrs[32];
    int saved = !kernel_get_ucred_caps(pid, old_caps) && !kernel_get_ucred_attrs(pid, old_attrs);
    if (saved) {
        kernel_set_ucred_caps(pid, caps_all);
        kernel_set_ucred_attrs(pid, attrs_shellcore);
        kernel_set_ucred_authid(pid, 0x4800000000010003ULL);
    }
    rpc_sess_t s;
    if (rpc_attach(&s, pid, f_cctx) != 0) {
        snprintf(err, sizeof(err), "could not attach to the game");
    } else {
        intptr_t at_int = s.scratch, at_title = s.scratch + 0x40, at_par = s.scratch + 0x80,
                 at_plat = s.scratch + 0x90, at_data = s.scratch + 0xa0;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        uint32_t uid = 0;
        int32_t hnd = -1, ctx = -1;
        rpc_call(&s, f_fg, at_int, 0, 0, 0, 0, 0);
        rpc_read(pid, at_int, &uid, 4);
        if (who) uid = who;          // the profile whose list was asked for
        long hrc = rpc_call(&s, f_chnd, at_int, 0, 0, 0, 0, 0), crc = -1, orc = -1;
        if ((int32_t)hrc == 0) rpc_read(pid, at_int, &hnd, 4);
        rpc_write(pid, at_title, set, sizeof(set));
        if ((int32_t)hrc == 0) crc = rpc_call(&s, f_cctx, at_int, uid, at_title, 0, 0, 0);
        if ((int32_t)crc == 0 && unlock == 2) {
            rpc_read(pid, at_int, &ctx, 4);
            static sys_title_t t; static sys_trophy_t d;
            intptr_t at_det = s.scratch + 0x600, at_td = s.scratch + 0xc00;
            memset(&t, 0, sizeof(t));
            rpc_write(pid, at_det, &t, sizeof(t));
            orc = f_tdet > 0 ? rpc_call(&s, f_tdet, hnd, ctx, at_det, 0, 0, 0) : -1;
            if ((int32_t)orc == 0) rpc_read(pid, at_det, &t, sizeof(t));
            int count = t.trophies > 0 && t.trophies <= 128 ? t.trophies : 128;
            out = malloc(PS4_LIST_MAX);
            if (out) on = snprintf(out, PS4_LIST_MAX, "NPLIST\n");
            int got = 0;
            uint8_t seen[100] = {0};
            for (int id = 0; out && id < count && !s.dead && on < PS4_LIST_MAX - 1400; id++) {
                uint8_t data[24] = {0};      // id, unlocked @4, time @8
                uint64_t tick = 0;
                memset(&d, 0, sizeof(d));
                rpc_write(pid, at_det, &d, sizeof(d));
                rpc_write(pid, at_td, data, sizeof(data));
                orc = rpc_call(&s, f_det, hnd, ctx, id, at_det, 0, 0);
                if ((int32_t)orc) continue;
                rpc_read(pid, at_det, &d, sizeof(d));
                // a set can list its trophies and still refuse their states
                long drc = f_data > 0 ? rpc_call(&s, f_data, hnd, ctx, id, at_td, 0, 0) : -1;
                if ((int32_t)drc == 0) {
                    rpc_read(pid, at_td, data, sizeof(data));
                    memcpy(&tick, data + 8, 8);
                } else {
                    failed++; data_rc = (uint32_t)drc;
                }
                ps4_clean(d.name, sizeof(d.name)); ps4_clean(d.desc, sizeof(d.desc));
                if (d.group >= 0 && d.group < 100) seen[d.group] = 1;
                int state = (int32_t)drc ? -1 : data[4] != 0;
                if (from_file && id < 128 && file_state[id] >= 0) { state = file_state[id]; tick = file_when[id]; }
                on += snprintf(out + on, PS4_LIST_MAX - on, "T|%d|%d|%d|%d|%d|%s|%s|%llu\n",
                               id, state, d.grade, d.hidden != 0, d.group, d.name, d.desc,
                               (unsigned long long)tick);
                got++;
            }
            if (out && got && !s.dead)
                on = ps4_group_names(&s, pid, f_grp, hnd, ctx, at_det, at_td, 4, seen, out, on);
            clock_gettime(CLOCK_MONOTONIC, &t2);
            if (out && got && on < PS4_LIST_MAX - 200)
                on += snprintf(out + on, PS4_LIST_MAX - on,
                               "D|read via pid %d: setup %ld ms, total %ld ms, %d trophies, %d states refused (0x%x), states from %s\n",
                               (int)pid,
                               (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000),
                               (long)((t2.tv_sec - t0.tv_sec) * 1000 + (t2.tv_nsec - t0.tv_nsec) / 1000000),
                               got, failed, data_rc, from_file ? "the trophy file" : "the console");
            orc = got ? 0 : (orc ? orc : -1);
        } else if ((int32_t)crc == 0) {
            rpc_read(pid, at_int, &ctx, 4);
            int32_t par[2] = { want < 0 ? 1 : 3, want < 0 ? 0 : want }, plat = -1;
            rpc_write(pid, at_par, par, sizeof(par));
            rpc_write(pid, at_plat, &plat, sizeof(plat));
            orc = rpc_call(&s, f_op, hnd, ctx, at_par, at_plat, 0, 0);
        }
        if ((int32_t)orc == 0 && unlock == 2) {
        } else if ((int32_t)orc == 0) {
            int n = want < 0 ? snprintf(msg, sizeof(msg), "%s: all trophies %s", set, unlock ? "unlocked" : "locked")
                             : snprintf(msg, sizeof(msg), "%s: trophy %d %s", set, want, unlock ? "unlocked" : "locked");
            uint8_t data[24] = {0};          // id, unlocked, time, visible
            if (want >= 0 && f_data > 0 &&
                !(int32_t)rpc_call(&s, f_data, hnd, ctx, want, at_data, 0, 0)) {
                rpc_read(pid, at_data, data, sizeof(data));
                snprintf(msg + n, sizeof(msg) - n, " (system now says %s)", data[4] ? "unlocked" : "locked");
            }
        } else {
            snprintf(err, sizeof(err), "system %s failed: handle=0x%x context=0x%x result=0x%x",
                     unlock == 2 ? "read" : unlock ? "unlock" : "lock", (uint32_t)hrc, (uint32_t)crc, (uint32_t)orc);
        }
        if (ctx >= 0 && f_dc > 0 && !s.dead) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        if (hnd >= 0 && f_dh > 0 && !s.dead) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (s.dead) snprintf(err, sizeof(err), "the game stopped answering");
        rpc_detach(&s);
    }
    if (saved) {
        kernel_set_ucred_caps(pid, old_caps);
        kernel_set_ucred_attrs(pid, old_attrs);
        kernel_set_ucred_authid(pid, old_authid);
    }
done:
    kernel_set_ucred_authid(me, my_authid);
    if (err[0]) send_error(session->sock, err);
    else if (unlock == 2 && out) send_response(session->sock, RESP_DATA, out, (uint32_t)on);
    else send_response(session->sock, RESP_DATA, msg, (uint32_t)strlen(msg));
    free(out);
}

// The game's loaded trophy library, code and data, saved for offline study:
// its data section holds the table of open sessions.
static void ps4_dump(client_session_t *session) {
    pid_t me = getpid();
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    uint32_t tr2h = 0, th = 0;
    char cand[256], msg[512] = "", err[128] = "";
    pid_t pid = trp_find_trophy_proc(&tr2h, cand, sizeof(cand));
    intptr_t base = 0, f_cctx = 0;
    if (pid > 0 && !krpc_dynlib_handle(pid, "libSceNpTrophy.sprx", &th) && th) {
        base = (intptr_t)kernel_dynlib_mapbase_addr(pid, th);
        f_cctx = (intptr_t)krpc_dlsym_checked(pid, th, "sceNpTrophyCreateContext");
    }
    FILE *f = base > 0 ? fopen("/data/trophy_manager/dumps/ps4_trophy_lib.bin", "wb") : NULL;
    if (!f) snprintf(err, sizeof(err), "start a PS4 game first (base=%lx)", (long)base);
    else {
        static uint8_t page[0x4000];
        size_t got = 0, total = 0;
        for (int bad = 0; total < 0x400000 && bad < 32; total += sizeof(page)) {
            if (rpc_read(pid, base + total, page, sizeof(page))) { memset(page, 0, sizeof(page)); bad++; }
            else { bad = 0; got += sizeof(page); }
            fwrite(page, 1, sizeof(page), f);
        }
        fclose(f);
        snprintf(msg, sizeof(msg), "DUMP pid=%d base=%lx cctx=%lx read=%zu of %zu",
                 (int)pid, (long)base, (long)f_cctx, got, total);
        if (!got) snprintf(err, sizeof(err), "library memory could not be read (base=%lx)", (long)base);
    }
    kernel_set_ucred_authid(me, oa);
    if (err[0]) send_error(session->sock, err);
    else send_response(session->sock, RESP_DATA, msg, (uint32_t)strlen(msg));
}

// The running game's event library, code and data, to find where it keeps the
// game's own context on this firmware.
static void uds_dump(client_session_t *session) {
    pid_t me = getpid();
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    uint32_t tr2h = 0, uh = 0;
    char cand[256], msg[512] = "", err[160] = "";
    pid_t pid = trp_find_trophy_proc(&tr2h, cand, sizeof(cand));
    intptr_t base = 0, f_post = 0;
    if (pid > 0 && !krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh) && uh) {
        base = (intptr_t)kernel_dynlib_mapbase_addr(pid, uh);
        f_post = krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent");
    }
    FILE *f = base > 0 ? fopen("/data/trophy_manager/dumps/ps5_uds_lib.bin", "wb") : NULL;
    if (!f) snprintf(err, sizeof(err), "start a PS5 game first (base=%lx)", (long)base);
    else {
        static uint8_t page[0x4000];
        size_t got = 0, total = 0;
        for (int bad = 0; total < 0x400000 && bad < 32; total += sizeof(page)) {
            if (rpc_read(pid, base + total, page, sizeof(page))) { memset(page, 0, sizeof(page)); bad++; }
            else { bad = 0; got += sizeof(page); }
            fwrite(page, 1, sizeof(page), f);
        }
        fclose(f);
        snprintf(msg, sizeof(msg), "DUMP pid=%d base=%lx post=%lx read=%zu of %zu",
                 (int)pid, (long)base, (long)f_post, got, total);
        if (!got) snprintf(err, sizeof(err), "library memory could not be read (base=%lx)", (long)base);
    }
    kernel_set_ucred_authid(me, oa);
    if (err[0]) send_error(session->sock, err);
    else send_response(session->sock, RESP_DATA, msg, (uint32_t)strlen(msg));
}

// Every process, its executable and its libraries: shows where a game keeps the
// trophy library when the normal lookup finds nothing.
int kernel_dynlib_path(int pid, unsigned int handle, char *path, unsigned long size);  // exported, not in the header
static void proc_report(client_session_t *session) {
    const size_t max = 256 * 1024;
    char *out = malloc(max), path[1024];
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0 };
    size_t len = 0;
    uint8_t *buf = NULL;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) == 0) { len += 16384; buf = malloc(len); }
    if (!out || !buf || sysctl(mib, 4, buf, &len, NULL, 0) != 0) {
        free(out); free(buf); send_error(session->sock, "process list failed"); return;
    }
    pid_t me = getpid();
    uint64_t oa = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);
    int n = snprintf(out, max, "PROCS\n");
    for (uint8_t *p = buf; p < buf + len; ) {
        struct kinfo_proc *ki = (struct kinfo_proc *)p;
        if (ki->ki_structsize <= 0) break;
        p += ki->ki_structsize;
        pid_t pid = ki->ki_pid;
        if (pid <= 0 || pid == me || n > (int)max - 4096) continue;
        const char *td = ki->ki_structsize > 447 ? (const char *)ki + 447 : "";
        path[0] = 0;
        int prc = kernel_dynlib_path(pid, 0, path, sizeof(path));
        n += snprintf(out + n, max - n, "pid=%d comm=%.19s td=%.16s rc=%d exe=%.200s\n",
                      (int)pid, ki->ki_comm, td, prc, prc ? "" : path);
        // games: every library; everything else: trophy libraries only
        int game = strstr(path, "CUSA") || strstr(path, "PPSA") || strstr(path, "app0")
                   || strstr(ki->ki_comm, "eboot");
        for (uint32_t h = 1; h < 0x200 && n < (int)max - 4096; h++) {
            path[0] = 0;
            if (kernel_dynlib_path(pid, h, path, sizeof(path))) continue;
            if (game || strstr(path, "rophy"))
                n += snprintf(out + n, max - n, "  %u %.200s\n", h, path);
        }
    }
    kernel_set_ucred_authid(me, oa);
    send_response(session->sock, RESP_DATA, out, (uint32_t)n);
    free(out); free(buf);
}

static const char *tm_lock(const char *npwr, const char *uid, const char *list);   // webpanel.h
void handle_trophy_unlock(client_session_t *session, const char *arg) {
    char resp[4096];
    if (!arg || !*arg) { send_error(session->sock, "Usage: unlock:<id|all>"); return; }
    int lock_mode = 0;
    const char *p = arg;
    // "...#<userid>" says whose list is meant. Unlocks and reads through the game
    // only ever act on the profile in use, so anything else is refused.
    uint32_t who = 0;
    char cmd[4096];
    const char *hash = strrchr(arg, '#');
    if (hash && (size_t)(hash - arg) < sizeof(cmd)) {
        who = (uint32_t)strtoul(hash + 1, NULL, 16);
        memcpy(cmd, arg, hash - arg); cmd[hash - arg] = 0;
        p = cmd;
        int active = 0;
        if (who && (!strncmp(p, "unlock:", 7) || !strncmp(p, "probe:ps4list", 13) || !strncmp(p, "probe:ps4unlock:", 16)) &&
            sceUserServiceGetForegroundUser(&active) == 0 && active > 0 && (uint32_t)active != who) {
            send_error(session->sock, "that list belongs to another profile; switch to it on the PS5");
            return;
        }
    }
    if (!strncmp(p, "reset:", 6)) {
        if (trophy_game_running()) { send_error(session->sock, "close the running game first"); return; }
        if (trophy_backup(p + 6) != 0) { send_error(session->sock, "trophy backup failed — nothing was reset"); return; }
        trophy_lock(session, p + 6, 0);
        return;
    }
    if (!strncmp(p, "lock:", 5)) { lock_mode = 1; p += 5; }
    else if (!strncmp(p, "unlock:", 7)) p += 7;
    // "lock:<npwr>:<id>" — direct TRPTITLE.DAT rewrite, no running game needed.
    if (lock_mode) {
        const char *colon = strchr(p, ':');
        if (!colon || colon == p || !colon[1]) {
            send_error(session->sock, "usage: lock:<npwr>:<id>");
            return;
        }
        char npwr[24];
        size_t nl = (size_t)(colon - p);
        if (nl >= sizeof(npwr)) nl = sizeof(npwr) - 1;
        memcpy(npwr, p, nl); npwr[nl] = 0;
        if (trophy_game_running()) { send_error(session->sock, "close the running game first"); return; }
        if (trophy_backup(npwr) != 0) { send_error(session->sock, "trophy backup failed — nothing was reset"); return; }
        trophy_lock(session, npwr, 0);
        return;
    }
    // PS4 commands look like a harmless "probe" to older servers.
    if (!strcmp(p, "probe:procs")) { proc_report(session); return; }
    if (!strcmp(p, "probe:ps4dump")) { ps4_dump(session); return; }
    if (!strcmp(p, "probe:udsdump")) { uds_dump(session); return; }
    if (!strncmp(p, "probe:find:", 11)) { find_text(session, p + 11); return; }
    if (!strncmp(p, "probe:ps4sysread:", 17)) {
        char set[32]; snprintf(set, sizeof(set), "%.12s:all", p + 17);
        ps4_system(session, set, 2, who); return;
    }
    if (!strncmp(p, "probe:ps4lock:", 14)) { ps4_system(session, p + 14, 0, who); return; }
    if (!strncmp(p, "probe:trpblank:", 15)) { trp_write_date(session, p + 15, 0, 0); return; }
    if (!strncmp(p, "probe:trpblank5:", 16)) { trp_write_date5(session, p + 16, 0, 0); return; }
    // probe:trpdate[5]:<time us>:<step us>:<npwr>:<userid>:<id,id,...>
    if (!strncmp(p, "probe:trpdate:", 14) || !strncmp(p, "probe:trpdate5:", 15)) {
        int ps5 = p[13] == '5', used = 0;
        const char *a = p + (ps5 ? 15 : 14);
        unsigned long long base = 0, step = 0;
        if (sscanf(a, "%llu:%llu:%n", &base, &step, &used) != 2 || !used ||
            base < 63082281600000000ULL || base > 66000000000000000ULL || step > 86400000000ULL) {
            send_error(session->sock, "bad date"); return;
        }
        // no unlock date may be ahead of the console's clock
        const char *list = strrchr(a + used, ':');
        uint64_t latest = (uint64_t)(time(NULL) + 62135596800LL) * 1000000ULL, last = base;
        for (const char *s = list; s && (s = strchr(s, ',')); s++) last += step;   // gap between trophies
        for (const char *s = list; s && (s = strchr(s, '+')); s++)                  // scrambled offsets
            if (base + strtoull(s + 1, NULL, 10) * 1000000ULL > last) last = base + strtoull(s + 1, NULL, 10) * 1000000ULL;
        if (last > latest) { send_error(session->sock, "that date is ahead of the console's clock"); return; }
        if (ps5) trp_write_date5(session, a + used, base, step);
        else trp_write_date(session, a + used, base, step);
        return;
    }
    if (!strncmp(p, "probe:ps5lock:", 14)) {
        char npwr[13] = "", uid[9] = "", list[1200] = "";
        if (sscanf(p + 14, "%12[A-Z0-9_]:%8[0-9a-fA-F]:%1199s", npwr, uid, list) != 3 || !trophy_npwr_ok(npwr) || strlen(uid) != 8) {
            send_error(session->sock, "use probe:ps5lock:<npwr>:<userid>:<id+grade,...>"); return;
        }
        const char *err = tm_lock(npwr, uid, list);
        if (err) send_error(session->sock, err);
        else send_response(session->sock, RESP_DATA, "Locked", 6);
        return;
    }
    if (!strncmp(p, "probe:ps4sysunlock:", 19)) { ps4_system(session, p + 19, 1, who); return; }
    // optional "@label,count" picks one set of a game that has several
    int label = 0, expect = 0;
    const char *at = strchr(p, '@');
    if (at) sscanf(at + 1, "%d,%d", &label, &expect);
    if (label < 0 || label > 15) label = 0;
    if (!strncmp(p, "probe:ps4list", 13)) { ps4_trophy(session, 1, -1, label, expect); return; }
    if (!strncmp(p, "probe:ps4unlock:", 16)) {
        int id = strncmp(p + 16, "all", 3) ? atoi(p + 16) : -1;
        if (id > 127) { send_error(session->sock, "bad trophy id"); return; }
        ps4_trophy(session, 0, id, label, expect);
        return;
    }
    // Pick the award path by the game's trophy stack. Any title with
    // libSceNpUniversalDataSystem mapped goes through the UDS event
    // pipeline — its real unlock event is resolved per-trophy from the
    // game's stats_extraction.json (appmeta, sce_sys, or the daemon's
    // /user/np_uds schema copy), and the daemon performs the award:
    // real toast + profile + daemon-written TRPTITLE.DAT. Only titles
    // with NO UDS lib at all fall through to the legacy sceNpTrophy2 path.
    if (!strcmp(p, "all") || (p[0] >= '0' && p[0] <= '9')) {
        int id = -1;
        if (p[0] != 'a') {
            id = atoi(p);
            if (id < 0 || id > 255) { send_error(session->sock, "bad trophy id"); return; }
        }
        pid_t me0 = getpid();
        uint64_t oa0 = kernel_get_ucred_authid(me0);
        kernel_set_ucred_authid(me0, 0x4800000000010003ULL);
        uint32_t tr2h0 = 0; char cd[128];
        pid_t g0 = trp_find_trophy_proc(&tr2h0, cd, sizeof(cd));
        uint32_t uh0 = 0;
        if (g0 > 0)
            krpc_dynlib_handle(g0, "libSceNpUniversalDataSystem.sprx", &uh0);
        kernel_set_ucred_authid(me0, oa0);
        if (g0 <= 0) {
            send_error(session->sock, "no trophy-capable game running — launch the title first");
            return;
        }
        if (uh0) {                    // UDS-capable title → event path
            uds_trophy_unlock(session, id < 0, id);
            return;
        }
        // else: no UDS — fall through to the legacy NpTrophy2 path,
        // which parses "all"/digits itself.
    }
    // "probe": report which trophy-related libs/exports exist in the game
    // process. No remote calls — pure dynlib handle + dlsym resolution.
    // "probe:<lib>|<sym1>,<sym2>,..." resolves arbitrary names (custom list).
    if (!strncmp(p, "probe", 5) && (p[5] == 0 || p[5] == ':')) {
        pid_t me2 = getpid();
        uint64_t oa = kernel_get_ucred_authid(me2);
        kernel_set_ucred_authid(me2, 0x4800000000010003ULL);
        uint32_t th = 0;
        char c2[256];
        pid_t gp = trp_find_trophy_proc(&th, c2, sizeof(c2));
        if (gp <= 0) {
            // Games that lazy-load (or never link) libSceNpTrophy2 still expose
            // the UDS path. Probe the eboot process directly so the report
            // shows which NP libs are actually mapped.
            pid_t eb = proc_find_name("eboot.bin");
            if (eb <= 0) eb = proc_find_name("eboot");
            if (eb > 0) gp = eb;
        }
        char r2[2048]; int o2 = snprintf(r2, sizeof(r2), "pid=%d%s", (int)gp, c2);
        if (gp > 0 && p[5] == ':') {
            // custom: probe:libname|sym1,sym2,... or probe:<pid>:libname|syms
            char spec[1024];
            snprintf(spec, sizeof(spec), "%s", p + 6);
            pid_t tpid = gp;
            char *colon = strchr(spec, ':');
            if (colon) {
                char *sep = strchr(colon + 1, '|');
                if (sep) {
                    int v = atoi(spec);
                    if (v > 0) { tpid = v; memmove(spec, colon + 1, strlen(colon)); }
                }
            }
            char *bar = strchr(spec, '|');
            if (bar) {
                *bar = 0;
                uint32_t h = 0;
                if (krpc_dynlib_handle(tpid, spec, &h) == 0 && h) {
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2, " %s=H%u[", spec, h);
                    char *t = strtok(bar + 1, ",");
                    while (t && o2 < (int)sizeof(r2) - 200) {
                        intptr_t fn = krpc_resolve_by_name(tpid, h, t);
                        if (fn > 0)
                            o2 += snprintf(r2 + o2, sizeof(r2) - o2, "%s=%lx,", t, (long)fn);
                        t = strtok(NULL, ",");
                    }
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2, "]");
                }
            }
            kernel_set_ucred_authid(me2, oa);
            send_response(session->sock, RESP_DATA, r2, (uint32_t)o2);
            return;
        }
        if (gp > 0) {
            static const char *libs[] = {
                "libSceNpTrophy2.sprx", "libSceNpTrophy.sprx",
                "libSceNpManager.sprx", "libSceNpCommon.sprx",
                "libSceNpUniversalDataSystem.sprx", "libSceNpUniversalDataSystemGameplay.sprx",
                "libSceNpTus.sprx", "libSceNpProfile2.sprx", NULL };
            static const char *syms[] = {
                "sceNpTrophyUnlockTrophy", "sceNpTrophy2UnlockTrophy",
                "sceNpTrophyUnlockTrophyGroup", "sceNpTrophy2UnlockTrophyGroup",
                "sceNpTrophy2SystemDebugUnlockTrophy", "sceNpTrophy2SystemDebugLockTrophy",
                "sceNpTrophyGetTrophyUnlockState", "sceNpTrophy2GetTrophyUnlockState",
                "sceNpTrophyVshInit", "sceNpTrophy2VshInit", NULL };
            for (int li = 0; libs[li] && o2 < (int)sizeof(r2) - 200; li++) {
                uint32_t h = 0;
                if (krpc_dynlib_handle(gp, libs[li], &h) != 0 || !h) continue;
                o2 += snprintf(r2 + o2, sizeof(r2) - o2, " %s=H%u[", libs[li], h);
                for (int si = 0; syms[si]; si++) {
                    intptr_t fn = (intptr_t)krpc_dlsym_checked(gp, h, syms[si]);
                    if (fn > 0)
                        o2 += snprintf(r2 + o2, sizeof(r2) - o2, "%s=%lx,", syms[si], (long)fn);
                }
                o2 += snprintf(r2 + o2, sizeof(r2) - o2, "]");
            }
        }
        kernel_set_ucred_authid(me2, oa);
        send_response(session->sock, RESP_DATA, r2, (uint32_t)o2);
        return;
    }

    // "nplib[:<id|all>[:<commId>]]" — run the legacy libSceNpTrophy sequence in
    // OUR OWN process, inside a worker thread with progress + timeout. Any NP
    // call can wedge in IPC; the command thread must never block on it.
    if (!strncmp(p, "nplib", 5)) {
        int single = -1;                      // -1 = all trophies
        const char *commarg = NULL;
        if (p[5] == ':') {
            const char *a = p + 6;
            const char *c2 = strchr(a, ':');
            if (c2) { commarg = c2 + 1; }
            if (strncmp(a, "all", 3)) {
                single = atoi(a);
                if (single < 0 || single > 127) { send_error(session->sock, "bad id"); return; }
            }
        } else if (p[5]) { send_error(session->sock, "usage: nplib[:id|all][:commId]"); return; }

        pthread_mutex_lock(&g_nplib_lock);
        if (g_nplib.running && !g_nplib.done) {
            char rr[3400];
            int n = snprintf(rr, sizeof(rr), "STILL RUNNING step=%d:\n%s",
                             g_nplib.step, g_nplib.buf);
            pthread_mutex_unlock(&g_nplib_lock);
            send_response(session->sock, RESP_DATA, rr, (uint32_t)n);
            return;
        }

        memset(g_nplib.buf, 0, sizeof(g_nplib.buf));
        g_nplib.len = 0;
        g_nplib.step = 0;
        g_nplib.done = 0;
        g_nplib.single = single;
        memset(g_nplib.commid, 0, sizeof(g_nplib.commid));
        if (commarg) snprintf(g_nplib.commid, sizeof(g_nplib.commid), "%s", commarg);

        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 256 * 1024);
        g_nplib.running = 1;
        if (pthread_create(&t, &at, nplib_worker, NULL) != 0) {
            g_nplib.running = 0;
            pthread_mutex_unlock(&g_nplib_lock);
            send_error(session->sock, "nplib worker spawn failed");
            return;
        }
        pthread_detach(t);
        pthread_mutex_unlock(&g_nplib_lock);

        // poll up to ~40s; a wedged IPC leaves the worker parked but the
        // payload stays alive and the partial log shows the blocking step.
        for (int i = 0; i < 800 && !g_nplib.done; i++) usleep(50000);
        pthread_mutex_lock(&g_nplib_lock);
        if (g_nplib.done) g_nplib.running = 0;
        char rr[3400];
        int n = snprintf(rr, sizeof(rr), "%s%s",
                         g_nplib.done ? "" : "TIMED OUT — worker parked at step ",
                         g_nplib.done ? "" : "");
        if (!g_nplib.done)
            n += snprintf(rr + n, sizeof(rr) - n, "%d\n", g_nplib.step);
        n += snprintf(rr + n, sizeof(rr) - n, "%s", g_nplib.buf);
        pthread_mutex_unlock(&g_nplib_lock);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)n);
        return;
    }

    // "lnc" — fast in-payload scan of SceShellCore text for the B5_LNC gate:
    // `test/and ... & 6 ; jz` near an `0x8094000f` error return. Local
    // kernel_proc_copyout — avoids holding the socket for a net-side scan.
    // "lncp" — same scan but NOPs the JZ after each `test [r+x],6` site
    // (B5_LNC bypass: lnc attr gate per PHU).
    if (!strcmp(p, "lnc") || !strcmp(p, "lncp") || !strcmp(p, "lnca")) {
        int do_patch = (p[3] == 'p');
        pid_t sc = proc_find_name("SceShellCore");
        if (sc <= 0) { send_error(session->sock, "ShellCore not found"); return; }
        // exec regions
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, sc };
        size_t size = 0;
        if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || !size) {
            send_error(session->sock, "vmmap fail"); return;
        }
        size += size / 4;
        char *vmbuf = malloc(size);
        if (!vmbuf || sysctl(mib, 4, vmbuf, &size, NULL, 0) != 0) {
            if (vmbuf) free(vmbuf);
            send_error(session->sock, "vmmap read fail"); return;
        }
        int all_sites = (p[3] == 'a');   // "lnca" — list every test&6 site
        uint64_t xr[256][2]; int xn = 0;
        for (char *pp = vmbuf; pp + sizeof(int) <= vmbuf + size && xn < 256; ) {
            struct kinfo_vmentry *kv = (struct kinfo_vmentry *)pp;
            if (kv->kve_structsize <= 0) break;
            pp += kv->kve_structsize;
            if ((kv->kve_protection & (PROT_READ|PROT_EXEC)) == (PROT_READ|PROT_EXEC)
                || (kv->kve_protection & PROT_EXEC)) {
                xr[xn][0] = kv->kve_start; xr[xn][1] = kv->kve_end; xn++;
            }
            (void)kv;
        }
        free(vmbuf);
        char *out = malloc(16384); int o = 0;
        o += snprintf(out, 16384, "pid=%d exec_regions=%d\n", (int)sc, xn);
        const uint8_t imm[4] = { 0x0f, 0x00, 0x94, 0x80 };
        static const size_t CH = 0x80000;
        uint8_t *buf = malloc(CH + 96);
        for (int r = 0; r < xn && buf; r++) {
            for (uint64_t pos = xr[r][0]; pos < xr[r][1] && o < 15000; ) {
                size_t want = (size_t)((xr[r][1] - pos) > CH ? CH : (xr[r][1] - pos));
                if (kernel_proc_copyout(sc, (intptr_t)pos, buf, want) != 0) {
                    pos += want; continue;
                }
                for (size_t i = 0; i + 4 <= want; i++) {
                    if (all_sites) {
                        // raw scan for `test/and &6` + conditional jump
                        int t6 = -1;
                        uint8_t b0 = buf[i], b1 = (i+1<want)?buf[i+1]:0;
                        if (b0 == 0xa8 && b1 == 0x06) t6 = 2;
                        else if (b0 == 0x83 && (b1 & 0xf8) == 0xe0 &&
                                 i + 2 < want && buf[i+2] == 0x06) t6 = 3;
                        else if (b0 == 0xf6 && (b1 == 0x46 || b1 == 0x86 ||
                                 b1 == 0x8e || b1 == 0xbe || b1 == 0xa6) &&
                                 i + 6 < want && buf[i+6] == 0x06) t6 = 7;
                        else if (b0 == 0x41 && b1 == 0xf6 &&
                                 i + 7 < want && buf[i+7] == 0x06) t6 = 8;
                        if (t6 < 0) continue;
                        size_t j = i + t6;
                        const char *kind = NULL;
                        if (j + 1 < want && buf[j] == 0x74) kind = "jz.s";
                        else if (j + 1 < want && buf[j] == 0x75) kind = "jnz.s";
                        else if (j + 5 < want && buf[j] == 0x0f && buf[j+1] == 0x84) kind = "jz.l";
                        else if (j + 5 < want && buf[j] == 0x0f && buf[j+1] == 0x85) kind = "jnz.l";
                        if (!kind) continue;
                        o += snprintf(out + o, 16384 - o, "site @0x%llx %s: ",
                            (unsigned long long)(pos + i), kind);
                        for (int k = 0; k < 20 && i + k < want; k++)
                            o += snprintf(out + o, 16384 - o, "%02x", buf[i + k]);
                        o += snprintf(out + o, 16384 - o, "\n");
                        if (o > 15000) break;
                        continue;
                    }
                    if (memcmp(buf + i, imm, 4) != 0) continue;
                    // check preceding ~96 bytes for a mask-6 test
                    int found6 = -1;
                    for (int j = (int)i - 96; j <= (int)i - 4; j++) {
                        if (j < 0) continue;
                        uint8_t b0 = buf[j], b1 = buf[j + 1];
                        // f6 /4x|8x disp8/32 ,6   | 41 f6 ... | a8 06 | 83 eX 06
                        if ((b0 == 0xf6 || b0 == 0xa8) && 0) {}
                        if (b0 == 0xa8 && b1 == 0x06) { found6 = j; break; }
                        if (b0 == 0x83 && (b1 & 0xf8) == 0xe0 && buf[j+2] == 0x06) { found6 = j; break; }
                        if (b0 == 0xf6 && (b1 == 0x46 || b1 == 0x86 || b1 == 0x8e ||
                            b1 == 0xbe || b1 == 0xa6) && buf[j+6] == 0x06) { found6 = j; break; }
                        if (b0 == 0x41 && b1 == 0xf6 && buf[j+6] == 0x06) { found6 = j; break; }
                    }
                    if (found6 >= 0) {
                        o += snprintf(out + o, 16384 - o,
                            "hit @0x%llx test6@-0x%x: ",
                            (unsigned long long)(pos + i), (unsigned)(i - found6));
                        for (int k = found6; k < (int)i + 8 && k < (int)want; k++)
                            o += snprintf(out + o, 16384 - o, "%02x", buf[k]);
                        o += snprintf(out + o, 16384 - o, "\n");
                        if (do_patch) {
                            // JZ expected immediately after the test insn;
                            // instruction length depends on the encoding form.
                            uint8_t b0 = buf[found6];
                            int tlen = 0;
                            if (b0 == 0xa8) tlen = 2;                    // a8 06
                            else if (b0 == 0x83) tlen = 3;               // 83 e? 06
                            else if (b0 == 0xf6) tlen = 7;               // f6 86 d32 06
                            else if (b0 == 0x41) tlen = 8;               // 41 f6 .. 06
                            int j = found6 + tlen;
                            int jzlen = 0;
                            if (tlen && j + 1 < (int)want) {
                                if (buf[j] == 0x74) jzlen = 2;
                                else if (buf[j] == 0x0f && buf[j+1] == 0x84) jzlen = 6;
                            }
                            if (jzlen) {
                                uint64_t va = pos + (uint64_t)j;
                                uint8_t nops[6] = {0x90,0x90,0x90,0x90,0x90,0x90};
                                int prc = kernel_proc_copyin(sc, nops, (intptr_t)va, jzlen);
                                o += snprintf(out + o, 16384 - o,
                                    "PATCH jz+%d @0x%llx rc=%d\n",
                                    jzlen, (unsigned long long)va, prc);
                            } else {
                                o += snprintf(out + o, 16384 - o,
                                    "NOPATCH no-jz (tlen=%d)\n", tlen);
                            }
                        }
                    }
                }
                pos += (want > 96) ? want - 96 : want;
            }
        }
        free(buf);
        send_response(session->sock, RESP_DATA, out, (uint32_t)o);
        free(out);
        return;
    }

    // "kread:<pid>:<va_hex>:<len>" — raw kernel_proc_copyout hexdump of any
    // process VA. mem_read (0x69) reads our own map; this path reads the
    // target's real pages via the kernel.
    if (!strncmp(p, "kread:", 6)) {
        int kpid = 0; uint64_t kva = 0; int klen = 0;
        sscanf(p + 6, "%d:%llx:%d", &kpid, (unsigned long long *)&kva, &klen);
        if (kpid <= 0 || !kva || klen <= 0 || klen > 65536) {
            send_error(session->sock, "usage kread:pid:va:len"); return;
        }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint8_t *kb = malloc(klen);
        int rc = kb ? kernel_proc_copyout(kpid, (intptr_t)kva, kb, klen) : -1;
        kernel_set_ucred_authid(me, oa);
        if (rc != 0) { if (kb) free(kb); send_error(session->sock, "copyout fail"); return; }
        send_response(session->sock, RESP_DATA, kb, (uint32_t)klen);
        free(kb);
        return;
    }

    // "kscan:<pid>:<hexpat>" — in-payload exec-region pattern scan via kernel
    // copyout. Prints "hit @0x<va>" lines only (bounded).
    if (!strncmp(p, "kscan:", 6)) {
        int kpid = 0; char hbuf[64];
        if (sscanf(p + 6, "%d:%63s", &kpid, hbuf) != 2 || kpid <= 0) {
            send_error(session->sock, "usage kscan:pid:hexbytes"); return;
        }
        uint8_t pat[32]; int plen = 0;
        for (const char *q = hbuf; *q && q[1] && plen < 32; q += 2) {
            unsigned v; sscanf(q, "%02x", &v); pat[plen++] = (uint8_t)v;
        }
        int all_regions = (plen > 0 && pat[plen - 1] == 0x7e);   // trailing '~'
        if (all_regions) plen--;
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, kpid };
        size_t size = 0;
        sysctl(mib, 4, NULL, &size, NULL, 0);
        size += size / 4;
        char *vmbuf = malloc(size);
        char *out = malloc(16384); int o = 0;
        if (vmbuf && sysctl(mib, 4, vmbuf, &size, NULL, 0) == 0) {
            const size_t CH = 0x80000;
            uint8_t *buf = malloc(CH + 64);
            for (char *pp = vmbuf; pp + sizeof(int) <= vmbuf + size && o < 15000; ) {
                struct kinfo_vmentry *kv = (struct kinfo_vmentry *)pp;
                if (kv->kve_structsize <= 0) break;
                pp += kv->kve_structsize;
                if (!(kv->kve_protection & (PROT_EXEC | PROT_READ)) ||
                    (!all_regions && !(kv->kve_protection & PROT_EXEC))) continue;
                for (uint64_t pos = kv->kve_start; pos < kv->kve_end && o < 15000; ) {
                    size_t want = (kv->kve_end - pos) > CH ? CH : (size_t)(kv->kve_end - pos);
                    if (kernel_proc_copyout(kpid, (intptr_t)pos, buf, want) != 0) {
                        pos += want; continue;
                    }
                    for (size_t i = 0; i + plen <= want && o < 15000; i++) {
                        if (memcmp(buf + i, pat, plen) == 0) {
                            o += snprintf(out + o, 16384 - o, "@0x%llx: ",
                                (unsigned long long)(pos + i));
                            int st = (i > 24) ? (int)i - 24 : 0;
                            for (int k = st; k < (int)i + 24 && k < (int)want; k++)
                                o += snprintf(out + o, 16384 - o, "%02x", buf[k]);
                            o += snprintf(out + o, 16384 - o, "\n");
                        }
                    }
                    pos += (want > 32) ? want - 32 : want;
                }
            }
            free(buf);
        }
        kernel_set_ucred_authid(me, oa);
        free(vmbuf);
        if (o == 0) o += snprintf(out, 16384, "no hits");
        send_response(session->sock, RESP_DATA, out, (uint32_t)o);
        free(out);
        return;
    }

    // "pinfo:<pid>" — dump the proc struct so we can locate the exec-time
    // authinfo (the signed-attributes field the daemon's debug check reads,
    // distinct from the ucred's mutable cr_sceAttrs). Compare a debug-authority
    // process (SceShellCore) against a game to find which field carries bit-30.
    // "pinfo:<pid>:<kaddr_hex>" — dump 0x80 bytes at a KERNEL address (to
    // follow proc pointer fields like p_authinfo/p_ucred).
    if (!strncmp(p, "pinfo:", 6)) {
        char *colon = strchr(p + 6, ':');
        if (colon) {
            intptr_t kaddr = (intptr_t)strtoull(colon + 1, NULL, 16);
            if (!kaddr) { send_error(session->sock, "usage pinfo:pid:kaddr"); return; }
            pid_t me = getpid();
            uint64_t oa = kernel_get_ucred_authid(me);
            kernel_set_ucred_authid(me, 0x4800000000010003ULL);
            char *m = malloc(4096); int n = 0;
            for (int off = 0; off < 0x80 && n < 3900; off += 8)
                n += snprintf(m + n, 4096 - n, "+%02x:%016lx\n", off,
                              (unsigned long)kernel_getlong(kaddr + off));
            kernel_set_ucred_authid(me, oa);
            send_response(session->sock, RESP_DATA, m, (uint32_t)n);
            free(m);
            return;
        }
        int kpid = atoi(p + 6);
        if (kpid <= 0) { send_error(session->sock, "usage pinfo:pid"); return; }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        intptr_t proc = kernel_get_proc(kpid);
        char *m = malloc(16384); int n = 0;
        if (!proc) {
            n += snprintf(m + n, 16384 - n, "pid=%d no proc\n", kpid);
        } else {
            n += snprintf(m + n, 16384 - n, "pid=%d proc=%lx\n", kpid, (long)proc);
            // dump a wide window of proc fields as u64 — authinfo is a
            // distinctive region of the exec-time signed attributes.
            for (long off = 0; off < 0x400 && n < 15000; off += 8) {
                uint64_t v = kernel_getlong((intptr_t)(proc + off));
                n += snprintf(m + n, 16384 - n, "+%03lx:%016llx\n",
                              off, (unsigned long long)v);
            }
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, m, (uint32_t)n);
        free(m);
        return;
    }

    // "ucred:<pid>" — dump authid + caps + attrs (find the authinfo bit30 field).
    // "kset:<kaddr_hex>:<val_hex>" — write a u64 to a kernel address (e.g.
    // proc->p_authinfo). Used to lend a process another's signed attributes.
    if (!strncmp(p, "kset:", 5)) {
        char *colon = strchr(p + 5, ':');
        if (!colon) { send_error(session->sock, "usage kset:kaddr:val"); return; }
        intptr_t kaddr = (intptr_t)strtoull(p + 5, NULL, 16);
        uint64_t kval = strtoull(colon + 1, NULL, 16);
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        kernel_setlong(kaddr, kval);
        kernel_set_ucred_authid(me, oa);
        char m[64]; int n = snprintf(m, 64, "set %lx = %lx\n",
                                     (long)kaddr, (long)kval);
        send_response(session->sock, RESP_DATA, m, (uint32_t)n);
        return;
    }
    if (!strncmp(p, "ucred:", 6)) {
        int kpid = atoi(p + 6);
        if (kpid <= 0) { send_error(session->sock, "usage ucred:pid"); return; }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint64_t authid = kernel_get_ucred_authid(kpid);
        uint8_t caps[16], attrs[32];
        memset(caps, 0, sizeof(caps)); memset(attrs, 0, sizeof(attrs));
        int c1 = kernel_get_ucred_caps(kpid, caps);
        int c2 = kernel_get_ucred_attrs(kpid, attrs);
        kernel_set_ucred_authid(me, oa);
        char m[256]; int n = snprintf(m, sizeof(m),
            "pid=%d authid=%llx caps_rc=%d attrs_rc=%d\ncaps:", kpid,
            (unsigned long long)authid, c1, c2);
        for (int i = 0; i < 16; i++) n += snprintf(m + n, sizeof(m) - n, "%02x", caps[i]);
        n += snprintf(m + n, sizeof(m) - n, "\nattrs:");
        for (int i = 0; i < 32; i++) n += snprintf(m + n, sizeof(m) - n, "%02x", attrs[i]);
        send_response(session->sock, RESP_DATA, m, (uint32_t)n);
        return;
    }

    // "kwrite:<pid>:<va_hex>:<hexdata>" — kernel_proc_copyin write.
    if (!strncmp(p, "kwrite:", 7)) {
        int kpid = 0; uint64_t kva = 0; char hbuf[96];
        if (sscanf(p + 7, "%d:%llx:%95s", &kpid, (unsigned long long *)&kva, hbuf) != 3
            || kpid <= 0 || !kva) {
            send_error(session->sock, "usage kwrite:pid:va:hex"); return;
        }
        uint8_t wbuf[48]; int wlen = 0;
        for (const char *q = hbuf; *q && q[1] && wlen < 48; q += 2) {
            unsigned v; sscanf(q, "%02x", &v); wbuf[wlen++] = (uint8_t)v;
        }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        int rc = kernel_proc_copyin(kpid, wbuf, (intptr_t)kva, wlen);
        kernel_set_ucred_authid(me, oa);
        char m[96];
        snprintf(m, sizeof(m), "wrote %dB @0x%llx pid=%d rc=%d", wlen,
                 (unsigned long long)kva, kpid, rc);
        send_response(session->sock, RESP_DATA, m, (uint32_t)strlen(m));
        return;
    }

    // "kdump:<pid>:<va_hex>:<len>:<path>" — dump target process memory to a
    // file under /data so it can be pulled via FTP for offline disasm.
    if (!strncmp(p, "kdump:", 6)) {
        int kpid = 0; uint64_t kva = 0; int klen = 0; char path[200];
        if (sscanf(p + 6, "%d:%llx:%d:%199s", &kpid,
                   (unsigned long long *)&kva, &klen, path) != 4
            || kpid <= 0 || !kva || klen <= 0 || klen > 8 * 1024 * 1024) {
            send_error(session->sock, "usage kdump:pid:va:len:/data/path");
            return;
        }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int bad = 0; long done = 0;
        if (fd >= 0) {
            uint8_t *buf = malloc(65536);
            for (long off = 0; off < klen && buf; off += 65536) {
                size_t want = (klen - off) > 65536 ? 65536 : (size_t)(klen - off);
                if (kernel_proc_copyout(kpid, (intptr_t)(kva + off), buf, want) != 0) {
                    memset(buf, 0, want); bad++;
                }
                if (write(fd, buf, want) != (ssize_t)want) { bad++; break; }
                done += want;
            }
            free(buf);
            close(fd);
        }
        kernel_set_ucred_authid(me, oa);
        char m[256];
        snprintf(m, sizeof(m), "dump %ld/%dB pid=%d va=%llx -> %s badchunks=%d fd=%d",
                 done, klen, kpid, (unsigned long long)kva, path, bad, fd);
        send_response(session->sock, RESP_DATA, m, (uint32_t)strlen(m));
        return;
    }

    // "udsr" — resolve the Int* (internal record/stat) API symbols inside the
    // game process and hexdump their prologues so signatures can be derived.
    if (!strcmp(p, "udsr")) {
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running");
            return;
        }
        uint32_t uh = 0;
        krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        if (!uh) { kernel_set_ucred_authid(me, oa); send_error(session->sock, "no uds lib"); return; }
        static const char *syms[] = {
            "sceNpUniversalDataSystemIntInitialize",
            "sceNpUniversalDataSystemIntCreateContext",
            "sceNpUniversalDataSystemIntCreateHandle",
            "sceNpUniversalDataSystemIntRegisterContext",
            "sceNpUniversalDataSystemIntCreateRecordObject",
            "sceNpUniversalDataSystemIntCreateRecordData",
            "sceNpUniversalDataSystemIntRecordObjectSetInt32",
            "sceNpUniversalDataSystemIntRecordObjectSetInt64",
            "sceNpUniversalDataSystemIntRecordObjectSetString",
            "sceNpUniversalDataSystemIntPostRecordData",
            "sceNpUniversalDataSystemIntDebugGetStatData",
            "sceNpUniversalDataSystemIntDebugDumpStats",
            "sceNpUniversalDataSystemIntNetSyncTitles",
            "sceNpUniversalDataSystemPostEvent",
            "sceNpUniversalDataSystemRegisterContext",
            NULL
        };
        char *out = malloc(8192); int o = 0;
        o += snprintf(out, 8192, "pid=%d uh=%x\n", (int)pid, uh);
        for (int i = 0; syms[i] && o < 7000; i++) {
            intptr_t f = (intptr_t)krpc_dlsym_checked(pid, uh, syms[i]);
            o += snprintf(out + o, 8192 - o, "%s=%lx\n", syms[i] + 24, (long)f);
            if (f > 0) {
                uint8_t code[64];
                if (rpc_read(pid, f, code, sizeof(code)) == 0) {
                    for (int k = 0; k < 48; k++)
                        o += snprintf(out + o, 8192 - o, "%02x", code[k]);
                    o += snprintf(out + o, 8192 - o, "\n");
                }
            }
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, out, (uint32_t)o);
        free(out);
        return;
    }

    // "auth" — scan ShellCore text for the B5 debug-auth function:
    // it tests bit 30 of authinfo (shr reg,0x1e ; and reg,1) — a very
    // distinctive pattern. "authp" patches every match to `mov eax,1; ret`.
    if (!strcmp(p, "auth") || !strcmp(p, "authp") ||
        !strncmp(p, "auth:", 5) || !strncmp(p, "authp:", 6)) {
        int do_patch = (p[4] == 'p');
        pid_t sc = 0;
        const char *colon = strchr(p, ':');
        if (colon) sc = (pid_t)strtol(colon + 1, NULL, 0);
        if (sc <= 0) sc = proc_find_name("SceShellCore");
        if (sc <= 0) { send_error(session->sock, "ShellCore not found"); return; }
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, sc };
        size_t size = 0;
        if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || !size) {
            send_error(session->sock, "vmmap fail"); return;
        }
        size += size / 4;
        char *vmbuf = malloc(size);
        if (!vmbuf || sysctl(mib, 4, vmbuf, &size, NULL, 0) != 0) {
            if (vmbuf) free(vmbuf);
            send_error(session->sock, "vmmap read fail"); return;
        }
        uint64_t xr[256][2]; int xn = 0;
        for (char *pp = vmbuf; pp + sizeof(int) <= vmbuf + size && xn < 256; ) {
            struct kinfo_vmentry *kv = (struct kinfo_vmentry *)pp;
            if (kv->kve_structsize <= 0) break;
            pp += kv->kve_structsize;
            if (kv->kve_protection & PROT_EXEC) {
                xr[xn][0] = kv->kve_start; xr[xn][1] = kv->kve_end; xn++;
            }
        }
        free(vmbuf);
        char *out = malloc(16384); int o = 0;
        o += snprintf(out, 16384, "pid=%d exec_regions=%d\n", (int)sc, xn);
        const size_t CH = 0x80000;
        uint8_t *buf = malloc(CH + 8);
        for (int r = 0; r < xn && buf; r++) {
            for (uint64_t pos = xr[r][0]; pos < xr[r][1] && o < 14000; ) {
                size_t want = (size_t)((xr[r][1]-pos) > CH ? CH : (xr[r][1]-pos));
                if (kernel_proc_copyout(sc, (intptr_t)pos, buf, want) != 0) {
                    pos += want; continue;
                }
                for (size_t i = 0; i + 4 <= want; i++) {
                    // 0x805539xx = trophy debug-auth rejection family —
                    // `b8 XX 39 55 80` = mov eax,<err>. authp zeroes the imm.
                    if (i + 5 <= want && buf[i] == 0xb8 &&
                        buf[i+2] == 0x39 && buf[i+3] == 0x55 && buf[i+4] == 0x80) {
                        uint8_t ec = buf[i+1];   // error low byte
                        o += snprintf(out + o, 16384 - o, "err805539%02x @0x%llx: ",
                            ec, (unsigned long long)(pos + i));
                        int st = (i > 32) ? (int)i - 32 : 0;
                        for (int k = st; k < (int)i + 16 && k < (int)want; k++)
                            o += snprintf(out + o, 16384 - o, "%02x", buf[k]);
                        // trace the auth-check call: nearest `e8 rel32` in the
                        // ~20 bytes before the mov — report its target so we
                        // can find the shared gate function.
                        for (int k = (int)i - 1; k >= st && k >= (int)i - 20; k--) {
                            if (buf[k] == 0xe8) {
                                int32_t rel; memcpy(&rel, buf + k + 1, 4);
                                uint64_t tgt = pos + k + 5 + (int64_t)rel;
                                o += snprintf(out + o, 16384 - o,
                                    " call@0x%llx->0x%llx",
                                    (unsigned long long)(pos + k),
                                    (unsigned long long)tgt);
                                break;
                            }
                        }
                        o += snprintf(out + o, 16384 - o, "\n");
                        if (do_patch) {
                            // turn `mov eax,0x805539xx` into `mov eax,0`
                            uint8_t z[4] = {0,0,0,0};
                            int prc = kernel_proc_copyin(sc, z, (intptr_t)(pos+i+1), 4);
                            o += snprintf(out + o, 16384 - o,
                                "PATCH err->0 @0x%llx rc=%d\n",
                                (unsigned long long)(pos+i), prc);
                        }
                        continue;
                    }
                    // bit-30 test: `test reg,0x40000000` (f7 cX 00000040) or
                    // `test eax,0x40000000` (a9 00000040)
                    int b0 = buf[i];
                    if ((b0 == 0xf7 && (buf[i+1] & 0xf8) == 0xc0 &&
                         i + 5 < want && buf[i+2] == 0x00 && buf[i+3] == 0x00 &&
                         buf[i+4] == 0x00 && buf[i+5] == 0x40) ||
                        (b0 == 0xa9 && i + 4 < want && buf[i+1] == 0x00 &&
                         buf[i+2] == 0x00 && buf[i+3] == 0x00 && buf[i+4] == 0x40)) {
                        o += snprintf(out + o, 16384 - o, "test30 @0x%llx: ",
                            (unsigned long long)(pos + i));
                        int st = (i > 24) ? (int)i - 24 : 0;
                        for (int k = st; k < (int)i + 16 && k < (int)want; k++)
                            o += snprintf(out + o, 16384 - o, "%02x", buf[k]);
                        o += snprintf(out + o, 16384 - o, "\n");
                        continue;
                    }
                    // shr reg,0x1e followed by and reg,1 — the debug-auth
                    // bit-30 test per PHU FUN_019f0660.
                    {
                    int is_shr = 0; size_t sl = 0;
                    if (b0 == 0xc1 && (buf[i+1] & 0xf8) == 0xe8 && buf[i+2] == 0x1e) { is_shr=1; sl=3; }
                    else if (b0 == 0x41 && buf[i+1] == 0xc1 && (buf[i+2] & 0xf8) == 0xe8 && buf[i+3] == 0x1e) { is_shr=1; sl=4; }
                    if (!is_shr) continue;
                    // require `and <same-or-any-reg>,1` within next 6 bytes
                    int has_and1 = 0;
                    for (size_t k = i + sl; k < i + sl + 6 && k + 2 < want; k++) {
                        if (buf[k] == 0x83 && (buf[k+1] & 0xf8) == 0xe0 && buf[k+2] == 0x01) { has_and1 = 1; break; }
                        if (buf[k] == 0x41 && buf[k+1] == 0x83 && (buf[k+2] & 0xf8) == 0xe0 && buf[k+3] == 0x01) { has_and1 = 1; break; }
                        if (buf[k] == 0x25 && buf[k+1] == 0x01 && buf[k+2] == 0x00) { has_and1 = 1; break; } // and eax,1
                    }
                    if (!has_and1) continue;
                    o += snprintf(out + o, 16384 - o, "shr30 @0x%llx: ",
                        (unsigned long long)(pos + i));
                    int st = (i > 24) ? (int)i - 24 : 0;
                    for (int k = st; k < (int)i + 16 && k < (int)want; k++)
                        o += snprintf(out + o, 16384 - o, "%02x", buf[k]);
                    o += snprintf(out + o, 16384 - o, "\n");
                    }
                }
                pos += (want > 8) ? want - 8 : want;
            }
        }
        free(buf);
        send_response(session->sock, RESP_DATA, out, (uint32_t)o);
        free(out);
        (void)do_patch;
        return;
    }

    // "udsn:<id>" — post _UnlockTrophy then call IntNetSyncTitles to force
    // the daemon to drain the persisted event queue (events.dat → stats).
    if (!strncmp(p, "udsn:", 5)) {
        int tid = atoi(p + 5);
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t uh = 0;
        krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        intptr_t f_init = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemInitialize") : 0;
        intptr_t f_cctx = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateContext") : 0;
        intptr_t f_chnd = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateHandle") : 0;
        intptr_t f_reg  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemRegisterContext") : 0;
        intptr_t f_cev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateEvent") : 0;
        intptr_t f_si3  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt32") : 0;
        intptr_t f_post = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent") : 0;
        intptr_t f_nst  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemIntNetSyncTitles") : 0;
        intptr_t f_dev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyEvent") : 0;
        intptr_t f_dh   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyHandle") : 0;
        intptr_t f_dc   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyContext") : 0;
        intptr_t f_fg   = 0;
        uint32_t ush = 0;
        if (krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) == 0 && ush)
            f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        char rr[3000];
        int o = snprintf(rr, sizeof(rr), "pid=%d nst=%lx", (int)pid, (long)f_nst);
        if (!f_cctx || !f_chnd || !f_cev || !f_si3 || !f_post || !f_nst) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, rr); return;
        }
        rpc_sess_t s;
        if (rpc_attach(&s, pid, f_cctx) != 0 || s.dead) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "attach fail"); return;
        }
        uint32_t uid = 0;
        if (f_fg) { rpc_call(&s, f_fg, s.scratch + 0x40, 0,0,0,0,0); rpc_read(pid, s.scratch+0x40, &uid, 4); }
        if (!uid) uid = 0x1b68ce95;
        intptr_t sn = s.scratch + 0x100, st = s.scratch + 0x120;
        rpc_write(pid, sn, "_UnlockTrophy", 14);
        rpc_write(pid, st, "_trophy_id", 11);
        if (f_init && !s.dead) {
            uint64_t ip[2] = { 16, 128u * 1024 };
            rpc_write(pid, s.scratch + 0x60, ip, sizeof(ip));
            rpc_call(&s, f_init, s.scratch + 0x60, 0,0,0,0,0);
        }
        int32_t ctx = 0, hnd = 0;
        rpc_call(&s, f_cctx, s.scratch, uid, 0, 0, 0, 0);
        rpc_read(pid, s.scratch, &ctx, 4);
        rpc_call(&s, f_chnd, s.scratch + 8, 0, 0, 0, 0, 0);
        rpc_read(pid, s.scratch + 8, &hnd, 4);
        long r_reg = rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0);
        uint64_t ev = 0;
        rpc_call(&s, f_cev, sn, 0, s.scratch + 0x10, s.scratch + 0x60, 0, 0);
        rpc_read(pid, s.scratch + 0x10, &ev, 8);
        uint64_t pobj = 0;
        rpc_read(pid, s.scratch + 0x60, &pobj, 8);
        if (!pobj) pobj = ev;
        long r_s = ev ? rpc_call(&s, f_si3, (long)pobj, st, tid, 0, 0, 0) : -1;
        long r_post = ev ? rpc_call(&s, f_post, ctx, hnd, (long)ev, 1, 0, 0) : -1;
        if (!s.dead) usleep(300000);
        // probe the IntNetSyncTitles arg space — IPC cmd 0x10012 takes
        // {ctx(32b), a2(32b), a3(64b)}; a2 is likely an enum, a3 a timeout/flags
        long nst_try[8];
        memset(nst_try, 0, sizeof(nst_try));
        // also try the game's own ctx (borrowed from the UDS singleton table)
        intptr_t ubase = f_post ? (f_post - 0x9c90) : 0;
        intptr_t singleton = 0;
        int32_t gctx = 0;
        if (ubase) {
            rpc_read(pid, ubase + 0x24088, &singleton, 8);
            for (intptr_t sl = singleton + 0x28; sl <= singleton + 0x160; sl += 8) {
                intptr_t node = 0; rpc_read(pid, sl, &node, 8);
                if (!node) continue;
                int32_t cid = 0; uint8_t act = 0;
                rpc_read(pid, node + 8, &cid, 4); rpc_read(pid, node + 0x14, &act, 1);
                if (cid > 0 && act && cid != ctx) { gctx = cid; break; }
            }
        }
        struct { int a2; long a3; } nst_args[4] = {
            {0, 0}, {1, 0}, {0, 60000000}, {1, 60000000},
        };
        for (int i = 0; i < 4 && !s.dead; i++)
            nst_try[i] = rpc_call(&s, f_nst, ctx, nst_args[i].a2, nst_args[i].a3, 0, 0, 0);
        long nst_g[4] = {0,0,0,0};
        if (gctx > 0)
            for (int i = 0; i < 4 && !s.dead; i++)
                nst_g[i] = rpc_call(&s, f_nst, gctx, nst_args[i].a2, nst_args[i].a3, 0, 0, 0);
        intptr_t f_term = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemTerminate") : 0;
        intptr_t f_abort = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemAbortHandle") : 0;
        // Terminate is risky inside the live game (tears down its UDS client
        // state) — only run it when explicitly asked via udsn:<id>:t
        long r_term = (f_term > 0 && !s.dead && strstr(p, ":t"))
            ? rpc_call(&s, f_term, 0,0,0,0,0,0) : -999;
        o += snprintf(rr + o, sizeof(rr) - o,
            " uid=%x ctx=%d hnd=%d reg=%lx ev=%lx s=%lx post=%lx"
            " nst[00]=%lx nst[10]=%lx nst[0t]=%lx nst[1t]=%lx"
            " gctx=%d gnst[00]=%lx gnst[10]=%lx gnst[0t]=%lx gnst[1t]=%lx"
            " term=%lx abort=%lx dead=%d",
            uid, ctx, hnd, r_reg, (long)ev, r_s, r_post,
            nst_try[0], nst_try[1], nst_try[2], nst_try[3],
            gctx, nst_g[0], nst_g[1], nst_g[2], nst_g[3], r_term, (long)f_abort, s.dead);
        if (!s.dead) {
            usleep(500000);
            if (ev && f_dev) rpc_call(&s, f_dev, (long)ev, 0,0,0,0,0);
            if (hnd && f_dh) rpc_call(&s, f_dh, hnd, 0,0,0,0,0);
            if (ctx && f_dc) rpc_call(&s, f_dc, ctx, 0,0,0,0,0);
        }
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "t2u:<id>" — direct award via the daemon debug op. The export exists on
    // this firmware as sceNpTrophy2SystemDebugUnlockTrophy(ctx, hnd, params*):
    // params[0]=2 selects unlock-by-id (validated 1..49), params[1]=trophy id.
    // The lib resolves ctx/hnd to daemon session ids and IPMIs the award to
    // SceShellCore — the same op the trophy service itself performs. Runs on
    // the game's borrowed registered pair.
    if (!strncmp(p, "t2u:", 4)) {
        int tid = atoi(p + 4);
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t t2h = 0;
        krpc_dynlib_handle(pid, "libSceNpTrophy2.sprx", &t2h);
        intptr_t f_tcc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateContext") : 0;
        intptr_t f_tch = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateHandle") : 0;
        intptr_t f_unl = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDebugUnlockTrophy") : 0;
        intptr_t f_lck = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDebugLockTrophy") : 0;
        intptr_t f_tgi = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetGameInfo") : 0;
        intptr_t f_tti = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetTrophyInfo") : 0;
        intptr_t f_tdh = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2DestroyHandle") : 0;
        char rr[2048];
        int o = snprintf(rr, sizeof(rr), "pid=%d t2h=%x tcc=%lx unl=%lx lck=%lx",
                         (int)pid, t2h, (long)f_tcc, (long)f_unl, (long)f_lck);
        rpc_sess_t s;
        memset(&s, 0, sizeof(s));
        if (f_tcc > 0 && rpc_attach(&s, pid, f_tcc) == 0) {
            int32_t tctx = -1, thnd = -1;
            intptr_t tbl = 0;
            rpc_read(pid, (f_tcc - 0x150) + 0x18080, &tbl, 8);
            for (intptr_t off = 0x158; tbl && off <= 0x250; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { tctx = cid; break; }
            }
            for (intptr_t off = 0x38; tbl && off <= 0x130; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { thnd = cid; break; }
            }
            int minted = 0;
            if (tctx > 0 && thnd <= 0 && f_tch > 0 && !s.dead) {
                rpc_call(&s, f_tch, s.scratch + 0x28, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x28, &thnd, 4);
                minted = thnd > 0;
            }
            o += snprintf(rr + o, sizeof(rr) - o, " tbl=%lx ctx=%d hnd=%d",
                          (long)tbl, tctx, thnd);
            if (tctx > 0 && thnd > 0 && f_unl > 0 && !s.dead) {
                // params: +0=2 (unlock-by-id), +4=trophyId, rest zero
                int32_t prm[16];
                memset(prm, 0, sizeof(prm));
                prm[0] = 2;
                prm[1] = tid;
                rpc_write(pid, s.scratch + 0x80, prm, sizeof(prm));
                long ru = rpc_call(&s, f_unl, tctx, thnd,
                                   s.scratch + 0x80, 0, 0, 0);
                o += snprintf(rr + o, sizeof(rr) - o, " unlock=%lx", ru);
                // post-state readback via GetTrophyInfo on the same pair
                if (f_tti > 0 && !s.dead) {
                    long rt = rpc_call(&s, f_tti, tctx, thnd, tid,
                                       s.scratch + 0x400, s.scratch + 0xa00, 0);
                    uint32_t un = 0;
                    rpc_read(pid, s.scratch + 0xa04, &un, 4);
                    o += snprintf(rr + o, sizeof(rr) - o, " info=%lx,u=%u", rt, un);
                }
                if (f_tgi > 0 && !s.dead) {
                    long rg = rpc_call(&s, f_tgi, tctx, thnd,
                                       s.scratch + 0x200, s.scratch + 0x300, 0, 0);
                    uint32_t unl2 = 0;
                    rpc_read(pid, s.scratch + 0x300, &unl2, 4);
                    o += snprintf(rr + o, sizeof(rr) - o, " game=%lx,unl=%u", rg, unl2);
                }
            }
            if (minted && f_tdh > 0 && !s.dead)
                rpc_call(&s, f_tdh, thnd, 0, 0, 0, 0, 0);
            o += snprintf(rr + o, sizeof(rr) - o, " dead=%d", s.dead);
            rpc_detach(&s);
        } else {
            o += snprintf(rr + o, sizeof(rr) - o, " attach-fail");
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "t2ui:" — borrow the game's Trophy2 ctx and invoke
    // sceNpTrophy2ShowTrophyList(ctx): the system trophy-list UI call is the
    // same trigger the XMB uses to force the daemon to evaluate pending
    // extraction before rendering the list.
    if (!strncmp(p, "t2ui", 4)) {
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t t2h = 0;
        krpc_dynlib_handle(pid, "libSceNpTrophy2.sprx", &t2h);
        intptr_t f_tcc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateContext") : 0;
        intptr_t f_stl = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2ShowTrophyList") : 0;
        intptr_t f_tgi = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetGameInfo") : 0;
        intptr_t f_tti = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2GetTrophyInfo") : 0;
        intptr_t f_cb  = 0;
        {
            uint32_t nmh = 0;
            static const char *np_libs[] = { "libSceNpCommon.sprx", "libSceNpManager.sprx", NULL };
            for (int i = 0; np_libs[i] && !f_cb; i++) {
                krpc_dynlib_handle(pid, np_libs[i], &nmh);
                if (nmh) f_cb = krpc_resolve_by_name(pid, nmh, "sceNpCheckCallback");
            }
        }
        char rr[1024];
        int o = snprintf(rr, sizeof(rr), "pid=%d tcc=%lx stl=%lx cb=%lx",
                         (int)pid, (long)f_tcc, (long)f_stl, (long)f_cb);
        rpc_sess_t s;
        memset(&s, 0, sizeof(s));
        if (f_tcc > 0 && rpc_attach(&s, pid, f_tcc) == 0) {
            int32_t tctx = -1;
            intptr_t tbl = 0;
            rpc_read(pid, (f_tcc - 0x150) + 0x18080, &tbl, 8);
            for (intptr_t off = 0x158; tbl && off <= 0x250; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { tctx = cid; break; }
            }
            int32_t thnd = -1;
            for (intptr_t off = 0x38; tbl && off <= 0x130; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { thnd = cid; break; }
            }
            o += snprintf(rr + o, sizeof(rr) - o, " tbl=%lx ctx=%d hnd=%d",
                          (long)tbl, tctx, thnd);
            if (tctx > 0 && f_stl > 0 && !s.dead) {
                long rs = rpc_call(&s, f_stl, tctx, 0, 0, 0, 0, 0);
                o += snprintf(rr + o, sizeof(rr) - o, " showlist=%lx", rs);
            }
            if (thnd > 0 && f_tgi > 0 && !s.dead) {
                long rg = rpc_call(&s, f_tgi, tctx, thnd,
                                   s.scratch + 0x200, s.scratch + 0x300, 0, 0);
                uint32_t unl2 = 0;
                rpc_read(pid, s.scratch + 0x300, &unl2, 4);
                o += snprintf(rr + o, sizeof(rr) - o, " game=%lx,unl=%u", rg, unl2);
            }
            for (int i = 1; i <= 3 && thnd > 0 && f_tti > 0 && !s.dead; i++) {
                long rt = rpc_call(&s, f_tti, tctx, thnd, i,
                                   s.scratch + 0x400, s.scratch + 0xa00, 0);
                uint32_t un = 0;
                rpc_read(pid, s.scratch + 0xa04, &un, 4);
                o += snprintf(rr + o, sizeof(rr) - o, " t%d=%lx,u=%u", i, rt, un);
            }
            if (f_cb > 0 && !s.dead)
                rpc_call(&s, f_cb, 0, 0, 0, 0, 0, 0);
            o += snprintf(rr + o, sizeof(rr) - o, " dead=%d", s.dead);
            rpc_detach(&s);
        } else {
            o += snprintf(rr + o, sizeof(rr) - o, " attach-fail");
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "su:<id>" — call the daemon debug-unlock op from inside SceShellUI.
    // The op is auth-gated for game callers (0x80553908); a vsh process is
    // the intended caller class. Probes libSceNpTrophy2 in SceShellUI,
    // creates its own ctx+handle pair and IPMIs the award.
    if (!strncmp(p, "su:", 3) || !strncmp(p, "sul:", 4)) {
        int tid = atoi(p + (p[2] == 'l' ? 4 : 3));
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        pid_t pid = proc_find_name("SceShellUI");
        char rr[1024];
        int o = snprintf(rr, sizeof(rr), "shellpid=%d", (int)pid);
        uint32_t t2h = 0;
        if (pid > 0)
            krpc_dynlib_handle(pid, "libSceNpTrophy2.sprx", &t2h);
        intptr_t f_tcc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemCreateContext") : 0;
        if (!f_tcc) f_tcc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateContext") : 0;
        intptr_t f_tch = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemCreateHandle") : 0;
        if (!f_tch) f_tch = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2CreateHandle") : 0;
        intptr_t f_reg = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2RegisterContext") : 0;
        intptr_t f_unl = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDebugUnlockTrophy") : 0;
        intptr_t f_lck = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDebugLockTrophy") : 0;
        int want_lock = (p[2] == 'l');   // "sul:<id>" uses the debug LOCK op
        intptr_t f_op = want_lock ? f_lck : f_unl;
        intptr_t f_tdh = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDestroyHandle") : 0;
        if (!f_tdh) f_tdh = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2DestroyHandle") : 0;
        intptr_t f_tdc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemDestroyContext") : 0;
        if (!f_tdc) f_tdc = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2DestroyContext") : 0;
        intptr_t f_fgu = 0;
        {
            uint32_t ush = 0;
            krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush);
            if (ush) f_fgu = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        }
        o += snprintf(rr + o, sizeof(rr) - o, " t2h=%x tcc=%lx unl=%lx fgu=%lx",
                      t2h, (long)f_tcc, (long)f_unl, (long)f_fgu);
        // The daemon auth-gates RegisterContext/DebugUnlock on the CALLER's
        // ucred authinfo bit 30 → 0x80553908 for a plain caller. The rpc calls
        // run in SceShellUI's context, so lend THAT process full caps + the
        // ShellCore authid for the duration, then restore at the end.
        static const uint8_t caps_all[16] = {
            0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
            0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
        };
        // SceShellCore's own authinfo attrs — has the bit-30 debug authority.
        // Lend SceShellUI the same attrs (not just caps/authid) so the daemon's
        // authinfo check sees the privileged bit.
        static const uint8_t attrs_shellcore[32] = {
            0x00,0x00,0x00,0x80,0x00,0x40,0x00,0x40,0x00,0x00,0x00,0x00,
            0x00,0x00,0x00,0x80,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x08,
            0x00,0x40,0xff,0xff,0x00,0x00,0x00,0xf0
        };
        uint64_t old_sh_authid = 0;
        uint8_t old_sh_caps[16], old_sh_attrs[32];
        int sh_cred_saved = 0;
        if (pid > 0) {
            old_sh_authid = kernel_get_ucred_authid(pid);
            if (kernel_get_ucred_caps(pid, old_sh_caps) == 0 &&
                kernel_get_ucred_attrs(pid, old_sh_attrs) == 0) {
                kernel_set_ucred_caps(pid, caps_all);
                kernel_set_ucred_attrs(pid, attrs_shellcore);
                kernel_set_ucred_authid(pid, 0x4800000000010003ULL);
                sh_cred_saved = 1;
            }
        }
        rpc_sess_t s;
        memset(&s, 0, sizeof(s));
        if (f_tcc > 0 && f_unl > 0 && rpc_attach(&s, pid, f_tcc) == 0) {
            int32_t tctx = -1, thnd = -1;
            intptr_t tbl = 0;
            rpc_read(pid, (f_tcc - 0x150) + 0x18080, &tbl, 8);
            for (intptr_t off = 0x158; tbl && off <= 0x250; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { tctx = cid; break; }
            }
            for (intptr_t off = 0x38; tbl && off <= 0x130; off += 8) {
                intptr_t node = 0;
                rpc_read(pid, tbl + off, &node, 8);
                if (!node) continue;
                uint8_t active = 0; int32_t cid = 0;
                rpc_read(pid, node + 0x14, &active, 1);
                rpc_read(pid, node + 0x08, &cid, 4);
                if (active && cid > 0) { thnd = cid; break; }
            }
            int minted = 0;
            int32_t fuid = 0;
            if (tctx <= 0 && f_fgu > 0 && !s.dead) {
                rpc_call(&s, f_fgu, s.scratch + 0x30, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x30, &fuid, 4);
            }
            long rreg = -999, rcc = -999;
            if (tctx <= 0 && fuid != 0 && !s.dead) {
                // SystemCreateContext(out, uid, params*, 0) — disasm shows
                // a3 must be non-NULL and a4 must be zero. params carries the
                // title binding — try the NpTitleId string first.
                char tp[64];
                memset(tp, 0, sizeof(tp));
                memcpy(tp, "PPSA01325_00", 12);
                rpc_write(pid, s.scratch + 0x100, tp, sizeof(tp));
                rcc = rpc_call(&s, f_tcc, s.scratch + 0x20, fuid,
                               s.scratch + 0x100, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x20, &tctx, 4);
                minted = 2;
            }
            if (tctx > 0 && thnd <= 0 && f_tch > 0 && !s.dead) {
                rpc_call(&s, f_tch, s.scratch + 0x28, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x28, &thnd, 4);
                if (minted == 0) minted = thnd > 0;
            }
            if (minted == 2 && tctx > 0 && thnd > 0 && f_reg > 0 && !s.dead)
                rreg = rpc_call(&s, f_reg, tctx, thnd, 0, 0, 0, 0);
            o += snprintf(rr + o, sizeof(rr) - o,
                          " tbl=%lx fuid=%x cc=%lx ctx=%d hnd=%d reg=%lx",
                          (long)tbl, fuid, rcc, tctx, thnd, rreg);
            intptr_t f_nst2 = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemNetSyncTitles") : 0;
            intptr_t f_cns2 = t2h ? krpc_resolve_by_name(pid, t2h, "sceNpTrophy2SystemCheckNetSyncTitles") : 0;
            if (tctx > 0 && thnd > 0 && !s.dead) {
                int32_t prm[16];
                memset(prm, 0, sizeof(prm));
                prm[0] = 2;
                prm[1] = tid;
                rpc_write(pid, s.scratch + 0x80, prm, sizeof(prm));
                long ru = rpc_call(&s, f_op, tctx, thnd,
                                   s.scratch + 0x80, 0, 0, 0);
                o += snprintf(rr + o, sizeof(rr) - o, " %s=%lx",
                              want_lock ? "lock" : "unlock", ru);
                if (f_cns2 > 0 && !s.dead) {
                    long rc2 = rpc_call(&s, f_cns2, tctx, thnd,
                                        s.scratch + 0x100, s.scratch + 0x140,
                                        0, 0);
                    uint32_t ov[4] = {0};
                    rpc_read(pid, s.scratch + 0x140, ov, 16);
                    o += snprintf(rr + o, sizeof(rr) - o,
                                  " cns=%lx[%x,%x]", rc2, ov[0], ov[1]);
                }
                if (f_nst2 > 0 && !s.dead) {
                    long rc3 = rpc_call(&s, f_nst2, tctx, thnd,
                                        s.scratch + 0x180, s.scratch + 0x1c0,
                                        0, 0);
                    uint32_t ov[4] = {0};
                    rpc_read(pid, s.scratch + 0x1c0, ov, 16);
                    o += snprintf(rr + o, sizeof(rr) - o,
                                  " nst=%lx[%x,%x]", rc3, ov[0], ov[1]);
                }
            }
            if (minted && f_tdh > 0 && thnd > 0 && !s.dead)
                rpc_call(&s, f_tdh, thnd, 0, 0, 0, 0, 0);
            (void)f_tdc;
            o += snprintf(rr + o, sizeof(rr) - o, " dead=%d", s.dead);
            rpc_detach(&s);
        } else {
            o += snprintf(rr + o, sizeof(rr) - o, " attach-fail");
        }
        if (sh_cred_saved) {
            kernel_set_ucred_caps(pid, old_sh_caps);
            kernel_set_ucred_attrs(pid, old_sh_attrs);
            kernel_set_ucred_authid(pid, old_sh_authid);
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "usync:<tid>" — drive the UDS internal net-sync path in SceShellUI:
    // IntCreateContext(out, uid, "<TID>_00", 0) → IntCreateHandle →
    // IntCheckNetSyncTitles / IntNetSyncTitles — the daemon-side pipeline
    // that drains the events journal and evaluates trophy stats.
    if (!strncmp(p, "usync:", 6)) {
        const char *tid = p + 6;
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        pid_t pid = proc_find_name("SceShellUI");
        char rr[1024];
        int o = snprintf(rr, sizeof(rr), "pid=%d", (int)pid);
        uint32_t uh = 0;
        if (pid > 0)
            krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        intptr_t f_icc = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemIntCreateContext") : 0;
        intptr_t f_ich = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemIntCreateHandle") : 0;
        intptr_t f_cns = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemIntCheckNetSyncTitles") : 0;
        intptr_t f_nst = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemIntNetSyncTitles") : 0;
        intptr_t f_fgu = 0;
        {
            uint32_t ush = 0;
            krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush);
            if (ush) f_fgu = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        }
        o += snprintf(rr + o, sizeof(rr) - o, " uh=%x icc=%lx nst=%lx fgu=%lx",
                      uh, (long)f_icc, (long)f_nst, (long)f_fgu);
        rpc_sess_t s;
        memset(&s, 0, sizeof(s));
        if (f_icc > 0 && rpc_attach(&s, pid, f_icc) == 0) {
            int32_t fuid = 0;
            if (f_fgu > 0) {
                rpc_call(&s, f_fgu, s.scratch + 0x30, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x30, &fuid, 4);
            }
            char tp[32]; memset(tp, 0, sizeof(tp));
            snprintf(tp, sizeof(tp), "%.9s_00", tid);
            rpc_write(pid, s.scratch + 0x100, tp, sizeof(tp));
            int32_t uctx = -1, uhnd = -1;
            long rcc = rpc_call(&s, f_icc, s.scratch + 0x20, fuid,
                                s.scratch + 0x100, 0, 0, 0);
            rpc_read(pid, s.scratch + 0x20, &uctx, 4);
            long rch = -999;
            if (uctx > 0 && f_ich > 0 && !s.dead) {
                rch = rpc_call(&s, f_ich, s.scratch + 0x28, uctx, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 0x28, &uhnd, 4);
            }
            o += snprintf(rr + o, sizeof(rr) - o,
                          " fuid=%x tp='%s' cc=%lx ctx=%d ch=%lx hnd=%d",
                          fuid, tp, rcc, uctx, rch, uhnd);
            if (uctx > 0 && f_cns > 0 && !s.dead) {
                long rc1 = rpc_call(&s, f_cns, uctx, uhnd > 0 ? uhnd : 0,
                                    0, s.scratch + 0x600, 0, 0);
                uint32_t outv[4] = {0};
                rpc_read(pid, s.scratch + 0x600, outv, 16);
                o += snprintf(rr + o, sizeof(rr) - o,
                              " cns=%lx out=%x,%x", rc1, outv[0], outv[1]);
            }
            if (uctx > 0 && f_nst > 0 && !s.dead) {
                long rc2 = rpc_call(&s, f_nst, uctx, uhnd > 0 ? uhnd : 0,
                                    0, s.scratch + 0x640, 0, 0);
                uint32_t outv[4] = {0};
                rpc_read(pid, s.scratch + 0x640, outv, 16);
                o += snprintf(rr + o, sizeof(rr) - o,
                              " nst=%lx out=%x,%x", rc2, outv[0], outv[1]);
            }
            o += snprintf(rr + o, sizeof(rr) - o, " dead=%d", s.dead);
            rpc_detach(&s);
        } else {
            o += snprintf(rr + o, sizeof(rr) - o, " attach-fail");
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "npdat" — inspect the game's NpAsmClient cache (B2 diagnostic):
    // call sceNpAsmClientGetNpTitleId(titleId, secret) directly; then locate
    // the singleton through the function's [rip+X] global load and dump the
    // cache flags (+0xa4/+0xa5/+0xa6) and subsystem_state (+0xbc).
    if (!strncmp(p, "npdat", 5)) {
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t nmh = 0;
        krpc_dynlib_handle(pid, "libSceNpManager.sprx", &nmh);
        intptr_t f_get = nmh ? (intptr_t)krpc_dlsym_checked(pid, nmh, "sceNpAsmClientGetNpTitleId") : 0;
        char rr[2048];
        int o = snprintf(rr, sizeof(rr), "pid=%d nmh=%x get=%lx",
                         (int)pid, nmh, (long)f_get);
        rpc_sess_t s;
        memset(&s, 0, sizeof(s));
        if (f_get > 0 && rpc_attach(&s, pid, f_get) == 0) {
            long rc = rpc_call(&s, f_get, s.scratch + 0x400, s.scratch + 0x500, 0, 0, 0, 0);
            char tid16[17]; memset(tid16, 0, sizeof(tid16));
            rpc_read(pid, s.scratch + 0x400, tid16, 16);
            uint8_t sec4[4] = {0};
            rpc_read(pid, s.scratch + 0x500, sec4, 4);
            o += snprintf(rr + o, sizeof(rr) - o,
                          " call=%lx title='%s' sec4=%02x%02x%02x%02x",
                          rc, tid16, sec4[0], sec4[1], sec4[2], sec4[3]);
            // find singleton: scan function prologue for mov reg,[rip+disp]
            uint8_t code[0x400];
            memset(code, 0, sizeof(code));
            rpc_read(pid, f_get, code, sizeof(code));
            intptr_t single_ptr_addr = 0;
            for (int i = 0; i < 0x3f0; i++) {
                if (code[i] == 0x48 && (code[i+1] & 0xc7) == 0x05 &&
                    (code[i+1] == 0x05 || code[i+1] == 0x0d ||
                     code[i+1] == 0x15 || code[i+1] == 0x1d ||
                     code[i+1] == 0x25 || code[i+1] == 0x2d ||
                     code[i+1] == 0x35 || code[i+1] == 0x3d)) {
                    int32_t disp = *(int32_t *)(code + i + 3);
                    intptr_t cand_addr = f_get + i + 7 + disp;
                    intptr_t val = 0;
                    rpc_read(pid, cand_addr, &val, 8);
                    if (val > 0x10000) { single_ptr_addr = cand_addr;
                        o += snprintf(rr + o, sizeof(rr) - o,
                                      " glob[%lx]=%lx", (long)cand_addr, (long)val);
                        break; }
                }
            }
            if (single_ptr_addr) {
                intptr_t st = 0;
                rpc_read(pid, single_ptr_addr, &st, 8);
                if (st) {
                    uint8_t fl[8]; uint32_t bc = 0;
                    rpc_read(pid, st + 0xa4, fl, 4);
                    rpc_read(pid, st + 0xbc, &bc, 4);
                    char t2[17]; memset(t2, 0, sizeof(t2));
                    rpc_read(pid, st + 0x14, t2, 16);
                    o += snprintf(rr + o, sizeof(rr) - o,
                                  " st=%lx a4=%u a5=%u a6=%u bc=%x title2='%s'",
                                  (long)st, fl[0], fl[1], fl[2], bc, t2);
                }
            }
            o += snprintf(rr + o, sizeof(rr) - o, " dead=%d", s.dead);
            rpc_detach(&s);
        } else {
            o += snprintf(rr + o, sizeof(rr) - o, " attach-fail");
        }
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "udsb:<id>" — borrow the GAME's own registered UDS ctx/hnd pair from the
    // libSceNpUniversalDataSystem singleton tables (ctx array at singleton+0x20
    // slots 1..40 → +0x28..+0x160; hnd array at +0x180 → +0x188..+0x2c0;
    // node+0x08=id, +0x14=active) and post _UnlockTrophy through it. Events
    // posted under the game's own session may reach the extraction pass that
    // runs on the game's real activity (checkpoint saves).
    if (!strncmp(p, "udsb:", 5)) {
        int tid = atoi(p + 5);
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t uh = 0;
        krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        intptr_t f_cev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateEvent") : 0;
        intptr_t f_si3  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt32") : 0;
        intptr_t f_post = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent") : 0;
        intptr_t f_dev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyEvent") : 0;
        intptr_t f_chnd = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateHandle") : 0;
        intptr_t f_reg  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemRegisterContext") : 0;
        intptr_t f_chk = 0;
        {
            const char *npmods[] = { "libSceNpManager.sprx", "libSceNpUtility.sprx",
                                     "libSceNp.sprx", NULL };
            for (int i = 0; npmods[i] && !f_chk; i++) {
                uint32_t nh = 0;
                if (krpc_dynlib_handle(pid, npmods[i], &nh) == 0 && nh)
                    f_chk = (intptr_t)krpc_dlsym_checked(pid, nh, "sceNpCheckCallback");
            }
        }
        // PostEvent resolved = uds_base + 0x9c90; singleton ptr at base+0x24088
        intptr_t ubase = f_post ? (f_post - 0x9c90) : 0;
        char rr[3000]; int o = snprintf(rr, sizeof(rr), "pid=%d uh=%x ubase=%lx", (int)pid, uh, (long)ubase);
        if (!uh || !f_cev || !f_si3 || !f_post || !ubase) {
            kernel_set_ucred_authid(me, oa); send_error(session->sock, rr); return;
        }
        intptr_t singleton = 0;
        rpc_read(pid, ubase + 0x24088, &singleton, 8);
        o += snprintf(rr + o, sizeof(rr) - o, " single=%lx", (long)singleton);
        rpc_sess_t s;
        if (rpc_attach(&s, pid, f_cev) != 0 || s.dead) {
            kernel_set_ucred_authid(me, oa);
            o += snprintf(rr + o, sizeof(rr) - o, " attachfail %s", g_scp_dbg);
            send_error(session->sock, rr); return;
        }
        // scan ctx slots singleton+0x28..+0x160, hnd slots singleton+0x188..+0x2c0
        int32_t ctxs[40], hnds[40]; int nc = 0, nh = 0;
        char rr2[1200]; int o2 = 0;
        for (intptr_t sl = singleton + 0x28; sl <= singleton + 0x160 && nc < 40; sl += 8) {
            intptr_t node = 0; rpc_read(pid, sl, &node, 8);
            if (!node) continue;
            int32_t cid = 0; uint8_t act = 0;
            rpc_read(pid, node + 8, &cid, 4); rpc_read(pid, node + 0x14, &act, 1);
            if (cid > 0 && act) {
                ctxs[nc++] = cid;
                // dump the whole ctx node — the bound handle id (0x2xxxx range)
                // should live inside the node or an adjacent registration rec
                if (o2 < (int)sizeof(rr2) - 80) {
                    uint8_t nd[80];
                    for (int k = 0; k < 80; k += 8)
                        rpc_read(pid, node + k, nd + k, 8);
                    o2 += snprintf(rr2 + o2, sizeof(rr2) - o2, " n@%lx:", (long)node);
                    for (int k = 0; k < 80; k++)
                        o2 += snprintf(rr2 + o2, sizeof(rr2) - o2, "%02x", nd[k]);
                }
            }
        }
        // widened hnd scan: sweep the whole first 0x800 of the singleton for
        // nodes whose id sits in the handle range (0x20000..0x3ffff)
        for (intptr_t sl = singleton + 0x8; sl <= singleton + 0x800 && nh < 40; sl += 8) {
            intptr_t node = 0; rpc_read(pid, sl, &node, 8);
            if (!node || (node & 0xf) != 0 || node < 0x100000 || node > 0x800000000000) continue;
            int32_t cid = 0; uint8_t act = 0;
            rpc_read(pid, node + 8, &cid, 4); rpc_read(pid, node + 0x14, &act, 1);
            if (cid >= 0x20000 && cid < 0x40000 && act) {
                int dup = 0;
                for (int i = 0; i < nh; i++) if (hnds[i] == cid) dup = 1;
                if (!dup) {
                    hnds[nh++] = cid;
                    if (o2 < (int)sizeof(rr2) - 90) {
                        o2 += snprintf(rr2 + o2, sizeof(rr2) - o2, " h@%lx(sl+%lx)", (long)node, (long)(sl - singleton));
                    }
                }
            }
        }
        o += snprintf(rr + o, sizeof(rr) - o, " nctx=%d[", nc);
        for (int i = 0; i < nc && o < 2700; i++) o += snprintf(rr + o, sizeof(rr) - o, "%d,", ctxs[i]);
        o += snprintf(rr + o, sizeof(rr) - o, "]%s nhnd=%d[", rr2, nh);
        for (int i = 0; i < nh && o < 2750; i++) o += snprintf(rr + o, sizeof(rr) - o, "%d,", hnds[i]);
        o += snprintf(rr + o, sizeof(rr) - o, "]");
        if (nc <= 0) {
            rpc_detach(&s); kernel_set_ucred_authid(me, oa);
            send_response(session->sock, RESP_DATA, rr, (uint32_t)o); return;
        }
        // No live game handle in the table — mint a fresh handle and BIND it
        // to the game's ctx via RegisterContext: the daemon only extracts
        // posts that arrive on the ctx's registered handle.
        if (nh <= 0 && f_chnd > 0) {
            int32_t fh = 0;
            rpc_call(&s, f_chnd, s.scratch + 0x8, 0, 0, 0, 0, 0);
            rpc_read(pid, s.scratch + 0x8, &fh, 4);
            if (fh > 0) {
                long rb = f_reg > 0
                    ? rpc_call(&s, f_reg, ctxs[0], fh, 0, 0, 0, 0) : -1;
                hnds[nh++] = fh;
                o += snprintf(rr + o, sizeof(rr) - o,
                              " fresh-hnd=%d,bind=%lx", fh, rb);
            }
        }
        if (nh <= 0) {
            rpc_detach(&s); kernel_set_ucred_authid(me, oa);
            send_response(session->sock, RESP_DATA, rr, (uint32_t)o); return;
        }
        intptr_t sn = s.scratch + 0x100, st = s.scratch + 0x120;
        rpc_write(pid, sn, "_UnlockTrophy", 14);
        rpc_write(pid, st, "_trophy_id", 11);
        uint64_t ev = 0;
        rpc_call(&s, f_cev, sn, 0, s.scratch + 0x10, s.scratch + 0x60, 0, 0);
        rpc_read(pid, s.scratch + 0x10, &ev, 8);
        uint64_t pobj = 0;
        rpc_read(pid, s.scratch + 0x60, &pobj, 8);
        if (!pobj) pobj = ev;
        long r_s = ev ? rpc_call(&s, f_si3, (long)pobj, st, tid, 0, 0, 0) : -1;
        // post under EVERY active ctx/hnd pair — the game's registered pair is
        // in there; one of them is bound to NPWR33521_00 daemon-side
        o += snprintf(rr + o, sizeof(rr) - o, " ev=%lx s=%lx", (long)ev, r_s);
        for (int i = 0; i < nc && !s.dead; i++) {
            for (int j = 0; j < nh && !s.dead; j++) {
                long rp = rpc_call(&s, f_post, ctxs[i], hnds[j], (long)ev, 1, 0, 0);
                o += snprintf(rr + o, sizeof(rr) - o, " p[%d,%d]=%lx", ctxs[i], hnds[j], rp);
            }
        }
        if (f_chk > 0)
            for (int i = 0; i < 8 && !s.dead; i++) {
                long rc8 = rpc_call(&s, f_chk, 0,0,0,0,0,0);
                if (i == 0 || i == 7)
                    o += snprintf(rr + o, sizeof(rr) - o, " chk%d=%lx", i, rc8);
                if (rc8 < 0) break;
                usleep(50000);
            }
        if (ev && f_dev && !s.dead) rpc_call(&s, f_dev, (long)ev, 0,0,0,0,0);
        // "udsb:<id>:a" — also post a synthetic activityEnd through the game ctx
        // to mimic the checkpoint-time event batch that kicks extraction.
        if (strstr(p, ":a") && !s.dead) {
            intptr_t f_ss = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetString") : 0;
            intptr_t s_ev   = s.scratch + 0x140;  // "activityEnd"
            intptr_t s_zone = s.scratch + 0x160;  // "zoneId"
            intptr_t s_act  = s.scratch + 0x180;  // "activityId"
            intptr_t s_out  = s.scratch + 0x1a0;  // "outcome"
            intptr_t s_scr  = s.scratch + 0x1c0;  // "score"
            intptr_t s_dif  = s.scratch + 0x1e0;  // "difficultySetting"
            intptr_t v_zone = s.scratch + 0x200;  // "ThePrison"
            intptr_t v_act  = s.scratch + 0x220;  // "ThePrison"
            intptr_t v_out  = s.scratch + 0x240;  // "completed"
            rpc_write(pid, s_ev,   "activityEnd", 12);
            rpc_write(pid, s_zone, "zoneId", 7);
            rpc_write(pid, s_act,  "activityId", 11);
            rpc_write(pid, s_out,  "outcome", 8);
            rpc_write(pid, s_scr,  "score", 6);
            rpc_write(pid, s_dif,  "difficultySetting", 18);
            rpc_write(pid, v_zone, "ThePrison", 10);
            rpc_write(pid, v_act,  "ThePrison", 10);
            rpc_write(pid, v_out,  "completed", 10);
            uint64_t aev = 0;
            long r_ce = rpc_call(&s, f_cev, s_ev, 0, s.scratch + 0x18, s.scratch + 0x60, 0, 0);
            rpc_read(pid, s.scratch + 0x18, &aev, 8);
            uint64_t apobj = 0;
            rpc_read(pid, s.scratch + 0x60, &apobj, 8);
            if (!apobj) apobj = aev;
            o += snprintf(rr + o, sizeof(rr) - o, " aev_ce=%lx aev=%lx", r_ce, (long)aev);
            if (aev && f_ss > 0) {
                o += snprintf(rr + o, sizeof(rr) - o, " ssz=%lx ssa=%lx sso=%lx",
                    rpc_call(&s, f_ss, (long)apobj, s_zone, v_zone, 0, 0, 0),
                    rpc_call(&s, f_ss, (long)apobj, s_act,  v_act,  0, 0, 0),
                    rpc_call(&s, f_ss, (long)apobj, s_out,  v_out,  0, 0, 0));
                o += snprintf(rr + o, sizeof(rr) - o, " sisc=%lx sidif=%lx",
                    rpc_call(&s, f_si3, (long)apobj, s_scr, 0, 0, 0, 0),
                    rpc_call(&s, f_si3, (long)apobj, s_dif, 0, 0, 0, 0));
            }
            if (aev)
                o += snprintf(rr + o, sizeof(rr) - o, " apost=%lx",
                    rpc_call(&s, f_post, ctxs[0], hnds[0], (long)aev, 0, 0, 0));
            if (aev && f_dev) rpc_call(&s, f_dev, (long)aev, 0,0,0,0,0);
        }
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "udst:<id>[:g][:s]" — post the trophy's REAL extraction event (resolved
    // from the game's stats_extraction.json — e.g. Onimusha's custom
    // "UnlockTrophy" with $.trophyId == "<n>") WITHOUT the file fallback, so
    // we can tell whether daemon-side extraction actually awards the trophy.
    //   :g — borrow the game's own registered ctx from the UDS singleton and
    //        bind a fresh handle to it (posts under the game's session)
    //   :s — set the property as STRING instead of int32 (type-mismatch test)
    if (!strncmp(p, "udst:", 5)) {
        int want_id = atoi(p + 5);
        int borrow = strstr(p, ":g") != NULL;
        int as_str = strstr(p, ":s") != NULL;
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        char cand[256]; uint32_t th = 0;
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running"); return;
        }
        uint32_t uh = 0;
        krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        intptr_t f_cev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateEvent") : 0;
        intptr_t f_si3  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt32") : 0;
        intptr_t f_si64 = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt64") : 0;
        intptr_t f_ss   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetString") : 0;
        intptr_t f_post = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent") : 0;
        intptr_t f_dev  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyEvent") : 0;
        intptr_t f_chnd = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateHandle") : 0;
        intptr_t f_cctx = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateContext") : 0;
        intptr_t f_reg  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemRegisterContext") : 0;
        intptr_t f_dh   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyHandle") : 0;
        intptr_t f_dc   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyContext") : 0;
        char rr[3000];
        int o = snprintf(rr, sizeof(rr), "pid=%d uh=%x cctx=%lx chnd=%lx reg=%lx cev=%lx si3=%lx si64=%lx ss=%lx post=%lx",
                         (int)pid, uh, (long)f_cctx, (long)f_chnd, (long)f_reg,
                         (long)f_cev, (long)f_si3, (long)f_si64,
                         (long)f_ss, (long)f_post);
        if (!uh || !f_cev || !f_post || !f_chnd) {
            kernel_set_ucred_authid(me, oa); send_error(session->sock, rr); return;
        }
        // resolve the plan entry for want_id (statid → event/prop/cond value)
        trop_ent_t ent; memset(&ent, 0, sizeof(ent));
        ent.id = want_id; ent.prog = -1; ent.target = 1; ent.statid = -1;
        ent.gid = 0; ent.evkind = -1; ent.evval = -1;
        trop_ent_t *plan = (trop_ent_t *)malloc(256 * sizeof(trop_ent_t));
        if (plan) {
            uint8_t *cf = NULL; size_t cfs = 0; char cd[128] = "";
            if (running_game_tropconf(pid, &cf, &cfs, cd, sizeof(cd)) == 0) {
                int np = tropconf_parse(cf, cfs, plan, 256);
                for (int i = 0; i < np; i++)
                    if (plan[i].id == want_id) { ent = plan[i]; break; }
            }
            if (cf) free(cf);
            free(plan);
        }
        uint8_t *xj = NULL, *ej = NULL; size_t xn = 0, ejn = 0;
        running_game_uds_member(pid, "stats_extraction.json", &xj, &xn);
        running_game_uds_member(pid, "events_definition.json", &ej, &ejn);
        if (ent.statid >= 0 && xj &&
            udsrule_for_stat(xj, xn, ent.statid, &ent) && ej && ent.evprop[0])
            ent.type1 = udsprop_type(ej, ejn, ent.evname, ent.evprop);
        if (xj) free(xj); if (ej) free(ej);
        o += snprintf(rr + o, sizeof(rr) - o,
                      " ent{id=%d statid=%d ev='%s' prop='%s' val=%d type=%d}",
                      ent.id, ent.statid, ent.evname, ent.evprop,
                      ent.evval, ent.type1);
        rpc_sess_t s;
        if (rpc_attach(&s, pid, f_cev) != 0 || s.dead) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "attach fail"); return;
        }
        int32_t ctx = 0, hnd = 0;
        if (borrow) {
            intptr_t ubase = f_post - 0x9c90;   // same derivation as udsb
            intptr_t singleton = 0;
            rpc_read(pid, ubase + 0x24088, &singleton, 8);
            o += snprintf(rr + o, sizeof(rr) - o, " single=%lx", (long)singleton);
            for (intptr_t sl = singleton + 0x28;
                 sl <= singleton + 0x160; sl += 8) {
                intptr_t node = 0;
                rpc_read(pid, sl, &node, 8);
                if (!node) continue;
                int32_t cid = 0; uint8_t act = 0;
                rpc_read(pid, node + 8, &cid, 4);
                rpc_read(pid, node + 0x14, &act, 1);
                if (cid > 0 && act) { ctx = cid; break; }
            }
            if (ctx > 0 && !s.dead) {
                rpc_call(&s, f_chnd, s.scratch + 8, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 8, &hnd, 4);
                if (hnd > 0 && f_reg > 0 && !s.dead)
                    rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0);
            }
        } else {
            uint32_t uid = 0, ush = 0;
            if (krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) == 0 && ush) {
                intptr_t f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
                if (f_fg && !s.dead) {
                    rpc_call(&s, f_fg, s.scratch + 0x40, 0, 0, 0, 0, 0);
                    rpc_read(pid, s.scratch + 0x40, &uid, 4);
                }
            }
            if (!uid) {
                DIR *home = opendir("/user/home");
                if (home) {
                    struct dirent *he;
                    while ((he = readdir(home))) {
                        if (he->d_name[0] == '.') continue;
                        uid = (uint32_t)strtoul(he->d_name, NULL, 16);
                        if (uid) break;
                    }
                    closedir(home);
                }
            }
            intptr_t f_ini = uh ? (intptr_t)krpc_dlsym_checked(
                pid, uh, "sceNpUniversalDataSystemInitialize") : 0;
            if (f_ini && !s.dead) {
                uint64_t ip[2] = { 16, 128u * 1024 };
                rpc_write(pid, s.scratch + 0x40, ip, sizeof(ip));
                rpc_call(&s, f_ini, s.scratch + 0x40, 0, 0, 0, 0, 0);
            }
            if (f_cctx && !s.dead) {
                rpc_call(&s, f_cctx, s.scratch, uid, 0, 0, 0, 0);
                rpc_read(pid, s.scratch, &ctx, 4);
            }
            if (!s.dead) {
                rpc_call(&s, f_chnd, s.scratch + 8, 0, 0, 0, 0, 0);
                rpc_read(pid, s.scratch + 8, &hnd, 4);
            }
            if (ctx > 0 && hnd > 0 && f_reg && !s.dead)
                rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0);
        }
        o += snprintf(rr + o, sizeof(rr) - o, " ctx=%d hnd=%d", ctx, hnd);
        if (ctx <= 0 || hnd <= 0 || s.dead) {
            rpc_detach(&s); kernel_set_ucred_authid(me, oa);
            send_error(session->sock, rr); return;
        }
        intptr_t s_ev = s.scratch + 0x100;
        intptr_t s_pp = s.scratch + 0x180;
        intptr_t s_vv = s.scratch + 0x1c0;
        const char *evn = ent.evname[0] ? ent.evname : "_UnlockTrophy";
        const char *evp = ent.evprop[0] ? ent.evprop : "_trophy_id";
        rpc_write(pid, s_ev, evn, strlen(evn) + 1);
        rpc_write(pid, s_pp, evp, strlen(evp) + 1);
        uint64_t ev = 0, pobj = 0;
        rpc_call(&s, f_cev, s_ev, 0, s.scratch + 0x10, s.scratch + 0x60, 0, 0);
        rpc_read(pid, s.scratch + 0x10, &ev, 8);
        rpc_read(pid, s.scratch + 0x60, &pobj, 8);
        if (!pobj) pobj = ev;
        o += snprintf(rr + o, sizeof(rr) - o, " ev=%lx pobj=%lx",
                      (long)ev, (long)pobj);
        long r_set = -1;
        if (ev && !s.dead) {
            long pv = ent.evval >= 0 ? ent.evval
                                    : (ent.target > 0 ? ent.target : want_id);
            if (as_str && f_ss > 0) {
                char vs[16];
                snprintf(vs, sizeof(vs), "%03d", (int)pv);
                rpc_write(pid, s_vv, vs, strlen(vs) + 1);
                r_set = rpc_call(&s, f_ss, (long)pobj, s_pp, s_vv, 0, 0, 0);
            } else {
                intptr_t fset = (ent.type1 == 1 || ent.type1 == 3) && f_si64 > 0
                              ? f_si64 : f_si3;
                r_set = rpc_call(&s, fset, (long)pobj, s_pp, pv, 0, 0, 0);
            }
        }
        long rp = (ev && !s.dead)
            ? rpc_call(&s, f_post, ctx, hnd, (long)ev, 1, 0, 0) : -1;
        if (!s.dead) usleep(50000);
        if (ev && f_dev > 0 && !s.dead)
            rpc_call(&s, f_dev, (long)ev, 0, 0, 0, 0, 0);
        if (hnd > 0 && f_dh > 0 && !s.dead)
            rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        // guard against a garbage ctx id (failed CreateContext leaves *out
        // untouched — DestroyContext on it kills the game thread)
        if (!borrow && ctx > 0 && ctx < 0x40000000 && f_dc > 0 && !s.dead)
            rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        o += snprintf(rr + o, sizeof(rr) - o,
                      " set=%lx post=%lx dead=%d", r_set, rp, s.dead);
        send_response(session->sock, RESP_DATA, rr, (uint32_t)o);
        return;
    }

    // "uds:<id|all>[:gid]" — post a real _UnlockTrophy UDS event from inside
    // the game process (the path games use: libSceNpUniversalDataSystem
    // CreateContext/CreateHandle/RegisterContext → CreateEvent("_UnlockTrophy")
    // → EventPropertyObjectSetInt3(_trophy_id) → PostEvent). Same technique as
    // the trophy-unlocker-uds daemon but using our own rpc_call bridge.
    if (!strncmp(p, "uds:", 4)) {
        const char *a = p + 4;
        int id_first = 0, id_last = 0, gid = 0;
        if (!strncmp(a, "all", 3)) { id_last = 49; }
        else {
            id_first = id_last = atoi(a);
            const char *c = strchr(a, ':');
            if (c) gid = atoi(c + 1);
            if (id_first < 0 || id_first > 255) {
                send_error(session->sock, "bad id"); return;
            }
        }
        pid_t me = getpid();
        uint64_t oa = kernel_get_ucred_authid(me);
        kernel_set_ucred_authid(me, 0x4800000000010003ULL);
        uint32_t th = 0;
        char cand[256];
        pid_t pid = trp_find_trophy_proc(&th, cand, sizeof(cand));
        if (pid <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, "no trophy game running");
            return;
        }
        uint32_t uh = 0;
        krpc_dynlib_handle(pid, "libSceNpUniversalDataSystem.sprx", &uh);
        intptr_t f_init  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemInitialize") : 0;
        intptr_t f_cctx  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateContext") : 0;
        intptr_t f_chnd  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateHandle") : 0;
        intptr_t f_reg   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemRegisterContext") : 0;
        intptr_t f_cev   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemCreateEvent") : 0;
        intptr_t f_seti3 = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt32") : 0;
        if (f_seti3 <= 0 && uh)
            f_seti3 = krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventPropertyObjectSetInt64");
        intptr_t f_post  = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemPostEvent") : 0;
        intptr_t f_dev   = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyEvent") : 0;
        intptr_t f_tostr = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemEventToString") : 0;
        intptr_t f_dh    = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyHandle") : 0;
        intptr_t f_dc    = uh ? krpc_resolve_by_name(pid, uh, "sceNpUniversalDataSystemDestroyContext") : 0;
        char r2[3000];
        int o2 = snprintf(r2, sizeof(r2), "pid=%d UH=%u init=%lx cctx=%lx ch=%lx reg=%lx cev=%lx set3=%lx post=%lx%s",
                          (int)pid, uh, (long)f_init, (long)f_cctx, (long)f_chnd,
                          (long)f_reg, (long)f_cev, (long)f_seti3, (long)f_post, cand);
        if (!uh || f_cctx <= 0 || f_chnd <= 0 || f_cev <= 0 || f_seti3 <= 0 || f_post <= 0) {
            kernel_set_ucred_authid(me, oa);
            send_error(session->sock, r2);
            return;
        }
        // foreground user inside the game
        intptr_t f_fg = 0;
        uint32_t ush = 0;
        if (krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) == 0 && ush)
            f_fg = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        rpc_sess_t s;
        int arc = rpc_attach(&s, pid, f_cctx);
        if (arc != 0 || s.dead) {
            kernel_set_ucred_authid(me, oa);
            o2 += snprintf(r2 + o2, sizeof(r2) - o2, " attach=%d %s", arc, g_scp_dbg);
            send_error(session->sock, r2);
            return;
        }
        uint32_t uid = 0;
        if (f_fg && !s.dead) {
            rpc_call(&s, f_fg, s.scratch + 0x40, 0, 0, 0, 0, 0);
            rpc_read(pid, s.scratch + 0x40, &uid, 4);
        }
        if (!uid) {
            DIR *home = opendir("/user/home");
            if (home) {
                struct dirent *he;
                while ((he = readdir(home))) {
                    if (he->d_name[0] == '.') continue;
                    uid = (uint32_t)strtoul(he->d_name, NULL, 16);
                    if (uid) break;
                }
                closedir(home);
            }
        }
        // stage the event/property name strings in the remote scratch area
        int use_prog = 0, keep = 0, send_gid = 0, dump_ev = 0;
        long post_flags = 0;
        {
            if (strstr(a, ":p")) use_prog = 1;
            if (strstr(a, ":k")) keep = 1;
            if (strstr(a, ":t")) dump_ev = 1;
            const char *ff = strstr(a, ":f");
            if (ff && ff[2] >= '0' && ff[2] <= '9') post_flags = atol(ff + 2);
            const char *gc = strchr(a, ':');
            if (gc && gc[1] >= '0' && gc[1] <= '9')
                send_gid = 1;   // numeric :gid — send _trophy_group_id too
        }
        intptr_t str_unlock = s.scratch + 0x100;
        intptr_t str_tid    = s.scratch + 0x120;
        intptr_t str_gid    = s.scratch + 0x140;
        intptr_t str_prog   = s.scratch + 0x160;
        intptr_t str_tprog  = s.scratch + 0x180;
        rpc_write(pid, str_unlock, "_UnlockTrophy", 14);
        rpc_write(pid, str_tid, "_trophy_id", 11);
        rpc_write(pid, str_gid, "_trophy_group_id", 17);
        rpc_write(pid, str_prog, "_UpdateTrophyProgress", 22);
        rpc_write(pid, str_tprog, "_trophy_progress", 17);
        o2 += snprintf(r2 + o2, sizeof(r2) - o2, " uid=%08x", uid);

        int32_t ctx = 0, hnd = 0;
        long r_init = -999;
        if (f_init > 0 && !s.dead) {
            uint64_t ip[2] = { 16, 128u * 1024 };
            rpc_write(pid, s.scratch + 0x60, ip, sizeof(ip));
            r_init = rpc_call(&s, f_init, s.scratch + 0x60, 0, 0, 0, 0, 0);
        }
        long r_ctx = s.dead ? -1
            : rpc_call(&s, f_cctx, s.scratch, uid, 0, 0, 0, 0);
        if (!s.dead) rpc_read(pid, s.scratch, &ctx, 4);
        long r_h = s.dead ? -1
            : rpc_call(&s, f_chnd, s.scratch + 8, 0, 0, 0, 0, 0);
        if (!s.dead) rpc_read(pid, s.scratch + 8, &hnd, 4);
        long r_reg = (ctx > 0 && hnd > 0 && !s.dead)
            ? rpc_call(&s, f_reg, ctx, hnd, 0, 0, 0, 0) : -1;
        o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                       " init=%lx cctx=%lx(ctx=%d) ch=%lx(hnd=%d) reg=%lx",
                       r_init, r_ctx, ctx, r_h, hnd, r_reg);

        int ok = 0, fail = 0;
        if (ctx > 0 && hnd > 0 && !s.dead) {
            for (int id = id_first; id <= id_last; id++) {
                uint64_t ev = 0;
                long r_ev = rpc_call(&s, f_cev,
                                     use_prog ? str_prog : str_unlock, 0,
                                     s.scratch + 0x10, s.scratch + 0x60, 0, 0);
                rpc_read(pid, s.scratch + 0x10, &ev, 8);
                // CreateEvent arg4 = out-property-object — the event's
                // "properties" holder. SetInt32 must target THAT, not the
                // event, or the field lands at the messagepack root where the
                // extractor can't see it (it reads properties.$._trophy_id).
                uint64_t pobj = 0;
                rpc_read(pid, s.scratch + 0x60, &pobj, 8);
                if (!s.dead && !pobj) pobj = ev;
                if ((int32_t)r_ev < 0 || ev == 0 || s.dead) {
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                   " [id%d cev=%lx ev=%lx]", id, r_ev, ev);
                    fail++; if (s.dead) break; else continue;
                }
                long r_s1 = rpc_call(&s, f_seti3, (long)pobj, str_tid, id, 0, 0, 0);
                // uds.ucp schema: _UnlockTrophy has ONLY $._trophy_id —
                // _trophy_group_id is not in the schema; sending it may trip
                // strict validation. _UpdateTrophyProgress takes
                // _trophy_id + _trophy_progress. Gid only if explicit.
                long r_s2 = 0;
                if (use_prog)
                    r_s2 = rpc_call(&s, f_seti3, (long)pobj, str_tprog, 100, 0, 0, 0);
                else if (send_gid)
                    r_s2 = rpc_call(&s, f_seti3, (long)pobj, str_gid, gid, 0, 0, 0);
                // :t — serialize the event before posting so we can verify the
                // wire format the daemon will see.
                if (dump_ev && f_tostr > 0 && !s.dead) {
                    long tr = rpc_call(&s, f_tostr, (long)ev, s.scratch + 0x240,
                                       0x200, s.scratch + 0x38, 0, 0);
                    char ej[320]; memset(ej, 0, sizeof(ej));
                    rpc_read(pid, s.scratch + 0x240, ej, sizeof(ej) - 1);
                    int32_t wn = 0;
                    rpc_read(pid, s.scratch + 0x38, &wn, 4);
                    o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                                   " evjson(%lx,n=%d)=%.240s", tr, wn, ej);
                }
                long r_post = rpc_call(&s, f_post, ctx, hnd, (long)ev, post_flags, 0, 0);
                // Post is synchronous IPC; a short drain pause is enough.
                if (!s.dead) usleep(50000);
                if (f_dev > 0 && !s.dead && !keep)
                    rpc_call(&s, f_dev, (long)ev, 0, 0, 0, 0, 0);
                o2 += snprintf(r2 + o2, sizeof(r2) - o2,
                               " [id%d ev=%lx s1=%lx s2=%lx post=%lx]",
                               id, ev, r_s1, r_s2, r_post);
                if ((int32_t)r_post >= 0) ok++; else fail++;
                if (s.dead) break;
            }
        }
        if (hnd > 0 && f_dh > 0 && !s.dead && !keep) rpc_call(&s, f_dh, hnd, 0, 0, 0, 0, 0);
        if (ctx > 0 && f_dc > 0 && !s.dead && !keep) rpc_call(&s, f_dc, ctx, 0, 0, 0, 0, 0);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, oa);
        o2 += snprintf(r2 + o2, sizeof(r2) - o2, " ok=%d fail=%d dead=%d %s",
                       ok, fail, s.dead, g_scp_dbg);
        send_response(session->sock, RESP_DATA, r2, (uint32_t)o2);
        return;
    }

    int do_all = !strcmp(p, "all");
    int probe = !strncmp(p, "deep", 4);
    // "q" — query real unlock state via sceNpTrophy2GetTrophyUnlockState using
    // the game's own registered ctx/hnd (verification, no mutation).
    int query_mode = (p[0] == 'q');
    int first = 0, last = 0;
    if (query_mode) {
        if (p[1] == 0 || !strcmp(p, "qall")) { first = 0; last = 127; }
        else { first = last = atoi(p + 1); }
        if (first < 0 || first > 255) { send_error(session->sock, "Bad trophy id"); return; }
    }
    else if (do_all) { last = 127; }
    else if (probe) { first = last = atoi(p + 4); }
    else {
        first = last = atoi(p);
        if (first < 0 || first > 255) { send_error(session->sock, "Bad trophy id"); return; }
    }

    // Elevated ucred for PT_ATTACH on the game process (same as ShellCore path).
    pid_t me = getpid();
    uint64_t old_authid = kernel_get_ucred_authid(me);
    kernel_set_ucred_authid(me, 0x4800000000010003ULL);

    uint32_t tr2h = 0;
    char cand[256];
    pid_t pid = trp_find_trophy_proc(&tr2h, cand, sizeof(cand));
    if (pid <= 0) {
        kernel_set_ucred_authid(me, old_authid);
        char e[384];
        snprintf(e, sizeof(e), "No process with libSceNpTrophy2 loaded — launch the game first.%s", cand);
        send_error(session->sock, e);
        return;
    }

    intptr_t fn_create_ctx = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2CreateContext");
    intptr_t fn_create_h   = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2CreateHandle");
    intptr_t fn_register   = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2RegisterContext");
    intptr_t fn_destroy_h  = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2DestroyHandle");
    intptr_t fn_destroy_c  = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2DestroyContext");
    // Primary: the normal game-side unlock (daemon cmd 0x9004a — no debug
    // authority needed). SystemDebug* ops are gated by a ShellCore auth check
    // (authinfo bit 30) that retail processes lack → they return 0x80553908.
    intptr_t fn_unlock_n   = lock_mode ? 0
        : (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2UnlockTrophy");
    if (fn_unlock_n <= 0 && !lock_mode)
        fn_unlock_n = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophyUnlockTrophy");
    intptr_t fn_op         = (intptr_t)krpc_dlsym_checked(pid, tr2h, lock_mode
        ? "sceNpTrophy2SystemDebugLockTrophy" : "sceNpTrophy2SystemDebugUnlockTrophy");
    intptr_t fn_qstate     = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2GetTrophyInfo");
    if (fn_qstate <= 0)
        fn_qstate = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophy2GetTrophyUnlockState");
    if (fn_qstate <= 0)
        fn_qstate = (intptr_t)krpc_dlsym_checked(pid, tr2h, "sceNpTrophyGetTrophyUnlockState");

    snprintf(resp, sizeof(resp), "pid=%d cctx=%lx ch=%lx reg=%lx unl=%lx op=%lx qs=%lx%s",
             (int)pid, (long)fn_create_ctx, (long)fn_create_h,
             (long)fn_register, (long)fn_unlock_n, (long)fn_op, (long)fn_qstate, cand);

    if (query_mode && fn_qstate <= 0) {
        kernel_set_ucred_authid(me, old_authid);
        send_error(session->sock, resp);
        return;
    }
    if (!query_mode &&
        ((fn_op <= 0 && fn_unlock_n <= 0) || fn_create_ctx <= 0 || fn_create_h <= 0 || fn_register <= 0)) {
        kernel_set_ucred_authid(me, old_authid);
        send_error(session->sock, resp);   // syms missing — report which resolved
        return;
    }

    // UserService syms inside the game process (for the real user id).
    intptr_t fn_fg = 0, fn_login = 0, fn_init = 0;
    uint32_t ush = 0;
    if (krpc_dynlib_handle(pid, "libSceUserService.sprx", &ush) == 0 && ush) {
        fn_fg    = krpc_resolve_by_name(pid, ush, "sceUserServiceGetForegroundUser");
        fn_login = (intptr_t)krpc_dlsym_checked(pid, ush, "sceUserServiceGetLoginUserIdList");
        fn_init  = (intptr_t)krpc_dlsym_checked(pid, ush, "sceUserServiceGetInitialUser");
    }

    rpc_sess_t s;
    int arc = rpc_attach(&s, pid, fn_create_ctx);
    if (arc != 0 || s.dead) {
        kernel_set_ucred_authid(me, old_authid);
        snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp), " attach=%d", arc);
        send_error(session->sock, resp);
        return;
    }

    // user id: foreground → login list → initial → /user/home hex dir fallback
    uint32_t uid = 0;
    if (fn_fg && !s.dead) {
        rpc_call(&s, fn_fg, s.scratch + 0x40, 0, 0, 0, 0, 0);
        rpc_read(pid, s.scratch + 0x40, &uid, 4);
    }
    if (!uid && fn_login && !s.dead) {
        uint32_t uids[8] = {0};
        rpc_call(&s, fn_login, s.scratch + 0x40, 8, 0, 0, 0, 0);
        rpc_read(pid, s.scratch + 0x40, uids, sizeof(uids));
        for (int i = 0; i < 8 && !uid; i++) if (uids[i]) uid = uids[i];
    }
    if (!uid && fn_init && !s.dead) {
        rpc_call(&s, fn_init, s.scratch + 0x40, 0, 0, 0, 0, 0);
        rpc_read(pid, s.scratch + 0x40, &uid, 4);
    }
    if (!uid) {
        DIR *home = opendir("/user/home");
        if (home) {
            struct dirent *he;
            while ((he = readdir(home))) {
                if (he->d_name[0] == '.') continue;
                uid = (uint32_t)strtoul(he->d_name, NULL, 16);
                if (uid) break;
            }
            closedir(home);
        }
    }
    if (!uid) {
        rpc_detach(&s);
        kernel_set_ucred_authid(me, old_authid);
        send_error(session->sock, "Could not resolve user id");
        return;
    }

    // CreateContext(&ctx, uid, 0, 0) → CreateHandle(&h) → RegisterContext(ctx,h,0)
    int32_t ctx = 0, hnd = 0;
    int ctx_ours = 1;
    intptr_t tbl = 0;
    rpc_read(pid, (fn_create_ctx - 0x150) + 0x18080, &tbl, 8);
    if (query_mode) {
        // Borrow the game's own registered ctx — the only one daemon-bound.
        for (intptr_t o = 0x158; tbl && o <= 0x250; o += 8) {
            intptr_t node = 0;
            rpc_read(pid, tbl + o, &node, 8);
            if (!node) continue;
            uint8_t active = 0; int32_t cid = 0;
            rpc_read(pid, node + 0x14, &active, 1);
            rpc_read(pid, node + 0x08, &cid, 4);
            if (active && cid > 0) { ctx = cid; ctx_ours = 0; break; }
        }
    }
    long rc_ctx = (!ctx && !s.dead)
        ? rpc_call(&s, fn_create_ctx, s.scratch, uid, 0, 0, 0, 0) : -1;
    if (!ctx && !s.dead) rpc_read(pid, s.scratch, &ctx, 4);
    if (((uint32_t)rc_ctx == 0x80553910u) || (rc_ctx >= 0 && ctx <= 0)) {
        // Context for this commId already exists in the process — reuse the
        // client's cached one. Verified 13.60 libSceNpTrophy2 layout:
        // singleton ptr at lib_base+0x18080; ctx table at singleton+0x150
        // (32 node ptrs at +0x158..+0x250), hnd table at singleton+0x30
        // (32 node ptrs at +0x38..+0x130). node+0x08 = id, +0x14 = active.
        for (intptr_t o = 0x158; tbl && o <= 0x250; o += 8) {
            intptr_t node = 0;
            rpc_read(pid, tbl + o, &node, 8);
            if (!node) continue;
            uint8_t active = 0; int32_t cid = 0;
            rpc_read(pid, node + 0x14, &active, 1);
            rpc_read(pid, node + 0x08, &cid, 4);
            if (active && cid > 0) { ctx = cid; ctx_ours = 0; break; }
        }
    }
    // Also borrow the game's own registered handle from the +0x30 hnd table —
    // it is already bound to ctx daemon-side, no CreateHandle/Register needed.
    int32_t hnd_borrowed = 0;
    for (intptr_t o = 0x38; tbl && o <= 0x130; o += 8) {
        intptr_t node = 0;
        rpc_read(pid, tbl + o, &node, 8);
        if (!node) continue;
        uint8_t active = 0; int32_t cid = 0;
        rpc_read(pid, node + 0x14, &active, 1);
        rpc_read(pid, node + 0x08, &cid, 4);
        if (active && cid > 0) { hnd_borrowed = cid; break; }
    }
    long rc_h = -1, rc_reg = -1;
    int hnd_ours = 0;
    // PHU B6 flow: ALWAYS create our own fresh handle — re-registering the
    // game's already-bound hnd is a daemon-side no-op (no objects created),
    // which is why DebugUnlock's daemon lookup returned 0x80553909. A fresh
    // hnd forces RegisterContext to run the real bind.
    // Do NOT reuse the game's already-bound hnd: registering it is a
    // daemon-side no-op (no objects created) → DebugUnlock's daemon lookup
    // returns 0x80553909. Always mint + register our own fresh handle so the
    // daemon runs the real bind.
    if (ctx > 0 && hnd <= 0 && !s.dead) {
        rc_h = rpc_call(&s, fn_create_h, s.scratch + 4, 0, 0, 0, 0, 0);
        rpc_read(pid, s.scratch + 4, &hnd, 4);
    }
    if (hnd > 0 && hnd != hnd_borrowed) hnd_ours = 1;
    if (hnd > 0 && hnd_ours && !s.dead)
        rc_reg = rpc_call(&s, fn_register, ctx, hnd, 0, 0, 0, 0);

    // The SystemDebug* calls are gated daemon-side on the CALLER's authinfo
    // bit 30 (FUN_019f0660 in SceShellCore — reads get_authinfo()[12..15]).
    // Retail games lack it → 0x80553908. Lend the game full ucred caps +
    // ShellCore authid for the duration of the op, then restore.
    static const uint8_t caps_all[16] = {
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
    };
    uint64_t old_game_authid = 0;
    uint8_t  old_game_caps[16]; uint8_t old_game_attrs[32];
    int game_cred_saved = 0;
    if (!query_mode && ctx > 0 && hnd > 0 && !s.dead) {
        old_game_authid = kernel_get_ucred_authid(pid);
        if (kernel_get_ucred_caps(pid, old_game_caps) == 0 &&
            kernel_get_ucred_attrs(pid, old_game_attrs) == 0) {
            kernel_set_ucred_caps(pid, caps_all);
            kernel_set_ucred_authid(pid, 0x4800000000010003ULL);
            game_cred_saved = 1;
        }
    }

    // Diagnostic probe (safe set only — direct internal-lookup calls killed the
    // game thread; keep to the send-wrapper path used by the export itself).
    // 13.60 RE findings:
    //   - export sceNpTrophy2SystemDebugUnlockTrophy sends cmd 0x90018 which
    //     daemon-side maps to CheckRecoveryRequiredJob (NOT debug unlock!)
    //   - real DebugUnlockTrophyJob = cmd 0x90046, sent by internal wrapper
    //     lib+0x3680: phase1 0x90045 [hnd,ctx] then phase2 0x90046 spec(0x9c)
    //   - the export wrapping it (lib+0x3500) does hnd/ctx client lookups like
    //     fn_op but additionally validates node state flags.
    if (probe) {
        intptr_t lbase = fn_create_ctx - 0x150;
        uint8_t spec[0x9c];
        memset(spec, 0, sizeof(spec));
        spec[0] = 1;                          // type=1 (by trophy id)
        spec[4] = (uint8_t)first;             // trophy id
        rpc_write(pid, s.scratch + 0x40, spec, sizeof(spec));
        // probe6: register the EXISTING game pair (ctx/hnd resolved above).
        // Daemon "already claimed" check nop'd at 0x4df47356 — RegisterContext
        // now runs the real bind steps (insert hnd/ctx objects daemon-side).
        // Also force client node +0x30 flags so export local checks pass.
        intptr_t cnode = 0, hnode = 0;
        for (intptr_t o = 0x158; tbl && o <= 0x250; o += 8) {
            intptr_t n = 0; rpc_read(pid, tbl + o, &n, 8);
            if (!n) continue;
            int32_t cid = 0; rpc_read(pid, n + 0x08, &cid, 4);
            if (cid == ctx) { cnode = n; break; }
        }
        for (intptr_t o = 0x38; tbl && o <= 0x130; o += 8) {
            intptr_t n = 0; rpc_read(pid, tbl + o, &n, 8);
            if (!n) continue;
            int32_t cid = 0; rpc_read(pid, n + 0x08, &cid, 4);
            if (cid == hnd) { hnode = n; break; }
        }
        // register requires BOTH nodes +0x30 == 0 (unregistered). Prior probe
        // runs may have left them at 1 — clear first, register, then report.
        int32_t zero = 0, one = 1;
        if (cnode) rpc_write(pid, cnode + 0x30, &zero, 4);
        if (hnode) rpc_write(pid, hnode + 0x30, &zero, 4);
        long rr6 = -1, pw = -1;
        int32_t cf = -1, hf = -1;
        if (ctx > 0 && hnd > 0 && !s.dead)
            rr6 = rpc_call(&s, fn_register, ctx, hnd, 0, 0, 0, 0);
        if (cnode) rpc_read(pid, cnode + 0x30, &cf, 4);
        if (hnode) rpc_read(pid, hnode + 0x30, &hf, 4);
        // export needs +0x30 == 1 — if register didn't set it, force it
        if (cf == 0 && cnode) rpc_write(pid, cnode + 0x30, &one, 4);
        if (hf == 0 && hnode) rpc_write(pid, hnode + 0x30, &one, 4);
        // probe7: run the two-phase debug-unlock manually — separate rc per
        // phase so we can see whether 0x80553909 comes from the 0x90045 bind
        // or the 0x90046 job.
        //   sess = 0x800f1fb70()          (global session wrapper)
        //   buf  = scratch+0x100: 1e9a0(buf) init, 1ea30(buf,hnd) set id
        //   ph1: 1c7d0(sess,&reqid,buf,hnd,ctx,spec) → poll 1ea90(buf,hnd)
        //   ph2: 1c850(sess,reqid)                  → final 1e9f0(buf,hnd)
        intptr_t buf = s.scratch + 0x100;
        long sess = -1, r1 = -1, r2 = -1, r3 = -1, r4 = -1, r5 = -1;
        int32_t reqid = -1;
        // NOTE: lbase = fn_create_ctx-0x150 = lib+0x14000 (not lib base!)
        if (!s.dead) sess = rpc_call(&s, lbase + 0xbb70, 0, 0, 0, 0, 0, 0);
        if (!s.dead) r1 = rpc_call(&s, lbase + 0xa9a0, buf, 0, 0, 0, 0, 0);
        if (!s.dead) r2 = rpc_call(&s, lbase + 0xaa30, buf, hnd, 0, 0, 0, 0);
        if (!s.dead) r3 = rpc_call(&s, lbase + 0x87d0, sess, s.scratch + 0x1f0,
                                   buf, hnd, ctx, s.scratch + 0x40);
        if (!s.dead) rpc_read(pid, s.scratch + 0x1f0, &reqid, 4);
        if (!s.dead) r4 = rpc_call(&s, lbase + 0xaa90, buf, hnd, 0, 0, 0, 0);
        if (!s.dead) r5 = rpc_call(&s, lbase + 0x8850, sess, reqid,
                                   0, 0, 0, 0);
        if (!s.dead) pw = rpc_call(&s, lbase + 0xa9f0, buf, hnd, 0, 0, 0, 0);
        snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                 " probe7 ctx=%d hnd=%d reg=%lx cf=%d hf=%d sess=%lx"
                 " i=%lx set=%lx ph1=%lx reqid=%d poll=%lx ph2=%lx fin=%lx dead=%d",
                 ctx, hnd, rr6, cf, hf, sess, r1, r2, r3, reqid, r4, r5, pw, s.dead);
        rpc_detach(&s);
        if (game_cred_saved) {
            kernel_set_ucred_caps(pid, old_game_caps);
            kernel_set_ucred_attrs(pid, old_game_attrs);
            kernel_set_ucred_authid(pid, old_game_authid);
        }
        kernel_set_ucred_authid(me, old_authid);
        send_response(session->sock, RESP_DATA, resp, (uint32_t)strlen(resp));
        return;
    }
    // "tcall:<a1_hex>:<a2_hex>" — sentinel arg-delivery test: call the debug
    // export with literal arg values to map which check returns which rc.
    if (!strncmp(p, "tcall:", 6)) {
        long ta1 = strtol(p + 6, NULL, 16);
        const char *c2 = strchr(p + 6, ':');
        long ta2 = c2 ? strtol(c2 + 1, NULL, 16) : 0;
        uint32_t spec[4] = { 1, (uint32_t)first, 0, 0 };
        rpc_write(pid, s.scratch + 0x40, spec, sizeof(spec));
        long r = rpc_call(&s, fn_op, ta1, ta2, s.scratch + 0x40, 0, 0, 0);
        snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                 " tcall a1=%lx a2=%lx rc=%lx dead=%d", ta1, ta2, r, s.dead);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, old_authid);
        send_response(session->sock, RESP_DATA, resp, (uint32_t)strlen(resp));
        return;
    }
    int ok = 0, fail = 0; long last_rc = 0;
    if (query_mode) {
        // sceNpTrophy2GetTrophyUnlockState(ctx, hnd, id, &state) — report rc and
        // first 16 bytes of the returned state per id. Daemon-authoritative:
        // tells us whether the posted UDS events actually flipped anything.
        int got = 0;
        snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                 " query ctx=%d hnd=%d:", ctx, hnd);
        for (int id = first; id <= last && !s.dead && got < 24; id++) {
            // GetTrophyInfo(ctx,hnd,id,&details,&data) — two 0x80 out-bufs.
            uint8_t z[0x80]; memset(z, 0, sizeof(z));
            rpc_write(pid, s.scratch + 0x50, z, sizeof(z));
            rpc_write(pid, s.scratch + 0xD0, z, sizeof(z));
            long qr = rpc_call(&s, fn_qstate, ctx, hnd, (long)id,
                               s.scratch + 0x50, s.scratch + 0xD0, 0);
            if ((int32_t)qr < 0) continue;   // id doesn't exist — skip silently
            uint8_t st[0x80], dt[0x80];
            rpc_read(pid, s.scratch + 0x50, st, sizeof(st));
            rpc_read(pid, s.scratch + 0xD0, dt, sizeof(dt));
            // unlocked flag typically lives in data.ts or details; dump the
            // non-zero-looking fields compactly.
            snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                     " [id%d rc=%lx det=%02x%02x%02x%02x:%02x%02x%02x%02x dat=%02x%02x%02x%02x:%02x%02x%02x%02x:%llx]",
                     id, qr, st[0], st[1], st[2], st[3],
                     st[8], st[9], st[10], st[11],
                     dt[0], dt[1], dt[2], dt[3],
                     dt[4], dt[5], dt[6], dt[7],
                     (unsigned long long)*(uint64_t*)(dt + 8));
            got++;
        }
        snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                 " dead=%d", s.dead);
        rpc_detach(&s);
        kernel_set_ucred_authid(me, old_authid);
        send_response(session->sock, RESP_DATA, resp, (uint32_t)strlen(resp));
        return;
    }
    if (ctx > 0 && hnd > 0 && !s.dead) {
        for (int id = first; id <= last; id++) {
            long r = -1;
            // Preferred path: sceNpTrophy2UnlockTrophy(ctx, hnd, id, &plat_out)
            if (fn_unlock_n > 0) {
                int32_t plat = -1;
                rpc_write(pid, s.scratch + 0x48, &plat, 4);
                r = rpc_call(&s, fn_unlock_n, ctx, hnd, (long)id,
                             s.scratch + 0x48, 0, 0);
                if ((int32_t)r >= 0) { ok++; last_rc = r; if (s.dead) break; else continue; }
                last_rc = r;
            }
            // Fallback: SystemDebugUnlockTrophy — try both arg orders and log
            // both rcs. 13.60 disasm: arg1 → +0x30 table, arg2 → +0x150 table.
            if (fn_op > 0 && !s.dead) {
                uint32_t spec[2] = { 1, (uint32_t)id };
                rpc_write(pid, s.scratch + 0x40, spec, sizeof(spec));
                long r1 = rpc_call(&s, fn_op, hnd, ctx, s.scratch + 0x40, 0, 0, 0);
                long r2 = s.dead ? -1 : rpc_call(&s, fn_op, ctx, hnd, s.scratch + 0x40, 0, 0, 0);
                snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
                         " [id%d hcx=%lx cxh=%lx]", id, r1, r2);
                r = ((int32_t)r1 >= 0) ? r1 : r2;
                last_rc = r;
                if ((int32_t)r >= 0) ok++; else fail++;
            } else if ((int32_t)r < 0) {
                fail++;
            }
            if (s.dead) break;
        }
    }

    if (hnd > 0 && hnd_ours && fn_destroy_h > 0) rpc_call(&s, fn_destroy_h, hnd, 0, 0, 0, 0, 0);
    if (ctx > 0 && ctx_ours && fn_destroy_c > 0) rpc_call(&s, fn_destroy_c, ctx, 0, 0, 0, 0, 0);
    rpc_detach(&s);
    if (game_cred_saved) {
        kernel_set_ucred_caps(pid, old_game_caps);
        kernel_set_ucred_attrs(pid, old_game_attrs);
        kernel_set_ucred_authid(pid, old_game_authid);
    }
    kernel_set_ucred_authid(me, old_authid);

    snprintf(resp + strlen(resp), sizeof(resp) - strlen(resp),
             " uid=%08x ctx=%d(rc=%lx) hnd=%d%s(rc=%lx) reg=%lx auth=%lx ok=%d fail=%d last=%lx dead=%d",
             uid, ctx, (long)rc_ctx, hnd, hnd_borrowed ? "*" : "", (long)rc_h, (long)rc_reg,
             (long)old_game_authid, ok, fail, (long)last_rc, s.dead);
    send_response(session->sock, RESP_DATA, resp, (uint32_t)strlen(resp));
}

// Handle client
// ============================================================================
// Embedded Web UI — Payload Manager-style menu on the PS5's own browser
// A homebrew tile launches http://127.0.0.1:<port>; this server renders an
// HTML/JS menu whose buttons hit /api?cmd=<name>&arg=<arg>. Each command runs
// through the *existing* client_thread dispatch on a unix socketpair — the
// whole CMD_* table is reused untouched, so every Suite op is reachable.
// ============================================================================
#define WEB_UI_PORT 2727
static volatile int g_webui_running = 0;
static int g_webui_port = 0;

extern void *client_thread(void *arg);

// Run one framed command through the real dispatch and capture the framed
// response. A socketpair stands in for the client TCP socket so
// send_response()/recv() work unchanged; the session thread exits on EOF.
static uint32_t web_exec(uint8_t opcode, const char *arg, uint32_t arglen,
                         uint8_t *rtype, uint8_t *out, uint32_t outcap) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return 0;
    client_session_t *sess = calloc(1, sizeof(client_session_t));
    if (!sess) { close(fds[0]); close(fds[1]); return 0; }
    sess->sock = fds[0];
    pthread_t t; pthread_attr_t a;
    pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, client_thread, sess) != 0) {
        close(fds[0]); close(fds[1]); free(sess);
        pthread_attr_destroy(&a); return 0;
    }
    pthread_attr_destroy(&a);
    uint8_t hdr[5]; hdr[0] = opcode; memcpy(hdr + 1, &arglen, 4);
    send(fds[1], hdr, 5, 0);
    if (arglen) send(fds[1], arg, arglen, 0);
    uint8_t rh[5];
    if (recv(fds[1], rh, 5, MSG_WAITALL) != 5) { close(fds[1]); return 0; }
    uint32_t rl; memcpy(&rl, rh + 1, 4); *rtype = rh[0];
    uint32_t got = 0;
    while (got < rl) {
        uint32_t want = rl - got, cap = outcap - got;
        ssize_t n = recv(fds[1], out + got, want < cap ? want : cap, 0);
        if (n <= 0) break;
        got += n;
        if (got >= outcap) {  // drain the rest so the session isn't write-blocked
            uint8_t j[2048]; uint32_t left = rl - got;
            while (left) { ssize_t m = recv(fds[1], j, left > 2048 ? 2048 : left, 0); if (m <= 0) break; left -= m; }
            break;
        }
    }
    shutdown(fds[1], SHUT_RDWR);   // EOF → session loop breaks → frees session
    close(fds[1]);
    return got;
}

// Nothing may be killed while it is attached to a game, writing trophy files or
// holding a mounted image: that can freeze the game or panic the console.
static volatile int g_busy = 0;
static void payload_restore_privileges(void);
static void tm_stop(void) {
    for (int i = 0; i < 600 && g_busy > 0; i++) usleep(100000);       // up to 60 s
    for (int i = 0; i < 100 && pthread_mutex_trylock(&g_save_mtx); i++) usleep(100000);
    payload_restore_privileges();
    exit(0);
}
static void *tm_stop_thread(void *arg) {
    (void)arg;
    usleep(500000);                       // let the reply reach the browser
    send_notification_pretty("Trophy Manager stopped", "Send the payload again to restart");
    tm_stop();
    return NULL;
}

#include "webpanel.h"

static void *webui_tile_wrapper(void *arg) {
    install_webui_tile((int)(intptr_t)arg);
    return NULL;
}

static struct { char msg[128]; char sub[96]; } g_startup_notif;
static void *startup_notif_thread(void *arg) {
    (void)arg;
    install_icon();
    send_notification_pretty(g_startup_notif.msg, g_startup_notif.sub);
    return NULL;
}

static void *web_serve_wrapper(void *arg) {
    int cs = (int)(intptr_t)arg;
    __sync_fetch_and_add(&g_busy, 1);
    web_serve_one(cs);
    __sync_fetch_and_sub(&g_busy, 1);
    return NULL;
}

// Listeners do not survive the network being switched off, changed or the
// console sleeping. A watcher bumps g_net_gen and every listener reopens.
static volatile unsigned g_net_gen = 0;
static volatile sig_atomic_t g_resumed = 0;
static void net_resumed(int sig) { (void)sig; g_resumed = 1; }

static void net_log(const char *what, unsigned v) {
    struct stat st;
    const char *p = "/data/trophy_manager/logs/network.log";
    FILE *f = fopen(p, stat(p, &st) == 0 && st.st_size > 65536 ? "w" : "a");
    if (f) { fprintf(f, "%ld %s %08x gen=%u\n", (long)time(NULL), what, v, g_net_gen); fclose(f); }
}

// The addresses in use, without loopback and not-yet-configured ones (0 = none).
static uint32_t net_signature(void) {
    struct ifaddrs *list = NULL;
    uint32_t sig = 0;
    if (getifaddrs(&list) != 0) return 0;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !strncmp(i->ifa_name, "lo", 2)) continue;
        uint32_t ip = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
        if (ip) sig = sig * 31 + ip;
    }
    freeifaddrs(list);
    return sig;
}

static void *net_watch_thread(void *arg) {
    (void)arg;
    uint32_t net = net_signature();
    time_t last = time(NULL), told = 0;
    net_log("watching", net);
    for (;;) {
        sleep(2);
        uint32_t now = net_signature();
        time_t t = time(NULL);
        const char *why = now != net ? "address changed" : g_resumed ? "resumed" :
                          t - last > 15 ? "woke after a pause" : NULL;
        net = now; last = t; g_resumed = 0;
        if (!why) continue;
        g_net_gen++; net_log(why, now);
        if (now && t - told > 10) {
            struct in_addr ip = { now };     // one interface: the signature is its address
            char sub[96], text[INET_ADDRSTRLEN] = "";
            inet_ntop(AF_INET, &ip, text, sizeof(text));
            sleep(2);                        // the listeners reopen first
            told = time(NULL);
            snprintf(sub, sizeof(sub), "Web panel: %s:%d", text, g_webui_port);
            send_notification_pretty("Trophy Manager resumed", sub);
        }
    }
    return NULL;
}

static int open_listener(int port) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;
    int on = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = htons(port);
    if (bind(sock, (struct sockaddr *)&a, sizeof(a)) || listen(sock, 128)) { close(sock); return -1; }
    return sock;
}

static void *web_ui_thread(void *arg) {
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1, np = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(ls, SOL_SOCKET, SO_NOSIGPIPE, &np, sizeof(np));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_ANY);
    int bound = 0;
    for (int p = WEB_UI_PORT; p < WEB_UI_PORT + 30; p++) {
        sa.sin_port = htons(p);
        if (bind(ls, (struct sockaddr *)&sa, sizeof(sa)) == 0) { bound = p; break; }
    }
    if (!bound || listen(ls, 16) != 0) { close(ls); g_webui_running = 0; return NULL; }
    g_webui_port = bound;
    {   // the app reads this: the port moves up when 2727 is taken
        FILE *pf = fopen("/data/trophy_manager/state/webport.txt", "w");
        if (pf) { fprintf(pf, "%d\n", bound); fclose(pf); }
    }
    {
        pthread_t tt; pthread_attr_t ta;
        pthread_attr_init(&ta); pthread_attr_setdetachstate(&ta, PTHREAD_CREATE_DETACHED);
        pthread_create(&tt, &ta, webui_tile_wrapper, (void*)(intptr_t)bound);
        pthread_attr_destroy(&ta);
    }
    unsigned gen = g_net_gen;
    while (g_webui_running) {
        if (ls >= 0 && gen != g_net_gen) { close(ls); ls = -1; }
        if (ls < 0) {
            gen = g_net_gen;
            if ((ls = open_listener(bound)) < 0) { sleep(1); continue; }
            net_log("web panel reopened", (unsigned)bound);
        }
        struct pollfd waiting = { ls, POLLIN, 0 };
        if (poll(&waiting, 1, 1000) == 0) continue;
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) { if (errno != EINTR && errno != EAGAIN) { close(ls); ls = -1; sleep(1); } continue; }
        setsockopt(cs, SOL_SOCKET, SO_NOSIGPIPE, &np, sizeof(np));
        pthread_t ct; pthread_attr_t ca;
        pthread_attr_init(&ca); pthread_attr_setdetachstate(&ca, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&ca, 2 * 1024 * 1024);
        if (pthread_create(&ct, &ca, web_serve_wrapper, (void *)(intptr_t)cs) != 0)
            web_serve_one(cs);
        pthread_attr_destroy(&ca);
    }
    close(ls); return NULL;
}

void web_ui_start(void) {
    if (g_webui_running) return;
    g_webui_running = 1;
    pthread_t t; pthread_attr_t a;
    pthread_attr_init(&a); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, web_ui_thread, NULL) != 0) g_webui_running = 0;
    pthread_attr_destroy(&a);
}

void *client_thread(void *arg) {
    client_session_t *session = (client_session_t *)arg;
    // +1: the buffer is reused across commands and handlers treat `data` as a
    // C string — without a terminator, strlen() reads a stale byte from the
    // previous command (visible as a garbage char appended to notifications).
    uint8_t *buffer = malloc(BUFFER_SIZE + 1);
    
    if (!buffer) {
        close(session->sock);
        free(session);
        __sync_fetch_and_sub(&g_active_sessions, 1);
        return NULL;
    }
    
    // Initialize upload_fd to -1 (not open)
    session->upload_fd = -1;
    session->upload_aborted = false;
    
    // No socket timeout - connection stays open indefinitely until client disconnects
    
    while (1) {
        // Read command header (5 bytes: 1 cmd + 4 data_len)
        uint8_t header[5];
        ssize_t n = recv(session->sock, header, 5, MSG_WAITALL);
        if (n != 5) {
            break;
        }
        
        uint8_t cmd = header[0];
        uint32_t data_len;
        memcpy(&data_len, header + 1, 4);
        dbg_kv("cmd=", cmd);
        
        // Read data if present
        uint8_t *data = NULL;
        if (data_len > 0) {
            if (data_len > BUFFER_SIZE) {
                send_error(session->sock, "Data too large");
                break;
            }
            data = buffer;
            ssize_t received = 0;
            while (received < data_len) {
                n = recv(session->sock, data + received, data_len - received, 0);
                if (n <= 0) {
                    break;
                }
                received += n;
            }
            if (received != data_len) {
                break;
            }
            data[data_len] = 0;
        }
        
        // Handle command
        switch (cmd) {
            case CMD_PING:
                handle_ping(session);
                break;
            case CMD_LIST_DIR:
                if (data) {
                    handle_list_dir(session, (const char *)data);
                }
                break;
            case CMD_DELETE_FILE:
                if (data) {
                    handle_delete_file(session, (const char *)data);
                }
                break;
            case CMD_START_UPLOAD:
                if (data) {
                    handle_start_upload(session, data, data_len);
                }
                break;
            case CMD_UPLOAD_CHUNK:
                if (data) {
                    handle_upload_chunk(session, data, data_len);
                }
                break;
            case CMD_END_UPLOAD:
                handle_end_upload(session);
                break;
            case CMD_DOWNLOAD_FILE:
                if (data) {
                    handle_download_file(session, (const char *)data);
                }
                break;
            case CMD_TROPHY_LIST:
                handle_trophy_list(session);
                break;
            case CMD_TROPHY_ICON:
                if (data) handle_trophy_icon(session, (const char *)data);
                else send_error(session->sock, "Usage: NPWR|file.png");
                break;
            case CMD_TROPHY_UNLOCK:
                __sync_fetch_and_add(&g_busy, 1);
                if (data) handle_trophy_unlock(session, (const char *)data);
                else send_error(session->sock, "Usage: unlock:<id|all> | lock:<id>");
                __sync_fetch_and_sub(&g_busy, 1);
                break;
            case CMD_LAUNCH_GAME:
                if (data) {
                    handle_launch_game(session, (const char *)data);
                } else {
                    send_error(session->sock, "No title ID provided");
                }
                break;
            case CMD_GET_RUNNING_APPS:
                handle_get_running_apps(session);
                break;
            case CMD_KILL_APP:
                if (data) {
                    handle_kill_app(session, (const char *)data);
                }
                break;
            case CMD_SHUTDOWN:
                // SECURITY: only the console itself (localhost) may kill the
                // server. Reject everyone else - they just get an error.
                if (!is_local_connection(session->sock)) {
                    send_error(session->sock, "SHUTDOWN only allowed from localhost");
                    break;
                }
                send_ok(session->sock, "Shutting down");
                tm_stop();
            default:
                send_error(session->sock, "Unknown command");
                break;
        }
    }
    
    free(buffer);
    // A failed chunk write hard-closes the socket (upload_aborted) and marks
    // ownership of the shared progress socket gone - clean it up here.
    if (session->sock >= 0) {
        progress_socket_clear(session->sock);
        close(session->sock);
    }
    if (session->upload_fd >= 0) {
        close(session->upload_fd);
        if (session->file_mutex) {
            release_file_mutex(session->upload_path);
        }
    }
    free(session->dl_buf);
    free(session);
    __sync_fetch_and_sub(&g_active_sessions, 1);
    return NULL;
}

// ============================================================================
// SELF-ELEVATION (the official ps5-payload-elfldr pattern, elfldr.c:411-433)
//
// Our payload runs as an un-privileged process spawned by the loader. Sce
// service IPC (AppInstUtil/UserService/LncUtil) is only answered for
// elevated processes — without elevation those calls block forever (seen as
// "Mount Games: No response" / "Unmount hangs"). The SDK exposes the exact
// kernel primitives the official elfldr uses to raise privileges, linked
// statically from crt1.o (no extra -l flags, loader-compatible):
//
//   kernel_get_root_vnode / kernel_set_proc_rootdir / kernel_set_proc_jaildir
//   kernel_set_ucred_uid   / kernel_set_ucred_caps
//
// We keep a backup of the original jaildir/rootdir and restore them when the
// payload shuts down (CMD_SHUTDOWN) so the console stays clean.
// ============================================================================
// Note: <ps5/kernel.h> already included at top of file

static intptr_t g_orig_jaildir = 0;
static intptr_t g_orig_rootdir = 0;
static int      g_elevated     = 0;

// Older copies of this server: found by their own process name only.
#define TM_PROC "trophymgr.elf"
static void kill_stale_instances(void) {
    int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_PROC };
    size_t size = 0;
    if (sysctl(mib, 3, NULL, &size, NULL, 0) != 0 || size == 0) return;
    size += size / 8;
    char *buf = malloc(size);
    if (!buf) return;
    if (sysctl(mib, 3, buf, &size, NULL, 0) == 0) {
        for (char *p = buf; p + sizeof(int) <= buf + size; ) {
            struct kinfo_proc *ki = (struct kinfo_proc *)p;
            if (ki->ki_structsize <= 0) break;
            p += ki->ki_structsize;
            if (ki->ki_pid != getpid() && !strcmp(ki->ki_tdname, TM_PROC)) kill(ki->ki_pid, SIGKILL);
        }
    }
    free(buf);
}

static void payload_self_elevate(void) {
    pid_t me = getpid();

    // Backup the current jail/root dirs for a clean restore on shutdown
    g_orig_jaildir = kernel_get_proc_jaildir(me);
    g_orig_rootdir = kernel_get_proc_rootdir(me);

    intptr_t rootvnode = kernel_get_root_vnode();
    if (!rootvnode) {
        send_notification("Elevation: root vnode unavailable (loader limits)");
        return;
    }

    // The exact elfldr_raise_privileges recipe:
    static const uint8_t caps_all[16] = {
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
    };

    if (kernel_set_proc_rootdir(me, rootvnode) != 0 ||
        kernel_set_proc_jaildir(me, 0)        != 0 ||
        kernel_set_ucred_uid(me, 0)           != 0 ||
        kernel_set_ucred_caps(me, caps_all)   != 0) {
        send_notification("Elevation failed — Sce services may be limited");
        return;
    }

    // ShellCore authid — THE key unlock: Sce service IPC (AppInstUtil,
    // LncUtil, UserService) is only answered for ShellCore-level callers.
    // With any other authid those calls block forever inside the kernel
    // (the "payload wedged" bug). Same value EchoStretch's ps5-app-dumper
    // uses for launches.
    kernel_set_ucred_authid(me, 0x4801000000000013ULL);

    g_elevated = 1;
}

static void payload_restore_privileges(void) {
    if (!g_elevated) return;
    pid_t me = getpid();
    if (g_orig_rootdir) kernel_set_proc_rootdir(me, g_orig_rootdir);
    if (g_orig_jaildir) kernel_set_proc_jaildir(me, g_orig_jaildir);
    g_elevated = 0;
}

// UDP auto-discovery responder. The client broadcasts "TROPHYMGR_DISCOVER" to
// the subnet broadcast address; we answer "TROPHYMGR|<bound_port>" from
// our real IP so the client can connect without typing an address.
// The discovery responder binds its UDP socket to the SAME port number as our
// TCP listener (g_bound_port). UDP and TCP port spaces are independent, and
// each launch gets a fresh TCP port via the takeover/fallback logic, so this
// UDP port is fresh too — robust to leftover/zombie instances that may still
// hold a fixed discovery port.
static int open_discovery(void) {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = INADDR_ANY;
    a.sin_port = htons(g_bound_port);
    if (bind(sock, (struct sockaddr*)&a, sizeof(a)) < 0) { close(sock); return -1; }
    return sock;
}

static void *discovery_thread(void *arg) {
    (void)arg;
    int sock = -1;
    unsigned gen = g_net_gen;
    char buf[256];
    for (;;) {
        if (sock >= 0 && gen != g_net_gen) { close(sock); sock = -1; }
        if (sock < 0) {
            gen = g_net_gen;
            if ((sock = open_discovery()) < 0) { sleep(2); continue; }
        }
        struct pollfd waiting = { sock, POLLIN, 0 };
        if (poll(&waiting, 1, 1000) == 0) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        ssize_t n = recvfrom(sock, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&from, &fl);
        if (n < 0) { if (errno != EINTR && errno != EAGAIN) { close(sock); sock = -1; sleep(1); } continue; }
        buf[n] = 0;
        if (strncmp(buf, "TROPHYMGR_DISCOVER", 18) != 0) continue;
        char resp[96];
        int rl = snprintf(resp, sizeof(resp), "TROPHYMGR|%d", g_bound_port);
        sendto(sock, resp, rl, 0, (struct sockaddr*)&from, fl);
    }
    return NULL;
}

// Creates the data folder and moves what earlier builds left in /data into it.
static void tm_tidy_data(void) {
    static const char *const dirs[] = { "", "/logs", "/state", "/dumps" };
    char p[128];
    for (int i = 0; i < 4; i++) {
        snprintf(p, sizeof(p), "/data/trophy_manager%s", dirs[i]);
        mkdir(p, 0755);
    }
    unlink("/user/data/notifi/ps5suite_logo.png");
    unlink("/data/ps5_suite_trace.log");
    rmdir("/data/save_mnt");     // only removes it when empty
}

int main() {
    syscall(SYS_thr_set_name, -1, TM_PROC);
    signal(SIGTERM, SIG_IGN);
    signal(SIGALRM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    // Elevate BEFORE anything else (elfldr does the same before spawning).
    // NOTE: before this the process is JAILED — /data is not visible, so the
    // boot log can only be opened after elevation.
    payload_self_elevate();
    tm_tidy_data();

    // Boot log — survives crashes, readable via FTP afterwards
    FILE *blog = fopen("/data/trophy_manager/logs/boot.log", "w");
    if (blog) { fputs("main: elevated ok\n", blog); fflush(blog); }
    dbg_init();

    // Self-update handoff: the outgoing instance leaves UPDATE_MARKER when it
    // pushes a new ELF to the loader. Finding a fresh marker means WE are the
    // update — sweep every stale payload process NOW (not only on bind
    // failure) so an old instance parked on a fallback port dies too.
    char update_prev[32] = "";
    {
        FILE *mf = fopen(UPDATE_MARKER, "r");
        if (mf) {
            char line[128];
            time_t ts = 0;
            while (fgets(line, sizeof(line), mf)) {
                if (!strncmp(line, "ts=", 3)) ts = (time_t)atoll(line + 3);
                else if (!strncmp(line, "prev=", 5)) sscanf(line + 5, "%31s", update_prev);
            }
            fclose(mf);
            unlink(UPDATE_MARKER);
            if (ts > 0 && time(NULL) - ts <= 120) {
                if (blog) { fputs("main: update marker — sweeping stale instances\n", blog); fflush(blog); }
                kill_stale_instances();
            } else {
                update_prev[0] = '\0';   // stale marker — normal boot
            }
        }
    }

    // Initialize worker threads for async disk I/O
    
    int server_sock;
    struct sockaddr_in server_addr;
    
    server_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (server_sock < 0) {
        return 1;
    }
    
    int opt = 1;
    setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    // NO SO_REUSEPORT here — it lets a second instance bind the same port while
    // a stale copy still listens, so bind() never fails and the stale-kill /
    // takeover path below never runs (instances stack up, port stays open).

    // Prevent SIGPIPE
    int no_sigpipe = 1;
    setsockopt(server_sock, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
    
    // 16MB buffers for maximum throughput
    int buf_size = 16 * 1024 * 1024;
    setsockopt(server_sock, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
    setsockopt(server_sock, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
    
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(SERVER_PORT);
    
    if (bind(server_sock, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
        if (blog) { fputs("main: bind failed, asking the old copy to stop\n", blog); fflush(blog); }
        int kill_sock = socket(AF_INET, SOCK_STREAM, 0);
        if (kill_sock >= 0) {
            struct sockaddr_in lo;
            memset(&lo, 0, sizeof(lo));
            lo.sin_family = AF_INET;
            lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            lo.sin_port = htons(SERVER_PORT);
            // The wedged listener can't answer: a blocking connect() stalls
            // ~75s on a full SYN backlog and a blocking recv() hangs forever.
            // Use non-blocking connect + poll, and a bounded recv.
            int fl = fcntl(kill_sock, F_GETFL, 0);
            fcntl(kill_sock, F_SETFL, fl | O_NONBLOCK);
            int conn_ok = 0;
            if (connect(kill_sock, (struct sockaddr*)&lo, sizeof(lo)) == 0) {
                conn_ok = 1;
            } else if (errno == EINPROGRESS) {
                struct pollfd pfd = { kill_sock, POLLOUT, 0 };
                if (poll(&pfd, 1, 400) > 0) {
                    int soerr = 0; socklen_t sl = sizeof(soerr);
                    getsockopt(kill_sock, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                    conn_ok = (soerr == 0);
                }
            }
            if (conn_ok) {
                uint8_t hdr[5] = { CMD_SHUTDOWN, 0, 0, 0, 0 };
                send(kill_sock, hdr, 5, 0);
                uint8_t resp[5];
                struct pollfd rpfd = { kill_sock, POLLIN, 0 };
                if (poll(&rpfd, 1, 300) > 0)
                    (void)recv(kill_sock, resp, sizeof(resp), 0);
                close(kill_sock);
                struct timespec ts200 = { 0, 200 * 1000 * 1000 };
                for (int i = 0; i < 400; i++) {  // up to 80s: it finishes its work first
                    nanosleep(&ts200, NULL);
                    int retry = socket(AF_INET, SOCK_STREAM, 0);
                    if (retry < 0) break;
                    setsockopt(retry, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
                    int rc = bind(retry, (struct sockaddr*)&server_addr, sizeof(server_addr));
                    close(retry);
                    if (rc == 0) break;
                }
            } else {
                close(kill_sock);
            }
        }
        // Retry our own bind — the port should be free now.
        kill_stale_instances();           // only if it did not stop by itself
        usleep(300000);
        server_sock = socket(AF_INET, SOCK_STREAM, 0);
        if (server_sock < 0) return 1;
        setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(server_sock, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
        setsockopt(server_sock, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size));
        setsockopt(server_sock, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size));
        if (bind(server_sock, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
            int bound_port = 0;
            for (int p = SERVER_PORT + 1; p <= SERVER_PORT + 30 && bound_port == 0; p++) {
                close(server_sock);
                server_sock = socket(AF_INET, SOCK_STREAM, 0);
                if (server_sock < 0) break;
                setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
                setsockopt(server_sock, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
                server_addr.sin_port = htons(p);
                if (bind(server_sock, (struct sockaddr*)&server_addr, sizeof(server_addr)) == 0)
                    bound_port = p;
            }
            if (bound_port == 0) {
                if (blog) { fputs("main: bind FAILED on all ports\n", blog); fclose(blog); }
                send_notification("Trophy Manager: no free port — reboot PS5");
                close(server_sock);
                return 1;
            }
            g_bound_port = bound_port;
            if (blog) { fprintf(blog, "main: fallback bound port %d\n", bound_port); fflush(blog); }
            FILE *pf = fopen("/data/trophy_manager/state/port.txt", "w");
            if (pf) { fprintf(pf, "%d\n", bound_port); fclose(pf); }
            goto bound_ok;
        }
        if (blog) { fputs("main: bind ok after takeover\n", blog); fflush(blog); }
    }

bound_ok:
    // Record the bound port — diagnostic for FTP inspection (the client
    // discovers the port by scanning 9113..9118, it can't read this file).
    {
        FILE *pf = fopen("/data/trophy_manager/state/port.txt", "w");
        if (pf) { fprintf(pf, "%d\n", g_bound_port); fclose(pf); }
    }
    // Increase backlog to handle multiple parallel connections (up to 128)
    if (listen(server_sock, 128) < 0) {
        if (blog) { fputs("main: listen FAILED\n", blog); fclose(blog); }
        close(server_sock);
        return 1;
    }
    if (blog) { fputs("main: LISTENING ok\n", blog); fclose(blog); }

    // UDP discovery responder — client broadcasts "TROPHYMGR_DISCOVER" and we
    // reply "TROPHYMGR|<bound_port>" so it learns IP+port automatically.
    {
        pthread_t dt;
        pthread_attr_t dat;
        pthread_attr_init(&dat);
        pthread_attr_setdetachstate(&dat, PTHREAD_CREATE_DETACHED);
        pthread_create(&dt, &dat, discovery_thread, NULL);
        pthread_attr_destroy(&dat);
    }

    // Get IP address
    char ip_str[INET_ADDRSTRLEN] = "0.0.0.0";
    struct ifaddrs *ifaddr, *ifa;
    if (getifaddrs(&ifaddr) == 0) {
        for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr == NULL) continue;
            if (ifa->ifa_addr->sa_family == AF_INET) {
                struct sockaddr_in *addr = (struct sockaddr_in *)ifa->ifa_addr;
                inet_ntop(AF_INET, &addr->sin_addr, ip_str, INET_ADDRSTRLEN);
                if (strcmp(ip_str, "127.0.0.1") != 0) {
                    break;
                }
            }
        }
        freeifaddrs(ifaddr);
    }
    
    web_ui_start();
    for (int i = 0; i < 300 && !g_webui_port && g_webui_running; i++) usleep(10000);
    snprintf(g_startup_notif.msg, sizeof(g_startup_notif.msg),
             "Welcome to Trophy Manager");
    if (g_webui_port)
        snprintf(g_startup_notif.sub, sizeof(g_startup_notif.sub), "Web panel: %s:%d", ip_str, g_webui_port);
    else
        snprintf(g_startup_notif.sub, sizeof(g_startup_notif.sub), "Server ready: %s (web panel unavailable)", ip_str);
    {
        pthread_t nt; pthread_attr_t na;
        pthread_attr_init(&na); pthread_attr_setdetachstate(&na, PTHREAD_CREATE_DETACHED);
        pthread_create(&nt, &na, startup_notif_thread, NULL);
        pthread_attr_destroy(&na);
    }
    { FILE *sf = fopen("/data/trophy_manager/state/status.txt", "w");
      if (sf) { fprintf(sf, "READY port=%d\n", g_bound_port); fclose(sf); } }

    // A listener does not survive the network being switched off or changed:
    // open a new one when the console's address changes or accept() fails.
    signal(SIGHUP, SIG_IGN);
    signal(SIGCONT, net_resumed);
    {
        pthread_t wt; pthread_attr_t wa;
        pthread_attr_init(&wa); pthread_attr_setdetachstate(&wa, PTHREAD_CREATE_DETACHED);
        pthread_create(&wt, &wa, net_watch_thread, NULL);
        pthread_attr_destroy(&wa);
    }
    unsigned gen = g_net_gen;
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        if (server_sock >= 0 && gen != g_net_gen) { close(server_sock); server_sock = -1; }
        if (server_sock < 0) {
            gen = g_net_gen;
            server_sock = open_listener(g_bound_port);
            if (server_sock < 0) { sleep(1); continue; }
            net_log("app server reopened", (unsigned)g_bound_port);
        }
        struct pollfd waiting = { server_sock, POLLIN, 0 };
        if (poll(&waiting, 1, 2000) == 0) continue;

        int client_sock = accept(server_sock, (struct sockaddr*)&client_addr, &client_len);
        if (client_sock < 0) {
            if (errno != EINTR && errno != EAGAIN) { close(server_sock); server_sock = -1; sleep(1); }
            continue;
        }
        dbg_kv("accept fd=", (unsigned long)client_sock);
        
        // Aggressive TCP socket options for sustained high speed
        setsockopt(client_sock, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
        
        // Increase buffers to 16MB for maximum throughput
        int large_buf = 16 * 1024 * 1024;
        setsockopt(client_sock, SOL_SOCKET, SO_RCVBUF, &large_buf, sizeof(large_buf));
        setsockopt(client_sock, SOL_SOCKET, SO_SNDBUF, &large_buf, sizeof(large_buf));
        
        // TCP optimizations - TCP_NODELAY for immediate send
        int nodelay = 1;
        setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        
        // TCP_MAXSEG: only lower the MSS on WiFi networks (where PMTUD
        // problems are common); on wired gigabit jumbo frames are common and
        // forcing 1460 reduced throughput.
        // int maxseg = 1460;
        // setsockopt(client_sock, IPPROTO_TCP, TCP_MAXSEG, &maxseg, sizeof(maxseg));
        
        // NOTE: Removed TCP_NOPUSH - it was causing buffering delays!
        
        // CRITICAL: Unlimited timeout for files of ANY size
        // Keepalive will detect and close dead connections (~25s)
        // This allows 50GB+ files to upload without timeout issues
        struct timeval tv;
        tv.tv_sec = 0;  // 0 = unlimited timeout
        tv.tv_usec = 0;
        setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(client_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        
        // CRITICAL: Aggressive keepalive to prevent connection drops on large files
        int keepalive = 1;
        setsockopt(client_sock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        
        // Set keepalive parameters (FreeBSD/PS5)
        int keepidle = 10;   // Start keepalive after 10 seconds of idle
        int keepintvl = 5;   // Send keepalive every 5 seconds
        int keepcnt = 3;     // Drop connection after 3 failed keepalives
        setsockopt(client_sock, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
        setsockopt(client_sock, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
        setsockopt(client_sock, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
        
        client_session_t *session = malloc(sizeof(client_session_t));
        if (!session) {
            close(client_sock);
            continue;
        }
        
        memset(session, 0, sizeof(client_session_t));
        session->sock = client_sock;
        
        // Reject connections beyond the session cap (client retries backoff)
        if (g_active_sessions >= MAX_CLIENT_SESSIONS) {
            const char *busy_msg = "Too many concurrent connections - retry shortly";
            uint8_t header[5];
            header[0] = RESP_ERROR;
            uint32_t mlen = (uint32_t)strlen(busy_msg) + 1;
            memcpy(header + 1, &mlen, 4);
            send_all(client_sock, header, 5);
            send_all(client_sock, busy_msg, mlen);
            usleep(50000);  // let the rejection reach the wire before closing
            close(client_sock);
            free(session);
            continue;
        }
        
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        
        if (pthread_create(&thread, &attr, client_thread, session) != 0) {
            close(client_sock);
            free(session);
        } else {
            __sync_fetch_and_add(&g_active_sessions, 1);
        }
        
        pthread_attr_destroy(&attr);
    }
    
    close(server_sock);
    return 0;
}
