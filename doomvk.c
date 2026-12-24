// Thin shim in front of CrossOver's MoltenVK so DOOM Eternal (idTech 7) boots.
// Fixes from https://github.com/KhronosGroup/MoltenVK/issues/2818 :
//  1. report VERTEX in subgroupSupportedStages (game refuses to start otherwise)
//  2. drop requested core features MoltenVK lacks (geometryShader, wideLines,
//     shaderCullDistance...) instead of failing vkCreateDevice
// Everything else is re-exported untouched from the real libMoltenVK.
#define VK_USE_PLATFORM_METAL_EXT 1
#define VK_USE_PLATFORM_MACOS_MVK 1
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <execinfo.h>
#include <libproc.h>
#include <spawn.h>
#include <notify.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

#ifndef REAL_MVK  // set by build.sh
#define REAL_MVK "@rpath/libMoltenVK.dylib"
#endif

static PFN_vkGetInstanceProcAddr real_gipa;
static PFN_vkGetPhysicalDeviceProperties2 real_props2, real_props2khr;
static PFN_vkGetPhysicalDeviceFeatures real_features;
static PFN_vkCreateDevice real_create_device;
static int mfx_on(void);  // MetalFX upscaling, further down
static int mfx_prepare_device(VkPhysicalDevice pd, VkDeviceCreateInfo *copy, const char **exts, VkPhysicalDeviceTimelineSemaphoreFeatures *tl);
static VkDevice mfx_dev;

static void fix_stages(VkPhysicalDeviceProperties2 *p) {
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)p->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES)
            ((VkPhysicalDeviceSubgroupProperties *)s)->supportedStages |= VK_SHADER_STAGE_VERTEX_BIT;
        else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES)
            ((VkPhysicalDeviceVulkan11Properties *)s)->subgroupSupportedStages |= VK_SHADER_STAGE_VERTEX_BIT;
    }
}

static int spoof_on(void) { const char *v = getenv("DOOMVK_SPOOF_AMD"); return v && atoi(v); }
// Games that nag about an unsupported (Apple, integrated) GPU: look like a discrete AMD RX 6700 XT.
static void spoof_vendor(VkPhysicalDeviceProperties *p) {
    if (!spoof_on()) return;
    p->vendorID = 0x1002, p->deviceID = 0x73df, p->deviceType = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    p->driverVersion = VK_MAKE_VERSION(2, 0, 300);
    snprintf(p->deviceName, sizeof p->deviceName, "AMD Radeon RX 6700 XT");
}
static void spoof_driver(VkPhysicalDeviceProperties2 *p) {
    if (!spoof_on()) return;
    for (VkBaseOutStructure *s = p->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
            VkPhysicalDeviceDriverProperties *d = (void *)s;
            d->driverID = VK_DRIVER_ID_AMD_PROPRIETARY;
            snprintf(d->driverName, sizeof d->driverName, "AMD proprietary driver");
        } else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES) {
            VkPhysicalDeviceVulkan12Properties *d = (void *)s;
            d->driverID = VK_DRIVER_ID_AMD_PROPRIETARY;
            snprintf(d->driverName, sizeof d->driverName, "AMD proprietary driver");
        }
    }
}
static PFN_vkGetPhysicalDeviceProperties real_props;
static void VKAPI_CALL hook_props(VkPhysicalDevice pd, VkPhysicalDeviceProperties *p) {
    real_props(pd, p);
    spoof_vendor(p);
}

static void VKAPI_CALL hook_props2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p) {
    real_props2(pd, p);
    fix_stages(p);
    spoof_vendor(&p->properties);
    spoof_driver(p);
}

static void VKAPI_CALL hook_props2khr(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p) {
    real_props2khr(pd, p);
    fix_stages(p);
    spoof_vendor(&p->properties);
    spoof_driver(p);
}

// VkPhysicalDeviceFeatures is a flat array of VkBool32.
static void mask_features(VkPhysicalDeviceFeatures *req, const VkPhysicalDeviceFeatures *sup) {
    VkBool32 *r = (VkBool32 *)req;
    const VkBool32 *s = (const VkBool32 *)sup;
    for (size_t i = 0; i < sizeof *req / sizeof(VkBool32); i++)
        if (r[i] && !s[i]) {
            fprintf(stderr, "doomvk: dropping unsupported feature #%zu\n", i);
            r[i] = VK_FALSE;
        }
}

static VkPhysicalDevice probe_pd;
static VkResult VKAPI_CALL hook_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo *ci,
                                              const VkAllocationCallbacks *a, VkDevice *dev) {
    probe_pd = pd;
    VkPhysicalDeviceFeatures sup, req;
    real_features(pd, &sup);
    VkDeviceCreateInfo copy = *ci;
    if (ci->pEnabledFeatures) {
        req = *ci->pEnabledFeatures;
        mask_features(&req, &sup);
        copy.pEnabledFeatures = &req;
    }
    // shortcut: edits the Features2 chain in place; winevulkan hands us its own host-side copy, so the game's memory is untouched.
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)ci->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
            mask_features(&((VkPhysicalDeviceFeatures2 *)s)->features, &sup);
    const char *exts[256]; VkPhysicalDeviceTimelineSemaphoreFeatures tl;
    int mfx = mfx_on() && mfx_prepare_device(pd, &copy, exts, &tl);
    VkResult r = real_create_device(pd, &copy, a, dev);
    if (mfx && r == VK_SUCCESS) mfx_dev = *dev;
    else if (mfx_on()) fprintf(stderr, "doomvk: metalfx off: device without VK_EXT_metal_objects (%d)\n", r);
    return r;
}


// MoltenVK 1.2.10's preallocated pools run dry under idTech's per-frame allocator even
// when the game's own counts fit (MVK_CONFIG_PREALLOCATE_DESCRIPTORS=0 avoids that but
// runs at ~2 FPS). So: oversize every pool, and when a reset-only pool (no FREE bit, so
// the game never frees single sets) still runs dry, serve the allocation from hidden
// overflow pools that get reset/destroyed together with it.
#define MAX_POOLS 256
#define MAX_EXTRA 32
typedef struct {
    VkDescriptorPool pool;              // game-visible pool; NULL = free slot
    VkDescriptorPoolCreateInfo ci;      // scaled create info for overflow pools
    VkDescriptorPoolSize sizes[16];
    VkDescriptorPool extra[MAX_EXTRA];
    uint32_t n_extra, cur;               // overflow pools before cur are full too
    int full;                           // original failed since last reset: skip it (failing is slow)
} PoolInfo;
// Slots are claimed/released under the lock; per-slot fields need no lock because Vulkan
// already requires the app to externally sync alloc/reset/destroy on the same pool.
static PoolInfo pools[MAX_POOLS];
static pthread_mutex_t pools_lock = PTHREAD_MUTEX_INITIALIZER;

static PFN_vkCreateDescriptorPool real_create_pool;
static PFN_vkAllocateDescriptorSets real_alloc_sets;
static PFN_vkResetDescriptorPool real_reset_pool;
static PFN_vkDestroyDescriptorPool real_destroy_pool;

static uint32_t pool_scale(void) {  // DOOMVK_POOL_SCALE env, default 4
    const char *e = getenv("DOOMVK_POOL_SCALE");
    int v = e ? atoi(e) : 0;
    return v > 0 ? (uint32_t)v : 4;
}
static PFN_vkGetDeviceProcAddr real_gdpa;
static int load_real(void);

static PoolInfo *find_pool(VkDescriptorPool p) {
    if (!p) return NULL;
    for (int i = 0; i < MAX_POOLS; i++)
        if (__atomic_load_n(&pools[i].pool, __ATOMIC_ACQUIRE) == p) return &pools[i];
    return NULL;
}

static void track_pool(VkDescriptorPool p, const VkDescriptorPoolCreateInfo *scaled) {
    if ((scaled->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT) || scaled->pNext ||
        scaled->poolSizeCount > 16)
        return;  // only plain reset-only pools get overflow support
    pthread_mutex_lock(&pools_lock);
    int i = 0;
    for (; i < MAX_POOLS; i++)
        if (!pools[i].pool) {
            PoolInfo *pi = &pools[i];
            pi->ci = *scaled;
            memcpy(pi->sizes, scaled->pPoolSizes, scaled->poolSizeCount * sizeof *pi->sizes);
            pi->ci.pPoolSizes = pi->sizes;
            pi->n_extra = pi->cur = 0;
            pi->full = 0;
            __atomic_store_n(&pi->pool, p, __ATOMIC_RELEASE);
            break;
        }
    pthread_mutex_unlock(&pools_lock);
    static int said;
    if (i == MAX_POOLS && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) fprintf(stderr, "doomvk: more than %d descriptor pools, no overflow for the rest\n", MAX_POOLS);
}

static VkResult VKAPI_CALL hook_create_pool(VkDevice d, const VkDescriptorPoolCreateInfo *ci,
                                            const VkAllocationCallbacks *a, VkDescriptorPool *pool) {
    VkDescriptorPoolSize sizes[64];
    if (ci->poolSizeCount > 64) return real_create_pool(d, ci, a, pool);
    uint32_t k = pool_scale();
    VkDescriptorPoolCreateInfo copy = *ci;
    for (uint32_t i = 0; i < ci->poolSizeCount; i++) {
        sizes[i] = ci->pPoolSizes[i];
        sizes[i].descriptorCount *= k;
    }
    copy.pPoolSizes = sizes;
    copy.maxSets *= k;
    VkResult r = real_create_pool(d, &copy, a, pool);
    if (r == VK_SUCCESS) track_pool(*pool, &copy);
    return r;
}

static VkResult VKAPI_CALL hook_alloc_sets(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets) {
    PoolInfo *pi = find_pool(ai->descriptorPool);
    VkResult r = VK_ERROR_OUT_OF_POOL_MEMORY;
    if (!pi || !pi->full) {
        r = real_alloc_sets(d, ai, sets);
        if (r == VK_SUCCESS || !pi || (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL)) {
            static int said;  // using the null set it gets would crash MoltenVK
            if (r < 0 && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 20) fprintf(stderr, "doomvk: vkAllocateDescriptorSets (no overflow pool) failed: %d\n", r);
            return r;
        }
        pi->full = 1;
    }
    VkDescriptorSetAllocateInfo ai2 = *ai;
    for (; pi->cur < pi->n_extra; pi->cur++) {
        ai2.descriptorPool = pi->extra[pi->cur];
        if ((r = real_alloc_sets(d, &ai2, sets)) == VK_SUCCESS) return r;
    }
    if (pi->n_extra < MAX_EXTRA && real_create_pool(d, &pi->ci, NULL, &pi->extra[pi->n_extra]) == VK_SUCCESS) {
        ai2.descriptorPool = pi->extra[pi->n_extra++];
        fprintf(stderr, "doomvk: pool %p ran dry, overflow pool #%u\n", (void *)ai->descriptorPool, pi->n_extra);
        if ((r = real_alloc_sets(d, &ai2, sets)) == VK_SUCCESS) return r;
    }
    fprintf(stderr, "doomvk: vkAllocateDescriptorSets(pool %p, %u sets) failed: %d\n",
            (void *)ai->descriptorPool, ai->descriptorSetCount, r);
    return r;
}

static VkResult VKAPI_CALL hook_reset_pool(VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f) {
    PoolInfo *pi = find_pool(p);
    if (pi) {
        pi->full = 0, pi->cur = 0;
        for (uint32_t i = 0; i < pi->n_extra; i++) real_reset_pool(d, pi->extra[i], 0);
    }
    return real_reset_pool(d, p, f);
}

static void VKAPI_CALL hook_destroy_pool(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) {
    PoolInfo *pi = find_pool(p);
    if (pi) {
        for (uint32_t i = 0; i < pi->n_extra; i++) real_destroy_pool(d, pi->extra[i], NULL);
        pthread_mutex_lock(&pools_lock);
        pi->n_extra = 0;
        __atomic_store_n(&pi->pool, (VkDescriptorPool)NULL, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&pools_lock);
    }
    real_destroy_pool(d, p, a);
}

// Logs frame rate, render size and where each frame's time goes (calls and ms per frame
// for every Vulkan call that can block), every 5 s. The cost is two clock reads per hooked call,
// so vkUpdateDescriptorSets isn't hooked: Detroit makes up to 900,000 a frame, and timing them took 60 ms.
enum { S_SUBMIT, S_SUBMIT2, S_WAITFENCE, S_FENCESTAT, S_WAITSEM, S_SEMVAL, S_QIDLE, S_DIDLE, S_QUERY,
       S_ACQUIRE, S_PRESENT, S_ENDCB, S_ALLOC, S_GFXPIPE, S_COMPPIPE,
       S_DRAW, S_DRAWIDX, S_DRAWIND, S_DRAWIDXIND, S_DISPATCH, S_RPASS, S_RENDERING, S_BLIT, S_COPYIMG, S_CLEAR, S_QUERY_NR, S_FENCE_NR, S_QUERY_ERR, S_VFIXED, S_COUNT };
static const char *stat_name[S_COUNT] = {"submit", "submit2", "waitFences", "fenceStatus", "waitSem",
    "semValue", "queueIdle", "deviceIdle", "queryResults", "acquire", "present", "endCB", "allocSets",
    "gfxPipes", "compPipes",
    "draw", "drawIdx", "drawInd", "drawIdxInd", "dispatch", "renderPass", "rendering", "blit", "copyImg", "clearImg", "queryNotReady", "fenceNotReady", "queryError", "vertexFixed"};
static uint64_t stat_calls[S_COUNT], stat_ns[S_COUNT];

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void stat_add(int i, uint64_t t0) {
    __atomic_add_fetch(&stat_ns[i], now_ns() - t0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_calls[i], 1, __ATOMIC_RELAXED);
}
// Watchdog (diagnostics): every Vulkan call through TIMED is registered while it runs; a thread
// logs any call still running after 5 s, i.e. a game thread stuck inside the driver.
static struct { const char *name; uint64_t start; int reported; } inflight[64];
static int inflight_enter(const char *name) {
    for (int i = 0; i < 64; i++) {
        const char *z = NULL;
        if (__atomic_compare_exchange_n(&inflight[i].name, &z, name, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            inflight[i].reported = 0;
            __atomic_store_n(&inflight[i].start, now_ns(), __ATOMIC_RELEASE);
            return i;
        }
    }
    return -1;
}
static void inflight_leave(int i) {
    if (i < 0) return;
    if (inflight[i].reported) fprintf(stderr, "doomvk: watchdog: %s returned after %.1f s\n", inflight[i].name, (now_ns() - inflight[i].start) / 1e9);
    __atomic_store_n(&inflight[i].start, 0, __ATOMIC_RELEASE);  // so a reused slot never shows the old start time
    __atomic_store_n(&inflight[i].name, NULL, __ATOMIC_RELEASE);
}
static uint64_t last_present;  // set by hook_present; 0 until the first frame
static uint64_t footprint_mb(void) {
    struct rusage_info_v4 ri;
    return proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&ri) ? 0 : ri.ri_phys_footprint >> 20;
}
// After 15 s without a frame, put the stacks of the driver's threads in the log, so a bug report needs only that file.
static void log_stacks(void) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "f=$(mktemp /tmp/doomvk.XXXXXX) || exit; sample %d 1 -mayDie -file $f >/dev/null 2>&1; echo 'doomvk: stacks:'; "
             "sed -n '/^Call graph/,/^Total number/p' $f | grep -E 'Thread_|MVK|vk[A-Z]|DoomVK|Metal|AGX|IOGPU|sigtramp' | cut -c1-200 | head -300; rm -f $f", getpid());
    char *argv[] = {"/bin/sh", "-c", cmd, NULL}, *env[] = {"PATH=/usr/bin:/bin", NULL};  // not ours: it has the driver's settings
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, 2, 1);
    pid_t pid;
    if (!posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, env)) waitpid(pid, NULL, 0);
    posix_spawn_file_actions_destroy(&fa);
}
// Always on: when the picture stops, a user's log then says what the game was waiting for and how much memory it had.
static void *watchdog(void *arg) {
    (void)arg;
    uint64_t frozen = 0, stacks = 0;  // last_present of the freeze already reported
    int left = 3;
    for (;;) {
        sleep(1);
        uint64_t t = now_ns(), lp = __atomic_load_n(&last_present, __ATOMIC_RELAXED);
        if (frozen && lp != frozen) fprintf(stderr, "doomvk: freeze: frames again after %.0f s\n", (lp - frozen) / 1e9), frozen = 0;
        if (lp && !frozen && t > lp && t - lp > 5000000000ull) {
            int lvl = 0; size_t sz = sizeof lvl;
            sysctlbyname("kern.memorystatus_vm_pressure_level", &lvl, &sz, NULL, 0);  // 1 normal, 2 warning, 4 critical
            frozen = lp;
            fprintf(stderr, "doomvk: freeze: no new frame for 5 s, game uses %llu MB, memory pressure %d, pipelines built since the last report %llu\n",
                    (unsigned long long)footprint_mb(), lvl, (unsigned long long)(__atomic_load_n(&stat_calls[S_GFXPIPE], __ATOMIC_RELAXED) + __atomic_load_n(&stat_calls[S_COMPPIPE], __ATOMIC_RELAXED)));
        }
        if (frozen && stacks != frozen && left && t > lp && t - lp > 15000000000ull) stacks = frozen, left--, log_stacks();
        for (int i = 0; i < 64; i++) {
            const char *n = __atomic_load_n(&inflight[i].name, __ATOMIC_ACQUIRE);
            uint64_t st = __atomic_load_n(&inflight[i].start, __ATOMIC_ACQUIRE);
            if (n && st && !inflight[i].reported && t > st && t - st > 5000000000ull)
                inflight[i].reported = 1, fprintf(stderr, "doomvk: watchdog: %s blocked for %.1f s\n", n, (t - st) / 1e9);
        }
    }
    return NULL;
}
static void watchdog_start(void) {
    static int started;
    if (__atomic_exchange_n(&started, 1, __ATOMIC_RELAXED)) return;
    pthread_t th;
    if (!pthread_create(&th, NULL, watchdog, NULL)) pthread_detach(th);
}
#define TIMED(i, call) ({ int _w = inflight_enter(stat_name[i]); uint64_t _t = now_ns(); VkResult _r = (call); stat_add(i, _t); inflight_leave(_w); _r; })

static void report(uint32_t frames, double secs) {
    char line[1024];
    static int heat_tok = -1;
    if (heat_tok < 0) notify_register_check("com.apple.system.thermalpressurelevel", &heat_tok);
    uint64_t heat = 0;  // 0 normal, 1 moderate, 2 heavy (the Mac slows itself down), 3 trapping, 4 sleeping
    notify_get_state(heat_tok, &heat);
    int lvl = 0; size_t sz = sizeof lvl;
    sysctlbyname("kern.memorystatus_vm_pressure_level", &lvl, &sz, NULL, 0);
    int n = snprintf(line, sizeof line, "doomvk: %.1f fps | %llu MB, memory pressure %d, heat %llu |", frames / secs,
                     (unsigned long long)footprint_mb(), lvl, (unsigned long long)heat);
    for (int i = 0; i < S_COUNT; i++) {
        uint64_t c = __atomic_exchange_n(&stat_calls[i], 0, __ATOMIC_RELAXED);
        uint64_t ns = __atomic_exchange_n(&stat_ns[i], 0, __ATOMIC_RELAXED);
        if (c && n < (int)sizeof line - 64)
            n += snprintf(line + n, sizeof line - n, " %s %.1f/f %.1fms/f", stat_name[i],
                          (double)c / frames, ns / 1e6 / frames);
    }
    fprintf(stderr, "%s\n", line);
}

