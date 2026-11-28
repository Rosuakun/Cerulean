#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#include <dwmapi.h>
#endif

#include "../../paths.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "vk.h"
#include "fsr3.h"
#include "../output_scale.h"
#include "../renderer.h"
#include "../../perf.h"

VkG g_vk;
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    static int n;
    if (sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && n++ < 500) LOG("[vk] %s\n", d->pMessage);
    return VK_FALSE;
}

// A custom driver (gpu_driver.c) is being tried: what would stop the game logs why and returns false instead, and
// ui_window_init falls back to the system driver.
static bool vk_soft;
#define VK_SOFT_FAIL(...) do { if (vk_soft) { LOG("[gpu] custom driver: " __VA_ARGS__); return false; } FATAL(__VA_ARGS__); } while (0)

// LARECOMP_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static bool create_instance(void) {
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[16];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
    bool validate = getenv("LARECOMP_VK_VALIDATION") != NULL;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "LARecomp",
                             .pEngineName = "LARecomp", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    VkResult r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        ci.enabledExtensionCount--;
        validate = false;
        r = vkCreateInstance(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) VK_SOFT_FAIL("vkCreateInstance: %d (is a Vulkan 1.3 driver installed?)\n", r);
#ifdef LGPE_VOLK
    volkLoadInstance(g_vk.inst);
#endif
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
    return true;
}

bool g_pipe_exec_stats;  // LARECOMP_PIPE_STATS and the driver has VK_KHR_pipeline_executable_properties

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

// Discrete GPU first (LARECOMP_GPU=<index> picks one), needs Vulkan 1.3 and a queue that can present.
static bool pick_device(void) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &n, NULL);
    if (!n) VK_SOFT_FAIL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vkEnumeratePhysicalDevices(g_vk.inst, &n, pd);
    int want = getenv("LARECOMP_GPU") ? atoi(getenv("LARECOMP_GPU")) : -1, best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if ((int)i == want) score = 100;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) { free(pd); VK_SOFT_FAIL("no Vulkan 1.3 device\n"); }
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    free(qp);
    if (g_vk.qfam == UINT32_MAX) VK_SOFT_FAIL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
    // which driver this is, by its own account (a custom driver's package name can say anything)
    VkPhysicalDeviceDriverProperties dp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    dp.driverInfo[strcspn(dp.driverInfo, "\r\n")] = 0;  // (Qualcomm's runs over several lines)
    uint32_t dv = g_vk.props.driverVersion;
    LOG("[vk] driver: %s (%s), id %d, version %#x, api %u.%u.%u, conformance %u.%u.%u.%u%s%s%s\n", dp.driverName, dp.driverInfo,
        (int)dp.driverID, dv, VK_API_VERSION_MAJOR(g_vk.props.apiVersion), VK_API_VERSION_MINOR(g_vk.props.apiVersion),
        VK_API_VERSION_PATCH(g_vk.props.apiVersion), dp.conformanceVersion.major, dp.conformanceVersion.minor,
        dp.conformanceVersion.subminor, dp.conformanceVersion.patch,
#ifdef LGPE_VOLK
        gpu_driver_active()[0] ? " - custom driver " : " - system driver", gpu_driver_active(), ""
#else
        "", "", ""
#endif
    );
    return true;
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++ || !g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) != VK_SUCCESS && 0) return;
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

static bool g_present_log;
static VkQueue present_q;  // the queue the scheduled images are presented on (create_device): the second, or the only one
// The swapchain is used by two threads with frame interpolation (acquire: the render thread; present: present_main), and
// Vulkan wants both externally synchronised: sc_lk around each call. Acquiring never waits holding it (vk_frame_begin).
static pthread_mutex_t sc_lk = PTHREAD_MUTEX_INITIALIZER;
static volatile bool g_sc_stale;  // (the present thread saw the swapchain out of date: the render thread recreates it)
static uint64_t g_sc_gen;  // swapchain generation (images acquired from an older one are not presented)
#ifdef __ANDROID__
static atomic_bool surface_suspended, surface_lost;
static bool sc_compositor_rotates;
static bool trace_present;
static uint64_t trace_submit_ns, trace_wsi_ns, trace_recreate_ns;
static VkResult trace_wsi_result;
static bool g_disp_timing;  // VK_GOOGLE_display_timing
static PFN_vkGetPastPresentationTimingGOOGLE p_past_timing;
static bool sc_locked;  // the swapchain was made for display-locked pacing (FIFO)
#endif

static char pcache_path[200] = "cache/vk_pipelines.bin";  // (a custom driver keeps a cache of its own)

static bool create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[12];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    // LARECOMP_PRESENT_LOG=<file>: when each window image reached the screen (present_log_*: VK_KHR_present_wait)
    g_present_log = getenv("LARECOMP_PRESENT_LOG") && has_ext(ep, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                    has_ext(ep, ne, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    if (g_present_log) ext[n_ext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME, ext[n_ext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
    else if (getenv("LARECOMP_PRESENT_LOG")) LOG("[vk] LARECOMP_PRESENT_LOG: the driver has no VK_KHR_present_wait\n");
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    // LARECOMP_PIPE_STATS: what the driver says about each compiled shader (registers, spills, ...), exec.c pipe_exec_report
    g_pipe_exec_stats = getenv("LARECOMP_PIPE_STATS") && has_ext(ep, ne, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    if (g_pipe_exec_stats) ext[n_ext++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
    else if (getenv("LARECOMP_PIPE_STATS")) LOG("[vk] LARECOMP_PIPE_STATS: the driver has no VK_KHR_pipeline_executable_properties\n");
    g_fault_ext = fault;
#ifdef __ANDROID__
    // When each window image reached the panel and when it may (display-locked pacing: present_swap_image)
    g_disp_timing = has_ext(ep, ne, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if (g_disp_timing) ext[n_ext++] = VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME;
    LOG("[vk] VK_GOOGLE_display_timing: %s\n", g_disp_timing ? "yes" : "no");
#endif
    free(ep);

    // features the backend relies on (all present on current desktop drivers)
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = VK_TRUE, .shaderTerminateInvocation = VK_TRUE,
                                            .maintenance4 = VK_TRUE,
                                            .pNext = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .timelineSemaphore = VK_TRUE, .shaderInt8 = VK_TRUE, .samplerMirrorClampToEdge = VK_TRUE,
                                            .uniformAndStorageBuffer8BitAccess = VK_TRUE, .storageBuffer8BitAccess = VK_TRUE,
                                            .scalarBlockLayout = VK_TRUE, .pNext = &f13};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .storageBuffer16BitAccess = VK_TRUE, .pNext = &f12};
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR, .pipelineExecutableInfo = VK_TRUE,
        .pNext = f.pNext};
    if (g_pipe_exec_stats) f.pNext = &pe;
    VkPhysicalDevicePresentWaitFeaturesKHR pw = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR,
                                                 .presentWait = VK_TRUE, .pNext = f.pNext};
    VkPhysicalDevicePresentIdFeaturesKHR pid = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
                                                .presentId = VK_TRUE, .pNext = &pw};
    if (g_present_log) f.pNext = &pid;
#ifdef __ANDROID__
    // Mobile drivers expose fewer optional features than the desktop baseline.
    // Keep the same query chain, then request only the features the driver reports.
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &f);
    memset(&f.features, 0, sizeof f.features);
    if (!f13.dynamicRendering || !f13.synchronization2 || !f12.timelineSemaphore)
        VK_SOFT_FAIL("Vulkan driver lacks dynamic rendering, synchronization2, or timeline semaphores\n");
    LOG("[vk] optional features: int8=%u storage8=%u storage16=%u scalar layout=%u demote=%u terminate=%u\n",
        f12.shaderInt8, f12.storageBuffer8BitAccess, f11.storageBuffer16BitAccess,
        f12.scalarBlockLayout, f13.shaderDemoteToHelperInvocation, f13.shaderTerminateInvocation);
    g_vk.divisor = g_vk.divisor && div.vertexAttributeInstanceRateDivisor;
    g_vk.custom_border = g_vk.custom_border && cbc.customBorderColors && cbc.customBorderColorWithoutFormat;
    g_fault_ext = g_fault_ext && ff.deviceFault;
    g_pipe_exec_stats = g_pipe_exec_stats && pe.pipelineExecutableInfo;
    g_present_log = g_present_log && pw.presentWait && pid.presentId;
#endif
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    b->samplerAnisotropy = h->samplerAnisotropy;
    b->textureCompressionBC = h->textureCompressionBC;
    b->shaderInt64 = h->shaderInt64;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->pipelineStatisticsQuery = h->pipelineStatisticsQuery;  // (LARECOMP_GPUPROF_STATS: invocations per draw)
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    if (getenv("LARECOMP_NO_ROBUST")) b->robustBufferAccess = VK_FALSE;  // (research: what the bounds checks cost)
    b->shaderClipDistance = h->shaderClipDistance;
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    static const float prio[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    // two queues when the family has them: the second only presents (device.c present_q: the scheduled images of frame
    // interpolation, drawn ahead and presented at their time without waiting behind the next frame's work)
    uint32_t nqf = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, NULL);
    VkQueueFamilyProperties qfp[16];
    if (nqf > 16) nqf = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nqf, qfp);
    uint32_t nqueues = g_vk.qfam < nqf && qfp[g_vk.qfam].queueCount >= 2 ? 2 : 1;
    VkDeviceQueueCreateInfo qi[1] = {{.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.qfam,
                                      .queueCount = nqueues, .pQueuePriorities = prio}};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f, .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VkResult dr = vkCreateDevice(g_vk.phys, &di, NULL, &g_vk.dev);
    if (dr != VK_SUCCESS) { g_vk.dev = VK_NULL_HANDLE; VK_SOFT_FAIL("vkCreateDevice failed: %d\n", dr); }
