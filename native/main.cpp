// DevSpoof Zygisk module: per-app Build.*, CPU and GPU spoofing.
// Config line (tab separated, /data/adb/devspoof/spoof.tsv):
// 0 pkg | 1 brand | 2 manufacturer | 3 model | 4 device | 5 product | 6 hardware
// 7 gl_renderer | 8 gl_vendor | 9 cpu_hardware | 10 soc_model | 11 soc_manufacturer | 12 board_platform
#include <jni.h>
#include <android/log.h>
#include <fcntl.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#include "zygisk.hpp"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "DevSpoof", __VA_ARGS__)
static const char *CONF = "/data/adb/devspoof/spoof.tsv";
static std::vector<std::string> g_f;
static zygisk::Api *g_api = nullptr;
static bool g_gpu = false, g_cpu = false;
static std::set<unsigned long> g_seen;
static std::mutex g_mu;

// ---------- GPU: OpenGL ES ----------
static const unsigned char *(*old_glGetString)(unsigned) = nullptr;
static const unsigned char *my_glGetString(unsigned name) {
    if (name == 0x1F01 && !g_f[7].empty()) return (const unsigned char *) g_f[7].c_str(); // GL_RENDERER
    if (name == 0x1F00 && !g_f[8].empty()) return (const unsigned char *) g_f[8].c_str(); // GL_VENDOR
    return old_glGetString(name);
}

// ---------- GPU: Vulkan (deviceName) ----------
typedef void (*VkPropsFn)(void *, void *);
typedef void *(*VkGipaFn)(void *, const char *);
static VkPropsFn old_vkProps = nullptr, old_vkProps2 = nullptr;
static VkGipaFn old_gipa = nullptr;
static void setVkName(char *props) { strncpy(props + 20, g_f[7].c_str(), 255); props[275] = 0; }
static void my_vkProps(void *pd, void *p) { old_vkProps(pd, p); if (!g_f[7].empty()) setVkName((char *) p); }
static void my_vkProps2(void *pd, void *p) { old_vkProps2(pd, p); if (!g_f[7].empty()) setVkName((char *) p + 16); }
static void *my_gipa(void *inst, const char *n) {
    void *r = old_gipa(inst, n);
    if (!r || !n || g_f[7].empty()) return r;
    if (!strcmp(n, "vkGetPhysicalDeviceProperties")) { old_vkProps = (VkPropsFn) r; return (void *) my_vkProps; }
    if (!strcmp(n, "vkGetPhysicalDeviceProperties2")) { old_vkProps2 = (VkPropsFn) r; return (void *) my_vkProps2; }
    return r;
}

// ---------- CPU: /proc/cpuinfo + SoC properties ----------
static int make_cpuinfo() {
    int rfd = syscall(SYS_openat, AT_FDCWD, "/proc/cpuinfo", O_RDONLY, 0);
    if (rfd < 0) return -1;
    std::string real; char buf[4096]; ssize_t n;
    while ((n = read(rfd, buf, sizeof buf)) > 0) real.append(buf, n);
    close(rfd);
    std::stringstream in(real); std::string out, l; bool hw = false;
    while (std::getline(in, l)) {
        if (l.rfind("Hardware", 0) == 0) { out += "Hardware\t: " + g_f[9] + "\n"; hw = true; }
        else out += l + "\n";
    }
    if (!hw && !g_f[9].empty()) out += "Hardware\t: " + g_f[9] + "\n";
    int m = syscall(SYS_memfd_create, "cpuinfo", 0);
    if (m < 0) return -1;
    write(m, out.data(), out.size());
    lseek(m, 0, SEEK_SET);
    return m;
}
static int (*old_open)(const char *, int, int) = nullptr;
static int (*old_openat)(int, const char *, int, int) = nullptr;
static FILE *(*old_fopen)(const char *, const char *) = nullptr;
static int (*old_prop_get)(const char *, char *) = nullptr;

static int my_open(const char *p, int fl, int mode) {
    if (g_cpu && p && !g_f[9].empty() && !strcmp(p, "/proc/cpuinfo")) { int m = make_cpuinfo(); if (m >= 0) return m; }
    return old_open(p, fl, mode);
}
static int my_openat(int d, const char *p, int fl, int mode) {
    if (g_cpu && p && !g_f[9].empty() && !strcmp(p, "/proc/cpuinfo")) { int m = make_cpuinfo(); if (m >= 0) return m; }
    return old_openat(d, p, fl, mode);
}
static FILE *my_fopen(const char *p, const char *m) {
    if (g_cpu && p && !g_f[9].empty() && !strcmp(p, "/proc/cpuinfo")) { int fd = make_cpuinfo(); if (fd >= 0) return fdopen(fd, "r"); }
    return old_fopen(p, m);
}
static int my_prop_get(const char *name, char *value) {
    if (g_cpu && name && value) {
        const std::string *v = nullptr;
        if (!strcmp(name, "ro.soc.model") || !strcmp(name, "ro.hardware.chipname")) v = &g_f[10];
        else if (!strcmp(name, "ro.soc.manufacturer")) v = &g_f[11];
        else if (!strcmp(name, "ro.board.platform") || !strcmp(name, "ro.product.board")) v = &g_f[12];
        if (v && !v->empty() && v->size() < 92) { strcpy(value, v->c_str()); return (int) v->size(); }
    }
    return old_prop_get(name, value);
}