static PFN_vkQueuePresentKHR real_present;
static PFN_vkCreateSwapchainKHR real_create_swapchain;


// Diagnostics (DOOMVK_PROBE=1): every 5 s, read the frame about to be presented back to the CPU
// and log how bright it is, to tell "the game renders black" from "the window shows nothing".
static PFN_vkQueueSubmit r_submit;
// Render targets the game creates (diagnostics): the probe reads back a 64x64 patch of each.
#define MAX_RT 48
static struct { VkImage img; int fmt; uint32_t w, h, bpp; } rts[MAX_RT];
static pthread_mutex_t rt_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t fmt_bpp(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_R32_UINT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R32G32_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}
static VkDevice probe_dev;
static VkSwapchainKHR probe_sc;
static VkExtent2D probe_ext;
#define GD(name) ((PFN_##name)real_gdpa(probe_dev, #name))
static void probe_frame(VkQueue q, const VkPresentInfoKHR *pi, VkPresentInfoKHR *out, VkSemaphore *sem_out) {
    static VkCommandPool pool; static VkCommandBuffer cb; static VkBuffer buf; static VkDeviceMemory mem;
    static VkFence fence; static VkSemaphore sem; static VkDeviceSize size; static void *map;
    if (pi->swapchainCount != 1 || pi->pSwapchains[0] != probe_sc || !probe_dev) return;
    VkDeviceSize need = (VkDeviceSize)probe_ext.width * probe_ext.height * 4;
    if (!pool) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        GD(vkCreateCommandPool)(probe_dev, &pci, NULL, &pool);
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        GD(vkAllocateCommandBuffers)(probe_dev, &ai, &cb);
        VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        GD(vkCreateFence)(probe_dev, &fci, NULL, &fence);
        VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        GD(vkCreateSemaphore)(probe_dev, &sci, NULL, &sem);
    }
    if (size < need) {
        if (buf) GD(vkDestroyBuffer)(probe_dev, buf, NULL), GD(vkFreeMemory)(probe_dev, mem, NULL);
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        GD(vkCreateBuffer)(probe_dev, &bci, NULL, &buf);
        VkMemoryRequirements mr; GD(vkGetBufferMemoryRequirements)(probe_dev, buf, &mr);
        VkPhysicalDeviceMemoryProperties mp;
        ((PFN_vkGetPhysicalDeviceMemoryProperties)dlsym(dlopen(REAL_MVK, RTLD_NOLOAD | RTLD_LAZY), "vkGetPhysicalDeviceMemoryProperties"))(probe_pd, &mp);
        uint32_t t = 0, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        while (t < mp.memoryTypeCount && !((mr.memoryTypeBits >> t & 1) && (mp.memoryTypes[t].propertyFlags & want) == want)) t++;
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
        if (t == mp.memoryTypeCount || GD(vkAllocateMemory)(probe_dev, &mai, NULL, &mem)) { fprintf(stderr, "doomvk: probe: no host memory\n"); return; }
        GD(vkBindBufferMemory)(probe_dev, buf, mem, 0);
        GD(vkMapMemory)(probe_dev, mem, 0, VK_WHOLE_SIZE, 0, &map);
        size = need;
    }
    uint32_t n = 0; GD(vkGetSwapchainImagesKHR)(probe_dev, probe_sc, &n, NULL);
    VkImage imgs[16]; if (n > 16) return;
    GD(vkGetSwapchainImagesKHR)(probe_dev, probe_sc, &n, imgs);
    VkImage img = imgs[pi->pImageIndices[0]];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    GD(vkBeginCommandBuffer)(cb, &bi);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
        VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    GD(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy c = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {probe_ext.width, probe_ext.height, 1}};
    GD(vkCmdCopyImageToBuffer)(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT, b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    GD(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    static VkBuffer rtbuf; static VkDeviceMemory rtmem; static void *rtmap;
    const VkDeviceSize slot = 64 * 64 * 16;
    if (!rtbuf) {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, slot * MAX_RT, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        GD(vkCreateBuffer)(probe_dev, &bci, NULL, &rtbuf);
        VkMemoryRequirements mr; GD(vkGetBufferMemoryRequirements)(probe_dev, rtbuf, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0};
        VkPhysicalDeviceMemoryProperties mp;
        ((PFN_vkGetPhysicalDeviceMemoryProperties)dlsym(dlopen(REAL_MVK, RTLD_NOLOAD | RTLD_LAZY), "vkGetPhysicalDeviceMemoryProperties"))(probe_pd, &mp);
        while (mai.memoryTypeIndex < mp.memoryTypeCount && !((mr.memoryTypeBits >> mai.memoryTypeIndex & 1) &&
               (mp.memoryTypes[mai.memoryTypeIndex].propertyFlags & 6) == 6)) mai.memoryTypeIndex++;
        GD(vkAllocateMemory)(probe_dev, &mai, NULL, &rtmem);
        GD(vkBindBufferMemory)(probe_dev, rtbuf, rtmem, 0);
        GD(vkMapMemory)(probe_dev, rtmem, 0, VK_WHOLE_SIZE, 0, &rtmap);
    }
    pthread_mutex_lock(&rt_lock);
    __typeof__(rts) snap; memcpy(snap, rts, sizeof rts);
    pthread_mutex_unlock(&rt_lock);
    if (rtmap) memset(rtmap, 0, slot * MAX_RT);
    for (int i = 0; i < MAX_RT && rtmap; i++) {
        if (!snap[i].img) continue;
        VkImageMemoryBarrier rb = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            snap[i].img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        GD(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &rb);
        uint32_t cw = snap[i].w < 64 ? snap[i].w : 64, ch = snap[i].h < 64 ? snap[i].h : 64;
        VkBufferImageCopy rc = {slot * i, cw, ch, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            {(int32_t)(snap[i].w - cw) / 2, (int32_t)(snap[i].h - ch) / 2, 0}, {cw, ch, 1}};
        GD(vkCmdCopyImageToBuffer)(cb, snap[i].img, VK_IMAGE_LAYOUT_GENERAL, rtbuf, 1, &rc);
    }
    GD(vkEndCommandBuffer)(cb);
    VkPipelineStageFlags st[8] = {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT};
    if (pi->waitSemaphoreCount > 8) return;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, pi->waitSemaphoreCount, pi->pWaitSemaphores, st, 1, &cb, 1, &sem};
    if (r_submit ? r_submit(q, 1, &si, fence) : GD(vkQueueSubmit)(q, 1, &si, fence)) return;
    *out = *pi; *sem_out = sem;
    out->waitSemaphoreCount = 1; out->pWaitSemaphores = sem_out;
    GD(vkWaitForFences)(probe_dev, 1, &fence, VK_TRUE, 2000000000ull);
    GD(vkResetFences)(probe_dev, 1, &fence);
    for (int i = 0; i < MAX_RT && rtmap; i++) {
        if (!snap[i].img) continue;
        const uint8_t *b = (const uint8_t *)rtmap + slot * i;
        uint32_t n = 64 * 64 * snap[i].bpp, nz = 0;
        for (uint32_t k = 0; k < n; k++) nz += b[k] != 0;
        fprintf(stderr, "doomvk: rt %d fmt %d %ux%u nonzero %.0f%%\n", i, snap[i].fmt, snap[i].w, snap[i].h, 100.0 * nz / n);
    }
    const uint8_t *px = map; uint64_t sum[4] = {0}, lit = 0, cnt = 0;
    for (VkDeviceSize i = 0; i < need; i += 4 * 97, cnt++) {
        for (int k = 0; k < 4; k++) sum[k] += px[i + k];
        lit += (px[i] | px[i + 1] | px[i + 2]) > 8;
    }
    // Save the alpha channel (quarter size) as a greyscale BMP: shows any shapes hidden in a black frame.
    char path[1024]; const char *home = getenv("HOME");
    snprintf(path, sizeof path, "%s/DoomVK/probe-alpha.bmp", home ? home : "/tmp");
    FILE *f = fopen(path, "wb");
    if (f) {
        uint32_t w = probe_ext.width / 4, h = probe_ext.height / 4, row = (w * 3 + 3) & ~3u, sz = 54 + row * h;
        uint8_t hdr[54] = {'B', 'M'};
        memcpy(hdr + 2, &sz, 4); hdr[10] = 54; hdr[14] = 40; memcpy(hdr + 18, &w, 4);
        int32_t nh = -(int32_t)h; memcpy(hdr + 22, &nh, 4); hdr[26] = 1; hdr[28] = 24;
        fwrite(hdr, 1, 54, f);
        uint8_t line[4096 * 3] = {0};
        for (uint32_t y = 0; y < h && row <= sizeof line; y++) {
            for (uint32_t x = 0; x < w; x++) {
                const uint8_t *q = px + ((size_t)y * 4 * probe_ext.width + x * 4) * 4;
                line[x * 3] = line[x * 3 + 1] = line[x * 3 + 2] = q[3];
                if (q[0] | q[1] | q[2]) line[x * 3 + 2] = 255;  // any colour at all: mark red
            }
            fwrite(line, 1, row, f);
        }
        fclose(f);
    }
    fprintf(stderr, "doomvk: probe %ux%u avg B%llu G%llu R%llu A%llu, %.1f%% lit\n", probe_ext.width, probe_ext.height,
            sum[0] / cnt, sum[1] / cnt, sum[2] / cnt, sum[3] / cnt, 100.0 * lit / cnt);
}

// Frame cap (DOOMVK_FPS_CAP=N): returns how long to sleep so presents come every 1/N s.
// After a slow frame it restarts the schedule instead of rushing to catch up.
static uint64_t frame_wait(uint64_t now, uint64_t *next, uint64_t interval) {
    if (!*next || *next + interval < now) *next = now;
    uint64_t wait = *next > now ? *next - now : 0;
    *next += interval;
    return wait;
}

// ---- MetalFX upscaling (DOOMVK_METALFX=1) ----
// Approach adapted from RisenSamurai's Detroit-Become-Human-Performance-boost-MetalFX (MIT, (c) 2026 Vladislav).
// The game gets stand-in swapchain images at its own size; each presented frame is upscaled by MTLFXSpatialScaler
// (metalfx.m) into a private image and copied into a real swapchain image of output size. Ordering runs through one
// timeline semaphore exported as an MTLSharedEvent, per frame n: 3n+1 game frame done, 3n+2 upscaled, 3n+3 copied.
// The game's swapchain handle is the real one, so recreation (oldSwapchain) and destroy need no translation.
void *mfx_create(void *dev, void *const *src, uint32_t n, void *dst, uint32_t in_w, uint32_t in_h, uint32_t out_w, uint32_t out_h);
int mfx_encode(void *ctx, uint32_t slot, void *event, uint64_t wait, uint64_t signal);
void mfx_destroy(void *ctx);
double mfx_layer_scale(void *layer_or_view, double scale);
double mfx_screen_scale(void *layer_or_view);
void hud_show_fps(double fps);  // metalfx.m: on-screen FPS counter

static int mfx_on(void) { static int on = -1; if (on < 0) { const char *v = getenv("DOOMVK_METALFX"); on = v && atoi(v); } return on; }
static double mfx_out(void) { const char *v = getenv("DOOMVK_METALFX_OUT"); double s = v ? atof(v) : 2.0; return s < 1 ? 1 : s > 3 ? 3 : s; }

// Upscale factor, limited so the output never exceeds the screen's real pixels; 1 or less means don't upscale.
static double mfx_factor(double want, double layer, double screen) { return want * layer > screen ? screen / layer : want; }

#define MFX_RING 4
typedef struct {
    VkSwapchainKHR sc;  // real swapchain, also the game's handle
    VkSurfaceKHR surface;
    uint32_t n, nreal, next;
    VkImage img[8], real[8], up;
    VkDeviceMemory mem[8], upmem;
    uint64_t slot_val[8];
    VkExtent2D in, out, rext;
    VkCommandPool pool;
    struct { VkCommandBuffer cb; VkSemaphore acq, pres; uint64_t done; } ring[MFX_RING];
    void *mfx;
} VSwap;
static VSwap *vswaps[8];
static VkDevice mfx_dev;
static VkQueue mfx_queue;           // the game's (first) queue, for our submits
static VkSemaphore mfx_tl;          // timeline semaphore = MTLSharedEvent
static void *mfx_event, *mfx_mtldev;
static uint64_t mfx_frame, mfx_frames;
static struct { VkSurfaceKHR s; void *layer; double scale; } mfx_surfaces[8];
#define MD(name) ((PFN_##name)real_gdpa(mfx_dev, #name))

static PFN_vkWaitSemaphores mfx_waitsem;
static int mfx_wait(uint64_t value) {  // CPU wait until the timeline reaches value
    PFN_vkWaitSemaphores w = mfx_waitsem;
    if (!w) w = MD(vkWaitSemaphores);
    if (!w) w = (PFN_vkWaitSemaphores)real_gdpa(mfx_dev, "vkWaitSemaphoresKHR");
    mfx_waitsem = w;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, NULL, 0, 1, &mfx_tl, &value};
    return w && value ? w(mfx_dev, &wi, 2000000000ull) == VK_SUCCESS : 1;
}
static VSwap *vswap_find(VkSwapchainKHR sc) { for (int i = 0; i < 8; i++) if (vswaps[i] && vswaps[i]->sc == sc) return vswaps[i]; return NULL; }
static double surface_scale(VkSurfaceKHR s) { for (int i = 0; i < 8; i++) if (mfx_surfaces[i].s == s && s) return mfx_surfaces[i].scale; return 1; }

static PFN_vkCreateMetalSurfaceEXT r_metalsurf;
static VkResult VKAPI_CALL h_metalsurf(VkInstance in, const VkMetalSurfaceCreateInfoEXT *ci, const VkAllocationCallbacks *a, VkSurfaceKHR *s) {
    VkResult r = r_metalsurf(in, ci, a, s);
    for (int i = 0; r == VK_SUCCESS && i < 8; i++) if (!mfx_surfaces[i].s) { mfx_surfaces[i].s = *s, mfx_surfaces[i].layer = (void *)ci->pLayer, mfx_surfaces[i].scale = 1; break; }
    return r;
}
static PFN_vkCreateMacOSSurfaceMVK r_macsurf;
static VkResult VKAPI_CALL h_macsurf(VkInstance in, const VkMacOSSurfaceCreateInfoMVK *ci, const VkAllocationCallbacks *a, VkSurfaceKHR *s) {
    VkResult r = r_macsurf(in, ci, a, s);
    for (int i = 0; r == VK_SUCCESS && i < 8; i++) if (!mfx_surfaces[i].s) { mfx_surfaces[i].s = *s, mfx_surfaces[i].layer = (void *)ci->pView, mfx_surfaces[i].scale = 1; break; }
    return r;
}
// The game must keep seeing the window's own size, not the upscaled drawable size.
static PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR r_caps;
static void unscale_caps(VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c) {
    double k = surface_scale(s);
    if (k != 1 && c->currentExtent.width != 0xFFFFFFFF)
        c->currentExtent.width = (uint32_t)(c->currentExtent.width / k + 0.5), c->currentExtent.height = (uint32_t)(c->currentExtent.height / k + 0.5);
}
static VkResult VKAPI_CALL h_caps(VkPhysicalDevice pd, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR *c) {
    VkResult r = r_caps(pd, s, c);
    if (r == VK_SUCCESS) unscale_caps(s, c);
    return r;
}
static PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR r_caps2;
static VkResult VKAPI_CALL h_caps2(VkPhysicalDevice pd, const VkPhysicalDeviceSurfaceInfo2KHR *si, VkSurfaceCapabilities2KHR *c) {
    VkResult r = r_caps2(pd, si, c);
    if (r == VK_SUCCESS) unscale_caps(si->surface, &c->surfaceCapabilities);
    return r;
}

static PFN_vkGetDeviceQueue r_getq;
static void VKAPI_CALL h_getq(VkDevice d, uint32_t fam, uint32_t idx, VkQueue *q) {
    r_getq(d, fam, idx, q);
    if (!mfx_queue && fam == 0) mfx_queue = *q;
}
static PFN_vkGetDeviceQueue2 r_getq2;
static void VKAPI_CALL h_getq2(VkDevice d, const VkDeviceQueueInfo2 *qi, VkQueue *q) {
    r_getq2(d, qi, q);
    if (!mfx_queue && qi->queueFamilyIndex == 0) mfx_queue = *q;
}

// Adds VK_EXT_metal_objects and the timeline semaphore feature to the device the game creates.
static int mfx_prepare_device(VkPhysicalDevice pd, VkDeviceCreateInfo *copy, const char **exts, VkPhysicalDeviceTimelineSemaphoreFeatures *tl) {
    uint32_t n = 0;
    PFN_vkEnumerateDeviceExtensionProperties en = (PFN_vkEnumerateDeviceExtensionProperties)dlsym(dlopen(REAL_MVK, RTLD_NOLOAD | RTLD_LAZY), "vkEnumerateDeviceExtensionProperties");
    if (!en || en(pd, NULL, &n, NULL) || !n) return 0;
    VkExtensionProperties *ep = calloc(n, sizeof *ep);
    en(pd, NULL, &n, ep);
    int have = 0;
    for (uint32_t i = 0; i < n; i++) have |= !strcmp(ep[i].extensionName, VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
    free(ep);
    if (!have || copy->enabledExtensionCount > 254) return 0;
    int already = 0;
    for (uint32_t i = 0; i < copy->enabledExtensionCount; i++) {
        exts[i] = copy->ppEnabledExtensionNames[i];
        already |= !strcmp(exts[i], VK_EXT_METAL_OBJECTS_EXTENSION_NAME);
    }
    if (!already) exts[copy->enabledExtensionCount++] = VK_EXT_METAL_OBJECTS_EXTENSION_NAME;
    // A Vulkan 1.1 device has no core vkWaitSemaphores: the KHR extension provides it.
    int tlext = 0;
    for (uint32_t i = 0; i < copy->enabledExtensionCount; i++) tlext |= !strcmp(exts[i], VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    if (!tlext) exts[copy->enabledExtensionCount++] = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME;
    copy->ppEnabledExtensionNames = exts;
    int done = 0;
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)copy->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) ((VkPhysicalDeviceVulkan12Features *)s)->timelineSemaphore = VK_TRUE, done = 1;
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) ((VkPhysicalDeviceTimelineSemaphoreFeatures *)s)->timelineSemaphore = VK_TRUE, done = 1;
    }
    if (!done) *tl = (VkPhysicalDeviceTimelineSemaphoreFeatures){VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, (void *)copy->pNext, VK_TRUE}, copy->pNext = tl;
    return 1;
}

static int mfx_device_objects(void) {  // the MTLDevice and the shared-event timeline, once
    if (mfx_tl) return 1;
    VkExportMetalDeviceInfoEXT di = {VK_STRUCTURE_TYPE_EXPORT_METAL_DEVICE_INFO_EXT};
    VkExportMetalObjectsInfoEXT oi = {VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT, &di};
    MD(vkExportMetalObjectsEXT)(mfx_dev, &oi);
    if (!(mfx_mtldev = di.mtlDevice)) return 0;
    VkExportMetalObjectCreateInfoEXT ex = {VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT, NULL, VK_EXPORT_METAL_OBJECT_TYPE_METAL_SHARED_EVENT_BIT_EXT};
    VkSemaphoreTypeCreateInfo ty = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, &ex, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ty};
    VkSemaphore s;
    if (MD(vkCreateSemaphore)(mfx_dev, &sci, NULL, &s)) return 0;
    VkExportMetalSharedEventInfoEXT ei = {VK_STRUCTURE_TYPE_EXPORT_METAL_SHARED_EVENT_INFO_EXT, NULL, s};
    oi.pNext = &ei;
    MD(vkExportMetalObjectsEXT)(mfx_dev, &oi);
    if (!(mfx_event = ei.mtlSharedEvent)) { MD(vkDestroySemaphore)(mfx_dev, s, NULL); return 0; }
    mfx_tl = s;
    return 1;
}

