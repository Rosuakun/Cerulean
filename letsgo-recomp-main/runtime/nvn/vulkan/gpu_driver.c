// Which Vulkan driver the renderer runs on (Android).
//
// Default: the system driver (libvulkan.so, the vendor's driver behind it). A custom driver (Mesa Turnip, other
// Qualcomm builds: the usual adrenotools package, a .so plus meta.json) is loaded with libadrenotools, which opens a
// private copy of the Vulkan loader in a linker namespace of its own and points it at the custom driver. Every Vulkan
// call goes through volk's function pointers (vk.h), initialised from the chosen driver's vkGetInstanceProcAddr
// (device.c ui_window_init).
//
//  - Installed drivers live in <data root>/gpu_drivers/<name>/ (internal storage: dlopen refuses shared storage).
//    Cerulean's GPU driver section imports a driver zip there (android ModImporter.importDriver).
//  - The choice: larecomp.ini gpu_driver = <name> (empty: system), overridden by LARECOMP_GPU_DRIVER (larecomp.env:
//    a folder name, an absolute folder, or "system"). It applies when the game process starts.
//  - When the custom driver cannot be opened, or device.c cannot make an instance / device with it, the system
//    driver is used and the reason logged, so a bad driver never stops the game.
//  - Crash guard: gpu_drivers/.booting names the custom driver while a start on it is under way (removed after the
//    first frames: gpu_driver_booted). Found at the next start, the setting goes back to the system driver.
#ifdef LGPE_VOLK
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <adrenotools/driver.h>

#include "../../paths.h"
#include "../../rt.h"
#include "../../settings.h"
#include "vk.h"

static char active[128];  // "" = system
static char marker[1100];
static char lib_path[1400];  // the custom driver's library (gpu_driver_mapped)

const char *gpu_driver_active(void) { return active; }

void gpu_driver_booted(void) {
    if (marker[0]) unlink(marker), marker[0] = 0;
}

// "libraryName" from meta.json, else the first .so in the folder
static bool driver_library(const char *dir, char *out, size_t cap) {
    char p[1200];
    snprintf(p, sizeof p, "%s/meta.json", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        char js[8192];
        size_t n = fread(js, 1, sizeof js - 1, f);
        fclose(f);
        js[n] = 0;
        const char *k = strstr(js, "\"libraryName\"");
        const char *c = k ? strchr(k + 13, ':') : NULL;
        const char *q = c ? strchr(c, '"') : NULL;
        const char *e = q ? strchr(q + 1, '"') : NULL;
        if (e && e > q + 1 && (size_t)(e - q - 1) < cap && !memchr(q + 1, '/', (size_t)(e - q - 1))) {
            memcpy(out, q + 1, (size_t)(e - q - 1));
            out[e - q - 1] = 0;
            return true;
        }
    }
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l > 3 && !strcmp(e->d_name + l - 3, ".so") && l < cap) {
            memcpy(out, e->d_name, l + 1);
            closedir(d);
            return true;
        }
    }
    if (d) closedir(d);
    return false;
}

static PFN_vkGetInstanceProcAddr open_custom(const char *name) {
    char dir[1100], lib[256], hooks[1100] = "";
    if (name[0] == '/') snprintf(dir, sizeof dir, "%s%s", name, name[strlen(name) - 1] == '/' ? "" : "/");
    else snprintf(dir, sizeof dir, "%s/gpu_drivers/%s/", rt_data_root(), name);
    Dl_info di;  // libadrenotools' hook libraries sit beside this one (the extracted nativeLibraryDir)
    if (dladdr((void *)open_custom, &di) && di.dli_fname) {
        snprintf(hooks, sizeof hooks, "%s", di.dli_fname);
        char *s = strrchr(hooks, '/');
        if (s) s[1] = 0;
    }
    if (!driver_library(dir, lib, sizeof lib)) {
        LOG("[gpu] driver %s: not installed (no .so in %s)\n", name, dir);
        return NULL;
    }
    if (!hooks[0] || strstr(hooks, ".apk!")) {
        LOG("[gpu] driver %s: the native libraries are not extracted (%s)\n", name, hooks);
        return NULL;
    }
    void *h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, NULL, hooks, dir, lib, NULL, NULL);
    PFN_vkGetInstanceProcAddr gipa = h ? (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr") : NULL;
    if (!gipa) {
        const char *err = dlerror();
        LOG("[gpu] driver %s: libadrenotools could not open %s%s (%s)\n", name, dir, lib, err ? err : "no handle");
        return NULL;
    }
    LOG("[gpu] driver %s: opened %s%s\n", name, dir, lib);
    snprintf(lib_path, sizeof lib_path, "%s%s", dir, lib);
    return gipa;
}