// ---------- Hook installer (re-run after every dlopen so late-loaded libs are covered) ----------
static void applyHooks();
static void *(*old_dlopen)(const char *, int) = nullptr;
static void *(*old_adlo)(const char *, int, const void *) = nullptr;
static void *my_dlopen(const char *f, int fl) { void *r = old_dlopen(f, fl); if (r) applyHooks(); return r; }
static void *my_adlo(const char *f, int fl, const void *e) { void *r = old_adlo(f, fl, e); if (r) applyHooks(); return r; }

static void applyHooks() {
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock() || !g_api) return;
    std::ifstream maps("/proc/self/maps"); std::string l; bool any = false;
    while (std::getline(maps, l)) {
        unsigned maj, min; unsigned long ino, s, e, off; char perms[8], path[512] = {0};
        if (sscanf(l.c_str(), "%lx-%lx %7s %lx %x:%x %lu %511[^\n]", &s, &e, perms, &off, &maj, &min, &ino, path) < 7) continue;
        if (!ino || !strstr(path, ".so") || strstr(path, "/libc.so") || strstr(path, "/libdl.so")) continue;
        if (!g_seen.insert(ino).second) continue;
        dev_t d = makedev(maj, min); any = true;
        auto R = [&](const char *sym, void *nf, void **of) { g_api->pltHookRegister(d, ino, sym, nf, of); };
        if (g_gpu) {
            R("glGetString", (void *) my_glGetString, (void **) &old_glGetString);
            R("vkGetPhysicalDeviceProperties", (void *) my_vkProps, (void **) &old_vkProps);
            R("vkGetPhysicalDeviceProperties2", (void *) my_vkProps2, (void **) &old_vkProps2);
            R("vkGetInstanceProcAddr", (void *) my_gipa, (void **) &old_gipa);
        }
        if (g_cpu) {
            R("open", (void *) my_open, (void **) &old_open);
            R("openat", (void *) my_openat, (void **) &old_openat);
            R("fopen", (void *) my_fopen, (void **) &old_fopen);
            R("__system_property_get", (void *) my_prop_get, (void **) &old_prop_get);
        }
        R("dlopen", (void *) my_dlopen, (void **) &old_dlopen);
        R("android_dlopen_ext", (void *) my_adlo, (void **) &old_adlo);
    }
    if (any && !g_api->pltHookCommit()) LOG("pltHookCommit failed");
}

// ---------- Java Build.* fields ----------
static void setStr(JNIEnv *env, jclass c, const char *field, const std::string &v) {
    if (v.empty()) return;
    jfieldID f = env->GetStaticFieldID(c, field, "Ljava/lang/String;");
    if (!f) { env->ExceptionClear(); return; }
    env->SetStaticObjectField(c, f, env->NewStringUTF(v.c_str()));
}

class DevSpoof : public zygisk::ModuleBase {
    zygisk::Api *api = nullptr;
    JNIEnv *env = nullptr;
public:
    void onLoad(zygisk::Api *a, JNIEnv *e) override { api = a; env = e; }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        const char *n = env->GetStringUTFChars(args->nice_name, nullptr);
        std::string pkg = n ? n : "";
        if (n) env->ReleaseStringUTFChars(args->nice_name, n);
        auto p = pkg.find(':');
        if (p != std::string::npos) pkg.resize(p);

        std::string line;
        int fd = api->connectCompanion();
        if (fd >= 0) {
            uint32_t len = pkg.size();
            write(fd, &len, 4); write(fd, pkg.data(), len);
            uint32_t m = 0;
            if (read(fd, &m, 4) == 4 && m > 0 && m < 4096) {
                line.resize(m);
                if (read(fd, &line[0], m) != (ssize_t) m) line.clear();
            }
            close(fd);
        }
        if (line.empty()) { api->setOption(zygisk::DLCLOSE_MODULE_LIBRARY); return; }
        std::stringstream ss(line); std::string tok;
        while (std::getline(ss, tok, '\t')) g_f.push_back(tok);
        g_f.resize(13);
        g_gpu = !g_f[7].empty() || !g_f[8].empty();
        g_cpu = !g_f[9].empty() || !g_f[10].empty() || !g_f[11].empty() || !g_f[12].empty();
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (g_f.empty()) return;
        jclass b = env->FindClass("android/os/Build");
        if (b) {
            setStr(env, b, "BRAND", g_f[1]);
            setStr(env, b, "MANUFACTURER", g_f[2]);
            setStr(env, b, "MODEL", g_f[3]);
            setStr(env, b, "DEVICE", g_f[4]);
            setStr(env, b, "PRODUCT", g_f[5]);
            setStr(env, b, "HARDWARE", g_f[6]);
            setStr(env, b, "SOC_MODEL", g_f[10]);
            setStr(env, b, "SOC_MANUFACTURER", g_f[11]);
            setStr(env, b, "BOARD", g_f[12]);
        } else env->ExceptionClear();
        if (g_gpu || g_cpu) { g_api = api; applyHooks(); }
    }
};

static void companion(int fd) {
    uint32_t n = 0;
    if (read(fd, &n, 4) != 4 || n == 0 || n > 512) return;
    std::string pkg(n, 0);
    if (read(fd, &pkg[0], n) != (ssize_t) n) return;
    std::string out, line; std::ifstream f(CONF);
    while (std::getline(f, line)) if (line.compare(0, n + 1, pkg + "\t") == 0) { out = line; break; }
    uint32_t m = out.size();
    write(fd, &m, 4);
    if (m) write(fd, out.data(), m);
}

REGISTER_ZYGISK_MODULE(DevSpoof)
REGISTER_ZYGISK_COMPANION(companion)