static int mfx_image(VkFormat f, VkExtent2D e, VkImageUsageFlags u, VkImage *img, VkDeviceMemory *mem, void **tex) {
    VkExportMetalObjectCreateInfoEXT ex = {VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT, NULL, VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT};
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ex, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, VK_IMAGE_TYPE_2D, f,
                             {e.width, e.height, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u};
    if (MD(vkCreateImage)(mfx_dev, &ici, NULL, img)) return 0;
    VkMemoryRequirements mr;
    MD(vkGetImageMemoryRequirements)(mfx_dev, *img, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)dlsym(dlopen(REAL_MVK, RTLD_NOLOAD | RTLD_LAZY), "vkGetPhysicalDeviceMemoryProperties"))(probe_pd, &mp);
    uint32_t t = mp.memoryTypeCount;  // device-local and not host-visible, so the texture is Private (MetalFX output needs that)
    for (uint32_t i = 0; i < mp.memoryTypeCount && t == mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) t = i;
    for (uint32_t i = 0; i < mp.memoryTypeCount && t == mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = i;
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t};
    if (t == mp.memoryTypeCount || MD(vkAllocateMemory)(mfx_dev, &mai, NULL, mem)) { MD(vkDestroyImage)(mfx_dev, *img, NULL), *img = VK_NULL_HANDLE; return 0; }
    MD(vkBindImageMemory)(mfx_dev, *img, *mem, 0);
    VkExportMetalTextureInfoEXT ti = {VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT, NULL, *img, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_ASPECT_PLANE_0_BIT};
    VkExportMetalObjectsInfoEXT oi = {VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT, &ti};
    MD(vkExportMetalObjectsEXT)(mfx_dev, &oi);
    *tex = ti.mtlTexture;
    return *tex != NULL;
}

static void vswap_free(VSwap *v) {
    if (mfx_tl) {  // wait for our last frame on it
        uint64_t last = 0;
        for (int r = 0; r < MFX_RING; r++) if (v->ring[r].done > last) last = v->ring[r].done;
        mfx_wait(last);
    }
    mfx_destroy(v->mfx);
    for (uint32_t i = 0; i < v->n; i++) if (v->img[i]) MD(vkDestroyImage)(mfx_dev, v->img[i], NULL), MD(vkFreeMemory)(mfx_dev, v->mem[i], NULL);
    if (v->up) MD(vkDestroyImage)(mfx_dev, v->up, NULL), MD(vkFreeMemory)(mfx_dev, v->upmem, NULL);
    for (int r = 0; r < MFX_RING; r++) {
        if (v->ring[r].acq) MD(vkDestroySemaphore)(mfx_dev, v->ring[r].acq, NULL);
        if (v->ring[r].pres) MD(vkDestroySemaphore)(mfx_dev, v->ring[r].pres, NULL);
    }
    if (v->pool) MD(vkDestroyCommandPool)(mfx_dev, v->pool, NULL);
    free(v);
}

// Called with the real swapchain just created at output size; returns 0 (and cleans up) if anything is missing.
static int vswap_make(VkDevice d, const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR sc, VkExtent2D rext) {
    VSwap *v = calloc(1, sizeof *v);
    const char *why = NULL;
    v->sc = sc, v->surface = ci->surface, v->in = ci->imageExtent, v->rext = rext;
    // MTLFXSpatialScaler goes up to 3x; a blit covers the rest
    v->out.width = rext.width < ci->imageExtent.width * 3 ? rext.width : ci->imageExtent.width * 3;
    v->out.height = rext.height < ci->imageExtent.height * 3 ? rext.height : ci->imageExtent.height * 3;
    v->n = ci->minImageCount < 3 ? 3 : ci->minImageCount > 8 ? 8 : ci->minImageCount;
    void *tex[8], *uptex = NULL;
    if (!mfx_device_objects()) why = "no Metal device or shared event (VK_EXT_metal_objects)";
    if (!mfx_queue) MD(vkGetDeviceQueue)(d, 0, 0, &mfx_queue);
    for (uint32_t i = 0; !why && i < v->n; i++)
        if (!mfx_image(ci->imageFormat, v->in, ci->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &v->img[i], &v->mem[i], &tex[i]))
            why = "stand-in image";
    if (!why && !mfx_image(ci->imageFormat, v->out, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &v->up, &v->upmem, &uptex))
        why = "upscaled image";
    if (!why) {
        v->nreal = 8;
        if (MD(vkGetSwapchainImagesKHR)(d, sc, &v->nreal, v->real) < 0 || !v->nreal) why = "real swapchain images";
    }
    if (!why) {
        VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        if (MD(vkCreateCommandPool)(d, &pci, NULL, &v->pool)) why = "command pool";
        for (int r = 0; !why && r < MFX_RING; r++) {
            VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, v->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            if (MD(vkAllocateCommandBuffers)(d, &ai, &v->ring[r].cb) || MD(vkCreateSemaphore)(d, &sci, NULL, &v->ring[r].acq) ||
                MD(vkCreateSemaphore)(d, &sci, NULL, &v->ring[r].pres)) why = "command buffers";
        }
    }
    if (!why && !(v->mfx = mfx_create(mfx_mtldev, tex, v->n, uptex, v->in.width, v->in.height, v->out.width, v->out.height))) why = "scaler";
    int slot = -1;
    for (int i = 0; !why && i < 8 && slot < 0; i++) if (!vswaps[i]) slot = i;
    if (!why && slot < 0) why = "too many swapchains";
    if (why) { fprintf(stderr, "doomvk: metalfx off: %s\n", why); vswap_free(v); return 0; }
    vswaps[slot] = v;
    fprintf(stderr, "doomvk: metalfx %ux%u -> %ux%u (swapchain %ux%u, %u stand-in images)\n", v->in.width, v->in.height,
            v->out.width, v->out.height, rext.width, rext.height, v->n);
    return 1;
}

// Real swapchain at output size for a stand-in one; *sc is the game's handle. 0: not done, use the normal path.
static int mfx_create_swapchain(VkDevice d, VkSwapchainCreateInfoKHR *copy, const VkAllocationCallbacks *a, VkSwapchainKHR *sc, VkResult *res) {
    if (!mfx_on() || mfx_dev != d || (copy->imageFormat != VK_FORMAT_B8G8R8A8_UNORM && copy->imageFormat != VK_FORMAT_B8G8R8A8_SRGB) ||
        copy->imageExtent.width < 256 || copy->imageExtent.height < 256) return 0;
    void *layer = NULL; int si = -1;
    for (int i = 0; i < 8; i++) if (mfx_surfaces[i].s == copy->surface && copy->surface) si = i, layer = mfx_surfaces[i].layer;
    double k = mfx_out();
    if (si < 0 || !layer || !mfx_layer_scale(layer, 0)) { fprintf(stderr, "doomvk: metalfx off: unknown surface layer\n"); return 0; }
    // A drawable bigger than the layer's own size: raise contentsScale so the layer expects it (else out-of-date).
    double base = mfx_surfaces[si].scale == 1 ? mfx_layer_scale(layer, 0) : mfx_layer_scale(layer, 0) / mfx_surfaces[si].scale;
    k = mfx_factor(k, base, mfx_screen_scale(layer));
    if (k <= 1.01) {
        mfx_layer_scale(layer, base), mfx_surfaces[si].scale = 1;
        fprintf(stderr, "doomvk: metalfx off: %ux%u already fills the screen's pixels\n", copy->imageExtent.width, copy->imageExtent.height);
        return 0;
    }
    mfx_layer_scale(layer, base * k);
    mfx_surfaces[si].scale = k;
    VkSurfaceCapabilitiesKHR caps;
    VkExtent2D rext = {(uint32_t)(copy->imageExtent.width * k + 0.5), (uint32_t)(copy->imageExtent.height * k + 0.5)};
    if (r_caps && r_caps(probe_pd, copy->surface, &caps) == VK_SUCCESS && caps.currentExtent.width != 0xFFFFFFFF) rext = caps.currentExtent;
    VkSwapchainCreateInfoKHR rc = *copy;
    rc.imageExtent = rext;
    rc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult r = real_create_swapchain(d, &rc, a, sc);
    if (r == VK_SUCCESS && vswap_make(d, copy, *sc, rext)) { *res = r; return 1; }
    if (r == VK_SUCCESS) MD(vkDestroySwapchainKHR)(d, *sc, a);
    mfx_layer_scale(layer, base);
    mfx_surfaces[si].scale = 1;
    return 0;
}

static PFN_vkGetSwapchainImagesKHR r_scimgs;
static VkResult VKAPI_CALL h_scimgs(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *imgs) {
    VSwap *v = vswap_find(sc);
    if (!v) return r_scimgs(d, sc, n, imgs);
    if (!imgs) { *n = v->n; return VK_SUCCESS; }
    uint32_t c = *n < v->n ? *n : v->n;
    memcpy(imgs, v->img, c * sizeof *imgs);
    *n = c;
    return c < v->n ? VK_INCOMPLETE : VK_SUCCESS;
}
// Forget what belongs to a destroyed surface or device: the next one may reuse the handle.
static PFN_vkDestroySurfaceKHR r_destroysurf;
static void VKAPI_CALL h_destroysurf(VkInstance in, VkSurfaceKHR s, const VkAllocationCallbacks *a) {
    for (int i = 0; i < 8; i++)
        if (s && mfx_surfaces[i].s == s) {
            if (mfx_surfaces[i].scale != 1) mfx_layer_scale(mfx_surfaces[i].layer, mfx_layer_scale(mfx_surfaces[i].layer, 0) / mfx_surfaces[i].scale);
            memset(&mfx_surfaces[i], 0, sizeof mfx_surfaces[i]);
        }
    r_destroysurf(in, s, a);
}
static PFN_vkDestroyDevice r_destroydev;
static void VKAPI_CALL h_destroydev(VkDevice d, const VkAllocationCallbacks *a) {
    if (d && d == mfx_dev) {
        if (mfx_tl) MD(vkDestroySemaphore)(d, mfx_tl, NULL);
        mfx_dev = NULL, mfx_queue = NULL, mfx_tl = VK_NULL_HANDLE, mfx_event = mfx_mtldev = NULL, mfx_waitsem = NULL, mfx_frame = 0;
    }
    r_destroydev(d, a);
}
static PFN_vkDestroySwapchainKHR r_destroysc;
static void VKAPI_CALL h_destroysc(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    for (int i = 0; i < 8; i++) if (vswaps[i] && vswaps[i]->sc == sc) { fprintf(stderr, "doomvk: metalfx swapchain destroyed after %llu frames\n", (unsigned long long)mfx_frame); vswap_free(vswaps[i]); vswaps[i] = NULL; }
    r_destroysc(d, sc, a);
}

// Acquire on a stand-in swapchain: next slot once MetalFX has finished reading it; signal the game's semaphore/fence.
static VkResult mfx_acquire(VSwap *v, VkSemaphore s, VkFence f, uint32_t *idx) {
    uint32_t i = v->next++ % v->n;
    mfx_wait(v->slot_val[i]);
    if (s || f) {
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        if (s) si.signalSemaphoreCount = 1, si.pSignalSemaphores = &s;
        r_submit(mfx_queue, 1, &si, f);
    }
    *idx = i;
    return VK_SUCCESS;
}

static VkResult mfx_present(VkQueue q, const VkPresentInfoKHR *pi, VSwap *v) {
    uint64_t n = mfx_frame++, b = 3 * n;
    uint32_t slot = pi->pImageIndices[0];
    // 1. game's frame done -> timeline b+1. Also waits for b, the previous frame's copy: all frames share v->up.
    VkPipelineStageFlags st[16];
    VkSemaphore ws1[16];
    uint64_t sig1 = b + 1, w0[16] = {0};
    uint32_t nw = pi->waitSemaphoreCount < 15 ? pi->waitSemaphoreCount : 15;
    for (uint32_t i = 0; i < nw; i++) ws1[i] = pi->pWaitSemaphores[i], st[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    ws1[nw] = mfx_tl, w0[nw] = b, st[nw++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo t1 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, nw, w0, 1, &sig1};
    VkSubmitInfo s1 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t1, nw, ws1, st, 0, NULL, 1, &mfx_tl};
    r_submit(q, 1, &s1, VK_NULL_HANDLE);
    // 2. MetalFX on our own Metal queue: waits b+1, signals b+2
    mfx_encode(v->mfx, slot, mfx_event, b + 1, b + 2);
    v->slot_val[slot] = b + 2;
    // 3. copy into a real swapchain image (waits b+2, signals b+3), then present it
    __typeof__(v->ring[0]) *r = &v->ring[n % MFX_RING];
    mfx_wait(r->done);
    uint32_t ri = 0;
    VkResult ar = MD(vkAcquireNextImageKHR)(mfx_dev, v->sc, UINT64_MAX, r->acq, VK_NULL_HANDLE, &ri);
    uint64_t sig3 = b + 3;
    if (ar < 0) {  // keep the timeline moving so later waits don't hang
        uint64_t w2 = b + 2;
        VkTimelineSemaphoreSubmitInfo t = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 1, &w2, 1, &sig3};
        VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo s = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t, 1, &mfx_tl, &ws, 0, NULL, 1, &mfx_tl};
        r_submit(q, 1, &s, VK_NULL_HANDLE);
        r->done = sig3;
        if (pi->pResults) pi->pResults[0] = ar;
        return ar;
    }
    VkCommandBuffer cb = r->cb;
    MD(vkResetCommandBuffer)(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    MD(vkBeginCommandBuffer)(cb, &bi);
    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier pre[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, v->up, rng},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, v->real[ri], rng}};
    MD(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, pre);
    VkImageSubresourceLayers l = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (v->out.width == v->rext.width && v->out.height == v->rext.height) {
        VkImageCopy c = {l, {0, 0, 0}, l, {0, 0, 0}, {v->out.width, v->out.height, 1}};
        MD(vkCmdCopyImage)(cb, v->up, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->real[ri], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {
        VkImageBlit bl = {l, {{0, 0, 0}, {(int32_t)v->out.width, (int32_t)v->out.height, 1}}, l, {{0, 0, 0}, {(int32_t)v->rext.width, (int32_t)v->rext.height, 1}}};
        MD(vkCmdBlitImage)(cb, v->up, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->real[ri], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
    }
    VkImageMemoryBarrier post = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, v->real[ri], rng};
    MD(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &post);
    MD(vkEndCommandBuffer)(cb);
    VkSemaphore ws2[2] = {r->acq, mfx_tl}, ss2[2] = {r->pres, mfx_tl};
    uint64_t wv[2] = {0, b + 2}, sv[2] = {0, sig3};
    VkPipelineStageFlags wst[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
    VkTimelineSemaphoreSubmitInfo t3 = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, NULL, 2, wv, 2, sv};
    VkSubmitInfo s3 = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &t3, 2, ws2, wst, 1, &cb, 2, ss2};
    r_submit(q, 1, &s3, VK_NULL_HANDLE);
    r->done = sig3;
    VkPresentInfoKHR rp = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &r->pres, 1, &v->sc, &ri, NULL};
    VkResult res = real_present(q, &rp);
    if (pi->pResults) pi->pResults[0] = res;
    if (res >= 0) mfx_frames++;
    if (res < 0) fprintf(stderr, "doomvk: metalfx present %llu slot %u real %u acquire %d present %d\n", (unsigned long long)n, slot, ri, ar, res);
    return res;
}
// ---- end MetalFX ----

static VkResult VKAPI_CALL hook_present(VkQueue q, const VkPresentInfoKHR *pi) {
    // shortcut: plain statics, fine because idTech presents from a single render thread.
    static uint32_t frames;
    static uint64_t t0, next_present;
    static int cap = -1;
    if (cap < 0) { const char *c = getenv("DOOMVK_FPS_CAP"); cap = c ? atoi(c) : 0; }
    if (cap > 0) {
        uint64_t w = frame_wait(now_ns(), &next_present, 1000000000ull / cap);
        if (w) { struct timespec ts = {(time_t)(w / 1000000000ull), (long)(w % 1000000000ull)}; nanosleep(&ts, NULL); }
    }
    uint64_t now = now_ns();
    __atomic_store_n(&last_present, now, __ATOMIC_RELAXED);
    if (!t0) t0 = now;
    static int hud = -1;  // FPS counter, refreshed twice a second
    static uint32_t hud_frames;
    static uint64_t hud_t0;
    if (hud < 0) { const char *h = getenv("DOOMVK_HUD"); hud = h ? atoi(h) : 0; }
    if (hud && (++hud_frames, !hud_t0 ? (hud_t0 = now, 0) : now - hud_t0 >= 500000000ull))
        hud_show_fps(hud_frames * 1e9 / (now - hud_t0)), hud_frames = 0, hud_t0 = now;
    if (++frames, now - t0 >= 5000000000ull) {
        report(frames, (now - t0) / 1e9);
        frames = 0;
        t0 = now;
        const char *pr = getenv("DOOMVK_PROBE");
        VkPresentInfoKHR p2; VkSemaphore s2;
        if (mfx_frames) fprintf(stderr, "doomvk: metalfx upscaled %llu frames\n", (unsigned long long)mfx_frames), mfx_frames = 0;
        if (pr && atoi(pr) && (p2.sType = 0, probe_frame(q, pi, &p2, &s2), p2.sType)) return TIMED(S_PRESENT, real_present(q, &p2));
    }
    VSwap *v = pi->swapchainCount == 1 ? vswap_find(pi->pSwapchains[0]) : NULL;  // shortcut: one swapchain per present, as both games do
    if (v) return TIMED(S_PRESENT, mfx_present(q, pi, v));
    return TIMED(S_PRESENT, real_present(q, pi));
}

static VkResult VKAPI_CALL hook_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci,
                                                 const VkAllocationCallbacks *a, VkSwapchainKHR *sc) {
    // Vsync off unless DOOMVK_VSYNC=1: FIFO rounds every frame up to a whole refresh interval,
    // and a macOS window is composited anyway, so immediate mode doesn't tear.
    VkSwapchainCreateInfoKHR copy = *ci;
    const char *vs = getenv("DOOMVK_VSYNC");
    if (!(vs && atoi(vs))) copy.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    // A non-opaque layer shows a frame whose alpha is 0 as see-through (black on Wine's window).
    copy.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    VkResult r;
    if (mfx_create_swapchain(d, &copy, a, sc, &r)) { watchdog_start(); return r; }
    r = real_create_swapchain(d, &copy, a, sc);
    if (r != VK_SUCCESS) r = real_create_swapchain(d, ci, a, sc), copy = *ci;
    if (r == VK_SUCCESS) probe_dev = d, probe_sc = *sc, probe_ext = ci->imageExtent, watchdog_start();
    fprintf(stderr, "doomvk: swapchain %ux%u, %u images, present mode %d (game asked %d), format %d space %d usage 0x%x alpha %d->%d -> %d\n",
            ci->imageExtent.width, ci->imageExtent.height, ci->minImageCount, copy.presentMode, ci->presentMode,
            ci->imageFormat, ci->imageColorSpace, ci->imageUsage, ci->compositeAlpha, copy.compositeAlpha, r);
    return r;
}

