/* Showing frames through Vulkan. The frame goes into a buffer the CPU can
 * write, is copied into an image on the GPU and then blitted, scaled, onto
 * the swapchain image: no shaders and no render pass are needed for that.
 *
 * Sharp scaling takes two blits: first by whole numbers with no filter,
 * which keeps every pixel of the console the same size, then the little
 * left to the size on screen with a linear filter, which only softens the
 * borders between pixels. A screen that is not a whole multiple of the
 * frame (the Steam Deck's 800 lines over 240) then shows neither pixels of
 * two sizes nor a blur.
 *
 * Everything here runs on the X11 backend's presenting thread, except
 * vkp_open, which runs before that thread starts. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES

#include "vulkan.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

/* The largest frame the image can take. */
#define SRC_W 1024
#define SRC_H 1024
#define MAX_IMAGES 8

/* What vulkan_xcb.h would give, without needing the xcb headers. */
typedef struct {
    VkStructureType sType;
    const void     *pNext;
    VkFlags         flags;
    void           *connection;
    uint32_t        window;
} xcb_surface_info_t;
typedef VkResult (*create_xcb_surface_fn)(VkInstance, const xcb_surface_info_t *,
                                          const VkAllocationCallbacks *, VkSurfaceKHR *);
#define STYPE_XCB_SURFACE ((VkStructureType)1000005000)

#define INSTANCE_FUNCS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkEnumerateDeviceExtensionProperties)

#define DEVICE_FUNCS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) X(vkQueueSubmit) X(vkCreateBuffer) X(vkDestroyBuffer) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetBufferMemoryRequirements) \
    X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) \
    X(vkBindImageMemory) X(vkMapMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) \
    X(vkCmdClearColorImage) X(vkCmdBlitImage) X(vkCreateFence) X(vkDestroyFence) \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore)

struct vkp {
    void *lib_vk, *lib_xcb;
    void *xcb;                          /* xcb_connection_t */
    void (*xcb_disconnect)(void *);

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
#define DECLARE(f) PFN_##f f;
    INSTANCE_FUNCS(DECLARE)
    DEVICE_FUNCS(DECLARE)
#undef DECLARE

    VkInstance       instance;
    VkSurfaceKHR     surface;
    VkPhysicalDevice gpu;
    VkDevice         dev;
    VkQueue          queue;
    u32              family;

    VkFormat         src_format, dst_format;
    VkColorSpaceKHR  color_space;
    VkPresentModeKHR mode;

    VkBuffer       staging;
    VkDeviceMemory staging_mem;
    u8            *staging_map;
    VkImage        src;
    VkDeviceMemory src_mem;
    VkImage        mid;                 /* the frame by whole numbers, for sharp scaling */
    VkDeviceMemory mid_mem;
    int            mid_w, mid_h;
    bool           linear;              /* the GPU can blit src_format with a filter */

    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkFence         done;
    VkSemaphore     acquired;

    VkSwapchainKHR swapchain;
    VkExtent2D     extent;
    int            req_w, req_h;        /* window size the swapchain was made for */
    u32            count;
    VkImage        images[MAX_IMAGES];
    VkSemaphore    drawn[MAX_IMAGES];   /* one per image: present may still hold one */
    bool           stale;               /* the swapchain should be made again */
};

/* dlsym gives an object pointer; ISO C has no cast from that to a function
 * pointer, POSIX guarantees the bytes are the same */
#define LOAD_SYM(fp, lib, name) do { void *p_ = dlsym(lib, name); memcpy(&(fp), &p_, sizeof p_); } while (0)

static int memory_type(vkp_t *v, u32 bits, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    v->vkGetPhysicalDeviceMemoryProperties(v->gpu, &mp);
    for (u32 i = 0; i < mp.memoryTypeCount; i++)
        if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return (int)i;
    return -1;
}