#ifdef LGPE_VOLK
    volkLoadDevice(g_vk.dev);  // direct device calls, without the loader's dispatch
#endif
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    present_q = g_vk.queue;
    if (nqueues == 2 && !getenv("LARECOMP_ONE_QUEUE")) vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 1, &present_q);
    LOG("[vk] %s\n", present_q != g_vk.queue ? "a second queue for presenting" : "one queue");
#ifdef __ANDROID__
    if (g_disp_timing)
        p_past_timing = (PFN_vkGetPastPresentationTimingGOOGLE)vkGetDeviceProcAddr(g_vk.dev, "vkGetPastPresentationTimingGOOGLE");
    g_disp_timing = g_disp_timing && p_past_timing;
    perf_init();
    perf_set_refresh_hz(g_settings.display_hz);
#endif

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = VK_API_VERSION_1_3};
#ifdef LGPE_VOLK
    VmaVulkanFunctions vf = {.vkGetInstanceProcAddr = vkGetInstanceProcAddr, .vkGetDeviceProcAddr = vkGetDeviceProcAddr};
    ai.pVulkanFunctions = &vf;  // (vma.cpp: no prototypes; VMA fetches the rest through these)
#endif
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));

    // pipeline cache: cache/vk_pipelines.bin (written by vk_pipeline_cache_save)
    size_t sz = 0;
    void *data = NULL;
#ifdef LGPE_VOLK
    if (gpu_driver_active()[0]) {
        snprintf(pcache_path, sizeof pcache_path, "cache/vk_pipelines-%.120s.bin", gpu_driver_active());
        for (char *c = pcache_path + 6; *c; c++) if (*c == '/') *c = '_';  // (an absolute folder from LARECOMP_GPU_DRIVER)
    }
#endif
    FILE *fp = fopen(pcache_path, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    // another driver's (or driver version's) cache is not handed to this one: header length, version, vendor, device, UUID
    if (sz && (sz < 32 || memcmp((uint8_t *)data + 16, g_vk.props.pipelineCacheUUID, VK_UUID_SIZE))) {
        LOG("[vk] %s is from another driver: not used\n", pcache_path);
        sz = 0;
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
    return true;
}

void vk_pipeline_cache_save(void) {  // (exit and exec.c's periodic save: one writer of the .tmp at a time)
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    size_t sz = 0;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) != VK_SUCCESS || !sz) { pthread_mutex_unlock(&lock); return; }
    void *data = malloc(sz);
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
        mkdir("cache", 0755);
        char tmp[220];
        snprintf(tmp, sizeof tmp, "%s.tmp", pcache_path);
        FILE *f = fopen(tmp, "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            fclose(f);
            if (ok) { remove(pcache_path); rename(tmp, pcache_path); }
        }
    }
    free(data);    pthread_mutex_unlock(&lock);
}

// ================================================================== swapchain
static VkSemaphore *done_sem;

static void destroy_swapchain(void) {
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
        vkDestroySemaphore(g_vk.dev, done_sem[i], NULL);
    }
    free(g_vk.sc_images);
    free(g_vk.sc_views);
    free(done_sem);
    if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.dev, g_vk.swapchain, NULL);
    g_vk.sc_images = NULL;
    g_vk.sc_views = NULL;
    done_sem = NULL;
    g_vk.swapchain = VK_NULL_HANDLE;
    g_vk.sc_count = 0;
}

static VkPresentModeKHR present_mode(void) {
#ifdef __ANDROID__
    // Display-locked pacing (perf_pace_locked, the default): FIFO, each game frame given the vsync it is to be shown at
    // (present_swap_image). The game paces itself to whole vsyncs of the panel, so the queue stays short.
    sc_locked = perf_pace_locked() && !getenv("LARECOMP_VK_PRESENT");
    if (sc_locked) return VK_PRESENT_MODE_FIFO_KHR;
#endif
    // MAILBOX by default: the game paces itself (vi.c's emulated 60 Hz vsync), and with FIFO every submission
    // queued behind the one waiting for a window image, so the game's fence waits followed the presentation engine:
    // a throttled / captured / busy compositor slowed the whole game (4-21 fps with the GPU mostly idle; mailbox:
    // 60). No tearing. LARECOMP_VK_PRESENT=fifo|immediate|mailbox to choose.
    const char *e = getenv("LARECOMP_VK_PRESENT");
    VkPresentModeKHR want = !e || !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

static void create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult capabilities = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
#ifdef __ANDROID__
    if (capabilities == VK_ERROR_SURFACE_LOST_KHR || capabilities == VK_ERROR_OUT_OF_DATE_KHR) {
        atomic_store(&surface_lost, true);
        return;
    }
#endif
    VK_CHECK(capabilities);
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return;  // minimised
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    // (+ 5: frame interpolation keeps a present's images drawn and acquired until their time - device.c backend_present)
    uint32_t count = caps.minImageCount + 5;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
#ifdef __ANDROID__
    // Display-locked FIFO: one image on screen, one queued, one being drawn and a spare - a deeper queue only adds
    // latency, and the pacing keeps it from filling.
    if (perf_pace_locked() && !getenv("LARECOMP_VK_PRESENT")) {
        count = caps.minImageCount + 1 > 4 ? caps.minImageCount + 1 : 4;
        if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    }
#endif
    VkSwapchainKHR old = g_vk.swapchain;
    VkSurfaceTransformFlagBitsKHR transform = caps.currentTransform;
#ifdef __ANDROID__
    // The renderer writes in window orientation. Let the compositor rotate the surface.
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
        transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#endif
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = transform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VkSwapchainKHR next;
    VkResult result = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &next);
#ifdef __ANDROID__
    if (result == VK_ERROR_SURFACE_LOST_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
        atomic_store(&surface_lost, true);
        return;
    }
#endif
    VK_CHECK(result);
    destroy_swapchain();
    g_vk.swapchain = next;
#ifdef __ANDROID__
    sc_compositor_rotates = transform != caps.currentTransform;
#endif
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    VK_CHECK(vkGetSwapchainImagesKHR(g_vk.dev, next, &g_vk.sc_count, NULL));
    g_vk.sc_images = calloc(g_vk.sc_count, sizeof *g_vk.sc_images);
    g_vk.sc_views = calloc(g_vk.sc_count, sizeof *g_vk.sc_views);
    done_sem = calloc(g_vk.sc_count, sizeof *done_sem);
    if (!g_vk.sc_images || !g_vk.sc_views || !done_sem) FATAL("Cannot allocate swapchain image state\n");
    VK_CHECK(vkGetSwapchainImagesKHR(g_vk.dev, next, &g_vk.sc_count, g_vk.sc_images));
#ifdef __ANDROID__
    static uint32_t previous_count;
    static VkSurfaceTransformFlagBitsKHR previous_transform;
    if (g_vk.sc_count != previous_count || transform != previous_transform) {
        LOG("[vk] swapchain offers %u images, transform %#x (current %#x)\n", g_vk.sc_count, transform, caps.currentTransform);
        previous_count = g_vk.sc_count;
        previous_transform = transform;
    }
#endif
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
}

static bool make_surface(void) {
#ifdef LGPE_VOLK
    struct ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    if (!nw) { LOG("[vk] no Android window for the surface\n"); return false; }
    VkAndroidSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = nw};
    VkResult r = vkCreateAndroidSurfaceKHR(g_vk.inst, &ci, NULL, &g_vk.surface);
    if (r != VK_SUCCESS) { LOG("[vk] vkCreateAndroidSurfaceKHR: %d\n", r); g_vk.surface = VK_NULL_HANDLE; return false; }
    return true;
#else
    if (SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) return true;
    LOG("[vk] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    return false;
#endif
}

static void recreate_swapchain(void) {
    pthread_mutex_lock(&sc_lk);
    vkDeviceWaitIdle(g_vk.dev);
#ifdef __ANDROID__
    if (atomic_exchange(&surface_lost, false)) {
        destroy_swapchain();
        if (g_vk.surface) vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);
        g_vk.surface = VK_NULL_HANDLE;
        if (!make_surface()) {
            atomic_store(&surface_lost, true);
            pthread_mutex_unlock(&sc_lk);
            return;
        }
    }
#endif
    create_swapchain();
    g_sc_gen++;
    g_sc_stale = false;
    pthread_mutex_unlock(&sc_lk);
}
// Acquire a window image without waiting while holding sc_lk (the present thread may need it to free one)
static VkResult acquire_image(VkSemaphore sem, uint32_t *img) {
    for (int tries = 0;; tries++) {
        pthread_mutex_lock(&sc_lk);
        VkResult r = vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, 0, sem, VK_NULL_HANDLE, img);
        pthread_mutex_unlock(&sc_lk);
        if (r != VK_NOT_READY && r != VK_TIMEOUT) return r;
        if (tries > 20000) return r;  // (~4 s: something is wrong; the caller skips the image)
        SDL_DelayPrecise(200000);
    }
}