static PFN_vkQueueSubmit r_submit;
static PFN_vkQueueSubmit2 r_submit2;
static PFN_vkWaitForFences r_waitfence;
static PFN_vkGetFenceStatus r_fencestat;
static PFN_vkWaitSemaphores r_waitsem;
static PFN_vkGetSemaphoreCounterValue r_semval;
static PFN_vkQueueWaitIdle r_qidle;
static PFN_vkDeviceWaitIdle r_didle;
static PFN_vkGetQueryPoolResults r_query;
static PFN_vkAcquireNextImageKHR r_acquire;
static PFN_vkEndCommandBuffer r_endcb;
static PFN_vkCreateGraphicsPipelines r_gfxpipe;
static PFN_vkCreateComputePipelines r_comppipe;


// Diagnostics: remember what last happened to each fence, to explain one that never signals.
static struct { VkFence f; VkFenceCreateFlags flags; uint32_t resets, polls; char op[120]; } fences[512];
static pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
static int fence_slot(VkFence f) {  // call with fence_lock held
    int empty = -1;
    for (int i = 0; i < 512; i++) { if (fences[i].f == f) return i; if (!fences[i].f && empty < 0) empty = i; }
    if (empty >= 0) memset(&fences[empty], 0, sizeof fences[empty]), fences[empty].f = f;
    return empty;
}
static void fence_note(VkFence f, const char *op) {
    if (!f) return;
    pthread_mutex_lock(&fence_lock);
    int i = fence_slot(f);
    if (i >= 0) snprintf(fences[i].op, sizeof fences[i].op, "%s", op), fences[i].polls = 0;
    pthread_mutex_unlock(&fence_lock);
}
static PFN_vkCreateFence r_cfence;
static VkResult VKAPI_CALL h_cfence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *f) {
    VkResult r = r_cfence(d, ci, a, f);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&fence_lock);
        int i = fence_slot(*f);
        if (i >= 0) fences[i].flags = ci->flags, snprintf(fences[i].op, sizeof fences[i].op, "created");
        pthread_mutex_unlock(&fence_lock);
    }
    return r;
}
static PFN_vkResetFences r_rfence;
static VkResult VKAPI_CALL h_rfence(VkDevice d, uint32_t n, const VkFence *f) {
    pthread_mutex_lock(&fence_lock);
    for (uint32_t k = 0; k < n; k++) { int i = fence_slot(f[k]); if (i >= 0) fences[i].resets++, snprintf(fences[i].op, sizeof fences[i].op, "reset"); }
    pthread_mutex_unlock(&fence_lock);
    return r_rfence(d, n, f);
}
static PFN_vkQueueBindSparse r_sparse;
static VkResult VKAPI_CALL h_sparse(VkQueue q, uint32_t n, const VkBindSparseInfo *b, VkFence f) {
    VkResult r = r_sparse(q, n, b, f);
    char op[120]; snprintf(op, sizeof op, "bindSparse n=%u -> %d", n, r); fence_note(f, op);
    return r;
}
static void fence_polled(VkFence f, VkResult r) {
    if (r != VK_NOT_READY) return;
    pthread_mutex_lock(&fence_lock);
    int i = fence_slot(f);
    if (i >= 0 && ++fences[i].polls == 50)
        fprintf(stderr, "doomvk: fence %p not ready after 50 polls: created flags %u, resets %u, last: %s\n",
                (void *)f, fences[i].flags, fences[i].resets, fences[i].op);
    pthread_mutex_unlock(&fence_lock);
}

static VkResult VKAPI_CALL h_submit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    VkResult r = TIMED(S_SUBMIT, r_submit(q, n, s, f));
    if (f) {
        uint32_t cbs = 0, w = 0, sg = 0;
        for (uint32_t k = 0; k < n; k++) cbs += s[k].commandBufferCount, w += s[k].waitSemaphoreCount, sg += s[k].signalSemaphoreCount;
        char op[120]; snprintf(op, sizeof op, "submit q=%p n=%u cbs=%u waits=%u signals=%u -> %d", (void *)q, n, cbs, w, sg, r);
        fence_note(f, op);
    }
    return r;
}
static VkResult VKAPI_CALL h_submit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f) {
    VkResult r = TIMED(S_SUBMIT2, r_submit2(q, n, s, f));
    char op[120]; snprintf(op, sizeof op, "submit2 q=%p n=%u -> %d", (void *)q, n, r); fence_note(f, op);
    return r;
}
static VkResult VKAPI_CALL h_waitfence(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t t) { return TIMED(S_WAITFENCE, r_waitfence(d, n, f, all, t)); }
static VkResult VKAPI_CALL h_fencestat(VkDevice d, VkFence f) {
    VkResult r = TIMED(S_FENCESTAT, r_fencestat(d, f));
    if (r == VK_NOT_READY) __atomic_add_fetch(&stat_calls[S_FENCE_NR], 1, __ATOMIC_RELAXED);
    fence_polled(f, r);
    return r;
}
static VkResult VKAPI_CALL h_waitsem(VkDevice d, const VkSemaphoreWaitInfo *w, uint64_t t) { return TIMED(S_WAITSEM, r_waitsem(d, w, t)); }
static VkResult VKAPI_CALL h_semval(VkDevice d, VkSemaphore s, uint64_t *v) { return TIMED(S_SEMVAL, r_semval(d, s, v)); }
static VkResult VKAPI_CALL h_qidle(VkQueue q) { return TIMED(S_QIDLE, r_qidle(q)); }
static VkResult VKAPI_CALL h_didle(VkDevice d) { return TIMED(S_DIDLE, r_didle(d)); }
static VkResult VKAPI_CALL h_query(VkDevice d, VkQueryPool p, uint32_t first, uint32_t n, size_t sz, void *data,
                                   VkDeviceSize stride, VkQueryResultFlags fl) {
    VkResult r = TIMED(S_QUERY, r_query(d, p, first, n, sz, data, stride, fl));
    if (r == VK_NOT_READY) __atomic_add_fetch(&stat_calls[S_QUERY_NR], 1, __ATOMIC_RELAXED);
    else if (r < 0) __atomic_add_fetch(&stat_calls[S_QUERY_ERR], 1, __ATOMIC_RELAXED);
    return r;
}
static VkResult VKAPI_CALL h_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, uint32_t *i) {
    VSwap *v = vswap_find(sc);
    if (v) return mfx_acquire(v, s, f, i);
    VkResult r = TIMED(S_ACQUIRE, r_acquire(d, sc, t, s, f, i));
    char op[120]; snprintf(op, sizeof op, "acquire -> %d", r); fence_note(f, op);
    return r;
}
static PFN_vkAcquireNextImage2KHR r_acquire2;
static VkResult VKAPI_CALL h_acquire2(VkDevice d, const VkAcquireNextImageInfoKHR *ai, uint32_t *i) {
    VSwap *v = vswap_find(ai->swapchain);
    return v ? mfx_acquire(v, ai->semaphore, ai->fence, i) : r_acquire2(d, ai, i);
}
// When a pipeline can't be built the game still binds the null handle it got; MoltenVK then crashes and the picture freezes.
// Such binds are skipped, and so are the draws or dispatches that would use them, until a real pipeline is bound.
#define NULLPIPE_MAX 256  // command buffers being recorded with a missing pipeline bound
static struct { VkCommandBuffer cb; uint32_t points; } nullpipe[NULLPIPE_MAX];
static uint32_t nullpipe_n;
static pthread_mutex_t nullpipe_lock = PTHREAD_MUTEX_INITIALIZER;
static int pipe_missing(VkCommandBuffer cb, VkPipelineBindPoint bp) {
    if (!__atomic_load_n(&nullpipe_n, __ATOMIC_ACQUIRE)) return 0;
    int hit = 0;
    pthread_mutex_lock(&nullpipe_lock);
    for (int i = 0; i < NULLPIPE_MAX; i++) if (nullpipe[i].cb == cb) hit = nullpipe[i].points >> bp & 1;
    pthread_mutex_unlock(&nullpipe_lock);
    return hit;
}
// Set or clear bind points for a command buffer.
static void pipe_mark(VkCommandBuffer cb, uint32_t set, uint32_t clear) {
    if (!set && !__atomic_load_n(&nullpipe_n, __ATOMIC_ACQUIRE)) return;
    pthread_mutex_lock(&nullpipe_lock);
    int at = -1;
    for (int i = 0; i < NULLPIPE_MAX; i++) if (nullpipe[i].cb == cb || (at < 0 && !nullpipe[i].cb)) { at = i; if (nullpipe[i].cb) break; }
    if (at >= 0 && (set || nullpipe[at].cb)) {
        if (!nullpipe[at].cb) nullpipe[at].cb = cb, __atomic_add_fetch(&nullpipe_n, 1, __ATOMIC_RELEASE);
        nullpipe[at].points = (nullpipe[at].points | set) & ~clear;
        if (!nullpipe[at].points) nullpipe[at].cb = NULL, __atomic_sub_fetch(&nullpipe_n, 1, __ATOMIC_RELEASE);
    } else if (set) fprintf(stderr, "doomvk: too many command buffers with a missing pipeline\n");
    pthread_mutex_unlock(&nullpipe_lock);
}
static PFN_vkCmdBindPipeline r_bindpipe;
static void VKAPI_CALL h_bindpipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (bp > 1) { if (p) r_bindpipe(cb, bp, p); return; }
    pipe_mark(cb, p ? 0 : 1u << bp, p ? 1u << bp : 0);
    if (p) { r_bindpipe(cb, bp, p); return; }
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) fprintf(stderr, "doomvk: game uses a pipeline that failed to build; skipping what it draws\n");
}
static VkResult VKAPI_CALL h_endcb(VkCommandBuffer cb) { pipe_mark(cb, 0, ~0u); return TIMED(S_ENDCB, r_endcb(cb)); }
static VkResult VKAPI_CALL h_alloc(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *s) { return TIMED(S_ALLOC, hook_alloc_sets(d, ai, s)); }
// ---- Missing vertex inputs (Detroit) ----------------------------------------------------------
// Vulkan drivers read a vertex shader input that the pipeline doesn't supply as zeros; Metal refuses
// to build the pipeline ("Vertex attribute ... is missing from the vertex descriptor"). When a
// pipeline fails, retry it with the vertex shader rewritten so each missing input is a Private
// variable initialised to zero (OpConstantNull).

// Returns malloc'd SPIR-V with every Input variable whose Location isn't in `have` (bit per
// location) turned into a zero Private variable, or NULL if nothing is missing or it isn't safe.
static __thread const char *vfix_why;  // why the last spv_zero_missing_inputs() gave up
#define GIVE_UP(why) do { vfix_why = (why); goto done; } while (0)
static uint32_t *spv_zero_missing_inputs(const uint32_t *code, size_t n, uint64_t have, size_t *out_n) {
    vfix_why = "nothing missing";
    if (n < 5 || code[0] != 0x07230203) return NULL;
    uint32_t bound = code[3], version = code[1];
    int32_t *loc = malloc(bound * sizeof *loc);
    uint32_t *ptr_sc = calloc(bound, 4), *ptr_type = calloc(bound, 4), *ptr_at = calloc(bound, 4);
    uint32_t *var_type = calloc(bound, 4), *var_sc = calloc(bound, 4);
    uint8_t *mark = calloc(bound, 1);  // 1 = missing input variable, 2 = access chain into one
    uint32_t *new_type = calloc(bound, 4), *new_init = calloc(bound, 4);
    uint32_t *out = NULL;
    int entries = 0, vertex = 0, builtin_ok = 1;
    if (!loc || !ptr_sc || !ptr_type || !ptr_at || !var_type || !var_sc || !mark || !new_type || !new_init) GIVE_UP("out of memory");
    for (uint32_t i = 0; i < bound; i++) loc[i] = -1;
    size_t first_fn = n;
    for (size_t o = 5; o < n;) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        if (!wc || o + wc > n) GIVE_UP("bad SPIR-V");
        const uint32_t *w = code + o;
        if (op == 15 && wc >= 2) entries++, vertex = w[1] == 0;
        else if (op == 71 && wc >= 4 && w[1] < bound) {
            if (w[2] == 30) loc[w[1]] = (int32_t)w[3];
            else if (w[2] == 11) loc[w[1]] = -2;  // built-in: never patch
        } else if (op == 32 && wc == 4 && w[1] < bound) ptr_sc[w[1]] = w[2], ptr_type[w[1]] = w[3], ptr_at[w[1]] = (uint32_t)o;
        else if (op == 59 && wc >= 4 && w[2] < bound) var_type[w[2]] = w[1], var_sc[w[2]] = w[3];
        else if (op == 54 && first_fn == n) first_fn = o;
        o += wc;
    }
    (void)builtin_ok;
    if (entries != 1 || !vertex) GIVE_UP("not a single vertex entry point");
    int missing = 0;
    for (uint32_t id = 1; id < bound; id++)
        if (var_sc[id] == 1 && loc[id] >= 0 && loc[id] < 64 && !(have >> loc[id] & 1) && var_type[id] < bound)
            mark[id] = 1, missing++;
    if (!missing) goto done;
    // Only loads (and access chains that are only loaded) may touch the missing variables.
    uint32_t chain_type[64], chain_id[64], nchain = 0;
    for (size_t o = first_fn; o < n; o += code[o] >> 16) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        for (uint32_t k = 1; k < wc; k++) {
            uint32_t v = code[o + k];
            if (v >= bound || !mark[v] || (op == 81 && k >= 4)) continue;  // 81: the rest are literals
            if (op == 61 && k == 3) continue;                                   // OpLoad
            if ((op == 65 || op == 66) && k == 3 && mark[v] == 1 && nchain < 64 && code[o + 2] < bound) {
                chain_type[nchain] = code[o + 1], chain_id[nchain++] = code[o + 2];
                mark[code[o + 2]] = 2;
                continue;
            }
            GIVE_UP(op == 65 || op == 66 ? "nested access chain" : "input used by an unsupported instruction");
        }
    }
    // New ids: per pointee type, a Private pointer and a null constant, inserted after the Input pointer.
    struct { uint32_t after, words[9], nw; } ins[128];
    uint32_t nins = 0, next = bound;
    uint32_t priv_of[128][2], npriv = 0;  // pointee type -> private pointer id
    #define PRIV_PTR(T, AFTER) ({ uint32_t _t = (T), _r = 0; \
        for (uint32_t _i = 0; _i < npriv; _i++) if (priv_of[_i][0] == _t) _r = priv_of[_i][1]; \
        for (uint32_t _i = 1; !_r && _i < bound; _i++) if (ptr_sc[_i] == 6 && ptr_type[_i] == _t) _r = _i; \
        if (!_r && npriv < 128 && nins < 128) { _r = next++; priv_of[npriv][0] = _t, priv_of[npriv++][1] = _r; \
            ins[nins].after = (AFTER), ins[nins].nw = 4, ins[nins].words[0] = (4u << 16) | 32, ins[nins].words[1] = _r, \
            ins[nins].words[2] = 6, ins[nins].words[3] = _t, nins++; } _r; })
    for (uint32_t id = 1; id < bound; id++) {
        if (mark[id] != 1) continue;
        uint32_t pt = var_type[id], t = ptr_type[pt];
        uint32_t pp = PRIV_PTR(t, ptr_at[pt]);
        if (!pp || nins >= 128) GIVE_UP("too many new types");
        uint32_t c = next++;
        ins[nins].after = ptr_at[pt], ins[nins].nw = 3, ins[nins].words[0] = (3u << 16) | 46, ins[nins].words[1] = t,
        ins[nins].words[2] = c, nins++;
        new_type[id] = pp, new_init[id] = c;
    }
    uint32_t chain_new[64];
    for (uint32_t i = 0; i < nchain; i++) {
        uint32_t rt = chain_type[i];
        if (rt >= bound || ptr_sc[rt] != 1) GIVE_UP("odd access chain type");
        if (!(chain_new[i] = PRIV_PTR(ptr_type[rt], ptr_at[rt]))) GIVE_UP("too many new types");
    }
    #undef PRIV_PTR
    out = malloc((n + n / 4 + nins * 9 + 16) * 4);  // n / 4: each variable declaration grows by a word
    if (!out) goto done;
    size_t m = 0;
    memcpy(out, code, 20), out[3] = next, m = 5;
    for (size_t o = 5; o < n;) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        const uint32_t *w = code + o;
        if (op == 15 && version < 0x10400) {  // drop the variables from the entry point's interface
            size_t start = m, k = 3;
            while (k < wc && (w[k] & 0xff000000) && (w[k] & 0xff0000) && (w[k] & 0xff00) && (w[k] & 0xff)) k++;
            k++;  // past the word holding the string's terminating zero
            for (uint32_t j = 0; j < wc && j < k; j++) out[m++] = w[j];
            for (uint32_t j = (uint32_t)k; j < wc; j++) if (w[j] >= bound || mark[w[j]] != 1) out[m++] = w[j];
            out[start] = (uint32_t)((m - start) << 16) | 15;
        } else if ((op == 71 || op == 332 || op == 5632) && wc >= 2 && w[1] < bound && mark[w[1]] == 1) {
            // decoration on a patched variable: drop
        } else if (op == 59 && wc >= 4 && w[2] < bound && mark[w[2]] == 1) {
            out[m++] = (5u << 16) | 59, out[m++] = new_type[w[2]], out[m++] = w[2], out[m++] = 6, out[m++] = new_init[w[2]];
        } else {
            for (uint32_t j = 0; j < wc; j++) out[m++] = w[j];
            if ((op == 65 || op == 66) && wc >= 3 && w[2] < bound && mark[w[2]] == 2)
                for (uint32_t i = 0; i < nchain; i++) if (chain_id[i] == w[2]) out[m - wc + 1] = chain_new[i];
        }
        for (uint32_t i = 0; i < nins; i++)
            if (ins[i].after == o) for (uint32_t j = 0; j < ins[i].nw; j++) out[m++] = ins[i].words[j];
        o += wc;
    }
    *out_n = m;
done:
    free(loc), free(ptr_sc), free(ptr_type), free(ptr_at), free(var_type), free(var_sc), free(mark), free(new_type), free(new_init);
    return out;
}

// Vertex shader SPIR-V by module handle (open addressing, deletion by backward shift).
#define MOD_CAP (1u << 18)
static uint32_t mods_n;
static size_t mods_bytes;
#define FRAG_BUDGET (256u << 20)  // Detroit's fragment shaders are ~48 KB each: don't keep copies of all of them if it never frees them
static struct { VkShaderModule key; uint32_t *code; size_t n; } mods[MOD_CAP];
static pthread_mutex_t mod_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t mod_hash(VkShaderModule m) { return (uint32_t)(((uint64_t)(uintptr_t)m >> 4) * 0x9E3779B97F4A7C15ull >> 46) & (MOD_CAP - 1); }
static void mod_del(uint32_t i) {  // call with mod_lock held
    free(mods[i].code), mods_n--, mods_bytes -= mods[i].n * 4;
    for (uint32_t j = (i + 1) & (MOD_CAP - 1); mods[j].key; j = (j + 1) & (MOD_CAP - 1))
        if (((j - mod_hash(mods[j].key)) & (MOD_CAP - 1)) >= ((j - i) & (MOD_CAP - 1))) mods[i] = mods[j], i = j;
    mods[i].key = VK_NULL_HANDLE, mods[i].code = NULL;
}
static int spv_has_model(const uint32_t *c, size_t n, uint32_t model) {
    if (n < 5 || c[0] != 0x07230203) return 0;
    for (size_t o = 5; o < n && (c[o] >> 16); o += c[o] >> 16)
        if ((c[o] & 0xffff) == 15 && o + 1 < n && c[o + 1] == model) return 1;
        else if ((c[o] & 0xffff) == 54) break;
    return 0;
}
// ---- Float fragment output into an R32_UINT attachment (Detroit) ----------------------------------------
// Undefined in Vulkan; desktop drivers store the raw bits of .x, Metal refuses to build the pipeline. When a
// pipeline fails, retry it with the fragment shader rewritten: the float output becomes a Private variable and
// a new uint output at the same location gets bitcast(.x) before the entry point returns.
static int ufix_on(void) { static int on = -1; if (on < 0) { const char *v = getenv("DOOMVK_FIX_UINT_OUTPUTS"); on = v && atoi(v); } return on; }

