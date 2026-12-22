// Owned Vulkan guest presenting to a hidden window through VK_KHR_win32_surface.
// Only the logical pixels of this process's own window are sampled.
#include "vulkan.h"

IMPORT handle CreateWindowExW(u32,const u16*,const u16*,u32,int,int,int,int,handle,handle,handle,handle);
IMPORT int DestroyWindow(handle);
IMPORT int IsWindowVisible(handle);
IMPORT int SetWindowPos(handle,handle,int,int,int,int,u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle,handle);
IMPORT u32 GetPixel(handle,int,int);

static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkQueue queue;
static VkHandle surface, swapchain, acquired, rendered, pool;
static VkHandle images[8];
static u32 image_count, width, height;
static VkCommandBuffer commands;
static handle hwnd, dc;

static int create_swapchain(VkHandle old) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps)) return 0;
    if (caps.currentExtent.width != width || caps.currentExtent.height != height ||
        !(caps.supportedUsageFlags & 2) || !(caps.supportedCompositeAlpha & 1)) return 0;
    u32 images_wanted = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    VkSwapchainCreateInfoKHR info = {ST_SWAPCHAIN_CREATE_INFO_KHR, 0, 0, surface, images_wanted, 44, 0,
        {width, height}, 1, 0x12, 0, 0, 0, caps.currentTransform, 1, 2, 1, old};
    VkHandle fresh = 0;
    if (vkCreateSwapchainKHR(device, &info, 0, &fresh) || !fresh) return 0;
    if (old) vkDestroySwapchainKHR(device, old, 0);
    swapchain = fresh;
    image_count = 8;
    return !vkGetSwapchainImagesKHR(device, swapchain, &image_count, images) && image_count >= 2;
}

// Acquire, clear to one color, present; returns the vkQueuePresentKHR result.
static i32 frame(float r, float g, float b) {
    u32 index = ~0u;
    i32 status = vkAcquireNextImageKHR(device, swapchain, ~0ull, acquired, 0, &index);
    if ((status && status != VK_SUBOPTIMAL_KHR) || index >= image_count) return -1000;
    VkCommandBufferBeginInfo begin = {ST_COMMAND_BUFFER_BEGIN_INFO, 0, 1, 0};
    VkImageSubresourceRange range = {1, 0, 1, 0, 1};
    VkImageMemoryBarrier to_clear = {ST_IMAGE_MEMORY_BARRIER, 0, 0, 0x1000, 0, 7, ~0u, ~0u, images[index], {1, 0, 1, 0, 1}};
    VkImageMemoryBarrier to_present = {ST_IMAGE_MEMORY_BARRIER, 0, 0x1000, 0, 7, 1000001002, ~0u, ~0u, images[index],
                                       {1, 0, 1, 0, 1}};
    VkClearValue color = {{r, g, b, 1}};
    if (vkResetCommandBuffer(commands, 0) || vkBeginCommandBuffer(commands, &begin)) return -1001;
    vkCmdPipelineBarrier(commands, 0x1000, 0x1000, 0, 0, 0, 0, 0, 1, &to_clear);
    vkCmdClearColorImage(commands, images[index], 7, &color, 1, &range);
    vkCmdPipelineBarrier(commands, 0x1000, 0x2000, 0, 0, 0, 0, 0, 1, &to_present);
    if (vkEndCommandBuffer(commands)) return -1002;
    VkFlags stage = 0x1000;
    VkSubmitInfo submit = {ST_SUBMIT_INFO, 0, 1, &acquired, &stage, 1, &commands, 1, &rendered};
    if (vkQueueSubmit(queue, 1, &submit, 0)) return -1003;
    i32 result = 12345;
    VkPresentInfoKHR present = {ST_PRESENT_INFO_KHR, 0, 1, &rendered, 1, &swapchain, &index, &result};
    status = vkQueuePresentKHR(queue, &present);
    if (vkQueueWaitIdle(queue) || result != status) return -1004;
    return status;
}

static int filled(u32 colorref) {
    for (u32 y = 0; y < height; y += 7)
        for (u32 x = 0; x < width; x += 5)
            if (GetPixel(dc, (int)x, (int)y) != colorref) return 0;
    return GetPixel(dc, (int)width - 1, (int)height - 1) == colorref;
}

static u32 worker(void* unused) {
    (void)unused;
    return (u32)frame(0, 0, 1);
}

