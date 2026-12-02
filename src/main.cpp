// GPUSpoof - Zygisk module: spoofs GPU renderer/vendor (OpenGL ES) and
// device name/vendorID (Vulkan) only for the packages listed in config.txt.
//
// How it works: PLT-hooks glGetString / eglGetProcAddress / dlsym /
// vkGetInstanceProcAddr / vkGetPhysicalDeviceProperties* inside the app's own
// libraries (not system libs), and also hooks dlopen/android_dlopen_ext so
// libraries loaded later by the game get hooked too.

#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <GLES2/gl2.h>
#include <vulkan/vulkan.h>

#include "zygisk.hpp"

#define TAG "GPUSpoof"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

using zygisk::Api;
using zygisk::AppSpecializeArgs;
using zygisk::ServerSpecializeArgs;

static Api *g_api = nullptr;
static std::mutex g_mutex;
static thread_local bool t_in_hook = false;
static std::set<std::pair<dev_t, ino_t>> g_seen;

static std::string g_renderer = "Adreno (TM) 840";
static std::string g_vendor = "Qualcomm";
static std::string g_vkname = "Adreno (TM) 840";
static uint32_t g_vk_vendor_id = 0x5143;  // Qualcomm
static std::vector<std::string> g_packages;

// ---------- original function pointers ----------
typedef const GLubyte *(*GetStringFn)(GLenum);
typedef void (*GPDPFn)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
typedef void (*GPDP2Fn)(VkPhysicalDevice, VkPhysicalDeviceProperties2 *);
typedef PFN_vkVoidFunction (*GIPAFn)(VkInstance, const char *);
typedef void *(*ProcFn)(const char *);

static GetStringFn orig_glGetString = nullptr;
static GPDPFn orig_vkGPDP = nullptr;
static GPDP2Fn orig_vkGPDP2 = nullptr;
static GPDP2Fn orig_vkGPDP2KHR = nullptr;
static GIPAFn orig_vkGIPA = nullptr;
static ProcFn orig_eglGPA = nullptr;
static void *(*orig_dlsym)(void *, const char *) = nullptr;
static void *(*orig_dlopen)(const char *, int) = nullptr;
static void *(*orig_dlopen_ext)(const char *, int, const android_dlextinfo *) = nullptr;

// ---------- spoofed functions ----------
static const GLubyte *my_glGetString(GLenum name) {
    if (name == GL_RENDERER) return (const GLubyte *)g_renderer.c_str();
    if (name == GL_VENDOR) return (const GLubyte *)g_vendor.c_str();
    return orig_glGetString ? orig_glGetString(name) : nullptr;
}

static void patch_props(VkPhysicalDeviceProperties *p) {
    if (!p) return;
    strncpy(p->deviceName, g_vkname.c_str(), VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1);
    p->deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE - 1] = 0;
    p->vendorID = g_vk_vendor_id;
}

static void my_vkGPDP(VkPhysicalDevice d, VkPhysicalDeviceProperties *p) {
    if (orig_vkGPDP) orig_vkGPDP(d, p);
    patch_props(p);
}

static void my_vkGPDP2(VkPhysicalDevice d, VkPhysicalDeviceProperties2 *p) {
    if (orig_vkGPDP2) orig_vkGPDP2(d, p);
    if (p) patch_props(&p->properties);
}

static void my_vkGPDP2KHR(VkPhysicalDevice d, VkPhysicalDeviceProperties2 *p) {
    if (orig_vkGPDP2KHR) orig_vkGPDP2KHR(d, p);
    else if (orig_vkGPDP2) orig_vkGPDP2(d, p);
    if (p) patch_props(&p->properties);
}

static PFN_vkVoidFunction my_vkGIPA(VkInstance, const char *);
static void *my_eglGPA(const char *);

// Given a function name and the real pointer, return our wrapper (if any).
static void *wrap_proc(const char *name, void *f) {
    if (!f || !name) return f;
    if (!strcmp(name, "glGetString")) {
        if (f != (void *)my_glGetString) orig_glGetString = (GetStringFn)f;
        return (void *)my_glGetString;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties")) {
        if (f != (void *)my_vkGPDP) orig_vkGPDP = (GPDPFn)f;
        return (void *)my_vkGPDP;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) {
        if (f != (void *)my_vkGPDP2) orig_vkGPDP2 = (GPDP2Fn)f;
        return (void *)my_vkGPDP2;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2KHR")) {
        if (f != (void *)my_vkGPDP2KHR) orig_vkGPDP2KHR = (GPDP2Fn)f;
        return (void *)my_vkGPDP2KHR;
    }
    return f;
}

static PFN_vkVoidFunction my_vkGIPA(VkInstance i, const char *name) {
    PFN_vkVoidFunction r = orig_vkGIPA ? orig_vkGIPA(i, name) : nullptr;
    return (PFN_vkVoidFunction)wrap_proc(name, (void *)r);
}

static void *my_eglGPA(const char *name) {
    void *r = orig_eglGPA ? orig_eglGPA(name) : nullptr;
    return wrap_proc(name, r);
}

static void *my_dlsym(void *h, const char *s) {
    void *r = orig_dlsym ? orig_dlsym(h, s) : nullptr;
    if (!r || !s) return r;
    if (!strcmp(s, "glGetString")) return wrap_proc(s, r);
    if (!strcmp(s, "vkGetInstanceProcAddr")) {
        if (r != (void *)my_vkGIPA) orig_vkGIPA = (GIPAFn)r;
        return (void *)my_vkGIPA;
    }
    if (!strcmp(s, "eglGetProcAddress")) {
        if (r != (void *)my_eglGPA) orig_eglGPA = (ProcFn)r;
        return (void *)my_eglGPA;
    }
    return r;
}