// Returns malloc'd SPIR-V, or NULL if no float output sits at a location in `locs` (bit per location) or it isn't safe.
static uint32_t *spv_uint_outputs(const uint32_t *code, size_t n, uint32_t locs, size_t *out_n) {
    if (n < 5 || code[0] != 0x07230203 || !locs) return NULL;
    uint32_t bound = code[3], version = code[1], entry = 0, uint_t = 0, nvar = 0, var[8], returns = 0;
    size_t *def = calloc(bound, sizeof *def);  // id -> offset of its type or variable instruction
    uint8_t *mark = calloc(bound, 1);          // 1 = patched output variable, 2 = access chain into one
    uint8_t *loc = calloc(bound, 1);           // location + 1
    uint32_t *out = NULL;
    int entries = 0, in_entry = 0;
    size_t first_fn = 0;
    if (!def || !mark || !loc) goto done;
    for (size_t o = 5; o < n; o += code[o] >> 16) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        const uint32_t *w = code + o;
        if (!wc || o + wc > n) goto done;
        if (op == 15 && wc >= 4) entries++, entry = w[1] == 4 ? w[2] : 0;
        else if (op == 71 && wc >= 4 && w[1] < bound && w[2] == 30 && w[3] < 8) loc[w[1]] = (uint8_t)(w[3] + 1);
        else if (op == 71 && wc >= 4 && (w[2] == 31 || w[2] == 32) && w[3]) goto done;  // packed or dual-source: leave alone
        else if (op == 21 && wc == 4 && w[2] == 32 && !w[3]) uint_t = w[1];
        else if ((op == 22 || op == 23 || op == 32) && wc >= 3 && w[1] < bound) def[w[1]] = o;
        else if (op == 59 && wc >= 4 && w[2] < bound) def[w[2]] = o;
        else if (op == 54 && wc >= 3) { if (!first_fn) first_fn = o; in_entry = w[2] == entry; }
        else if (op == 56) in_entry = 0;
        else if (op == 253 && in_entry) returns++;
    }
    if (entries != 1 || !entry || !first_fn) goto done;
    // A candidate: Output variable at a wanted location, pointing to float32 or a vector of float32.
    #define OP(id) ((id) < bound && def[id] ? code[def[id]] & 0xffff : 0)
    #define WD(id, k) code[def[id] + (k)]
    for (uint32_t id = 1; id < bound && nvar < 8; id++) {
        if (OP(id) != 59 || WD(id, 3) != 3 || !loc[id] || !(locs >> (loc[id] - 1) & 1)) continue;
        uint32_t p = WD(id, 1);
        if (OP(p) != 32) continue;
        uint32_t t = WD(p, 3), e = OP(t) == 23 ? WD(t, 2) : t;
        if (OP(e) == 22 && WD(e, 2) == 32) var[nvar++] = id, mark[id] = 1;
    }
    if (!nvar) goto done;
    // Only loads, stores, copies and one-level access chains may touch them.
    for (size_t o = first_fn; o < n; o += code[o] >> 16) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        // operands from `lit` on are literals, not ids
        uint32_t lit = op == 8 ? 1 : op == 61 ? 4 : op == 62 || op == 63 ? 3 : op == 81 ? 4 : op == 82 || op == 79 ? 5 : wc;
        for (uint32_t k = 1; k < wc && k < lit; k++) {
            uint32_t v = code[o + k];
            if (v >= bound || !mark[v] || (op == 12 && k == 4)) continue;
            if ((op == 61 && k == 3) || (op == 62 && k == 1) || (op == 63 && k <= 2)) continue;
            if ((op == 65 || op == 66) && k == 3 && mark[v] == 1 && code[o + 2] < bound) { mark[code[o + 2]] = 2; continue; }
            goto done;
        }
    }
    uint32_t next = bound, ut = uint_t ? uint_t : next++, uptr = next++;
    uint32_t priv[8], pelem[8], newv[8], type[8], elem[8];
    for (uint32_t i = 0; i < nvar; i++) {
        type[i] = WD(WD(var[i], 1), 3), elem[i] = OP(type[i]) == 23 ? WD(type[i], 2) : type[i];
        priv[i] = next++, pelem[i] = next++, newv[i] = next++;
    }
    out = malloc((n + 16 + nvar * 24 + (size_t)returns * nvar * 16) * 4);
    if (!out) goto done;
    size_t m = 5;
    memcpy(out, code, 20);
    #define EMIT(...) do { const uint32_t _w[] = {__VA_ARGS__}; memcpy(out + m, _w, sizeof _w), m += sizeof _w / 4; } while (0)
    in_entry = 0;
    for (size_t o = 5; o < n; o += code[o] >> 16) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16, i = 0;
        const uint32_t *w = code + o;
        if (o == first_fn) {  // all types exist by here: declare the uint outputs
            if (!uint_t) EMIT((4u << 16) | 21, ut, 32, 0);
            EMIT((4u << 16) | 32, uptr, 3, ut);
            for (uint32_t k = 0; k < nvar; k++) EMIT((4u << 16) | 59, uptr, newv[k], 3);
        }
        if (op == 54) in_entry = w[2] == entry;
        else if (op == 56) in_entry = 0;
        else if (op == 253 && in_entry)
            for (uint32_t k = 0; k < nvar; k++) {
                uint32_t val = next++, x = val;
                EMIT((4u << 16) | 61, type[k], val, var[k]);
                if (type[k] != elem[k]) { x = next++; EMIT((5u << 16) | 81, elem[k], x, val, 0); }
                uint32_t bits = next++;
                EMIT((4u << 16) | 124, ut, bits, x, (3u << 16) | 62, newv[k], bits);
            }
        if (op == 15) {  // interface: before 1.4 it lists only In/Out, so swap the ids; later, add the new ones
            size_t start = m, k = 3;
            while (k < wc && (w[k] & 0xff000000) && (w[k] & 0xff0000) && (w[k] & 0xff00) && (w[k] & 0xff)) k++;
            k++;
            for (uint32_t j = 0; j < wc; j++) {
                uint32_t v = w[j];
                if (j >= k && v < bound && mark[v] == 1 && version < 0x10400) continue;
                out[m++] = v;
            }
            for (uint32_t j = 0; j < nvar; j++) out[m++] = newv[j];
            out[start] = (uint32_t)((m - start) << 16) | 15;
            continue;
        }
        if ((op == 71 || op == 332 || op == 5632) && wc >= 3 && w[1] < bound && mark[w[1]] == 1) {
            if (op == 71 && w[2] == 30) {
                while (var[i] != w[1]) i++;
                EMIT((4u << 16) | 71, newv[i], 30, w[3]);
            } else if (op == 71 && w[2] == 0) memcpy(out + m, w, wc * 4), m += wc;  // RelaxedPrecision stays
            continue;
        }
        if (op == 59 && w[2] < bound && mark[w[2]] == 1) {
            while (var[i] != w[2]) i++;
            EMIT((4u << 16) | 32, priv[i], 6, type[i], (4u << 16) | 32, pelem[i], 6, elem[i]);
            EMIT((wc << 16) | 59, priv[i], var[i], 6);
            if (wc > 4) out[m++] = w[4];
            continue;
        }
        memcpy(out + m, w, wc * 4), m += wc;
        if ((op == 65 || op == 66) && w[2] < bound && mark[w[2]] == 2) {
            while (var[i] != w[3]) i++;
            out[m - wc + 1] = pelem[i];
        }
    }
    out[3] = next;
    *out_n = m;
    #undef EMIT
    #undef OP
    #undef WD
done:
    free(def), free(mark), free(loc);
    return out;
}
static int spv_is_vertex(const uint32_t *c, size_t n) { return spv_has_model(c, n, 0); }
static int vfix_on(void) { static int on = -1; if (on < 0) { const char *v = getenv("DOOMVK_FIX_VERTEX_INPUTS"); on = v && atoi(v); } return on; }
// ---- Doubles (DOOM) ----------------------------------------------------------------------------
// Metal has no double, so a module that declares Float64 can never be built: rewrite it to use float.
// shortcut: leaves duplicate float types behind (invalid per spirv-val, accepted by MoltenVK's SPIRV-Cross),
// and results lose precision above 2^24; merge the type ids if a validator ever has to pass it.
static int spv_has_float64(const uint32_t *c, size_t n) {
    if (n < 5 || c[0] != 0x07230203) return 0;
    for (size_t o = 5; o + 1 < n && (c[o] >> 16) && (c[o] & 0xffff) == 17; o += c[o] >> 16)  // capabilities come first
        if (c[o + 1] == 10) return 1;
    return 0;
}
// Returns malloc'd SPIR-V, or NULL (with *why) if a double's size or bit pattern matters somewhere.
static uint32_t *spv_doubles_to_floats(const uint32_t *code, size_t n, size_t *out_n, const char **why) {
    *why = "bad SPIR-V";
    if (!spv_has_float64(code, n)) { *why = "no Float64"; return NULL; }
    uint32_t bound = code[3];
    uint8_t *type = calloc(bound, 1), *val = calloc(bound, 1);  // id is / holds a type made of doubles
    uint8_t *f32t = calloc(bound, 1), *f32v = calloc(bound, 1);  // the same for 32-bit floats
    uint32_t *out = malloc(n * 4);
    size_t m = 5;
    if (!type || !val || !f32t || !f32v || !out) goto fail;
    memcpy(out, code, 20);
    #define D(id) ((id) < bound && type[id])
    for (size_t o = 5; o < n;) {
        uint32_t op = code[o] & 0xffff, wc = code[o] >> 16;
        const uint32_t *w = code + o;
        if (!wc || o + wc > n) goto fail;
        o += wc;
        if (op == 17 && wc == 2 && w[1] == 10) continue;  // OpCapability Float64
        memcpy(out + m, w, wc * 4);
        if (op == 22 && wc >= 3 && w[2] == 64 && w[1] < bound) type[w[1]] = 1, out[m + 2] = 32;
        else if (op == 22 && wc >= 3 && w[2] == 32 && w[1] < bound) f32t[w[1]] = 1;
        else if ((op == 23 || op == 24 || op == 28 || op == 29) && wc >= 3 && w[1] < bound) type[w[1]] = D(w[2]), f32t[w[1]] = w[2] < bound && f32t[w[2]];  // vector, matrix, arrays
        else if (op == 32 && wc == 4 && w[1] < bound) type[w[1]] = D(w[3]);                        // pointer
        else if (op == 30) { for (uint32_t k = 2; k < wc; k++) if (D(w[k])) { *why = "double in a struct or buffer"; goto fail; } }
        else if (op >= 19 && op <= 39) {}  // other type declarations
        else if ((op == 43 || op == 50) && wc == 5 && D(w[1])) {  // (spec) constant: two words -> one
            if (op == 50) { *why = "double specialization constant"; goto fail; }
            double d; memcpy(&d, w + 3, 8);
            float f = (float)d;
            out[m] = (4u << 16) | op; memcpy(out + m + 3, &f, 4);
            val[w[2] < bound ? w[2] : 0] = 1, m += 4;
            continue;
        } else if (wc >= 3) {
            if (D(w[1]) && w[2] < bound) val[w[2]] = 1;  // result of a double type
            if (w[1] < bound && f32t[w[1]] && w[2] < bound) f32v[w[2]] = 1;
            if (op == 124 && wc == 4 && (D(w[1]) || (w[3] < bound && val[w[3]]))) { *why = "bitcast of a double"; goto fail; }
            if (op == 12 && wc >= 5 && D(w[1]) && w[4] == 59) { *why = "PackDouble2x32"; goto fail; }
            if (op == 12 && wc >= 6 && w[4] == 60 && w[5] < bound && val[w[5]]) { *why = "UnpackDouble2x32"; goto fail; }
            // FConvert that is now float -> float: a copy
            if (op == 115 && wc == 4 && w[3] < bound && ((D(w[1]) && (val[w[3]] || f32v[w[3]])) || (val[w[3]] && f32t[w[1] < bound ? w[1] : 0]))) out[m] = (4u << 16) | 83;
        }
        m += wc;
    }
    #undef D
    free(type), free(val), free(f32t), free(f32v);
    *out_n = m, *why = NULL;
    return out;
fail:
    free(type), free(val), free(f32t), free(f32v), free(out);
    return NULL;
}

// ---- Triangles meant to be thrown away (Doom's water) ----------------------------------------------------
// idTech marks the points of its water grid that hit no water with gl_Position = (0, 0, 0, -infinity). Desktop
// GPUs drop every triangle that has such a corner; Apple's draw some of them stretched, as a purple sheet across
// the sky. They do drop triangles with a NaN corner, so store that instead.
// Returns malloc'd SPIR-V, or NULL if this isn't a vertex shader that stores such a constant.
// shortcut: handles one such constant per shader (SPIR-V has no reason to repeat it), loop if a game has more
static uint32_t *spv_nan_cull(const uint32_t *c, size_t n, size_t *out_n) {
    if (!spv_is_vertex(c, n)) return NULL;
    uint32_t f32 = 0, inf = 0, vec = 0, stored = 0; size_t at = 0;
    for (size_t o = 5, len; o < n && (len = c[o] >> 16) && len <= n - o; o += len) {
        uint32_t op = c[o] & 0xffff;
        if (op == 22 && len >= 3 && c[o + 2] == 32) f32 = c[o + 1];                                    // OpTypeFloat
        else if (op == 43 && len == 4 && f32 && c[o + 1] == f32 && c[o + 3] == 0xff800000) inf = c[o + 2];  // OpConstant
        else if (op == 44 && len == 7 && inf && !vec && c[o + 6] == inf) vec = c[o + 2], at = o;      // OpConstantComposite, vec4
        else if (op == 62 && len >= 3 && vec && c[o + 2] == vec) { stored = 1; break; }               // OpStore
    }
    uint32_t *out = stored ? malloc((n + 4) * 4) : NULL;
    if (!out) return NULL;
    uint32_t nan[4] = {4u << 16 | 43, f32, c[3], 0x7fc00000};  // new id = the old bound
    memcpy(out, c, at * 4); memcpy(out + at, nan, sizeof nan); memcpy(out + at + 4, c + at, (n - at) * 4);
    out[3]++; out[at + 4 + 6] = nan[2];
    *out_n = n + 4;
    return out;
}
static PFN_vkCreateShaderModule r_cmod;
static VkResult VKAPI_CALL h_cmod(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *m) {
    size_t n = ci->codeSize / 4, fn = 0;
    VkShaderModuleCreateInfo fci = *ci;
    uint32_t *fixed = NULL;
    if (spv_has_float64(ci->pCode, n)) {
        const char *why;
        if ((fixed = spv_doubles_to_floats(ci->pCode, n, &fn, &why))) fci.pCode = fixed, fci.codeSize = fn * 4, n = fn, ci = &fci;
        fprintf(stderr, "doomvk: shader with doubles: %s%s\n", fixed ? "rewritten to float" : "left alone: ", fixed ? "" : why);
    }
    uint32_t *culled = spv_nan_cull(ci->pCode, n, &fn);
    if (culled) {
        free(fixed); fixed = culled;
        fci.pCode = fixed, fci.codeSize = fn * 4, n = fn, ci = &fci;
        fprintf(stderr, "doomvk: water shader fixed (no stretched triangles)\n");
    }
    VkResult r = r_cmod(d, ci, a, m);
    if (r == VK_SUCCESS && ((vfix_on() && spv_is_vertex(ci->pCode, n)) || (ufix_on() && spv_has_model(ci->pCode, n, 4)))) {
        uint32_t *copy = malloc(ci->codeSize);
        if (copy) {
            memcpy(copy, ci->pCode, ci->codeSize);
            pthread_mutex_lock(&mod_lock);
            uint32_t h = mod_hash(*m), i = 0;
            while (i < MOD_CAP && mods[h].key) h = (h + 1) & (MOD_CAP - 1), i++;
            if (mods_n < MOD_CAP / 4 * 3 && (mods_bytes < FRAG_BUDGET || spv_is_vertex(copy, n))) mods_bytes += n * 4, mods[h].key = *m, mods[h].code = copy, mods[h].n = n, copy = NULL, mods_n++;  // mod_del needs free slots to stop at
            else { static int said; if (!said++) fprintf(stderr, "doomvk: too many shaders in use, new ones can't be repaired\n"); }
            pthread_mutex_unlock(&mod_lock);
            free(copy);
        }
    }
    free(fixed);
    return r;
}
static PFN_vkDestroyShaderModule r_dmod;
static void VKAPI_CALL h_dmod(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) {
    if (m && (vfix_on() || ufix_on())) {
        pthread_mutex_lock(&mod_lock);
        for (uint32_t h = mod_hash(m), i = 0; i < MOD_CAP && mods[h].key; h = (h + 1) & (MOD_CAP - 1), i++)
            if (mods[h].key == m) { mod_del(h); break; }
        pthread_mutex_unlock(&mod_lock);
    }
    r_dmod(d, m, a);
}
// Patched copy of a vertex module for this pipeline, or VK_NULL_HANDLE.
static VkShaderModule vfix_module(VkDevice d, const VkGraphicsPipelineCreateInfo *ci, uint32_t *stage) {
    const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
    if (!vi) return VK_NULL_HANDLE;
    uint64_t have = 0;
    for (uint32_t k = 0; k < vi->vertexAttributeDescriptionCount; k++)
        if (vi->pVertexAttributeDescriptions[k].location < 64) have |= 1ull << vi->pVertexAttributeDescriptions[k].location;
    for (uint32_t s = 0; s < ci->stageCount; s++) {
        if (ci->pStages[s].stage != VK_SHADER_STAGE_VERTEX_BIT) continue;
        VkShaderModule m = ci->pStages[s].module;
        uint32_t *fixed = NULL; size_t fn = 0;
        pthread_mutex_lock(&mod_lock);
        vfix_why = "vertex module not tracked";
        for (uint32_t h = mod_hash(m), i = 0; m && i < MOD_CAP && mods[h].key; h = (h + 1) & (MOD_CAP - 1), i++)
            if (mods[h].key == m) {
                fixed = spv_zero_missing_inputs(mods[h].code, mods[h].n, have, &fn);
                // Nothing missing, yet Metal says an input is: MoltenVK reused a conversion cached for another
                // vertex layout of this module. A fresh copy of the module has an empty cache.
                if (!fixed && !strcmp(vfix_why, "nothing missing") && (fixed = malloc(mods[h].n * 4)))
                    memcpy(fixed, mods[h].code, mods[h].n * 4), fn = mods[h].n, vfix_why = "fresh copy";
                break;
            }
        pthread_mutex_unlock(&mod_lock);
        if (!fixed) {
            char buf[1024]; int len = 0;
            for (uint32_t k = 0; k < vi->vertexBindingDescriptionCount && len < 900; k++)
                len += snprintf(buf + len, sizeof buf - len, " b%u:stride%u%s", vi->pVertexBindingDescriptions[k].binding,
                                vi->pVertexBindingDescriptions[k].stride, vi->pVertexBindingDescriptions[k].inputRate ? "/inst" : "");
            for (uint32_t k = 0; k < vi->vertexAttributeDescriptionCount && len < 900; k++)
                len += snprintf(buf + len, sizeof buf - len, " L%u:b%u:f%d:+%u", vi->pVertexAttributeDescriptions[k].location,
                                vi->pVertexAttributeDescriptions[k].binding, vi->pVertexAttributeDescriptions[k].format,
                                vi->pVertexAttributeDescriptions[k].offset);
            fprintf(stderr, "doomvk: vertex fix skipped: %s;%s\n", m ? vfix_why : "inline shader", buf);
            return VK_NULL_HANDLE;
        }
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fn * 4, fixed};
        VkShaderModule out = VK_NULL_HANDLE;
        if (r_cmod(d, &mci, NULL, &out)) out = VK_NULL_HANDLE;
        free(fixed);
        *stage = s;
        return out;
    }
    return VK_NULL_HANDLE;
}