/* An image of the source format on the GPU, to blit to and from. */
static bool make_image(vkp_t *v, int w, int h, VkImage *img, VkDeviceMemory *mem)
{
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = v->src_format,
        .extent = { (u32)w, (u32)h, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryRequirements req;
    if (v->vkCreateImage(v->dev, &ii, NULL, img) != VK_SUCCESS)
        return false;
    v->vkGetImageMemoryRequirements(v->dev, *img, &req);
    int t = memory_type(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0)
        t = memory_type(v, req.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = req.size, .memoryTypeIndex = (u32)t };
    return t >= 0 && v->vkAllocateMemory(v->dev, &ai, NULL, mem) == VK_SUCCESS &&
           v->vkBindImageMemory(v->dev, *img, *mem, 0) == VK_SUCCESS;
}

static void drop_mid(vkp_t *v)
{
    if (v->mid) v->vkDestroyImage(v->dev, v->mid, NULL);
    if (v->mid_mem) v->vkFreeMemory(v->dev, v->mid_mem, NULL);
    v->mid = VK_NULL_HANDLE;
    v->mid_mem = VK_NULL_HANDLE;
    v->mid_w = v->mid_h = 0;
}

/* The image for the whole number step, at least w x h; false when there is
 * none, and the frame is then scaled in one step. */
static bool need_mid(vkp_t *v, int w, int h)
{
    if (v->mid && v->mid_w >= w && v->mid_h >= h)
        return true;
    v->vkDeviceWaitIdle(v->dev);
    drop_mid(v);
    if (!make_image(v, w, h, &v->mid, &v->mid_mem)) {
        drop_mid(v);
        return false;
    }
    v->mid_w = w;
    v->mid_h = h;
    return true;
}

static void destroy_swapchain_parts(vkp_t *v)
{
    for (u32 i = 0; i < MAX_IMAGES; i++) {
        if (v->drawn[i])
            v->vkDestroySemaphore(v->dev, v->drawn[i], NULL);
        v->drawn[i] = VK_NULL_HANDLE;
    }
}

/* (Re)makes the swapchain for a window of w x h. Returns false on errors
 * that mean Vulkan cannot go on; a window of no size leaves no swapchain. */
static bool make_swapchain(vkp_t *v, int w, int h)
{
    VkSurfaceCapabilitiesKHR caps;
    v->vkDeviceWaitIdle(v->dev);
    if (v->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v->gpu, v->surface, &caps) != VK_SUCCESS)
        return false;
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = (u32)(w > 0 ? w : 1);
        ext.height = (u32)(h > 0 ? h : 1);
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    VkSwapchainKHR old = v->swapchain;
    v->req_w = w;
    v->req_h = h;
    destroy_swapchain_parts(v);
    v->swapchain = VK_NULL_HANDLE;
    v->count = 0;
    v->stale = false;
    v->extent = ext;
    if (!ext.width || !ext.height) {  /* minimised */
        if (old)
            v->vkDestroySwapchainKHR(v->dev, old, NULL);
        return true;
    }

    u32 n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount)
        n = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        for (u32 b = 1; b; b <<= 1)
            if (caps.supportedCompositeAlpha & b) { alpha = (VkCompositeAlphaFlagBitsKHR)b; break; }

    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = v->surface,
        .minImageCount = n,
        .imageFormat = v->dst_format,
        .imageColorSpace = v->color_space,
        .imageExtent = ext,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = alpha,
        .presentMode = v->mode,
        .clipped = VK_TRUE,
        .oldSwapchain = old,
    };
    VkResult r = v->vkCreateSwapchainKHR(v->dev, &ci, NULL, &v->swapchain);
    if (old)
        v->vkDestroySwapchainKHR(v->dev, old, NULL);
    if (r != VK_SUCCESS) {
        v->swapchain = VK_NULL_HANDLE;
        return false;
    }
    n = MAX_IMAGES;
    r = v->vkGetSwapchainImagesKHR(v->dev, v->swapchain, &n, v->images);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE)
        return false;
    v->count = n;
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        if (v->vkCreateSemaphore(v->dev, &si, NULL, &v->drawn[i]) != VK_SUCCESS)
            return false;
    return true;
}