// ---------- hook installation ----------
static void hook_new_libs();

static void *my_dlopen(const char *path, int flags) {
    void *r = orig_dlopen ? orig_dlopen(path, flags) : nullptr;
    if (r && !t_in_hook) hook_new_libs();
    return r;
}

static void *my_dlopen_ext(const char *path, int flags, const android_dlextinfo *ext) {
    void *r = orig_dlopen_ext ? orig_dlopen_ext(path, flags, ext) : nullptr;
    if (r && !t_in_hook) hook_new_libs();
    return r;
}

static void hook_new_libs() {
    t_in_hook = true;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        FILE *f = fopen("/proc/self/maps", "r");
        if (f) {
            char line[1024];
            bool any = false;
            while (fgets(line, sizeof(line), f)) {
                unsigned long long s, e, off, inode;
                unsigned int maj, mnr;
                char perms[8];
                char path[512] = "";
                int n = sscanf(line, "%llx-%llx %7s %llx %x:%x %llu %511[^\n]", &s, &e, perms,
                               &off, &maj, &mnr, &inode, path);
                if (n < 7 || inode == 0) continue;
                auto key = std::make_pair(makedev(maj, mnr), (ino_t)inode);
                if (g_seen.count(key)) continue;
                g_seen.insert(key);

                const char *p = path;
                while (*p == ' ') p++;
                if (strstr(p, "/data/adb/")) continue;  // skip our own / module libs

                // dlopen hooks go into every library (the loader lives in system libs)
                g_api->pltHookRegister(key.first, key.second, "dlopen", (void *)my_dlopen,
                                       (void **)&orig_dlopen);
                g_api->pltHookRegister(key.first, key.second, "android_dlopen_ext",
                                       (void *)my_dlopen_ext, (void **)&orig_dlopen_ext);

                // GPU hooks only in the app's own libraries, never in system ones
                bool is_app = strstr(p, "/data/app/") || strstr(p, "/data/data/") ||
                              strstr(p, "/data/user/") || strstr(p, "/data/local/");
                if (is_app) {
                    g_api->pltHookRegister(key.first, key.second, "dlsym", (void *)my_dlsym,
                                           (void **)&orig_dlsym);
                    g_api->pltHookRegister(key.first, key.second, "glGetString",
                                           (void *)my_glGetString, (void **)&orig_glGetString);
                    g_api->pltHookRegister(key.first, key.second, "eglGetProcAddress",
                                           (void *)my_eglGPA, (void **)&orig_eglGPA);
                    g_api->pltHookRegister(key.first, key.second, "vkGetInstanceProcAddr",
                                           (void *)my_vkGIPA, (void **)&orig_vkGIPA);
                    g_api->pltHookRegister(key.first, key.second,
                                           "vkGetPhysicalDeviceProperties", (void *)my_vkGPDP,
                                           (void **)&orig_vkGPDP);
                    g_api->pltHookRegister(key.first, key.second,
                                           "vkGetPhysicalDeviceProperties2",
                                           (void *)my_vkGPDP2, (void **)&orig_vkGPDP2);
                    g_api->pltHookRegister(key.first, key.second,
                                           "vkGetPhysicalDeviceProperties2KHR",
                                           (void *)my_vkGPDP2KHR, (void **)&orig_vkGPDP2KHR);
                }
                any = true;
            }
            fclose(f);
            if (any) g_api->pltHookCommit();
        }
    }
    t_in_hook = false;
}

// ---------- module ----------
class GPUSpoofModule : public zygisk::ModuleBase {
public:
    void onLoad(Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
        g_api = api;
    }

    void preAppSpecialize(AppSpecializeArgs *args) override {
        // nice_name pode ser nulo (webview_zygote / app_zygote): nesse caso sai sem fazer nada
        if (!args || !args->nice_name) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        const char *nm = env_->GetStringUTFChars(args->nice_name, nullptr);
        if (!nm) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        std::string proc = nm;
        env_->ReleaseStringUTFChars(args->nice_name, nm);

        // Processos auxiliares (webview, sandbox, isolados) nunca sao alvo
        if (proc.find(':') != std::string::npos || proc.find("webview") != std::string::npos ||
            proc.find("sandboxed_process") != std::string::npos) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        load_config();
        for (auto &p : g_packages) {
            if (p == proc) enabled_ = true;
        }
        if (!enabled_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void postAppSpecialize(const AppSpecializeArgs *) override {
        if (!enabled_) return;
        LOGI("enabled: renderer=%s", g_renderer.c_str());
        hook_new_libs();
    }

private:
    Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool enabled_ = false;

    void load_config() {
        int dirfd = api_->getModuleDir();
        int fd = openat(dirfd, "config.txt", O_RDONLY);
        if (fd < 0) return;
        FILE *f = fdopen(fd, "r");
        if (!f) {
            close(fd);
            return;
        }
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
                s.pop_back();
            if (s.empty() || s[0] == '#') continue;
            size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = s.substr(0, eq), v = s.substr(eq + 1);
            if (k == "renderer") g_renderer = v;
            else if (k == "vendor") g_vendor = v;
            else if (k == "vkname") g_vkname = v;
            else if (k == "package") g_packages.push_back(v);
        }
        fclose(f);
    }
};

REGISTER_ZYGISK_MODULE(GPUSpoofModule)