// MoltenVK holds one lock on the pipeline cache while it converts and compiles a shader, so Detroit's 11 loading threads
// build one shader at a time (1-3 fps for a minute in a new area). Without the cache each shader module has its own lock.
static int no_pipe_cache(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DOOMVK_NO_PIPELINE_CACHE"); on = e && atoi(e); }
    return on;
}
static VkShaderModule ufix_module(VkDevice d, const VkGraphicsPipelineCreateInfo *ci, uint32_t *stage);
static VkResult VKAPI_CALL h_gfxpipe(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                     const VkAllocationCallbacks *a, VkPipeline *p) {
    if (no_pipe_cache()) pc = VK_NULL_HANDLE;
    VkResult r = TIMED(S_GFXPIPE, r_gfxpipe(d, pc, n, ci, a, p));
    if (r < 0 && (vfix_on() || ufix_on())) {  // retry each failed pipeline with its shaders repaired
        VkResult all = VK_SUCCESS;
        for (uint32_t i = 0; i < n; i++) {
            if (p[i]) continue;
            uint32_t vs = 0, fs = 0;
            VkShaderModule vm = vfix_on() ? vfix_module(d, &ci[i], &vs) : VK_NULL_HANDLE;
            VkShaderModule fm = ufix_module(d, &ci[i], &fs);
            VkResult ri = r;
            if ((vm || fm) && ci[i].stageCount <= 8) {
                VkPipelineShaderStageCreateInfo st[8];
                memcpy(st, ci[i].pStages, ci[i].stageCount * sizeof *st);
                if (vm) st[vs].module = vm;
                if (fm) st[fs].module = fm;
                VkGraphicsPipelineCreateInfo c = ci[i];
                c.pStages = st;
                // created alone, so an index into the game's array would point nowhere
                c.flags &= ~VK_PIPELINE_CREATE_DERIVATIVE_BIT, c.basePipelineHandle = VK_NULL_HANDLE, c.basePipelineIndex = -1;
                // No pipeline cache on the retry: MoltenVK's cache is keyed by SPIR-V content, so it would hand
                // back the conversion that was made for a different vertex layout.
                ri = r_gfxpipe(d, VK_NULL_HANDLE, 1, &c, a, &p[i]);
            }
            if (vm) r_dmod(d, vm, NULL);
            if (fm) r_dmod(d, fm, NULL);
            if ((vm || fm) && ri < 0) fprintf(stderr, "doomvk: shader repair (%s%s) applied but pipeline still failed: %d\n", vm ? "vertex " : "", fm ? "uint output" : "", ri);
            if (fm && ri >= 0) fprintf(stderr, "doomvk: float output to R32_UINT rewritten, pipeline built\n");
            if (ri < 0) all = ri;
            else if (vm) __atomic_add_fetch(&stat_calls[S_VFIXED], 1, __ATOMIC_RELAXED);
        }
        r = all;
    }
    if (r < 0) fprintf(stderr, "doomvk: %u graphics pipelines failed: %d\n", n, r);
    return r;
}
static VkResult VKAPI_CALL h_comppipe(VkDevice d, VkPipelineCache pc, uint32_t n, const VkComputePipelineCreateInfo *ci,
                                      const VkAllocationCallbacks *a, VkPipeline *p) {
    if (no_pipe_cache()) pc = VK_NULL_HANDLE;
    VkResult r = TIMED(S_COMPPIPE, r_comppipe(d, pc, n, ci, a, p));
    if (r < 0) fprintf(stderr, "doomvk: %u compute pipelines failed: %d\n", n, r);
    return r;
}

// Diagnostics: log images that need MoltenVK's special view emulation (2D-on-3D, block texel views).
static PFN_vkCreateImage r_createimg;
static VkResult VKAPI_CALL h_createimg(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *img) {
    VkResult r = r_createimg(d, ci, a, img);
    uint32_t bpp = fmt_bpp(ci->format);
    if (r == VK_SUCCESS && bpp && ci->imageType == VK_IMAGE_TYPE_2D && ci->samples == VK_SAMPLE_COUNT_1_BIT &&
        ci->extent.width >= 256 && (ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) &&
        (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        pthread_mutex_lock(&rt_lock);
        for (int i = 0; i < MAX_RT; i++)
            if (!rts[i].img) { rts[i].img = *img, rts[i].fmt = ci->format, rts[i].w = ci->extent.width, rts[i].h = ci->extent.height, rts[i].bpp = bpp; break; }
        pthread_mutex_unlock(&rt_lock);
    }
    if (ci->flags & (VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT | VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT))
        fprintf(stderr, "doomvk: image type %d fmt %d %ux%ux%u layers %u mips %u flags 0x%x usage 0x%x -> %d\n", ci->imageType,
                ci->format, ci->extent.width, ci->extent.height, ci->extent.depth, ci->arrayLayers, ci->mipLevels, ci->flags, ci->usage, r);
    return r;
}

static PFN_vkCreateQueryPool r_qpool;
static VkResult VKAPI_CALL h_qpool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *p) {
    VkResult r = r_qpool(d, ci, a, p);
    fprintf(stderr, "doomvk: query pool type %d count %u stats 0x%x -> %d\n", ci->queryType, ci->queryCount, ci->pipelineStatistics, r);
    return r;
}

// Diagnostics: what the game gets when it saves or loads its pipeline cache.
static PFN_vkGetPipelineCacheData r_pcdata;
// MoltenVK's cache holds converted shader source for every pipeline: 2.2 GB for Detroit's 99k pipelines,
// which the game cannot write (it overflows a 32-bit size, leaves an empty file and marks the cache
// corrupt). Above 1 GiB, hand out a placeholder instead: the standard header plus a marked block.
// When the game loads that placeholder again, MoltenVK gets an empty cache.
#define FAKE_CACHE_TAG "DOOMVK placeholder pipeline cache"
#define FAKE_CACHE_SIZE (32 + 4096)
static VkPipelineCache big_caches[16];
#define BIG_CACHE (1ull << 30)
static void big_cache_swap(VkPipelineCache from, VkPipelineCache to) {  // (NULL, c) marks c as big, (c, NULL) unmarks it
    for (int i = 0; i < 16; i++) {
        VkPipelineCache z = from;
        if (to && __atomic_load_n(&big_caches[i], __ATOMIC_RELAXED) == to) break;
        if (__atomic_compare_exchange_n(&big_caches[i], &z, to, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) && to) break;  // unmark every copy
    }
}
static VkResult VKAPI_CALL h_pcdata(VkDevice d, VkPipelineCache c, size_t *size, void *data) {
    int big = no_pipe_cache();  // nothing in it: the game still needs a file, or it recompiles everything at every start
    for (int i = 0; i < 16; i++) big |= __atomic_load_n(&big_caches[i], __ATOMIC_RELAXED) == c;
    if (!big) {
        size_t real = 0;
        uint64_t t = now_ns();
        VkResult r = r_pcdata(d, c, &real, NULL);
        if (now_ns() - t > 100000000ull) fprintf(stderr, "doomvk: pipeline cache size query took %.1f s (%zu MB)\n", (now_ns() - t) / 1e9, real >> 20);
        if (r == VK_SUCCESS && real > BIG_CACHE) {
            fprintf(stderr, "doomvk: pipeline cache is %zu bytes, giving the game a placeholder instead\n", real);
            big_cache_swap(VK_NULL_HANDLE, c);
            big = 1;
        } else if (!data) { *size = real; return r; }  // walking the whole cache is slow: don't ask twice
    }
    if (!big) return r_pcdata(d, c, size, data);
    // The game saves only once the cache passes some size, so grow the placeholder 1 MB per size query
    // until it asks for the data, then keep that size.
    static size_t fake = FAKE_CACHE_SIZE, saved;
    if (!data) {
        if (!__atomic_load_n(&saved, __ATOMIC_RELAXED) && fake < (1536ull << 20)) fake += 1 << 20;
        *size = fake;
        return VK_SUCCESS;
    }
    size_t n = *size < fake ? *size : fake;
    if (!saved) fprintf(stderr, "doomvk: game saved the placeholder pipeline cache at %zu bytes\n", n);
    __atomic_store_n(&saved, 1, __ATOMIC_RELAXED);
    VkPhysicalDeviceProperties pp;
    ((PFN_vkGetPhysicalDeviceProperties)dlsym(dlopen(REAL_MVK, RTLD_NOLOAD | RTLD_LAZY), "vkGetPhysicalDeviceProperties"))(probe_pd, &pp);
    uint8_t blob[FAKE_CACHE_SIZE] = {0};
    uint32_t w[4] = {32, VK_PIPELINE_CACHE_HEADER_VERSION_ONE, pp.vendorID, pp.deviceID};
    memcpy(blob, w, 16), memcpy(blob + 16, pp.pipelineCacheUUID, 16), memcpy(blob + 32, FAKE_CACHE_TAG, sizeof FAKE_CACHE_TAG);
    memcpy(data, blob, n < FAKE_CACHE_SIZE ? n : FAKE_CACHE_SIZE);
    if (n > FAKE_CACHE_SIZE) memset((uint8_t *)data + FAKE_CACHE_SIZE, 0, n - FAKE_CACHE_SIZE);
    *size = n;
    return n < fake ? VK_INCOMPLETE : VK_SUCCESS;
}
static PFN_vkMergePipelineCaches r_pcmerge;
static VkResult VKAPI_CALL h_pcmerge(VkDevice d, VkPipelineCache dst, uint32_t n, const VkPipelineCache *src) {
    if (no_pipe_cache()) return VK_SUCCESS;
    uint64_t t = now_ns();
    // Detroit merges its 12 compile caches after the first-run compile: 25 s, and about 5 GB more memory that it keeps
    // (14 GB in all), for a cache too big to save. A merge is only a hint, so skip it when the result would be that big.
    size_t total = 0;
    for (uint32_t i = 0; i < n; i++) { size_t one = 0; if (r_pcdata(d, src[i], &one, NULL) == VK_SUCCESS) total += one; }
    if (total > BIG_CACHE) {
        big_cache_swap(VK_NULL_HANDLE, dst);
        fprintf(stderr, "doomvk: skipped merging %u pipeline caches (%zu MB, too big to save)\n", n, total >> 20);
        return VK_SUCCESS;
    }
    VkResult r = r_pcmerge(d, dst, n, src);
    fprintf(stderr, "doomvk: vkMergePipelineCaches(%u) -> %d, %.1f s\n", n, r, (now_ns() - t) / 1e9);
    return r;
}
static PFN_vkDestroyPipelineCache r_pcdestroy;
static void VKAPI_CALL h_pcdestroy(VkDevice d, VkPipelineCache c, const VkAllocationCallbacks *a) {
    if (c) big_cache_swap(c, VK_NULL_HANDLE);  // the handle may be reused
    r_pcdestroy(d, c, a);
}
static PFN_vkCreatePipelineCache r_pccreate;
static VkResult VKAPI_CALL h_pccreate(VkDevice d, const VkPipelineCacheCreateInfo *ci, const VkAllocationCallbacks *a, VkPipelineCache *c) {
    VkPipelineCacheCreateInfo copy = *ci;
    if (no_pipe_cache()) copy.initialDataSize = 0, copy.pInitialData = NULL;
    else if (ci->initialDataSize >= 32 + sizeof FAKE_CACHE_TAG &&
        !memcmp((const uint8_t *)ci->pInitialData + 32, FAKE_CACHE_TAG, sizeof FAKE_CACHE_TAG))
        copy.initialDataSize = 0, copy.pInitialData = NULL, fprintf(stderr, "doomvk: game loaded the placeholder pipeline cache\n");
    else if (ci->initialDataSize)
        fprintf(stderr, "doomvk: vkCreatePipelineCache(initial %zu bytes)\n", ci->initialDataSize);
    return r_pccreate(d, &copy, a, c);
}


// MoltenVK 1.4.2 aborts ("mutex lock failed") in vkDestroyImage when the image's memory was freed first,
// which Vulkan allows and Detroit does when it rebuilds render targets. So a free of memory that still has
// live images or buffers bound waits until the last of them is destroyed.
typedef struct { uint64_t k, v; } kv;  // open addressing, key 0 = empty, deletion by backward shift
#define KV_CAP (1u << 20)
static uint32_t kv_h(uint64_t k) { return (uint32_t)((k >> 3) * 0x9E3779B97F4A7C15ull >> 44) & (KV_CAP - 1); }
static kv *kv_get(kv *t, uint64_t k, int add) {
    for (uint32_t h = kv_h(k), i = 0; i < KV_CAP; h = (h + 1) & (KV_CAP - 1), i++) {
        if (t[h].k == k) return &t[h];
        if (!t[h].k) return add ? (t[h].k = k, t[h].v = 0, &t[h]) : NULL;
    }
    return NULL;
}
static void kv_del(kv *t, kv *e) {
    uint32_t i = (uint32_t)(e - t);
    for (uint32_t j = (i + 1) & (KV_CAP - 1); t[j].k; j = (j + 1) & (KV_CAP - 1))
        if (((j - kv_h(t[j].k)) & (KV_CAP - 1)) >= ((j - i) & (KV_CAP - 1))) t[i] = t[j], i = j;  // t[j] may move up into the hole
    t[i].k = 0;
}
// Which R32_UINT colour locations each render pass subpass has: render pass -> 8 bits per subpass (first 8).
static kv rp_uint[KV_CAP];
static pthread_mutex_t rp_lock = PTHREAD_MUTEX_INITIALIZER;
static void rp_note(VkRenderPass rp, uint64_t mask) {
    if (!mask) return;
    pthread_mutex_lock(&rp_lock);
    kv *e = kv_get(rp_uint, (uint64_t)rp, 1);
    if (e) e->v = mask;
    pthread_mutex_unlock(&rp_lock);
}
#define RP_HOOK(fn, real, info) \
    static PFN_##fn real; \
    static VkResult VKAPI_CALL h_##real(VkDevice d, const info *ci, const VkAllocationCallbacks *a, VkRenderPass *rp) { \
        VkResult r = real(d, ci, a, rp); \
        uint64_t mask = 0; \
        for (uint32_t s = 0; r == VK_SUCCESS && ufix_on() && s < ci->subpassCount && s < 8; s++) \
            for (uint32_t c = 0; c < ci->pSubpasses[s].colorAttachmentCount && c < 8; c++) { \
                uint32_t at = ci->pSubpasses[s].pColorAttachments[c].attachment; \
                if (at < ci->attachmentCount && ci->pAttachments[at].format == VK_FORMAT_R32_UINT) mask |= 1ull << (s * 8 + c); \
            } \
        if (r == VK_SUCCESS) rp_note(*rp, mask); \
        return r; \
    }
RP_HOOK(vkCreateRenderPass, r_crp, VkRenderPassCreateInfo)
RP_HOOK(vkCreateRenderPass2, r_crp2, VkRenderPassCreateInfo2)
static PFN_vkDestroyRenderPass r_drp;
static void VKAPI_CALL h_drp(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&rp_lock);
    kv *e = rp ? kv_get(rp_uint, (uint64_t)rp, 0) : NULL;
    if (e) kv_del(rp_uint, e);
    pthread_mutex_unlock(&rp_lock);
    r_drp(d, rp, a);
}
static uint32_t uint_locations(const VkGraphicsPipelineCreateInfo *ci) {
    uint32_t mask = 0;
    if (ci->renderPass) {
        pthread_mutex_lock(&rp_lock);
        kv *e = kv_get(rp_uint, (uint64_t)ci->renderPass, 0);
        if (e && ci->subpass < 8) mask = (uint32_t)(e->v >> (ci->subpass * 8)) & 0xff;
        pthread_mutex_unlock(&rp_lock);
    } else
        for (const VkBaseInStructure *s = ci->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
                const VkPipelineRenderingCreateInfo *ri = (const void *)s;
                for (uint32_t c = 0; c < ri->colorAttachmentCount && c < 8; c++)
                    if (ri->pColorAttachmentFormats[c] == VK_FORMAT_R32_UINT) mask |= 1u << c;
            }
    return mask;
}
// Patched copy of the fragment module for this pipeline, or VK_NULL_HANDLE.
static VkShaderModule ufix_module(VkDevice d, const VkGraphicsPipelineCreateInfo *ci, uint32_t *stage) {
    uint32_t locs = ufix_on() ? uint_locations(ci) : 0;
    for (uint32_t s = 0; locs && s < ci->stageCount; s++) {
        if (ci->pStages[s].stage != VK_SHADER_STAGE_FRAGMENT_BIT) continue;
        VkShaderModule m = ci->pStages[s].module, out = VK_NULL_HANDLE;
        uint32_t *fixed = NULL; size_t fn = 0;
        pthread_mutex_lock(&mod_lock);
        for (uint32_t h = mod_hash(m), i = 0; m && i < MOD_CAP && mods[h].key; h = (h + 1) & (MOD_CAP - 1), i++)
            if (mods[h].key == m) { fixed = spv_uint_outputs(mods[h].code, mods[h].n, locs, &fn); break; }
        pthread_mutex_unlock(&mod_lock);
        if (!fixed) return VK_NULL_HANDLE;
        VkShaderModuleCreateInfo mci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, fn * 4, fixed};
        if (r_cmod(d, &mci, NULL, &out)) out = VK_NULL_HANDLE;
        free(fixed);
        *stage = s;
        return out;
    }
    return VK_NULL_HANDLE;
}