// ================================================================== frames (start screen and game)
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 10
static VkSemaphore acquire_sem[FRAMES];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok; } Frame;
static Frame cur_frame;

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
bool vk_frame_begin(const float clear[4]) {
    cur_frame.ok = false;
#ifdef LGPE_VOLK
    static int frames;  // (gpu_driver.c: the custom driver got through its start)
    if (frames < 600 && ++frames == 600) gpu_driver_booted();
#endif
#ifdef __ANDROID__
    if (atomic_load(&surface_suspended)) return false;
    if (atomic_load(&surface_lost)) recreate_swapchain();
    if (atomic_load(&surface_lost)) return false;
#endif
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (!w || !h) return false;  // minimised
    if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height) recreate_swapchain();
    if (!g_vk.swapchain) return false;
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    vk_wait_seq(slot_seq[slot]);
    if (g_sc_stale) recreate_swapchain();
    VkResult r = acquire_image(acquire_sem[slot], &cur_frame.image);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain();
        if (!g_vk.swapchain) return false;
        r = acquire_image(acquire_sem[slot], &cur_frame.image);
    }
#ifdef __ANDROID__
    if (r == VK_ERROR_SURFACE_LOST_KHR) atomic_store(&surface_lost, true);
#endif
    static unsigned acquire_fails;  // (a window the driver keeps reporting out of date: logged once per 600, not every frame)
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        if (acquire_fails++ % 600 == 0) LOG("[vk] acquire failed: %d (%u times)\n", r, acquire_fails);
        return false;
    }
    acquire_fails = 0;
    if (trace) LOG("[vk] acquired image %u\n", cur_frame.image);
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    VkCommandBuffer cb = vk_cmd();
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                    .clearValue.color.float32 = {clear[0], clear[1], clear[2], clear[3]}};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    return true;
}

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok) vkCmdEndRendering(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = g_vk.sc_views[cur_frame.image],
                                    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_vk.sc_extent}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// LARECOMP_PRESENT_LOG=<file>: each window image's present call and the time it reached the screen (a thread waits
// for each with vkWaitForPresentKHR): "id,frame,image,nimg,present_ms,shown_ms" (ms since the first image)
static struct { uint64_t id, frame, t; int image, nimg; } pl_q[256];
static uint64_t pl_head, pl_tail, pl_id, pl_t0;
static pthread_mutex_t pl_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pl_cv = PTHREAD_COND_INITIALIZER;
static void *present_log_main(void *arg) {
    { extern void perf_thread_name(const char *); perf_thread_name("lgpe-presentlog"); }
    FILE *f = arg;
    PFN_vkWaitForPresentKHR wait = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(g_vk.dev, "vkWaitForPresentKHR");
    fputs("id,frame,image,nimg,present_ms,shown_ms\n", f);
    for (;;) {
        pthread_mutex_lock(&pl_lk);
        while (pl_head == pl_tail) pthread_cond_wait(&pl_cv, &pl_lk);
        __typeof__(pl_q[0]) e = pl_q[pl_head % 256];
        pthread_mutex_unlock(&pl_lk);
        VkResult r = wait(g_vk.dev, g_vk.swapchain, e.id, 200000000);
        uint64_t now = SDL_GetTicksNS();
        pthread_mutex_lock(&pl_lk);
        pl_head++;
        pthread_mutex_unlock(&pl_lk);
        fprintf(f, "%llu,%llu,%d,%d,%.3f,%.3f%s\n", (unsigned long long)e.id, (unsigned long long)e.frame, e.image, e.nimg,
                (e.t - pl_t0) / 1e6, (now - pl_t0) / 1e6, r == VK_SUCCESS ? "" : ",fail");
        if (e.id % 64 == 0) fflush(f);
    }
    return NULL;
}
static uint64_t pl_frame; static int pl_image, pl_nimg;
void vk_present_log_tag(uint64_t frame, int image, int nimg) { pl_frame = frame, pl_image = image, pl_nimg = nimg; }

#ifdef __ANDROID__
// ---- display-locked pacing and display feedback (VK_GOOGLE_display_timing)
// Each game frame gets a target vsync: a whole number of vsyncs (the game's pacing period over the panel's) after the
// last frame's target, never earlier than the pipeline can have it on screen (now + the measured latency), on the
// choreographer's vsync grid. desiredPresentTime is half a vsync before it: the compositor shows it at that vsync and
// not before - a frame finished early waits instead of cutting the one before it short (1/3 vsyncs instead of 2/2 at
// 30 fps), and a late one goes at the next vsync it can, the cadence restarting from there.
// The feedback (actual times, from vkGetPastPresentationTimingGOOGLE a few frames later) is the panel's truth: the
// latency estimate, the debug.lgpe.framecsv display.csv rows and the "[pace]" log line every 10 s.
static uint32_t dt_id;
static struct { uint64_t call, desired, frame; } dt_ring[128];
static uint64_t pace_target, pace_lat;  // the last frame's target vsync; present call to earliest on-screen time
static uint64_t dt_prev_actual, dt_hist[8], dt_n, dt_late, dt_t0, dt_log_at;
static FILE *disp_csv;
static uint64_t pace_desired(uint64_t now) {
    uint64_t vb, r;
    if (!perf_vsync_grid(&vb, &r)) return 0;
    extern volatile uint64_t g_pace_period_ns;
    uint64_t n = (g_pace_period_ns + r / 2) / r;
    if (!n) n = 1;
    if (!pace_lat) pace_lat = 2 * r;
    uint64_t earliest = now + pace_lat + r / 4;  // (a quarter vsync of safety over the measured latency)
    uint64_t target = pace_target ? pace_target + n * r : earliest;
    // More than a vsync and a half of slack for a second's frames in a row: the frames have been waiting in the queue
    // (after a stall, or a latency spike that has passed) - back to the earliest, in one step (one frame shown short,
    // once, instead of a short frame per vsync of slack). (At least 25 ms: a vsync and a half of a panel at 120 Hz is
    // less than the frame's own period at 60 fps, the queue's ordinary depth there.)
    static int slack_frames;
    uint64_t slack = r + r / 2 > 25000000ull ? r + r / 2 : 25000000ull;
    if (target > earliest + slack) {
        if (++slack_frames >= 30) target = earliest, slack_frames = 0;
    } else slack_frames = 0;
    if (target < earliest) target = earliest;
    if (target > vb) target = vb + (target - vb + r / 2) / r * r;  // (the nearest vsync of the grid)
    pace_target = target;
    return target - r / 2;
}
// Images on screen and those held 2+ vsyncs, as the panel reports them (exec.c: the 60 fps scenes' in-between images
// rendered smaller when they miss their vsync)
volatile uint64_t g_disp_shown, g_disp_held;
static void disp_timing_poll(void) {  // (sc_lk)
    VkPastPresentationTimingGOOGLE t[16];
    uint32_t n = 16;
    if (p_past_timing(g_vk.dev, g_vk.swapchain, &n, t) < 0) return;
    uint64_t vb, r;
    if (!perf_vsync_grid(&vb, &r)) r = 16666667;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = t[i].presentID;
        if (!id || dt_id - id >= 128) continue;
        __typeof__(dt_ring[0]) *e = &dt_ring[id % 128];
        uint64_t actual = t[i].actualPresentTime, earliest = t[i].earliestPresentTime;
        // The latency estimate, from the present call to the earliest vsync it could have made: the vsync it was shown
        // at less the margin it was ready by (presentMargin; Android reports earliestPresentTime as the actual time, so
        // that one says nothing). Rises at once, falls slowly.
        // The estimate is the 90th percentile of the last 32 (one slow frame does not move it; a slower pipeline does).
        uint64_t ready = actual > t[i].presentMargin ? actual - t[i].presentMargin : 0, s = ready > e->call ? ready - e->call : 0;
        if (s && s < 500000000ull) {
            static uint64_t lat_s[32];
            static unsigned lat_n;
            lat_s[lat_n++ % 32] = s;
            unsigned k = lat_n < 32 ? lat_n : 32;
            uint64_t v[32];
            memcpy(v, lat_s, sizeof v);
            for (unsigned x = 1; x < k; x++)
                for (unsigned y = x; y > 0 && v[y - 1] > v[y]; y--) { uint64_t tmp = v[y]; v[y] = v[y - 1]; v[y - 1] = tmp; }
            pace_lat = v[(k * 9) / 10 < k ? (k * 9) / 10 : k - 1];
        }
        if (!dt_t0) dt_t0 = e->call;
        uint64_t iv = dt_prev_actual && actual > dt_prev_actual ? actual - dt_prev_actual : 0;
        int vs = iv ? (int)((iv + r / 2) / r) : 0;
        if (iv) dt_hist[vs < 7 ? vs : 7]++, dt_n++, g_disp_shown++, g_disp_held += vs >= 2;
        if (e->desired && actual > e->desired + r) dt_late++;
        if (disp_csv)
            fprintf(disp_csv, "%u,%llu,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%.3f\n", id, (unsigned long long)e->frame,
                    (e->call - dt_t0) / 1e6, e->desired ? (e->desired - dt_t0) / 1e6 : 0.0, earliest ? (earliest - dt_t0) / 1e6 : 0.0,
                    (actual - dt_t0) / 1e6, iv / 1e6, vs, t[i].presentMargin / 1e6);
        dt_prev_actual = actual;
    }
    uint64_t now = perf_now_ns();
    if (!dt_log_at) dt_log_at = now + 10000000000ull;
    if (now >= dt_log_at && dt_n) {
        dt_log_at = now + 10000000000ull;
        extern volatile uint64_t g_pace_period_ns;
        LOG("[pace] %llu frames on screen (period %.2f ms, panel %.2f Hz): vsyncs per frame 1:%llu 2:%llu 3:%llu 4:%llu 5+:%llu; "
            "late %llu; latency %.1f ms\n", (unsigned long long)dt_n, g_pace_period_ns / 1e6, 1e9 / r,
            (unsigned long long)dt_hist[1], (unsigned long long)dt_hist[2], (unsigned long long)dt_hist[3], (unsigned long long)dt_hist[4],
            (unsigned long long)(dt_hist[5] + dt_hist[6] + dt_hist[7]), (unsigned long long)dt_late, pace_lat / 1e6);
        memset(dt_hist, 0, sizeof dt_hist), dt_n = dt_late = 0;
        if (disp_csv) fflush(disp_csv);
    }
}
#endif