static bool pick_formats(vkp_t *v)
{
    VkSurfaceFormatKHR f[64];
    u32 n = 64;
    VkResult r = v->vkGetPhysicalDeviceSurfaceFormatsKHR(v->gpu, v->surface, &n, f);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n)
        return false;
    /* plain 8 bit formats first; with an sRGB one the source image is
     * read as sRGB too, so the blit leaves the values alone */
    static const VkFormat order[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                                      VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_B8G8R8A8_SRGB,
                                      VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_A8B8G8R8_SRGB_PACK32 };
    for (size_t k = 0; k < sizeof order / sizeof *order; k++)
        for (u32 i = 0; i < n; i++)
            if (f[i].format == order[k] ||
                (n == 1 && f[i].format == VK_FORMAT_UNDEFINED && k == 0)) {
                v->dst_format = order[k];
                v->color_space = f[i].colorSpace;
                v->src_format = k >= 3 ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
                VkFormatProperties sp, dp;
                v->vkGetPhysicalDeviceFormatProperties(v->gpu, v->src_format, &sp);
                v->vkGetPhysicalDeviceFormatProperties(v->gpu, v->dst_format, &dp);
                v->linear = (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
                            (sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
                if ((sp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                    (dp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
                    return true;
            }
    return false;
}

/* The device that can show on the surface; a separate GPU before one that
 * is part of the processor, since the screen is usually connected there. */
static bool pick_gpu(vkp_t *v)
{
    VkPhysicalDevice list[16];
    u32 n = 16;
    VkResult r = v->vkEnumeratePhysicalDevices(v->instance, &n, list);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n)
        return false;
    int best = -1;
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        v->vkGetPhysicalDeviceProperties(list[i], &p);
        VkExtensionProperties ext[256];
        u32 ne = 256;
        bool swapchain = false;
        r = v->vkEnumerateDeviceExtensionProperties(list[i], NULL, &ne, ext);
        if (r == VK_SUCCESS || r == VK_INCOMPLETE)
            for (u32 e = 0; e < ne; e++)
                if (!strcmp(ext[e].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
                    swapchain = true;
        if (!swapchain)
            continue;
        VkQueueFamilyProperties q[32];
        u32 nq = 32;
        v->vkGetPhysicalDeviceQueueFamilyProperties(list[i], &nq, q);
        for (u32 f = 0; f < nq; f++) {
            VkBool32 ok = VK_FALSE;
            if (!(q[f].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                continue;
            if (v->vkGetPhysicalDeviceSurfaceSupportKHR(list[i], f, v->surface, &ok) != VK_SUCCESS || !ok)
                continue;
            int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                        p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 :
                        p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
            if (best < score) {
                best = score;
                v->gpu = list[i];
                v->family = f;
            }
            break;
        }
    }
    return best >= 0;
}

static bool make_resources(vkp_t *v)
{
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)SRC_W * SRC_H * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (v->vkCreateBuffer(v->dev, &bi, NULL, &v->staging) != VK_SUCCESS)
        return false;
    VkMemoryRequirements req;
    v->vkGetBufferMemoryRequirements(v->dev, v->staging, &req);
    int t = memory_type(v, req.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t < 0)
        return false;
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = req.size, .memoryTypeIndex = (u32)t };
    if (v->vkAllocateMemory(v->dev, &ai, NULL, &v->staging_mem) != VK_SUCCESS ||
        v->vkBindBufferMemory(v->dev, v->staging, v->staging_mem, 0) != VK_SUCCESS ||
        v->vkMapMemory(v->dev, v->staging_mem, 0, VK_WHOLE_SIZE, 0, (void **)&v->staging_map) != VK_SUCCESS)
        return false;

    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = v->src_format,
        .extent = { SRC_W, SRC_H, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (v->vkCreateImage(v->dev, &ii, NULL, &v->src) != VK_SUCCESS)
        return false;
    v->vkGetImageMemoryRequirements(v->dev, v->src, &req);
    t = memory_type(v, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (t < 0)
        t = memory_type(v, req.memoryTypeBits, 0);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = (u32)t;
    if (t < 0 || v->vkAllocateMemory(v->dev, &ai, NULL, &v->src_mem) != VK_SUCCESS ||
        v->vkBindImageMemory(v->dev, v->src, v->src_mem, 0) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                   .queueFamilyIndex = v->family };
    if (v->vkCreateCommandPool(v->dev, &pi, NULL, &v->pool) != VK_SUCCESS)
        return false;
    VkCommandBufferAllocateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       .commandPool = v->pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                       .commandBufferCount = 1 };
    VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                             .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    return v->vkAllocateCommandBuffers(v->dev, &ci, &v->cmd) == VK_SUCCESS &&
           v->vkCreateFence(v->dev, &fi, NULL, &v->done) == VK_SUCCESS &&
           v->vkCreateSemaphore(v->dev, &si, NULL, &v->acquired) == VK_SUCCESS;
}

#define FAIL(...) do { snprintf(err, errcap, __VA_ARGS__); vkp_close(v); return NULL; } while (0)

vkp_t *vkp_open(u32 window, char *name, size_t namecap, char *err, size_t errcap)
{
    vkp_t *v = calloc(1, sizeof *v);
    if (!v) { snprintf(err, errcap, "out of memory"); return NULL; }

    v->lib_vk = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!v->lib_vk)
        FAIL("libvulkan.so.1 not found");
    v->lib_xcb = dlopen("libxcb.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!v->lib_xcb)
        FAIL("libxcb.so.1 not found");
    void *(*xcb_connect)(const char *, int *);
    int (*xcb_has_error)(void *);
    LOAD_SYM(xcb_connect, v->lib_xcb, "xcb_connect");
    LOAD_SYM(xcb_has_error, v->lib_xcb, "xcb_connection_has_error");
    LOAD_SYM(v->xcb_disconnect, v->lib_xcb, "xcb_disconnect");
    if (!xcb_connect || !xcb_has_error || !v->xcb_disconnect)
        FAIL("libxcb.so.1 lacks xcb_connect");
    /* a connection of our own: the window belongs to the server, so any
     * client may draw on it */
    v->xcb = xcb_connect(NULL, NULL);
    if (xcb_has_error(v->xcb))
        FAIL("xcb cannot reach the X server");

    LOAD_SYM(v->vkGetInstanceProcAddr, v->lib_vk, "vkGetInstanceProcAddr");
    if (!v->vkGetInstanceProcAddr)
        FAIL("libvulkan.so.1 lacks vkGetInstanceProcAddr");
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)v->vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!create_instance)
        FAIL("no vkCreateInstance");
    static const char *const inst_ext[] = { VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_xcb_surface" };
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "Saton", .apiVersion = VK_API_VERSION_1_0 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app,
                                 .enabledExtensionCount = 2, .ppEnabledExtensionNames = inst_ext };
    VkResult r = create_instance(&ici, NULL, &v->instance);
    if (r != VK_SUCCESS)
        FAIL("vkCreateInstance failed (%d)", (int)r);
#define LOAD_I(f) if (!(v->f = (PFN_##f)v->vkGetInstanceProcAddr(v->instance, #f))) FAIL("no " #f);
    INSTANCE_FUNCS(LOAD_I)
#undef LOAD_I

    create_xcb_surface_fn create_surface =
        (create_xcb_surface_fn)v->vkGetInstanceProcAddr(v->instance, "vkCreateXcbSurfaceKHR");
    xcb_surface_info_t sci = { .sType = STYPE_XCB_SURFACE, .connection = v->xcb, .window = window };
    if (!create_surface || create_surface(v->instance, &sci, NULL, &v->surface) != VK_SUCCESS)
        FAIL("cannot make a Vulkan surface on the window");
    if (!pick_gpu(v))
        FAIL("no Vulkan device can show on this window");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                   .queueFamilyIndex = v->family, .queueCount = 1,
                                   .pQueuePriorities = &prio };
    static const char *const dev_ext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
                               .enabledExtensionCount = 1, .ppEnabledExtensionNames = dev_ext };
    r = v->vkCreateDevice(v->gpu, &dci, NULL, &v->dev);
    if (r != VK_SUCCESS)
        FAIL("vkCreateDevice failed (%d)", (int)r);
#define LOAD_D(f) if (!(v->f = (PFN_##f)v->vkGetDeviceProcAddr(v->dev, #f))) FAIL("no " #f);
    DEVICE_FUNCS(LOAD_D)
#undef LOAD_D
    v->vkGetDeviceQueue(v->dev, v->family, 0, &v->queue);

    if (!pick_formats(v))
        FAIL("no surface format the GPU can blit to");
    /* mailbox shows the newest frame at the next refresh without tearing
     * and without making the caller wait; fifo is always there */
    VkPresentModeKHR modes[16];
    u32 nm = 16;
    v->mode = VK_PRESENT_MODE_FIFO_KHR;
    r = v->vkGetPhysicalDeviceSurfacePresentModesKHR(v->gpu, v->surface, &nm, modes);
    if (r == VK_SUCCESS || r == VK_INCOMPLETE)
        for (u32 i = 0; i < nm; i++)
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR)
                v->mode = VK_PRESENT_MODE_MAILBOX_KHR;
    if (!make_resources(v))
        FAIL("cannot allocate the frame buffers on the GPU");
    VkSurfaceCapabilitiesKHR caps;
    if (v->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v->gpu, v->surface, &caps) != VK_SUCCESS ||
        !(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        FAIL("the swapchain cannot be a blit target");
    v->stale = true;

    VkPhysicalDeviceProperties p;
    v->vkGetPhysicalDeviceProperties(v->gpu, &p);
    snprintf(name, namecap, "%s, %s", p.deviceName,
             v->mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo");
    return v;
}

void vkp_close(vkp_t *v)
{
    if (!v)
        return;
    if (v->dev) {
        v->vkDeviceWaitIdle(v->dev);
        destroy_swapchain_parts(v);
        if (v->swapchain) v->vkDestroySwapchainKHR(v->dev, v->swapchain, NULL);
        if (v->acquired) v->vkDestroySemaphore(v->dev, v->acquired, NULL);
        if (v->done) v->vkDestroyFence(v->dev, v->done, NULL);
        if (v->pool) v->vkDestroyCommandPool(v->dev, v->pool, NULL);
        drop_mid(v);
        if (v->src) v->vkDestroyImage(v->dev, v->src, NULL);
        if (v->src_mem) v->vkFreeMemory(v->dev, v->src_mem, NULL);
        if (v->staging) v->vkDestroyBuffer(v->dev, v->staging, NULL);
        if (v->staging_mem) v->vkFreeMemory(v->dev, v->staging_mem, NULL);
        v->vkDestroyDevice(v->dev, NULL);
    }
    if (v->surface)
        v->vkDestroySurfaceKHR(v->instance, v->surface, NULL);
    if (v->instance)
        v->vkDestroyInstance(v->instance, NULL);
    if (v->xcb)
        v->xcb_disconnect(v->xcb);
    if (v->lib_xcb)
        dlclose(v->lib_xcb);
    if (v->lib_vk)
        dlclose(v->lib_vk);
    free(v);
}

static void barrier(vkp_t *v, VkImage img, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags src_access, VkAccessFlags dst_access,
                    VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    v->vkCmdPipelineBarrier(v->cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

bool vkp_present(vkp_t *v, const u32 *fb, int stride, int width, int height, int win_w, int win_h,
                 bool fill, bool sharp)
{
    if (width <= 0 || height <= 0 || width > SRC_W || height > SRC_H)
        return true;
    if (v->vkWaitForFences(v->dev, 1, &v->done, VK_TRUE, UINT64_MAX) != VK_SUCCESS)
        return false;
    /* the window size comes from the X11 events, which some drivers do not
     * turn into an out of date swapchain */
    if (v->stale || !v->swapchain ||
        win_w != v->req_w || win_h != v->req_h)
        if (!make_swapchain(v, win_w, win_h))
            return false;
    if (!v->swapchain)
        return true;

    u32 idx;
    VkResult r = v->vkAcquireNextImageKHR(v->dev, v->swapchain, UINT64_MAX, v->acquired,
                                          VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        v->stale = true;
        return true;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR)
        return false;
    if (r == VK_SUBOPTIMAL_KHR)
        v->stale = true;

    for (int y = 0; y < height; y++)
        memcpy(v->staging_map + (size_t)y * (size_t)width * 4, fb + (size_t)y * (size_t)stride,
               (size_t)width * 4);

    /* the picture keeps the 4:3 shape of a television, centred, unless
     * it is to fill the screen */
    int ww = (int)v->extent.width, wh = (int)v->extent.height, ox = 0, oy = 0;
    if (fill) {
    } else if (ww * 3 > wh * 4) {
        ox = (ww - wh * 4 / 3) / 2;
        ww = wh * 4 / 3;
    } else {
        oy = (wh - ww * 3 / 4) / 2;
        wh = ww * 3 / 4;
    }
    /* the whole number step of sharp scaling, when there is something
     * left for the filter to do */
    int kx = ww / width, ky = wh / height;
    if (kx < 1) kx = 1;
    if (ky < 1) ky = 1;
    bool two_steps = sharp && v->linear && (kx * width != ww || ky * height != wh) &&
                     need_mid(v, kx * width, ky * height);

    VkImage dst = v->images[idx];
    v->vkResetFences(v->dev, 1, &v->done);
    v->vkResetCommandBuffer(v->cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    v->vkBeginCommandBuffer(v->cmd, &bi);

    barrier(v, v->src, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy = {
        .bufferRowLength = (u32)width,
        .bufferImageHeight = (u32)height,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { (u32)width, (u32)height, 1 },
    };
    v->vkCmdCopyBufferToImage(v->cmd, v->staging, v->src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    barrier(v, v->src, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

    barrier(v, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
    VkImageSubresourceRange all = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    v->vkCmdClearColorImage(v->cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    barrier(v, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (ww > 0 && wh > 0 && two_steps) {
        barrier(v, v->mid, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit up = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { width, height, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { kx * width, ky * height, 1 } },
        };
        v->vkCmdBlitImage(v->cmd, v->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          v->mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up, VK_FILTER_NEAREST);
        barrier(v, v->mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit rest = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { kx * width, ky * height, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { ox, oy, 0 }, { ox + ww, oy + wh, 1 } },
        };
        v->vkCmdBlitImage(v->cmd, v->mid, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rest, VK_FILTER_LINEAR);
    } else if (ww > 0 && wh > 0) {
        VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { width, height, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { ox, oy, 0 }, { ox + ww, oy + wh, 1 } },
        };
        v->vkCmdBlitImage(v->cmd, v->src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
    barrier(v, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (v->vkEndCommandBuffer(v->cmd) != VK_SUCCESS)
        return false;

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &v->acquired, .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &v->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &v->drawn[idx],
    };
    if (v->vkQueueSubmit(v->queue, 1, &si, v->done) != VK_SUCCESS)
        return false;
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &v->drawn[idx],
        .swapchainCount = 1, .pSwapchains = &v->swapchain, .pImageIndices = &idx,
    };
    r = v->vkQueuePresentKHR(v->queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR)
        v->stale = true;
    else if (r != VK_SUCCESS)
        return false;
    return true;
}