static kv bound[KV_CAP];   // image or buffer -> its memory
static kv memrefs[KV_CAP];  // memory -> live objects bound to it, top bit = the game already freed it
#define FREED (1ull << 63)
static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t deferred_frees;
static PFN_vkFreeMemory r_freemem;
static void track_bind(uint64_t obj, VkDeviceMemory mem) {
    if (!obj || !mem) return;
    pthread_mutex_lock(&mem_lock);
    kv *b = kv_get(bound, obj, 1), *m = kv_get(memrefs, (uint64_t)mem, 1);
    if (b && m) b->v = (uint64_t)mem, m->v++;
    pthread_mutex_unlock(&mem_lock);
}
// Two steps around the real destroy: once that returns, another thread may already have bound a new object with the same handle.
static uint64_t track_unbind(uint64_t obj) {  // before the destroy: forget the binding, return its memory (0 if none)
    pthread_mutex_lock(&mem_lock);
    kv *b = obj ? kv_get(bound, obj, 0) : NULL;
    uint64_t mem = b ? b->v : 0;
    if (b) kv_del(bound, b);
    pthread_mutex_unlock(&mem_lock);
    return mem;
}
static void track_release(VkDevice d, uint64_t mem) {  // after the destroy: drop the reference, free if the game already did
    VkDeviceMemory free_now = VK_NULL_HANDLE;
    pthread_mutex_lock(&mem_lock);
    kv *m = mem ? kv_get(memrefs, mem, 0) : NULL;
    if (m && (--m->v & ~FREED) == 0) {
        if (m->v & FREED) free_now = (VkDeviceMemory)m->k;
        kv_del(memrefs, m);
    }
    pthread_mutex_unlock(&mem_lock);
    // shortcut: the deferred free passes no allocator; winevulkan never hands app allocators to the host driver.
    if (free_now) r_freemem(d, free_now, NULL);
}
static void VKAPI_CALL h_freemem(VkDevice d, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&mem_lock);
    kv *m = mem ? kv_get(memrefs, (uint64_t)mem, 0) : NULL;
    int defer = m && (m->v & ~FREED);
    if (defer) m->v |= FREED;
    else if (m) kv_del(memrefs, m);
    pthread_mutex_unlock(&mem_lock);
    if (!defer) { r_freemem(d, mem, a); return; }
    uint32_t n = __atomic_add_fetch(&deferred_frees, 1, __ATOMIC_RELAXED);
    if (n <= 3 || n % 1000 == 0) fprintf(stderr, "doomvk: memory freed before its images/buffers, deferred (%u so far)\n", n);
}
static PFN_vkBindImageMemory r_bindimg;
static VkResult VKAPI_CALL h_bindimg(VkDevice d, VkImage img, VkDeviceMemory mem, VkDeviceSize off) {
    VkResult r = r_bindimg(d, img, mem, off);
    if (r == VK_SUCCESS) track_bind((uint64_t)img, mem);
    return r;
}
static PFN_vkBindImageMemory2 r_bindimg2;
static VkResult VKAPI_CALL h_bindimg2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *bi) {
    VkResult r = r_bindimg2(d, n, bi);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) track_bind((uint64_t)bi[i].image, bi[i].memory);
    return r;
}
static PFN_vkAllocateMemory r_allocmem;
static VkResult VKAPI_CALL h_allocmem(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    VkResult r = r_allocmem(d, ai, a, m);
    if (r < 0) fprintf(stderr, "doomvk: vkAllocateMemory of %llu MB failed: %d (game uses %llu MB)\n", (unsigned long long)ai->allocationSize >> 20, r, (unsigned long long)footprint_mb());
    return r;
}
static PFN_vkBindBufferMemory r_bindbuf;
static VkResult VKAPI_CALL h_bindbuf(VkDevice d, VkBuffer buf, VkDeviceMemory mem, VkDeviceSize off) {
    VkResult r = r_bindbuf(d, buf, mem, off);
    if (r == VK_SUCCESS) track_bind((uint64_t)buf, mem);
    return r;
}
static PFN_vkBindBufferMemory2 r_bindbuf2;
static VkResult VKAPI_CALL h_bindbuf2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *bi) {
    VkResult r = r_bindbuf2(d, n, bi);
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) track_bind((uint64_t)bi[i].buffer, bi[i].memory);
    return r;
}
static PFN_vkDestroyBuffer r_destroybuf;
static void VKAPI_CALL h_destroybuf(VkDevice d, VkBuffer buf, const VkAllocationCallbacks *a) {
    uint64_t mem = track_unbind((uint64_t)buf);
    r_destroybuf(d, buf, a);
    track_release(d, mem);
}
static PFN_vkDestroyImage r_destroyimg;
static void VKAPI_CALL h_destroyimg(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&rt_lock);
    for (int i = 0; i < MAX_RT; i++) if (rts[i].img == img) rts[i].img = VK_NULL_HANDLE;
    pthread_mutex_unlock(&rt_lock);
    uint64_t mem = track_unbind((uint64_t)img);
    r_destroyimg(d, img, a);
    track_release(d, mem);
}

// Command counters (diagnostics): how much each frame actually draws.
#define COUNTED(i, T, name, params, args) static T r_##name; \
    static void VKAPI_CALL h_##name params { __atomic_add_fetch(&stat_calls[i], 1, __ATOMIC_RELAXED); r_##name args; }
#define PIPED(bp, i, T, name, params, args) static T r_##name; \
    static void VKAPI_CALL h_##name params { if (pipe_missing(c, bp)) return; __atomic_add_fetch(&stat_calls[i], 1, __ATOMIC_RELAXED); r_##name args; }
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAW, PFN_vkCmdDraw, draw, (VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e), (c, a, b, d, e))
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAWIDX, PFN_vkCmdDrawIndexed, drawidx, (VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f), (c, a, b, d, e, f))
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAWIND, PFN_vkCmdDrawIndirect, drawind, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st), (c, b, o, n, st))
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAWIDXIND, PFN_vkCmdDrawIndexedIndirect, drawidxind, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t st), (c, b, o, n, st))
PIPED(VK_PIPELINE_BIND_POINT_COMPUTE, S_DISPATCH, PFN_vkCmdDispatch, dispatch, (VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z), (c, x, y, z))
PIPED(VK_PIPELINE_BIND_POINT_COMPUTE, S_DISPATCH, PFN_vkCmdDispatchIndirect, dispatchind, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o), (c, b, o))
PIPED(VK_PIPELINE_BIND_POINT_COMPUTE, S_DISPATCH, PFN_vkCmdDispatchBase, dispatchbase, (VkCommandBuffer c, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z), (c, bx, by, bz, x, y, z))
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAWIND, PFN_vkCmdDrawIndirectCount, drawindcnt, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t n, uint32_t st), (c, b, o, cb, co, n, st))
PIPED(VK_PIPELINE_BIND_POINT_GRAPHICS, S_DRAWIDXIND, PFN_vkCmdDrawIndexedIndirectCount, drawidxindcnt, (VkCommandBuffer c, VkBuffer b, VkDeviceSize o, VkBuffer cb, VkDeviceSize co, uint32_t n, uint32_t st), (c, b, o, cb, co, n, st))
COUNTED(S_RPASS, PFN_vkCmdBeginRenderPass, rpass, (VkCommandBuffer c, const VkRenderPassBeginInfo *b, VkSubpassContents sc), (c, b, sc))
COUNTED(S_RENDERING, PFN_vkCmdBeginRendering, rendering, (VkCommandBuffer c, const VkRenderingInfo *ri), (c, ri))
COUNTED(S_BLIT, PFN_vkCmdBlitImage, blit, (VkCommandBuffer c, VkImage si, VkImageLayout sl, VkImage di, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f), (c, si, sl, di, dl, n, r, f))
COUNTED(S_COPYIMG, PFN_vkCmdCopyImage, copyimg, (VkCommandBuffer c, VkImage si, VkImageLayout sl, VkImage di, VkImageLayout dl, uint32_t n, const VkImageCopy *r), (c, si, sl, di, dl, n, r))
COUNTED(S_CLEAR, PFN_vkCmdClearColorImage, clear, (VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue *v, uint32_t n, const VkImageSubresourceRange *r), (c, i, l, v, n, r))

static const struct { const char *name; void **real; void *hook; } timed_hooks[] = {
    {"vkCreateImage", (void **)&r_createimg, (void *)h_createimg},
    {"vkDestroyImage", (void **)&r_destroyimg, (void *)h_destroyimg},
    {"vkDestroyBuffer", (void **)&r_destroybuf, (void *)h_destroybuf},
    {"vkFreeMemory", (void **)&r_freemem, (void *)h_freemem},
    {"vkBindImageMemory", (void **)&r_bindimg, (void *)h_bindimg},
    {"vkBindImageMemory2", (void **)&r_bindimg2, (void *)h_bindimg2},
    {"vkBindImageMemory2KHR", (void **)&r_bindimg2, (void *)h_bindimg2},
    {"vkAllocateMemory", (void **)&r_allocmem, (void *)h_allocmem},
    {"vkBindBufferMemory", (void **)&r_bindbuf, (void *)h_bindbuf},
    {"vkBindBufferMemory2", (void **)&r_bindbuf2, (void *)h_bindbuf2},
    {"vkBindBufferMemory2KHR", (void **)&r_bindbuf2, (void *)h_bindbuf2},
    {"vkCreateQueryPool", (void **)&r_qpool, (void *)h_qpool},
    {"vkCreateShaderModule", (void **)&r_cmod, (void *)h_cmod},
    {"vkCreateRenderPass", (void **)&r_crp, (void *)h_r_crp},
    {"vkCreateRenderPass2", (void **)&r_crp2, (void *)h_r_crp2},
    {"vkCreateRenderPass2KHR", (void **)&r_crp2, (void *)h_r_crp2},
    {"vkDestroyRenderPass", (void **)&r_drp, (void *)h_drp},
    {"vkGetPipelineCacheData", (void **)&r_pcdata, (void *)h_pcdata},
    {"vkCreatePipelineCache", (void **)&r_pccreate, (void *)h_pccreate},
    {"vkMergePipelineCaches", (void **)&r_pcmerge, (void *)h_pcmerge},
    {"vkDestroyPipelineCache", (void **)&r_pcdestroy, (void *)h_pcdestroy},
    {"vkDestroyShaderModule", (void **)&r_dmod, (void *)h_dmod},
    {"vkCreateFence", (void **)&r_cfence, (void *)h_cfence},
    {"vkResetFences", (void **)&r_rfence, (void *)h_rfence},
    {"vkQueueBindSparse", (void **)&r_sparse, (void *)h_sparse},
    {"vkCmdDraw", (void **)&r_draw, (void *)h_draw},
    {"vkCmdDrawIndexed", (void **)&r_drawidx, (void *)h_drawidx},
    {"vkCmdDrawIndirect", (void **)&r_drawind, (void *)h_drawind},
    {"vkCmdDrawIndexedIndirect", (void **)&r_drawidxind, (void *)h_drawidxind},
    {"vkCmdDispatch", (void **)&r_dispatch, (void *)h_dispatch},
    {"vkCmdBindPipeline", (void **)&r_bindpipe, (void *)h_bindpipe},
    {"vkCmdDispatchIndirect", (void **)&r_dispatchind, (void *)h_dispatchind},
    {"vkCmdDispatchBase", (void **)&r_dispatchbase, (void *)h_dispatchbase},
    {"vkCmdDispatchBaseKHR", (void **)&r_dispatchbase, (void *)h_dispatchbase},
    {"vkCmdDrawIndirectCount", (void **)&r_drawindcnt, (void *)h_drawindcnt},
    {"vkCmdDrawIndirectCountKHR", (void **)&r_drawindcnt, (void *)h_drawindcnt},
    {"vkCmdDrawIndirectCountAMD", (void **)&r_drawindcnt, (void *)h_drawindcnt},
    {"vkCmdDrawIndexedIndirectCount", (void **)&r_drawidxindcnt, (void *)h_drawidxindcnt},
    {"vkCmdDrawIndexedIndirectCountKHR", (void **)&r_drawidxindcnt, (void *)h_drawidxindcnt},
    {"vkCmdDrawIndexedIndirectCountAMD", (void **)&r_drawidxindcnt, (void *)h_drawidxindcnt},
    {"vkCmdBeginRenderPass", (void **)&r_rpass, (void *)h_rpass},
    {"vkCmdBeginRendering", (void **)&r_rendering, (void *)h_rendering},
    {"vkCmdBeginRenderingKHR", (void **)&r_rendering, (void *)h_rendering},
    {"vkCmdBlitImage", (void **)&r_blit, (void *)h_blit},
    {"vkCmdCopyImage", (void **)&r_copyimg, (void *)h_copyimg},
    {"vkCmdClearColorImage", (void **)&r_clear, (void *)h_clear},
    {"vkQueueSubmit", (void **)&r_submit, (void *)h_submit},
    {"vkQueueSubmit2", (void **)&r_submit2, (void *)h_submit2},
    {"vkQueueSubmit2KHR", (void **)&r_submit2, (void *)h_submit2},
    {"vkWaitForFences", (void **)&r_waitfence, (void *)h_waitfence},
    {"vkGetFenceStatus", (void **)&r_fencestat, (void *)h_fencestat},
    {"vkWaitSemaphores", (void **)&r_waitsem, (void *)h_waitsem},
    {"vkWaitSemaphoresKHR", (void **)&r_waitsem, (void *)h_waitsem},
    {"vkGetSemaphoreCounterValue", (void **)&r_semval, (void *)h_semval},
    {"vkGetSemaphoreCounterValueKHR", (void **)&r_semval, (void *)h_semval},
    {"vkQueueWaitIdle", (void **)&r_qidle, (void *)h_qidle},
    {"vkDeviceWaitIdle", (void **)&r_didle, (void *)h_didle},
    {"vkGetQueryPoolResults", (void **)&r_query, (void *)h_query},
    {"vkAcquireNextImageKHR", (void **)&r_acquire, (void *)h_acquire},
    {"vkAcquireNextImage2KHR", (void **)&r_acquire2, (void *)h_acquire2},
    {"vkGetSwapchainImagesKHR", (void **)&r_scimgs, (void *)h_scimgs},
    {"vkDestroySwapchainKHR", (void **)&r_destroysc, (void *)h_destroysc},
    {"vkDestroySurfaceKHR", (void **)&r_destroysurf, (void *)h_destroysurf},
    {"vkDestroyDevice", (void **)&r_destroydev, (void *)h_destroydev},
    {"vkGetDeviceQueue", (void **)&r_getq, (void *)h_getq},
    {"vkGetDeviceQueue2", (void **)&r_getq2, (void *)h_getq2},
    {"vkCreateMetalSurfaceEXT", (void **)&r_metalsurf, (void *)h_metalsurf},
    {"vkCreateMacOSSurfaceMVK", (void **)&r_macsurf, (void *)h_macsurf},
    {"vkGetPhysicalDeviceSurfaceCapabilitiesKHR", (void **)&r_caps, (void *)h_caps},
    {"vkGetPhysicalDeviceSurfaceCapabilities2KHR", (void **)&r_caps2, (void *)h_caps2},
    {"vkEndCommandBuffer", (void **)&r_endcb, (void *)h_endcb},
    {"vkCreateGraphicsPipelines", (void **)&r_gfxpipe, (void *)h_gfxpipe},
    {"vkCreateComputePipelines", (void **)&r_comppipe, (void *)h_comppipe},
};

static PFN_vkVoidFunction device_hook(const char *name, PFN_vkVoidFunction f) {
    for (size_t i = 0; i < sizeof timed_hooks / sizeof *timed_hooks; i++)
        if (!strcmp(name, timed_hooks[i].name)) {
            *timed_hooks[i].real = (void *)f;
            return (PFN_vkVoidFunction)timed_hooks[i].hook;
        }
    if (!strcmp(name, "vkQueuePresentKHR")) {
        real_present = (PFN_vkQueuePresentKHR)f;
        return (PFN_vkVoidFunction)hook_present;
    }
    if (!strcmp(name, "vkCreateSwapchainKHR")) {
        real_create_swapchain = (PFN_vkCreateSwapchainKHR)f;
        return (PFN_vkVoidFunction)hook_create_swapchain;
    }
    if (!strcmp(name, "vkCreateDescriptorPool")) {
        real_create_pool = (PFN_vkCreateDescriptorPool)f;
        return (PFN_vkVoidFunction)hook_create_pool;
    }
    if (!strcmp(name, "vkAllocateDescriptorSets")) {
        real_alloc_sets = (PFN_vkAllocateDescriptorSets)f;
        return (PFN_vkVoidFunction)h_alloc;
    }
    if (!strcmp(name, "vkResetDescriptorPool")) {
        real_reset_pool = (PFN_vkResetDescriptorPool)f;
        return (PFN_vkVoidFunction)hook_reset_pool;
    }
    if (!strcmp(name, "vkDestroyDescriptorPool")) {
        real_destroy_pool = (PFN_vkDestroyDescriptorPool)f;
        return (PFN_vkVoidFunction)hook_destroy_pool;
    }
    return f;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice dev, const char *name) {
    if (!load_real() || !real_gdpa) return NULL;
    PFN_vkVoidFunction f = real_gdpa(dev, name);
    if (!f) return f;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    return device_hook(name, f);
}

static int load_real(void) {
    if (real_gipa) return 1;
    void *h = dlopen(REAL_MVK, RTLD_NOW);
    if (h) real_gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vkGetInstanceProcAddr");
    if (h) real_gdpa = (PFN_vkGetDeviceProcAddr)dlsym(h, "vkGetDeviceProcAddr");
    if (!real_gipa) fprintf(stderr, "doomvk: cannot load %s: %s\n", REAL_MVK, dlerror());
    return real_gipa != NULL;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst, const char *name) {
    if (!load_real()) return NULL;
    PFN_vkVoidFunction f = real_gipa(inst, name);
    if (!f || !inst) return f;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)vkGetInstanceProcAddr;
    if (!strcmp(name, "vkGetDeviceProcAddr")) {
        real_gdpa = (PFN_vkGetDeviceProcAddr)f;
        return (PFN_vkVoidFunction)vkGetDeviceProcAddr;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties")) {
        real_props = (PFN_vkGetPhysicalDeviceProperties)f;
        return (PFN_vkVoidFunction)hook_props;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2")) {
        real_props2 = (PFN_vkGetPhysicalDeviceProperties2)f;
        return (PFN_vkVoidFunction)hook_props2;
    }
    if (!strcmp(name, "vkGetPhysicalDeviceProperties2KHR")) {
        real_props2khr = (PFN_vkGetPhysicalDeviceProperties2)f;
        return (PFN_vkVoidFunction)hook_props2khr;
    }
    if (!strcmp(name, "vkCreateDevice")) {
        real_features = (PFN_vkGetPhysicalDeviceFeatures)real_gipa(inst, "vkGetPhysicalDeviceFeatures");
        if (!real_features) return f;
        real_create_device = (PFN_vkCreateDevice)f;
        return (PFN_vkVoidFunction)hook_create_device;
    }
    return device_hook(name, f);
}