static void recreate_swapchain(void);
// Present window image img (drawn and submitted, done_sem[img] signalled when done) on queue q; frame / image / nimg:
// what it is (LARECOMP_PRESENT_LOG). From the present thread (other_thread) an out-of-date swapchain is only noted.
static void present_swap_image(uint32_t img, VkQueue q, uint64_t frame, int image, int nimg, bool other_thread) {
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] present image %u\n", img);
    VkPresentIdKHR pidi = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1};
    uint64_t id = 0;
    if (g_present_log) {
        static bool started;
        if (!started) {
            started = true;
            pl_t0 = SDL_GetTicksNS();
            FILE *f = fopen(getenv("LARECOMP_PRESENT_LOG"), "w");
            pthread_t th;
            if (f) pthread_create(&th, NULL, present_log_main, f);
            else g_present_log = false;
        }
        id = ++pl_id;
        pidi.pPresentIds = &id;
        pi.pNext = &pidi;
    }
    uint64_t tpres = SDL_GetTicksNS();
#ifdef __ANDROID__
    VkPresentTimeGOOGLE ptime = {0};
    VkPresentTimesInfoGOOGLE ptimes = {.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, .swapchainCount = 1, .pTimes = &ptime};
    if (g_disp_timing) {
        static bool csv_checked;
        if (!csv_checked) {
            csv_checked = true;
            char mode[PROP_VALUE_MAX] = "";
            __system_property_get("debug.lgpe.framecsv", mode);
            if (!strcmp(mode, "1") && (disp_csv = fopen("display.csv", "w")))
                fputs("id,frame,call_ms,desired_ms,earliest_ms,actual_ms,interval_ms,vsyncs,margin_ms\n", disp_csv);
        }
        uint64_t now = perf_now_ns();
        ptime.presentID = ++dt_id;
        // (game frames only: the extra images of frame interpolation keep their own schedule)
        ptime.desiredPresentTime = sc_locked && nimg == 1 ? pace_desired(now) : 0;
        dt_ring[dt_id % 128].call = now, dt_ring[dt_id % 128].desired = ptime.desiredPresentTime, dt_ring[dt_id % 128].frame = frame;
        ptimes.pNext = pi.pNext;
        pi.pNext = &ptimes;
    }
#endif
    pthread_mutex_lock(&sc_lk);
    VkResult r = vkQueuePresentKHR(q, &pi);
#ifdef __ANDROID__
    if (g_disp_timing) disp_timing_poll();
#endif
#ifdef __ANDROID__
    bool compositor_rotates = sc_compositor_rotates;
#endif
    pthread_mutex_unlock(&sc_lk);
#ifdef __ANDROID__
    if (!other_thread && trace_present) {
        trace_wsi_ns += SDL_GetTicksNS() - tpres;
        trace_wsi_result = r;
    }
#endif
    if (g_present_log) {
        pthread_mutex_lock(&pl_lk);
        if (pl_tail - pl_head < 256) {
            pl_q[pl_tail % 256].id = id, pl_q[pl_tail % 256].frame = frame, pl_q[pl_tail % 256].t = tpres;
            pl_q[pl_tail % 256].image = image, pl_q[pl_tail % 256].nimg = nimg;
            pl_tail++;
            pthread_cond_signal(&pl_cv);
        }
        pthread_mutex_unlock(&pl_lk);
    }
    if (trace) LOG("[vk] presented: %d\n", r);
#ifdef __ANDROID__
    if (r == VK_ERROR_SURFACE_LOST_KHR) atomic_store(&surface_lost, true);
    if (atomic_load(&surface_lost) || atomic_load(&surface_suspended)) return;
    if (r == VK_SUBOPTIMAL_KHR && compositor_rotates) {
        // The deliberate transform mismatch can return SUBOPTIMAL on every present.
        // Keep the usable chain. Frame begin handles size changes and OUT_OF_DATE.
        char mode[PROP_VALUE_MAX];
        __system_property_get("debug.lgpe.rebuild_suboptimal", mode);
        if (strcmp(mode, "1") != 0) return;
    }
#endif
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        if (other_thread) g_sc_stale = true;
        else {
#ifdef __ANDROID__
            uint64_t start = trace_present ? SDL_GetTicksNS() : 0;
#endif
            recreate_swapchain();
#ifdef __ANDROID__
            if (trace_present) trace_recreate_ns += SDL_GetTicksNS() - start;
#endif
        }
    }
}

// End rendering into the window image and present it - or, g_defer_present, leave it drawn for present_swap_image
// (g_deferred_img). shot_path: also save the window image as PNG.
static bool g_defer_present, g_deferred_ok;
static uint32_t g_deferred_img;
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vkCmdEndRendering(cb);
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
#ifdef __ANDROID__
    uint64_t submit_start = trace_present ? SDL_GetTicksNS() : 0;
#endif
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
#ifdef __ANDROID__
    if (trace_present) trace_submit_ns += SDL_GetTicksNS() - submit_start;
#endif
    if (g_defer_present) g_deferred_img = img, g_deferred_ok = true;  // (presented later: present_swap_image)
    else present_swap_image(img, g_vk.queue, pl_frame, pl_image, pl_nimg, false);
    cur_frame.ok = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        for (uint64_t i = 0; bgr && i < (uint64_t)w * h; i++) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
        for (uint64_t i = 0; i < (uint64_t)w * h; i++) px[i * 4 + 3] = 255;
        vk_save_png(shot_path, px, w, h);
    }
}

// LARECOMP_SHOT_RAW=<file>: the numbered series (".../frame_NNNNN.png") goes to one raw file instead, no PNG encoding:
// per frame a record of u32 frame number + 480x270 RGB (box-filtered), read by tools/bateria_scan.py. Several times faster
// than PNGs (and ffmpeg) for a 900-frame route.
#define RAW_W 480
#define RAW_H 270
static bool shot_raw(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    static FILE *f; static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("LARECOMP_SHOT_RAW");
        if (e && *e) { f = fopen(e, "wb"); if (f) setvbuf(f, NULL, _IOFBF, 1 << 20); else LOG("[vk] cannot open %s\n", e); }
    }
    const char *n = strstr(path, "frame_");
    if (!f || !n) return false;
    static uint8_t out[RAW_W * RAW_H * 3];
    for (uint32_t y = 0; y < RAW_H; y++) {
        uint32_t y0 = (uint64_t)y * h / RAW_H, y1 = (uint64_t)(y + 1) * h / RAW_H; if (y1 <= y0) y1 = y0 + 1;
        for (uint32_t x = 0; x < RAW_W; x++) {
            uint32_t x0 = (uint64_t)x * w / RAW_W, x1 = (uint64_t)(x + 1) * w / RAW_W; if (x1 <= x0) x1 = x0 + 1;
            uint32_t s[3] = {0, 0, 0};
            for (uint32_t yy = y0; yy < y1; yy++)
                for (uint32_t xx = x0; xx < x1; xx++) { const uint8_t *p = rgba + ((uint64_t)yy * w + xx) * 4; s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; }
            uint32_t c = (y1 - y0) * (x1 - x0);
            uint8_t *o = out + ((uint64_t)y * RAW_W + x) * 3;
            o[0] = (uint8_t)(s[0] / c); o[1] = (uint8_t)(s[1] / c); o[2] = (uint8_t)(s[2] / c);
        }
    }
    uint32_t fn = (uint32_t)atol(n + 6);
    fwrite(&fn, 4, 1, f); fwrite(out, sizeof out, 1, f); fflush(f);  // (the game leaves with _exit)
    if (getenv("LARECOMP_SHOT_RAW_LAST") && (long)fn >= atol(getenv("LARECOMP_SHOT_RAW_LAST"))) { LOG("[vk] raw frames done at %u\n", fn); fflush(stderr); _exit(0); }
    return true;
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    if (shot_raw(path, rgba, w, h)) return;
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    if (!s || !SDL_SavePNG(s, path)) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, total_frames, g_frame_counter;
static uint64_t g_window_images;  // (images presented: present_image)
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;
// The game's window crop for the last present (nvnWindowSetCrop, texels; w or h 0: the whole texture) and the same as a
// share of the texture (uv origin and size). The game sets one when it runs handheld: 1280 x 720 of its 1920 x 1080
// window textures. Kept images presented later (exec.c's in-between frames) use the crop of the newest present.
static int g_last_crop[4];
static float g_present_uv[4] = {0, 0, 1, 1};

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t, const int crop[4]);
void backend_represent(void);
static void represent_job(void *unused) { (void)unused; backend_represent(); }
void backend_represent(void) {
    if (rt_active() && !rt_on_render_thread()) { rt_call(represent_job, NULL); return; }  // (the keyboard dialog: game thread)
    if (g_last_presented) backend_present(g_last_presented, g_last_crop);
    else SDL_Delay(16);
}