// With the system driver, or the custom driver's library in this process: libadrenotools hands back its private loader
// even when the custom library cannot be loaded (not an ELF, wrong architecture), and that loader then quietly runs the
// stock driver. The library is in place once an instance exists (device.c checks then).
bool gpu_driver_mapped(void) {
    if (!active[0]) return true;
    FILE *f = fopen("/proc/self/maps", "r");
    char line[2048];
    bool found = false;
    while (f && !found && fgets(line, sizeof line, f)) found = strstr(line, lib_path) != NULL;
    if (f) fclose(f);
    return found;
}

PFN_vkGetInstanceProcAddr gpu_driver_open(bool system) {
    active[0] = 0;
    gpu_driver_booted();
    if (!system) {
        const char *env = getenv("LARECOMP_GPU_DRIVER");
        const char *name = env && env[0] ? env : g_settings.gpu_driver;
        if (!strcmp(name, "system")) name = "";
        char gdir[1100];
        snprintf(gdir, sizeof gdir, "%s/gpu_drivers", rt_data_root());
        snprintf(marker, sizeof marker, "%s/.booting", gdir);
        FILE *f = fopen(marker, "r");
        char last[128] = "";
        if (f) {
            if (!fgets(last, sizeof last, f)) last[0] = 0;
            fclose(f);
            last[strcspn(last, "\r\n")] = 0;
            unlink(marker);
        }
        if (name[0] && !strcmp(last, name)) {
            LOG("[gpu] driver %s: the last start on it ended before its first frames: the system driver this time\n", name);
            if (!env || !env[0]) {  // (the setting goes back; the env override stays the tester's to change)
                g_settings.gpu_driver[0] = 0;
                settings_store("gpu_driver", "");
            }
            name = "";
        }
        marker[0] = 0;
        if (name[0]) {
            mkdir(gdir, 0700);
            snprintf(marker, sizeof marker, "%s/.booting", gdir);
            f = fopen(marker, "w");
            if (f) fprintf(f, "%s\n", name), fclose(f);
            else marker[0] = 0;
            PFN_vkGetInstanceProcAddr gipa = open_custom(name);
            if (gipa) {
                snprintf(active, sizeof active, "%s", name);
                return gipa;
            }
            gpu_driver_booted();
            LOG("[gpu] using the system driver instead\n");
        }
    }
    void *h = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    PFN_vkGetInstanceProcAddr gipa = h ? (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr") : NULL;
    LOG("[gpu] driver: system%s\n", gipa ? "" : " (libvulkan.so not usable)");
    return gipa;
}

// ---- Cerulean's GPU driver section (android GameActivity / CeruleanSidebar)
#include <jni.h>

// The setting: the folder name of gpu_drivers/ the next start uses ("" = the system driver).
JNIEXPORT jstring JNICALL Java_dev_lgpe_port_GameActivity_nativeGpuDriver(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, g_settings.gpu_driver);
}

JNIEXPORT void JNICALL Java_dev_lgpe_port_GameActivity_nativeGpuDriverSet(JNIEnv *env, jclass cls, jstring name) {
    (void)cls;
    const char *s = (*env)->GetStringUTFChars(env, name, NULL);
    if (!s) return;
    if (!strchr(s, '/') && !strstr(s, "..")) {
        snprintf(g_settings.gpu_driver, sizeof g_settings.gpu_driver, "%s", s);
        settings_store("gpu_driver", g_settings.gpu_driver);
        LOG("[gpu] driver for the next start: %s\n", s[0] ? s : "system");
    }
    (*env)->ReleaseStringUTFChars(env, name, s);
}

// What runs now: "<folder or empty>\n<the driver's own name and version>"; the folder is the env override's value
// when that chose the driver.
JNIEXPORT jstring JNICALL Java_dev_lgpe_port_GameActivity_nativeGpuDriverActive(JNIEnv *env, jclass cls) {
    (void)cls;
    char t[600];
    VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    if (g_vk.phys) {
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    }
    dp.driverInfo[strcspn(dp.driverInfo, "\r\n")] = 0;  // (Qualcomm's runs over several lines)
    snprintf(t, sizeof t, "%s\n%s%s%s", active, dp.driverName, dp.driverInfo[0] ? " " : "", dp.driverInfo);
    return (*env)->NewStringUTF(env, t);
}
#endif