#ifdef DOOMVK_TEST
#include <assert.h>
static uint64_t fake_freed;
static void VKAPI_CALL fake_free_impl(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) { (void)d, (void)a; fake_freed = (uint64_t)m; }
#include <stdint.h>
static uint32_t seen_sets, seen_count, next_handle = 1, resets, destroys;
static VkDescriptorPool dry_pool;  // fake MoltenVK: this pool always "runs dry"
static VkResult VKAPI_CALL fake_create_pool(VkDevice d, const VkDescriptorPoolCreateInfo *ci,
                                            const VkAllocationCallbacks *a, VkDescriptorPool *pool) {
    seen_sets = ci->maxSets;
    seen_count = ci->pPoolSizes[0].descriptorCount;
    *pool = (VkDescriptorPool)(uintptr_t)next_handle++;
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fake_alloc(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets) {
    if (ai->descriptorPool == dry_pool) return VK_ERROR_OUT_OF_POOL_MEMORY;
    sets[0] = (VkDescriptorSet)(uintptr_t)ai->descriptorPool;  // remember which pool served it
    return VK_SUCCESS;
}
static VkResult VKAPI_CALL fake_reset(VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f) { resets++; return VK_SUCCESS; }
static void VKAPI_CALL fake_destroy(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) { destroys++; }
static int fake_binds, fake_draws;
static void VKAPI_CALL fake_bindpipe(VkCommandBuffer c, VkPipelineBindPoint b, VkPipeline p) { (void)c, (void)b; assert(p); fake_binds++; }
static void VKAPI_CALL fake_draw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { (void)c, (void)a, (void)b, (void)d, (void)e; fake_draws++; }
static void VKAPI_CALL fake_dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) { (void)c, (void)x, (void)y, (void)z; fake_draws++; }
static VkResult VKAPI_CALL fake_endcb(VkCommandBuffer c) { (void)c; return VK_SUCCESS; }
static size_t fake_cache_size; static int fake_merges;
static VkResult VKAPI_CALL fake_pcdata(VkDevice d, VkPipelineCache c, size_t *n, void *p) { (void)d, (void)c, (void)p; *n = fake_cache_size; return VK_SUCCESS; }
static VkResult VKAPI_CALL fake_pcmerge(VkDevice d, VkPipelineCache c, uint32_t n, const VkPipelineCache *s) { (void)d, (void)c, (void)n, (void)s; fake_merges++; return VK_SUCCESS; }
static void VKAPI_CALL fake_pcdestroy(VkDevice d, VkPipelineCache c, const VkAllocationCallbacks *a) { (void)d, (void)c, (void)a; }
static void VKAPI_CALL fake_dmod(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { (void)d, (void)m, (void)a; }
static VkResult VKAPI_CALL fake_cmod(VkDevice d, const VkShaderModuleCreateInfo *c, const VkAllocationCallbacks *a, VkShaderModule *m) { (void)d, (void)c, (void)a; *m = (VkShaderModule)0x77777770; return VK_SUCCESS; }
int main(void) {
    {   // position constant (0, 0, 0, -inf) becomes (0, 0, 0, NaN), other shaders are left alone
        uint32_t v[] = {0x07230203, 0x10300, 0, 20, 0,  5u<<16|15, 0, 1, 0x6e69616d, 0,  3u<<16|22, 2, 32,  4u<<16|23, 3, 2, 4,
                        4u<<16|43, 2, 4, 0,  4u<<16|43, 2, 5, 0xff800000,  7u<<16|44, 3, 6, 4, 4, 4, 5,  3u<<16|62, 7, 6};
        size_t n = sizeof v / 4, m = 0; uint32_t *o = spv_nan_cull(v, n, &m);
        assert(o && m == n + 4 && o[3] == 21 && !memcmp(o + 5, v + 5, 20 * 4));
        assert(o[25] == (4u<<16|43) && o[26] == 2 && o[27] == 20 && o[28] == 0x7fc00000);  // the new constant
        assert(o[29] == v[25] && o[34] == 4 && o[35] == 20 && !memcmp(o + 36, v + 32, 3 * 4));
        assert(!spv_nan_cull(o, m, &m)); free(o);                       // already fixed
        for (size_t k = 0; k < n; k++) free(spv_nan_cull(v, k, &m));    // cut short: no crash
        v[6] = 4; assert(!spv_nan_cull(v, n, &m)); v[6] = 0;            // fragment shader
        v[34] = 5; assert(!spv_nan_cull(v, n, &m)); v[34] = 6;          // never stored
        v[24] = 0x7f800000; assert(!spv_nan_cull(v, n, &m));            // +inf
    }
    VkPhysicalDeviceFeatures sup = {0}, req = {0};
    sup.wideLines = VK_TRUE;
    req.wideLines = req.geometryShader = req.shaderCullDistance = VK_TRUE;
    mask_features(&req, &sup);
    assert(req.wideLines && !req.geometryShader && !req.shaderCullDistance);
    assert(mfx_factor(2, 1, 2) == 2 && mfx_factor(2, 2, 2) == 1 && mfx_factor(2, 1, 1) == 1);  // Retina, High Resolution Mode, 1x screen
    VkPhysicalDeviceSubgroupProperties sg = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    sg.supportedStages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sg};
    fix_stages(&p);
    assert(sg.supportedStages & VK_SHADER_STAGE_VERTEX_BIT);

    real_create_pool = fake_create_pool; real_alloc_sets = fake_alloc;
    real_reset_pool = fake_reset; real_destroy_pool = fake_destroy;
    // pool hook scales sizes and maxSets, leaves the caller's struct alone
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 10};
    VkDescriptorPoolCreateInfo pci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 3, 1, &ps};
    VkDescriptorPool pool;
    assert(hook_create_pool(NULL, &pci, NULL, &pool) == VK_SUCCESS);
    assert(seen_sets == 3 * 4 && seen_count == 10 * 4 && ps.descriptorCount == 10);

    // dry pool -> served from an overflow pool created with the same scaled sizes
    dry_pool = pool;
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, NULL};
    assert(hook_alloc_sets(NULL, &ai, &set) == VK_SUCCESS);
    PoolInfo *pi = find_pool(pool);
    assert(pi && pi->full && pi->n_extra == 1 && set == (VkDescriptorSet)pi->extra[0]);
    assert(seen_sets == 3 * 4 && seen_count == 10 * 4);
    assert(hook_alloc_sets(NULL, &ai, &set) == VK_SUCCESS && pi->n_extra == 1);  // reuses it
    dry_pool = pi->extra[0];  // that one fills up too: the next is used, and the full one isn't tried again
    assert(hook_alloc_sets(NULL, &ai, &set) == VK_SUCCESS && pi->n_extra == 2 && pi->cur == 1 && set == (VkDescriptorSet)pi->extra[1]);
    // reset clears "full" and resets the overflow pool too; destroy frees everything
    assert(hook_reset_pool(NULL, pool, 0) == VK_SUCCESS && !pi->full && !pi->cur && resets == 3);
    hook_destroy_pool(NULL, pool, NULL);
    assert(destroys == 3 && !find_pool(pool));

    // pools the game frees sets from individually are never redirected
    pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    assert(hook_create_pool(NULL, &pci, NULL, &pool) == VK_SUCCESS && !find_pool(pool));
    dry_pool = pool; ai.descriptorPool = pool;
    assert(hook_alloc_sets(NULL, &ai, &set) == VK_ERROR_OUT_OF_POOL_MEMORY);

    setenv("DOOMVK_POOL_SCALE", "16", 1);
    pci.flags = 0;
    assert(hook_create_pool(NULL, &pci, NULL, &pool) == VK_SUCCESS && seen_sets == 3 * 16);
    // the crash fix: real vkGetDeviceProcAddr must be found even if nobody asked GIPA for it
    assert(load_real() && real_gdpa);
    {  // frame cap: steady 60 fps schedule, no catch-up burst after a slow frame
        uint64_t next = 0, iv = 16666666;
        assert(frame_wait(1000, &next, iv) == 0);
        assert(frame_wait(1000 + 5000000, &next, iv) == iv - 5000000);
        assert(frame_wait(1000 + iv * 10, &next, iv) == 0 && next == 1000 + iv * 11);
    }
    {  // missing vertex input (location 12) becomes a zero Private variable
        const uint32_t spv[] = {0x07230203, 0x00010000, 0, 15, 0,
            (2u << 16) | 17, 1, (3u << 16) | 14, 0, 1,
            (8u << 16) | 15, 0, 10, 0x6e69616d, 0, 7, 8, 9,
            (4u << 16) | 71, 7, 30, 0, (4u << 16) | 71, 8, 30, 12, (4u << 16) | 71, 9, 11, 0,
            (2u << 16) | 19, 1, (3u << 16) | 33, 2, 1, (3u << 16) | 22, 3, 32, (4u << 16) | 23, 4, 3, 4,
            (4u << 16) | 32, 5, 1, 4, (4u << 16) | 32, 6, 3, 4,
            (4u << 16) | 59, 5, 7, 1, (4u << 16) | 59, 5, 8, 1, (4u << 16) | 59, 6, 9, 3,
            (5u << 16) | 54, 1, 10, 0, 2, (2u << 16) | 248, 11,
            (4u << 16) | 61, 4, 12, 7, (4u << 16) | 61, 4, 13, 8, (5u << 16) | 129, 4, 14, 12, 13,
            (3u << 16) | 62, 9, 14, (1u << 16) | 253, (1u << 16) | 56};
        size_t n = sizeof spv / 4, m = 0;
        assert(spv_is_vertex(spv, n));
        assert(!spv_zero_missing_inputs(spv, n, 1ull | 1ull << 12, &m));  // nothing missing
        uint32_t *o = spv_zero_missing_inputs(spv, n, 1ull, &m);
        assert(o && o[3] == 17 && m == n + 4 + 3 + 1 - 4 - 1);  // +ptr +null +init -decoration -interface id
        int var8 = 0, ptr = 0, null = 0, deco8 = 0, in_iface = 0;
        for (size_t k = 5; k < m; k += o[k] >> 16) {
            uint32_t op = o[k] & 0xffff;
            if (op == 59 && o[k + 2] == 8) var8 = (o[k] >> 16) == 5 && o[k + 1] == 15 && o[k + 3] == 6 && o[k + 4] == 16;
            if (op == 32 && o[k + 1] == 15) ptr = o[k + 2] == 6 && o[k + 3] == 4 && !var8;
            if (op == 46 && o[k + 2] == 16) null = o[k + 1] == 4 && !var8;
            if (op == 71 && o[k + 1] == 8) deco8 = 1;
            if (op == 15) for (uint32_t j = 5; j < (o[k] >> 16); j++) in_iface |= o[k + j] == 8;
        }
        assert(var8 && ptr && null && !deco8 && !in_iface);
        free(o);
    }
    {   // cache merge: skipped (and marked big) only above BIG_CACHE; the mark goes with the handle
        VkPipelineCache src[3] = {(VkPipelineCache)0x10, (VkPipelineCache)0x20, (VkPipelineCache)0x30}, dst = (VkPipelineCache)0x40;
        r_pcdata = fake_pcdata, r_pcmerge = fake_pcmerge, r_pcdestroy = fake_pcdestroy;
        fake_cache_size = BIG_CACHE / 4;
        assert(h_pcmerge(NULL, dst, 3, src) == VK_SUCCESS && fake_merges == 1 && big_caches[0] == NULL);
        fake_cache_size = BIG_CACHE / 2;
        assert(h_pcmerge(NULL, dst, 3, src) == VK_SUCCESS && fake_merges == 1 && big_caches[0] == dst);
        h_pcmerge(NULL, dst, 3, src); h_pcdestroy(NULL, dst, NULL); assert(!big_caches[0] && !big_caches[1]);
    }
    {   // missing pipeline: its bind and draws are skipped, per command buffer and bind point, until a real bind or the end
        VkCommandBuffer a = (VkCommandBuffer)0x10, b = (VkCommandBuffer)0x20; VkPipeline ok = (VkPipeline)0x30;
        r_bindpipe = fake_bindpipe, r_draw = fake_draw, r_dispatch = fake_dispatch, r_endcb = fake_endcb;
        h_bindpipe(a, 0, ok); h_draw(a, 3, 1, 0, 0); assert(fake_binds == 1 && fake_draws == 1);
        h_bindpipe(b, 0, NULL); h_bindpipe(a, 0, NULL); h_bindpipe(a, 0, NULL); assert(fake_binds == 1 && nullpipe_n == 2);
        h_draw(a, 3, 1, 0, 0); h_draw(b, 3, 1, 0, 0); assert(fake_draws == 1);
        h_dispatch(a, 1, 1, 1); assert(fake_draws == 2);
        h_bindpipe(b, 0, ok); h_draw(b, 3, 1, 0, 0); h_draw(a, 3, 1, 0, 0); assert(fake_draws == 3 && nullpipe_n == 1);
        h_endcb(a); assert(!nullpipe_n); h_draw(a, 3, 1, 0, 0); assert(fake_draws == 4);
    }
    {   // shader module table: handles sharing a home slot, delete from the middle, the rest stay findable, nothing left behind
        VkShaderModule ms[32]; int nm = 0;
        for (uint64_t k = 16; nm < 32; k += 16) if (mod_hash((VkShaderModule)k) == mod_hash((VkShaderModule)16)) ms[nm++] = (VkShaderModule)k;
        for (int i = 0; i < nm; i++) { uint32_t h = mod_hash(ms[i]); while (mods[h].key) h = (h + 1) & (MOD_CAP - 1); mods[h].key = ms[i], mods[h].n = i; }
        #define MOD_FIND(M) ({ uint32_t _h = mod_hash(M); while (mods[_h].key && mods[_h].key != (M)) _h = (_h + 1) & (MOD_CAP - 1); _h; })
        for (int i = 0; i < nm; i += 2) mod_del(MOD_FIND(ms[i]));
        for (int i = 0; i < nm; i++) { uint32_t h = MOD_FIND(ms[i]); assert((mods[h].key != NULL) == (i & 1) && (!(i & 1) || mods[h].n == (size_t)i)); }
        for (int i = 1; i < nm; i += 2) mod_del(MOD_FIND(ms[i]));
        for (uint32_t i = 0; i < MOD_CAP; i++) assert(!mods[i].key);
    }
    {   // deferred memory free: free before destroy waits; aliasing counts; colliding keys survive deletes
        r_freemem = (PFN_vkFreeMemory)fake_free_impl;
        track_bind(0x1000, (VkDeviceMemory)0x9000), track_bind(0x2000, (VkDeviceMemory)0x9000);
        h_freemem(NULL, (VkDeviceMemory)0x9000, NULL);
        assert(fake_freed == 0);
        track_release(NULL, track_unbind(0x1000)); assert(fake_freed == 0);
        uint64_t m2 = track_unbind(0x2000);
        track_bind(0x2000, (VkDeviceMemory)0xA000);  // another thread reuses the handle while the old object is being destroyed
        track_release(NULL, m2); assert(fake_freed == 0x9000);
        assert(kv_get(bound, 0x2000, 0)->v == 0xA000 && kv_get(memrefs, 0xA000, 0)->v == 1);
        track_release(NULL, track_unbind(0x2000)); assert(!kv_get(memrefs, 0xA000, 0));
        assert(!kv_get(memrefs, 0x9000, 0) && !kv_get(bound, 0x1000, 0));
        fake_freed = 0; h_freemem(NULL, (VkDeviceMemory)0x7000, NULL); assert(fake_freed == 0x7000);  // untracked: freed at once
        uint64_t ks[64]; int nk = 0;  // keys sharing one home slot, delete from the middle, the rest stay findable
        for (uint64_t k = 8; nk < 64; k += 8) if (kv_h(k) == kv_h(8)) ks[nk++] = k;
        for (int i = 0; i < nk; i++) kv_get(bound, ks[i], 1)->v = i;
        for (int i = 0; i < nk; i += 2) kv_del(bound, kv_get(bound, ks[i], 0));
        for (int i = 0; i < nk; i++) assert((kv_get(bound, ks[i], 0) != NULL) == (i & 1) && (!(i & 1) || kv_get(bound, ks[i], 0)->v == (uint64_t)i));
        for (int i = 1; i < nk; i += 2) kv_del(bound, kv_get(bound, ks[i], 0));
        for (uint32_t i = 0; i < KV_CAP; i++) assert(!bound[i].k);
    }
    {   // doubles: a double in a struct (so maybe a buffer) or a specialization constant is left alone
        const uint32_t st[] = {0x07230203, 0x10000, 0, 4, 0, (2u << 16) | 17, 10, (3u << 16) | 22, 1, 64, (3u << 16) | 30, 2, 1};
        const uint32_t sp[] = {0x07230203, 0x10000, 0, 4, 0, (2u << 16) | 17, 10, (3u << 16) | 22, 1, 64, (5u << 16) | 50, 1, 2, 0, 0};
        const uint32_t ok[] = {0x07230203, 0x10000, 0, 4, 0, (2u << 16) | 17, 10, (3u << 16) | 22, 1, 64, (5u << 16) | 43, 1, 2, 0, 0x40080000};
        size_t m = 0; const char *why;
        assert(!spv_doubles_to_floats(st, sizeof st / 4, &m, &why) && !spv_doubles_to_floats(sp, sizeof sp / 4, &m, &why));
        uint32_t *o = spv_doubles_to_floats(ok, sizeof ok / 4, &m, &why); float f;
        assert(o && m == 5 + 3 + 4 && o[7] == 32); memcpy(&f, o + 11, 4); assert(f == 3.0f);
        free(o);
    }
    {   // a full shader table must not hang the next destroy
        mods_n = 0; memset(mods, 0, sizeof mods);
        for (uint32_t i = 0; i < MOD_CAP / 4 * 3; i++) mods[(i * 5) & (MOD_CAP - 1)].key = (VkShaderModule)(uintptr_t)(16 * (i + 1)), mods_n++;
        uint32_t v[] = {0x07230203, 0x10000, 0, 20, 0, (4u << 16) | 15, 0, 1, 0};
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof v, v};
        VkShaderModule m; setenv("DOOMVK_FIX_VERTEX_INPUTS", "1", 1); r_cmod = fake_cmod;
        uint32_t before = mods_n; h_cmod(NULL, &ci, NULL, &m); assert(mods_n == before);
        pthread_mutex_lock(&mod_lock); mod_del(0); pthread_mutex_unlock(&mod_lock); assert(mods_n == before - 1);
        // over the memory budget, vertex shaders are still kept but fragment shaders aren't
        memset(mods, 0, sizeof mods), mods_n = 0, mods_bytes = FRAG_BUDGET; r_dmod = fake_dmod;
        setenv("DOOMVK_FIX_UINT_OUTPUTS", "1", 1);
        v[6] = 4; h_cmod(NULL, &ci, NULL, &m); assert(!mods_n);
        v[6] = 0; h_cmod(NULL, &ci, NULL, &m); assert(mods_n == 1); h_dmod(NULL, m, NULL); assert(!mods_n && mods_bytes == FRAG_BUDGET);
        mods_bytes = 0;
        // cut-off instructions in a damaged shader (ASan build: no access past the end)
        size_t mm; const uint32_t cut[] = {0x07230203, 0x10000, 0, 20, 0, (1u << 16) | 15};
        assert(!spv_zero_missing_inputs(cut, 6, 0, &mm));
    }
    puts("doomvk self-test ok");
}
#endif

// MoltenVK settings live in ~/DoomVK/doom.env (KEY=VALUE lines, # comments), which beats
// the environment so tuning never needs a rebuild; the defaults below fill in what's missing.
static void load_env_file(void) {
    char path[1024], line[512];
    const char *home = getenv("HOME");
    if (!home) return;
    const char *file = getenv("DOOMVK_ENV_FILE");  // per-game settings, set by that game's launcher
    if (file) snprintf(path, sizeof path, "%s", file);
    else snprintf(path, sizeof path, "%s/DoomVK/doom.env", home);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        setenv(line, eq + 1, 1);
        fprintf(stderr, "doomvk: %s=%s\n", line, eq + 1);
    }
    fclose(f);
}

// On abort (e.g. an uncaught C++ exception in MoltenVK), log the native stack, then let Wine's handler run.
static struct sigaction prev_abrt;
static void on_abort(int sig, siginfo_t *si, void *uc) {
    static const char msg[] = "doomvk: abort, native stack:\n";
    write(2, msg, sizeof msg - 1);
    void *frames[48];
    backtrace_symbols_fd(frames, backtrace(frames, 48), 2);
    if (prev_abrt.sa_flags & SA_SIGINFO) prev_abrt.sa_sigaction(sig, si, uc);
    else if (prev_abrt.sa_handler != SIG_DFL && prev_abrt.sa_handler != SIG_IGN) prev_abrt.sa_handler(sig);
    else signal(sig, SIG_DFL), raise(sig);
}

__attribute__((constructor)) static void doomvk_loaded(void) {
    struct sigaction sa = {.sa_sigaction = on_abort, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGABRT, &sa, &prev_abrt);
    load_env_file();
    setenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "1", 0);     // idTech shaders use more textures per stage than Metal's 128 slots
    setenv("MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS", "1", 0);  // encode Metal on the game's worker threads, not MoltenVK's single queue thread
    fprintf(stderr, "doomvk: DoomVK " DOOMVK_VERSION " loaded\n");
}