// One image into the window: b (the game's presented texture, or one exec.c kept: vk_interp_keep), the overlay menu,
// the test shots. frame: the present it belongs to (the count when it was made); image / nimg: which of its images.
static void present_image(TexBackend *b, bool final, int image, int nimg, uint64_t frame) {
    static const float black[4] = {0, 0, 0, 1};
#ifdef __ANDROID__
    char trace_mode[PROP_VALUE_MAX];
    __system_property_get("debug.lgpe.present_trace", trace_mode);
    trace_present = strcmp(trace_mode, "1") == 0;
    trace_submit_ns = trace_wsi_ns = trace_recreate_ns = 0;
    trace_wsi_result = VK_SUCCESS;
    uint64_t record_ns = 0;
#endif
    vk_end_pass();  // (a scheduled image comes between the next frame's lists: their pass begins again after it)
    uint64_t t0 = SDL_GetTicksNS();
    bool have = vk_frame_begin(black);
    uint64_t nd = SDL_GetTicksNS() - t0;
    if (nd > 30000000) {
        static int warned;
        if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
    }
    if (have) {
        double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
        // render scale + placement in the window (the game's 16:9 image, fitted): runtime/nvn/output_scale.c;
        // no GPU timer here (-1): dynamic resolution goes by the frame time
        OutScale os;
        double gpu_ms = -1;
#ifdef __ANDROID__
        {   // The GPU's time for the frame (its work finished since the last present), for dynamic resolution
            extern uint64_t vk_gpu_busy_total(void);
            static uint64_t g0;
            uint64_t g = vk_gpu_busy_total();
            if (g0) gpu_ms = (double)(g - g0) / 1e6;
            g0 = g;
        }
#endif
        output_scale(dw, dh, false, SDL_GetTicksNS() / 1e9, gpu_ms, g_present_uv[3], &os);
        double sx = os.sx, sy = os.sy, vx = os.vx, vy = os.vy, vw = os.vw, vh = os.vh;
        float crop[4];  // uv origin and size: the game's window crop (the whole image without one)
        memcpy(crop, g_present_uv, sizeof crop);
        {   // where the game image is in the window (pixels): the mouse as a finger on the touch screen (hle/input.c)
            extern double g_present_rect[4];
            g_present_rect[0] = vx, g_present_rect[1] = vy, g_present_rect[2] = vw, g_present_rect[3] = vh;
        }
        renderer_set_scale((float)sx, (float)sy);
        VkCommandBuffer cb = vk_cmd();
        float pv[8] = {renderer_origin_lower_left() ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
        memcpy(g_shot_crop, crop, sizeof crop);
        // The game's first two presents are a blue full-screen 2D quad drawn while it loads (then black, then the
        // controller screen): a flash on every start. Keep the window black for them. LARECOMP_HIDE_FIRST_FRAMES=<n>
        // (0: show everything).
        static long hide = -1;
        if (hide < 0) hide = getenv("LARECOMP_HIDE_FIRST_FRAMES") ? atol(getenv("LARECOMP_HIDE_FIRST_FRAMES")) : 2;
        if ((long)frame >= hide) vk_present_draw(cb, b, (float)vx, (float)vy, (float)vw, (float)vh, pv);
        static long menu_at = -1;
        if (menu_at < 0) menu_at = getenv("LARECOMP_MENU_AT") ? atol(getenv("LARECOMP_MENU_AT")) : 0;
        if (final && menu_at && (long)frame + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
        menu_render((void *)cb, g_vk.sc_extent.width, g_vk.sc_extent.height);
        static long win_shot = -1;
        if (win_shot < 0) win_shot = getenv("LARECOMP_WINDOW_SHOT") ? atol(getenv("LARECOMP_WINDOW_SHOT")) : 0;
        // (the in-between image: build/window_mid.png, with interpolation on)
        bool shot = win_shot && (long)frame + 1 == win_shot;
        // LARECOMP_WINDOW_SHOTS=<n>,<n>,...: the in-between image and the frame of each, build/frames/{mid,fin}_<n>.png
        static long list[512]; static int nlist = -1;
        if (nlist < 0) {
            nlist = 0;
            const char *e = getenv("LARECOMP_WINDOW_SHOTS");
            for (; e && *e && nlist < 512; nlist++) { list[nlist] = atol(e); e = strchr(e, ','); if (!e) { nlist++; break; } e++; }
        }
        static char lpath[96];
        extern long fps60_scene_start(void);
        static bool rel_list = false;
        { static bool init; if (!init) { init = true; rel_list = getenv("LARECOMP_WINDOW_SHOTS_REL") != NULL; } }
        // (k > 2: the in-between images are mid1 .. mid<k-1>)
        char mid[16];
        if (nimg > 2) snprintf(mid, sizeof mid, "mid%d", image + 1);
        else snprintf(mid, sizeof mid, "mid");
        static char wpath[64];
        snprintf(wpath, sizeof wpath, "build/window_%s.png", mid);
        const char *path = shot ? (final ? "build/window.png" : wpath) : NULL;
        for (int i = 0; i < nlist; i++)
            if (rel_list ? (fps60_scene_start() >= 0 && (long)frame + 1 - fps60_scene_start() == list[i])
                         : (long)frame + 1 == list[i]) {
                mkdir("build/frames", 0755);
                snprintf(lpath, sizeof lpath, "build/frames/%s_%ld.png", final ? "fin" : mid, list[i]);
                path = lpath;
            }
        extern void vk_present_log_tag(uint64_t frame, int image, int nimg);
        vk_present_log_tag(frame, image, nimg);
#ifdef __ANDROID__
        if (trace_present) record_ns = SDL_GetTicksNS() - t0 - nd;
#endif
        vk_frame_end(path);
        g_window_images++;
        if (final && shot && getenv("LARECOMP_EXIT_AFTER_SHOT")) { fflush(stderr); _exit(0); }
    } else {
        renderer_submit();
    }
#ifdef __ANDROID__
    if (trace_present) {
        LOG("[present-trace] frame %llu rendered %d acquire %.3f ms record %.3f ms submit %.3f ms wsi %.3f ms result %d recreate %.3f ms total %.3f ms\n",
            (unsigned long long)frame, have, nd / 1e6, record_ns / 1e6, trace_submit_ns / 1e6,
            trace_wsi_ns / 1e6, trace_wsi_result, trace_recreate_ns / 1e6, (SDL_GetTicksNS() - t0) / 1e6);
        trace_present = false;
    }
#endif
}

// ---- the images of a present, on schedule
// With frame interpolation a present has k images (exec.c vk_interp_*): the k - 1 in-between ones, rendered and kept
// at once (the next frame's recording clears what they are made of), then frame N's own, a k-th of the period apart.
// They wait here: the render thread shows them when they are due, between the next frame's jobs or while it has none
// (renderthread.c), so the game goes on meanwhile; without it this thread waits.
// Evenly apart, all of them: the first one is not shown as soon as it is rendered but `ip_lead` after the present (the
// replays' time on the GPU, learnt below), on a timeline that follows the game's presents smoothly. Shown at once, the
// first came early and the last on time: at 2x, 6.7 / 10 ms apart instead of 8.3 / 8.3 - the window's rate doubled
// but the motion went in steps of two, much of the smoothness gone (LARECOMP_PRESENT_LOG shows it).
typedef struct { TexBackend *b; bool final; int image, nimg; uint64_t frame, due, seq; bool pre; uint32_t sc_img; uint64_t gen; } Pending;
static Pending pend[16];
static int pend_n;
static uint64_t ip_lead = 2000000;  // ns from the present's time on the timeline to its first image
// An image shown at its time (sequence seq on the GPU): not done by then, more lead (up to 16 ms: at 4K the GPU finishes
// a present's images 9 - 12.5 ms after it); done, a little less, slowly
static void lead_adapt(uint64_t seq) {
    extern uint64_t vk_completed_seq(void);
    if (vk_completed_seq() < seq) ip_lead = ip_lead + 250000 > 16000000 ? 16000000 : ip_lead + 250000;
    else if (ip_lead > 500000) ip_lead -= 5000;
}

// A scheduled image to the window: drawn ahead (pre: presented from present_q - the next frame's work on the main queue
// doesn't hold it up), or drawn now
static void pending_show(const Pending *p) {
    if (!p->pre) { present_image(p->b, p->final, p->image, p->nimg, p->frame); return; }
    if (p->gen != g_sc_gen) return;  // (its swapchain is gone)
    present_swap_image(p->sc_img, present_q, p->frame, p->image, p->nimg, false);
}

// ---- the present thread: the images drawn ahead (pre) are presented here at their time - the render thread waits for
// the GPU inside some of the next frame's jobs (at 4K it runs ~10 ms behind), and an image due meanwhile went out with
// the next one (each present's last image ~8 ms late, beside the next present's first: one of the two lost)
static Pending pq[32];
static int pq_n;
static pthread_mutex_t pq_lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pq_cv = PTHREAD_COND_INITIALIZER;
static void pq_show(const Pending *p, bool other_thread) {
    if (p->gen != g_sc_gen) return;
    if (p->seq) lead_adapt(p->seq);
    present_swap_image(p->sc_img, present_q, p->frame, p->image, p->nimg, other_thread);
}
static void *present_main(void *arg) {
    { extern void perf_thread_name(const char *); perf_thread_name("lgpe-present"); }
    (void)arg;
    pthread_mutex_lock(&pq_lk);
    for (;;) {
        if (!pq_n) { pthread_cond_wait(&pq_cv, &pq_lk); continue; }
        uint64_t now = SDL_GetTicksNS(), due = pq[0].due;
        if (due > now) {  // (1 ms slices of the high-resolution timer: a timed wait on the condition woke up late)
            pthread_mutex_unlock(&pq_lk);
            SDL_DelayPrecise(due - now > 1000000 ? 1000000 : due - now);
            pthread_mutex_lock(&pq_lk);
            continue;
        }
        Pending p = pq[0];
        memmove(pq, pq + 1, (size_t)--pq_n * sizeof *pq);
        pthread_mutex_unlock(&pq_lk);
        pq_show(&p, true);
        pthread_mutex_lock(&pq_lk);
    }
    return NULL;
}
static void pq_push(const Pending *p) {
    static bool started;
    if (!started) {
        started = true;
        pthread_t th;
        pthread_create(&th, NULL, present_main, NULL);
    }
    pthread_mutex_lock(&pq_lk);
    if (pq_n < 32) pq[pq_n++] = *p;
    pthread_cond_signal(&pq_cv);
    pthread_mutex_unlock(&pq_lk);
}
// The oldest image held drawn, presented now (before acquiring another would wait for it); false: none
static bool pq_pop_oldest(void) {
    pthread_mutex_lock(&pq_lk);
    if (!pq_n) { pthread_mutex_unlock(&pq_lk); return false; }
    Pending p = pq[0];
    memmove(pq, pq + 1, (size_t)--pq_n * sizeof *pq);
    pthread_mutex_unlock(&pq_lk);
    pq_show(&p, false);
    return true;
}
// Images presented before their time because the window images held drawn ran out (backend_present): frame generation
// "Auto" takes them as frames come late (exec.c ip_auto_mult)
static uint64_t pq_forced;
uint64_t vk_fg_forced_presents(void) { return pq_forced; }
static int pq_count(void) {
    pthread_mutex_lock(&pq_lk);
    int n = pq_n;
    pthread_mutex_unlock(&pq_lk);
    return n;
}
static void pq_flush(void) { while (pq_pop_oldest()) {} }  // (an image shown now must come after them)

// The scheduled images due by now (all: every one, now - the next present's must not come before them)
void vk_pending_run(bool all) {
    while (pend_n) {
        if (!all && pend[0].due > SDL_GetTicksNS()) return;
        Pending p = pend[0];
        memmove(pend, pend + 1, (size_t)--pend_n * sizeof *pend);
        if (p.seq && !all) lead_adapt(p.seq);
        static int plog = -1;  // LARECOMP_PENDING_LOG=1: each scheduled image's lateness when it is shown
        if (plog < 0) plog = getenv("LARECOMP_PENDING_LOG") != NULL;
        if (plog) {
            LOG("[pend] f%llu %d/%d late %.2f ms (lead %.2f)%s\n", (unsigned long long)p.frame, p.image, p.nimg,
                ((int64_t)SDL_GetTicksNS() - (int64_t)p.due) / 1e6, ip_lead / 1e6, all ? " all" : "");
        }
        pending_show(&p);
    }
}

// The display's refresh (Windows: the compositor's timing, DwmGetCompositionTimingInfo): the last vertical blank on
// SDL's clock and the period, in ns; false when unknown
// The display's refresh rate (Windows' compositor timing), read at most once a second; 0 when unknown (frame
// generation "Auto": exec.c ip_auto_mult)
double vk_display_hz(void) {
#ifdef _WIN32
    static double hz;
    static uint64_t at;
    uint64_t now = SDL_GetTicksNS();
    if (at && now - at < 1000000000ull) return hz;
    at = now;
    DWM_TIMING_INFO ti = {.cbSize = sizeof ti};
    if (DwmGetCompositionTimingInfo(NULL, &ti) == S_OK && ti.rateRefresh.uiDenominator && ti.rateRefresh.uiNumerator)
        hz = (double)ti.rateRefresh.uiNumerator / ti.rateRefresh.uiDenominator;
    else if (DwmGetCompositionTimingInfo(NULL, &ti) == S_OK && ti.qpcRefreshPeriod) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        hz = (double)f.QuadPart / (double)ti.qpcRefreshPeriod;
    }
    return hz;
#else
    return 0;
#endif
}

static bool vblank_grid(uint64_t *vb, uint64_t *vp) {
#ifdef _WIN32
    static int off = -1;
    // (LARECOMP_FG_VRR=1: variable refresh shows each image when it comes - no grid to wait for)
    if (off < 0) off = getenv("LARECOMP_FG_NO_VSYNC_GRID") != NULL || getenv("LARECOMP_FG_VRR") != NULL;
    if (off) return false;
    DWM_TIMING_INFO ti = {.cbSize = sizeof ti};
    if (DwmGetCompositionTimingInfo(NULL, &ti) != S_OK || !ti.qpcRefreshPeriod || !ti.qpcVBlank) return false;
    LARGE_INTEGER f, now;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    uint64_t t = SDL_GetTicksNS();
    double ns = 1e9 / (double)f.QuadPart;
    int64_t ago = (int64_t)((double)(now.QuadPart - (int64_t)ti.qpcVBlank) * ns);
    *vp = (uint64_t)((double)ti.qpcRefreshPeriod * ns);
    if (*vp < 2000000 || *vp > 50000000) return false;  // (500 .. 20 Hz: anything else is not a display's)
    *vb = t - (uint64_t)ago;
    return true;
#else
    (void)vb, (void)vp;
    return false;
#endif
}

// The images of the presents before `frame` still waiting (their kept images are about to be written again)
static void pending_run_before(uint64_t frame) {
    while (pend_n && pend[0].frame < frame) {
        Pending p = pend[0];
        memmove(pend, pend + 1, (size_t)--pend_n * sizeof *pend);
        pending_show(&p);
    }
}

void vk_pending_drop(void) {  // (a reboot: renderthread.c rt_reset, the render thread stopped)
    pend_n = 0;
    pthread_mutex_lock(&pq_lk);
    pq_n = 0;
    pthread_mutex_unlock(&pq_lk);
}

// When the next scheduled image is due (false: none)
bool vk_pending_next(uint64_t *due) {
    if (!pend_n) return false;
    *due = pend[0].due;
    return true;
}

// Without the render thread: wait for the scheduled images and show them
static void pending_wait_all(void) {
    while (pend_n) {
        uint64_t now = SDL_GetTicksNS();
        if (pend[0].due > now) SDL_DelayPrecise(pend[0].due - now);
        vk_pending_run(false);
    }
}

void backend_present(NvnTexture *t, const int crop[4]) {
    {   // (LARECOMP_HEAL_KEYS research key F5: every texture re-checks its memory)
        extern volatile int g_heal_tex;
        extern void backend_pool_written(uint64_t addr, uint64_t size);
        if (g_heal_tex) { g_heal_tex = 0; backend_pool_written(GUEST_ADDRESS(0x7000000000ull), 0x320000000ull); }
    }
    // (the images of the present before last still waiting: this one's replays write their kept images - exec.c keeps
    // two sets; the last present's can wait for their time)
    if (total_frames) pending_run_before(total_frames - 1);
    g_last_presented = t;
#ifdef __ANDROID__
    if (perf_pace_locked() != sc_locked && g_vk.swapchain) g_sc_stale = true, pace_target = 0;  // (A/B: FIFO <-> mailbox)
#endif
    if (crop != g_last_crop) memcpy(g_last_crop, crop, sizeof g_last_crop);
    {   // the crop as a share of the texture (texels of the game's size: the same share of a scaled allocation)
        float tw = t->width ? (float)t->width : 1, th = t->height ? (float)t->height : 1;
        float x = (float)crop[0] / tw, y = (float)crop[1] / th, w = (float)crop[2] / tw, h = (float)crop[3] / th;
        bool whole = crop[2] <= 0 || crop[3] <= 0 || x < 0 || y < 0 || x + w > 1.0001f || y + h > 1.0001f;
        float uv[4] = {whole ? 0 : x, whole ? 0 : y, whole ? 1 : w, whole ? 1 : h};
        if (memcmp(uv, g_present_uv, sizeof uv)) {
            static int nlog;
            if (nlog++ < 8) LOG("[vk] window crop %d,%d %dx%d of %ux%u%s\n", crop[0], crop[1], crop[2], crop[3], t->width, t->height,
                                whole ? " (the whole texture)" : "");
            memcpy(g_present_uv, uv, sizeof uv);
        }
    }
    TexBackend *b = vk_tex(t, true);
    b->presented = true;
    vk_end_pass();
    uint64_t t0 = SDL_GetTicksNS();
    static uint64_t last_present, period = 33333333;
    if (last_present && t0 - last_present > 5000000 && t0 - last_present < 100000000) period = (period * 7 + (t0 - last_present)) / 8;
    last_present = t0;
    {   // 60 fps mode: a menu's frames come every 33.3 ms, but the smoothed period still holds the world's 16.7 ms for its
        // first frames - the second image would come too early
        extern bool fps60_menu(void);
        if (fps60_menu()) period = 33333333;
    }
    // Frame interpolation (exec.c vk_interp_begin): k images per present (vk_interp_mult, from the period)
    TexBackend *hold = NULL;
    extern bool vk_interp_begin(TexBackend *b, TexBackend **hold, uint64_t period);
    extern void vk_interp_replay(float t);
    extern TexBackend *vk_interp_keep(TexBackend *b, int slot, bool now);
    extern void vk_interp_end(void);
    extern int vk_interp_images(void);
    bool inter = vk_interp_begin(b, &hold, period);
    int nimg = inter ? vk_interp_images() : 1;
    // the timeline: a period after the last present's time, pulled toward this one's (t0 jitters with the jobs before
    // it); a jump (a stall, a change of rate) takes t0
    static uint64_t tl;
    int64_t off = (int64_t)(t0 - (tl + period));
    if (!tl || off > (int64_t)period / 2 || off < -(int64_t)period / 2) tl = t0;
    else tl = tl + period + off / 8;
    if (!inter) vk_pending_run(true), pq_flush();  // (the game's own texture, shown now: after any image still waiting)
    extern uint64_t vk_pending_seq(void);
    uint64_t vbl = 0, vper = 0;
    bool have_grid = inter && vblank_grid(&vbl, &vper);
    static int one_queue_path = -1;  // (LARECOMP_FG_DRAW_AT_TIME=1: research, the images drawn at their time as before)
    if (one_queue_path < 0) one_queue_path = getenv("LARECOMP_FG_DRAW_AT_TIME") != NULL;
    // The battle again's opening, run behind the dark screen the capture left (runtime/hle/wildbattle.c hidden_begin,
    // g_present_fast): its frames aren't shown at all. Presented, each waited for a vsync (FIFO, display-locked
    // pacing) and the opening that was meant to run through at full speed took ~9.5 s at 60 on the RP6. Its work is
    // submitted as usual; the panel keeps the last image (dark) until the battle is shown.
    extern volatile int g_present_fast;
    bool unshown = g_present_fast && !inter;
    if (unshown) renderer_submit();
    for (int image = 0; !unshown && image < nimg && pend_n < 16; image++) {
        bool final = image == nimg - 1;
        TexBackend *img = final ? (inter ? hold : b) : NULL;
        if (!final) {  // (rendered into the game's textures, then kept: the next replay writes them again)
            vk_interp_replay((float)(image + 1) / (float)nimg);
            img = vk_interp_keep(b, image, !one_queue_path);  // (drawn into a window image just below: not copied)
        }
        uint64_t due = inter ? tl + ip_lead + period * (uint64_t)image / (uint64_t)nimg : t0;
        // On the display's refresh grid: a quarter of a refresh after the blank before its time, so it is shown at the next
        // one. Off the grid, an image due near a blank went at that blank or the one after by microseconds: 1 / 3
        // refreshes apart instead of 2 (240 Hz, 120 images: 12 % of the intervals).
        if (inter && have_grid && due > vbl) due = vbl + (due - vbl) / vper * vper + vper / 4;
        Pending pe = {img, final, image, nimg, total_frames, due, inter ? vk_pending_seq() : 0};
        if (inter && !one_queue_path) {
            // Drawn into a window image now, right after its replay (the GPU does it before the next frame's work), and
            // only presented at its time from present_q. Drawn at its time on the one queue, it waited behind the next
            // frame's lists: at 4K a fifth of the images reached the screen with the next one (one of the two lost).
            // (Window images held drawn: at most the swapchain's less 3 - beyond, the oldest goes now, or acquiring
            // would wait for a present this thread makes.)
            while (pq_count() > 0 && pq_count() >= (int)g_vk.sc_count - 3) pq_pop_oldest(), pq_forced++;
            g_defer_present = true, g_deferred_ok = false;
            present_image(img, final, image, nimg, total_frames);
            g_defer_present = false;
            if (!g_deferred_ok) continue;  // (no window image: nothing to show)
            pe.pre = true, pe.sc_img = g_deferred_img, pe.gen = g_sc_gen, pe.seq = vk_pending_seq() - 1;
            pq_push(&pe);  // (presented by present_main at its time)
            continue;
        }
        pend[pend_n++] = pe;
        vk_pending_run(false);  // (the last present's images due meanwhile)
    }
    vk_interp_end();
    {   // LARECOMP_FG_GPULAG=1 (research): how long after the present the GPU finishes what was submitted by now (waits)
        static int lag = -1;
        if (lag < 0) lag = getenv("LARECOMP_FG_GPULAG") != NULL;
        if (lag && inter) {
            extern void vk_wait_seq(uint64_t seq);
            renderer_submit();
            uint64_t sq = vk_pending_seq() - 1, w0 = SDL_GetTicksNS();
            uint64_t done0 = 0;
            { extern uint64_t vk_completed_seq(void); done0 = vk_completed_seq(); }
            vk_wait_seq(sq);
            LOG("[gpulag] present %llu: prepared at +%.2f ms, GPU done at +%.2f ms (%llu submissions behind)\n",
                (unsigned long long)total_frames, (w0 - t0) / 1e6, (SDL_GetTicksNS() - t0) / 1e6, (unsigned long long)(sq - done0));
        }
    }
    if (inter) renderer_submit();  // (the GPU starts on the replays now, not when the first image is shown)
    if (!rt_active()) pending_wait_all();
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    frames++;
    total_frames++;
    g_frame_counter++;
    {   // Opt-in game-present intervals (not the extra menu image shown by the 60 fps mode).
        static FILE *csv;
        static uint64_t previous;
        static bool initialized;
        if (!initialized) {
            initialized = true;
            const char *path = getenv("LARECOMP_FRAMETIME_CSV");
#ifdef __ANDROID__
            char csv_mode[PROP_VALUE_MAX];
            __system_property_get("debug.lgpe.framecsv", csv_mode);
            if ((!path || !*path) && strcmp(csv_mode, "1") == 0) path = "frametimes.csv";
#endif
            if (path && *path) {
                csv = fopen(path, "w");
                if (csv) fputs("present,dt_ms,game_cpu_ms,rt_cpu_ms,gpu_ms,wait_ms,gpu_mhz,gpu_busy,gpu_temp,cpu_mhz,thermal,headroom\n", csv);
                else LOG("[vk] cannot open frametime CSV: %s\n", path);
            }
        }
        // The render thread's CPU time for this frame (ADPF with the game thread's, perf_frame_work)
        static uint64_t rcpu0;
        uint64_t rcpu = perf_thread_cpu_ns(), rt_cpu = rcpu0 ? rcpu - rcpu0 : 0;
        rcpu0 = rcpu;
        if (rt_on_render_thread()) perf_frame_work(PERF_RENDER, rt_cpu);
        {   // (a thread's first JNI call - SDL's, ours - renames it "Thread-N": name it again once it presents)
            static bool named;
            if (!named && rt_on_render_thread()) named = true, perf_thread_name("lgpe-render");
        }
        if (csv) {
            // present, the interval since the last (render thread), the game's present thread and the render thread's
            // CPU time, GPU time finished meanwhile, waits for the GPU (all threads), the GPU's clock / load /
            // temperature, the prime core's clock, the thermal status and 10 s headroom
            extern uint64_t vk_gpu_busy_total(void), vk_wait_total(void);
            extern volatile uint64_t g_game_cpu_ns;
            static uint64_t gpu0, wait0;
            uint64_t now = SDL_GetTicksNS(), gpu = vk_gpu_busy_total(), wt = vk_wait_total();
            PerfSample ps;
            perf_sample(&ps);
            if (previous)
                fprintf(csv, "%llu,%.6f,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%d,%.3f\n", (unsigned long long)total_frames, (now - previous) / 1e6,
                        g_game_cpu_ns / 1e6, rt_cpu / 1e6, (gpu - gpu0) / 1e6, (wt - wait0) / 1e6, ps.gpu_mhz, ps.gpu_busy_pct,
                        ps.gpu_temp_c, ps.cpu_big_mhz, ps.thermal_status, ps.headroom);
            previous = now, gpu0 = gpu, wait0 = wt;
            if (total_frames % 60 == 0) fflush(csv);
            static long exit_at = -1;
            if (exit_at < 0) exit_at = getenv("LARECOMP_EXIT_AT_PRESENT") ? atol(getenv("LARECOMP_EXIT_AT_PRESENT")) : 0;
            if (exit_at && (long)total_frames >= exit_at) { LOG("[vk] exit at present %llu\n", (unsigned long long)total_frames); fflush(csv); fflush(stderr); _exit(0); }
        }
    }
    {   // LARECOMP_FG_AT=<present>:<k>,...: frame generation set to k (0, 2, 3, 4) at those presents, as the F12 menu does
        const char *e = getenv("LARECOMP_FG_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            int k = *p == ':' ? (int)strtol(p + 1, (char **)&p, 10) : 0;
            if (at == (long)total_frames) { g_settings.frame_gen = (k >= 2 && k <= 4) || k == FG_AUTO ? k : 0; LOG("[vk] frame generation %d (LARECOMP_FG_AT)\n", k); }
            if (*p == ',') p++; else break;
        }
    }
    {   // LARECOMP_FPS_AT=<present>:<fps>,...: the frame rate limit changed at those presents, as the F12 menu does
        const char *e = getenv("LARECOMP_FPS_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            int fps = *p == ':' ? (int)strtol(p + 1, (char **)&p, 10) : 30;
            if (at == (long)total_frames) { g_settings.fps = fps; LOG("[vk] frame rate limit %d (LARECOMP_FPS_AT)\n", fps); }
            if (*p == ',') p++; else break;
        }
    }
#ifdef __ANDROID__
    {   // debug.lgpe.set="<key> = <value>;...": larecomp.ini lines applied when the property changes (A/B over adb, as the
        // F12 menu would; not saved). Read every 30 presents.
        static char last[PROP_VALUE_MAX];
        if (total_frames % 30 == 0) {
            char v[PROP_VALUE_MAX] = "";
            __system_property_get("debug.lgpe.set", v);
            if (strcmp(v, last)) {
                snprintf(last, sizeof last, "%s", v);
                extern void settings_set_line(const char *line);
                for (char *p = v, *end; p && *p; p = end ? end + 1 : NULL) {
                    end = strchr(p, ';');
                    if (end) *end = 0;
                    if (*p) { settings_set_line(p); LOG("[vk] setting \"%s\" (debug.lgpe.set)\n", p); }
                }
            }
        }
    }
#endif
    {   // LARECOMP_SET_AT="<present>:<key> = <value>;...": a larecomp.ini line applied at that present, as the F12 menu
        // changes a setting while the game runs (tests of switching one: SSAO / GI levels, the anti-aliasing...)
        const char *e = getenv("LARECOMP_SET_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            const char *end = strchr(p, ';');
            if (*p == ':' && at == (long)total_frames) {
                char line[160];
                int n = (int)(end ? end - p - 1 : (long)strlen(p + 1));
                snprintf(line, sizeof line, "%.*s", n < 0 ? 0 : n, p + 1);
                extern void settings_set_line(const char *line);
                settings_set_line(line);
                LOG("[vk] setting \"%s\" (LARECOMP_SET_AT)\n", line);
            }
            if (!end) break;
            p = end + 1;
        }
    }
    {   // LARECOMP_RENDERDOC_AT=<frame>: under RenderDoc (renderdoccmd capture), capture the frame after that one
        extern void renderdoc_frame(uint64_t frame);
        renderdoc_frame(total_frames);
    }
    // (with the render thread the game thread runs these three when it queues the present: rt_present)
    extern void input_frame(uint64_t frame);
    if (!rt_on_render_thread()) input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("LARECOMP_SLOW_FRAME_MS") ? atol(getenv("LARECOMP_SLOW_FRAME_MS")) : 0;
    if (slow_ms > 0 && total_frames > 2600) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    if (!rt_on_render_thread()) fnprof_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (LARECOMP_REBOOT_AT)
    if (!rt_on_render_thread()) reboot_test_frame(total_frames);
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // LARECOMP_DEBUG_FRAMES=<n> (with LARECOMP_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("LARECOMP_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // LARECOMP_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern bool g_gpuprof_draws_requested;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
#ifdef __ANDROID__
        // A new nonzero token requests one frame; repeated reads do not retrigger it.
        static int last_gpu_request;
        char gpu_request[PROP_VALUE_MAX];
        __system_property_get("debug.lgpe.gpframe", gpu_request);
        int request = atoi(gpu_request);
        if (request && request != last_gpu_request) {
            char draw_mode[PROP_VALUE_MAX];
            __system_property_get("debug.lgpe.gpdraws", draw_mode);
            g_gpuprof_draws_requested = !strcmp(draw_mode, "1");
            last_gpu_request = request;
            g_gpuprof_frame = true;
        }
#endif
        const char *e = getenv("LARECOMP_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // LARECOMP_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("LARECOMP_SHOT_AT"); if (next) mkdir("build/frames", 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("LARECOMP_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                renderer_save_texture_tex(b, path);
            }
            if (*next == ',') next++;
        }
    }
    {   // LARECOMP_SHOT_INPUT=<every>,<count> (research): after each remote input script (runtime/hle/input.c), the game
        // image every <every> presents, <count> times (build/frames/in_<script>_<n>.png, n presents after it loaded)
        extern volatile uint64_t g_remote_loaded_at, g_remote_loads;
        static long every = -2, count;
        if (every == -2) { const char *e = getenv("LARECOMP_SHOT_INPUT"); every = -1; if (e && sscanf(e, "%ld,%ld", &every, &count) != 2) every = -1; }
        long k = (long)total_frames - (long)g_remote_loaded_at;
        if (every > 0 && g_remote_loads && k >= 0 && k % every == 0 && k / every < count) {
            char path[256];
            snprintf(path, sizeof path, "build/frames/in_%llu_%04ld.png", (unsigned long long)g_remote_loads, k);
            renderer_save_texture_tex(b, path);
        }
    }
    {   // LARECOMP_SHOT_REL=<n>,<n>,...: the game image n presents after a capture began (fps60.c marks it)
        extern long fps60_scene_start(void);
        static const char *rel = (const char *)1;
        if (rel == (const char *)1) { rel = getenv("LARECOMP_SHOT_REL"); if (rel) mkdir("build/frames", 0755); }
        long st = rel ? fps60_scene_start() : -1;
        for (const char *p = rel; st >= 0 && p && *p;) {
            long n = strtol(p, (char **)&p, 10);
            if ((long)total_frames == st + n) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/rel_%04ld.png", n);
                renderer_save_texture_tex(b, path);
            }
            if (*p == ',') p++;
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("LARECOMP_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        renderer_save_texture_tex(b, path);
        // a series (SCREENSHOT_FROM) runs on until LARECOMP_WINDOW_SHOT exits
        if (getenv("LARECOMP_EXIT_AFTER_SHOT") && !shot_from) { fflush(stderr); _exit(0); }
    }
    uint64_t now_ns = SDL_GetTicksNS();
    double now = now_ns / 1e9;
    static double fps_iv = -1;
    static uint64_t prev_present_ns, max_gap_ns;
    static unsigned over_25, over_50, over_100;
    if (fps_iv < 0) fps_iv = getenv("LARECOMP_FPS_INTERVAL") ? atof(getenv("LARECOMP_FPS_INTERVAL")) : 2.0;
    if (prev_present_ns) {
        uint64_t gap = now_ns - prev_present_ns;
        if (gap > max_gap_ns) max_gap_ns = gap;
        over_25 += gap > 25000000;
        over_50 += gap > 50000000;
        over_100 += gap > 100000000;
    }
    prev_present_ns = now_ns;
    if (now - last_fps_time >= fps_iv) {
        static uint64_t img_prev;  // (the images that reached the window: with frame interpolation, k per frame)
        if (last_fps_time > 0 && g_window_images - img_prev != frames)
            LOG("[vk] t=%.1f window %.1f fps (lead %.1f ms)\n", now, (double)(g_window_images - img_prev) / (now - last_fps_time),
                ip_lead / 1e6);
        img_prev = g_window_images;
        if (last_fps_time > 0)
            LOG("[vk] t=%.1f frame %llu %.1f fps max %.0fms >25ms %u >50ms %u >100ms %u (%s)\n", now,
                (unsigned long long)total_frames, frames / (now - last_fps_time), max_gap_ns / 1e6,
                over_25, over_50, over_100, renderer_stats());
        max_gap_ns = 0;
        over_25 = over_50 = over_100 = 0;
        frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void vk_exec_init(void);
void vk_shaders_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("LARECOMP_VK_TRACE") != NULL;
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    if (g_vk.dev) {
        vkDeviceWaitIdle(g_vk.dev);
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        vk_pipeline_cache_save();
    }
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    input_load_user_mappings();
    int win_w = 1280, win_h = 720;
    if (getenv("LARECOMP_WINDOW")) sscanf(getenv("LARECOMP_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef __ANDROID__
    wflags |= SDL_WINDOW_FULLSCREEN;
#endif
    if (getenv("LARECOMP_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    window = SDL_CreateWindow(RT_APP_NAME, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the start screen on (not only once the game runs); test windows stay windows
    if (g_settings.fullscreen && !getenv("LARECOMP_WINDOW") && !getenv("LARECOMP_HIDDEN")) SDL_SetWindowFullscreen(window, true);
#ifdef LGPE_VOLK
    for (int attempt = 0;; attempt++) {
        PFN_vkGetInstanceProcAddr gipa = gpu_driver_open(attempt > 0);
        if (!gipa) FATAL("no usable Vulkan driver\n");
        volkInitializeCustom(gipa);
        vk_soft = gpu_driver_active()[0] != 0;
        bool ok = create_instance();
        if (ok && !gpu_driver_mapped()) {
            LOG("[gpu] custom driver %s: its library did not load (the stock driver would run in its place)\n", gpu_driver_active());
            ok = false;
        }
        if (ok && !make_surface()) {
            if (!vk_soft) FATAL("no Vulkan surface for the window\n");
            ok = false;
        }
        if (ok) ok = pick_device() && create_device();
        if (ok) break;
        LOG("[gpu] custom driver %s failed: falling back to the system driver\n", gpu_driver_active());
        if (g_vk.dev) vkDestroyDevice(g_vk.dev, NULL);
        if (g_vk.surface) vkDestroySurfaceKHR(g_vk.inst, g_vk.surface, NULL);
        if (g_vk.inst) vkDestroyInstance(g_vk.inst, NULL);
        g_vk.dev = VK_NULL_HANDLE, g_vk.surface = VK_NULL_HANDLE, g_vk.inst = VK_NULL_HANDLE, g_vk.phys = VK_NULL_HANDLE;
    }
    vk_soft = false;
#else
    create_instance();
    if (!make_surface()) FATAL("no Vulkan surface for the window\n");
    pick_device();
    create_device();
#endif
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
}

SDL_Window *ui_window(void) { return window; }

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    rt_reset();  // (the queued work belongs to the game that is going away)
    if (!g_vk.dev) return;
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {}  // (exec.c re-imports the heap on first use)
void backend_clear_window(void) {
    // (the render thread first: the game's last queued frames are dropped and it is idle, else it would record
    // into the same frame's command buffer as this one - a crash in the driver on an in-place restart)
    rt_reset();
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
#ifdef __ANDROID__
        // Drain one input batch, then yield below. SDL's Android timed wait repeatedly
        // pumps joystick/audio maintenance when lifecycle wakeups keep arriving.
        // The UI thread does not render; it must not consume a core between events.
        while (SDL_PollEvent(&e)) {
#else
        while (SDL_WaitEventTimeout(&e, 16)) {
#endif
#ifdef __ANDROID__
            if (e.type == SDL_EVENT_WILL_ENTER_BACKGROUND) atomic_store(&surface_suspended, true);
            if (e.type == SDL_EVENT_DID_ENTER_FOREGROUND) {
                atomic_store(&surface_lost, true);
                atomic_store(&surface_suspended, false);
            }
#endif
            if (e.type == SDL_EVENT_QUIT) {
                LOG("window closed\n");
                exit(0);
            }
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        input_ui_tick();  // (motion aiming: opens / closes the gyroscope with the game's aim, runtime/hle/input.c)
        menu_apply_window_requests(window);
#ifdef __ANDROID__
        // At most 4 ms input dispatch latency; use a sleeping delay, not a spin wait.
        SDL_Delay(4);
#endif
    }
}