static int setup(void) {
    static const char* instance_extensions[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    static const char* device_extensions[] = {"VK_KHR_swapchain"};
    VkApplicationInfo app = {ST_APPLICATION_INFO, 0, "transmute vulkan swapchain", 1, 0, 0, VK_MAKE_API_VERSION(0, 1, 1, 0)};
    VkInstanceCreateInfo info = {ST_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 2, instance_extensions};
    if (vkCreateInstance(&info, 0, &instance) || !vk_load_instance(instance)) return 1;
    u32 count = 1;
    if (vkEnumeratePhysicalDevices(instance, &count, &gpu) > VK_INCOMPLETE || !gpu) return 2;
    if (!vkGetPhysicalDeviceWin32PresentationSupportKHR(gpu, 0)) return 3;
    VkWin32SurfaceCreateInfoKHR surface_info = {ST_WIN32_SURFACE_CREATE_INFO_KHR, 0, 0, GetModuleHandleW(0), hwnd};
    if (vkCreateWin32SurfaceKHR(instance, &surface_info, 0, &surface) || !surface) return 4;
    VkBool32 supported = 0;
    if (vkGetPhysicalDeviceSurfaceSupportKHR(gpu, 0, surface, &supported) || !supported) return 5;
    VkSurfaceFormatKHR formats[64];
    count = 64;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &count, formats)) return 6;
    int bgra = 0;
    for (u32 i = 0; i < count; ++i) bgra |= formats[i].format == 44 && formats[i].colorSpace == 0;
    u32 modes[16];
    u32 mode_count = 16;
    int fifo = 0;
    if (!bgra || vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &mode_count, modes)) return 7;
    for (u32 i = 0; i < mode_count; ++i) fifo |= modes[i] == 2;
    if (!fifo) return 8;
    static const float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {ST_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &priority};
    VkDeviceCreateInfo device_info = {ST_DEVICE_CREATE_INFO, 0, 0, 1, &queue_info, 0, 0, 1, device_extensions, 0};
    if (vkCreateDevice(gpu, &device_info, 0, &device) || !vk_load_device(device)) return 9;
    vkGetDeviceQueue(device, 0, 0, &queue);
    VkSemaphoreCreateInfo semaphore_info = {ST_SEMAPHORE_CREATE_INFO};
    VkCommandPoolCreateInfo pool_info = {ST_COMMAND_POOL_CREATE_INFO, 0, 2, 0};
    if (!queue || vkCreateSemaphore(device, &semaphore_info, 0, &acquired) ||
        vkCreateSemaphore(device, &semaphore_info, 0, &rendered) || vkCreateCommandPool(device, &pool_info, 0, &pool))
        return 10;
    VkCommandBufferAllocateInfo command_info = {ST_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, 0, 1};
    if (vkAllocateCommandBuffers(device, &command_info, &commands)) return 11;
    return create_swapchain(0) ? 0 : 12;
}

int entry(void) {
    width = 64;
    height = 48;
    hwnd = CreateWindowExW(0, W("STATIC"), W("Vulkan"), 0x80000000, 0, 0, (int)width, (int)height, 0, 0, GetModuleHandleW(0), 0);
    if (!hwnd || IsWindowVisible(hwnd) || !(dc = GetDC(hwnd))) return 1;
    int status = setup();
    if (status) return 10 + status;
    // Main-thread presents reach the window immediately.
    if (frame(1, 0, 0) || !filled(0x0000ff)) return 30;
    if (frame(0, 1, 0) || !filled(0x00ff00)) return 31;
    // A worker's present waits for the GUI thread's next runtime call.
    handle thread = CreateThread(0, 0, worker, 0, 0, 0);
    u32 code = 1;
    if (!thread || WaitForSingleObject(thread, 20000) || !GetExitCodeThread(thread, &code) || code) return 32;
    CloseHandle(thread);
    if (!filled(0xff0000)) return 33;
    // Window resizes show up as the surface extent; the guest rebuilds.
    if (!ReleaseDC(hwnd, dc) || !SetWindowPos(hwnd, 0, 0, 0, 80, 60, 6) || !(dc = GetDC(hwnd))) return 34;
    width = 80;
    height = 60;
    if (!create_swapchain(swapchain)) return 35;
    if (frame(1, 1, 1) || !filled(0xffffff)) return 36;
    if (IsWindowVisible(hwnd)) return 37;
    if (vkDeviceWaitIdle(device)) return 38;
    vkDestroySwapchainKHR(device, swapchain, 0);
    vkDestroySemaphore(device, acquired, 0);
    vkDestroySemaphore(device, rendered, 0);
    vkDestroyCommandPool(device, pool, 0);
    vkDestroyDevice(device, 0);
    vkDestroySurfaceKHR(instance, surface, 0);
    vkDestroyInstance(instance, 0);
    if (!ReleaseDC(hwnd, dc) || !DestroyWindow(hwnd)) return 39;
    PRINT("Vulkan swapchain presented 4 frames to a hidden window\n");
    return 0;
}
