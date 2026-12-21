// Owned Vulkan guest: instance, device, an offscreen triangle and a pixel
// readback through guest-mapped memory. Debug messages and host allocations
// call back into this guest code through vulkan-1.dll.
#include "vulkan.h"
#include "vulkan_shaders.h"

enum { WIDTH = 64, HEIGHT = 48, COVERED = 528 };
static const u32 RED = 0xff0000ffu, CLEAR = 0xffff0000u;  // RGBA bytes in memory order.

static u32 allocations, reallocations, frees, messages, label_seen, object_seen;
static char heap[1 << 22];
static u64 heap_top;

static void* allocate(void* user, u64 size, u64 alignment, u32 scope) {
    if (user != &allocations || !alignment || (alignment & (alignment - 1)) || scope > 4) return 0;
    u64 start = (heap_top + 16 + alignment - 1) & ~(alignment - 1);
    if (start + size > sizeof heap) return 0;
    heap_top = start + size;
    ((u64*)(heap + start))[-1] = size;
    ++allocations;
    return heap + start;
}

static void* reallocate(void* user, void* old, u64 size, u64 alignment, u32 scope) {
    char* fresh = allocate(user, size, alignment, scope);
    if (!fresh || !old) return fresh;
    u64 old_size = ((u64*)old)[-1];
    for (u64 i = 0; i < old_size && i < size; ++i) fresh[i] = ((char*)old)[i];
    ++reallocations;
    return fresh;
}

static void release(void* user, void* memory) {
    if (user == &allocations && memory) ++frees;
}

static const VkAllocationCallbacks allocator = {&allocations, allocate, reallocate, release, 0, 0};

static VkBool32 message(u32 severity, VkFlags types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    // Driver chatter is legal; only the probe message from this program is checked.
    if (user != &messages || !data || data->sType != ST_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT) return 0;
    if (!data->pMessage || !vk_same(data->pMessage, "transmute probe")) return 0;
    if (severity == 0x100 && types == 2 && data->messageIdNumber == 77 && data->pMessageIdName &&
        vk_same(data->pMessageIdName, "probe-id")) ++messages;
    if (data->queueLabelCount == 1 && vk_same(data->pQueueLabels[0].pLabelName, "queue label") &&
        data->pQueueLabels[0].color[2] == 0.5f) ++label_seen;
    if (data->objectCount == 1 && data->pObjects[0].objectType == 1 && data->pObjects[0].pObjectName &&
        vk_same(data->pObjects[0].pObjectName, "the instance")) ++object_seen;
    return 0;
}

static VkInstance instance;
static VkPhysicalDevice gpu;
static VkDevice device;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties memory_types;
static VkExtensionProperties extensions[512];

static int memory_type(u32 bits, u32 flags) {
    for (u32 i = 0; i < memory_types.memoryTypeCount; ++i)
        if ((bits >> i & 1) && (memory_types.memoryTypes[i].propertyFlags & flags) == flags) return (int)i;
    return -1;
}

static int bind_buffer(VkHandle buffer, u32 flags, VkHandle* memory) {
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(device, buffer, &need);
    int type = memory_type(need.memoryTypeBits, flags);
    VkMemoryAllocateInfo info = {ST_MEMORY_ALLOCATE_INFO, 0, need.size, (u32)type};
    return type >= 0 && !vkAllocateMemory(device, &info, 0, memory) && !vkBindBufferMemory(device, buffer, *memory, 0);
}

static int instance_checks(void) {
    u32 version = 0, count = 0;
    if (vkEnumerateInstanceVersion(&version) || VK_VERSION_MAJOR(version) != 1 || VK_VERSION_MINOR(version) < 3)
        return 0;
    if (vkEnumerateInstanceLayerProperties(&count, 0) || count) return 0;
    count = 2;
    if (vkEnumerateInstanceExtensionProperties(0, &count, extensions) != VK_INCOMPLETE || count != 2) return 0;
    count = 512;
    if (vkEnumerateInstanceExtensionProperties(0, &count, extensions) || count < 4) return 0;
    if (!vk_has_extension(extensions, count, "VK_KHR_surface") ||
        !vk_has_extension(extensions, count, "VK_KHR_win32_surface") ||
        !vk_has_extension(extensions, count, "VK_EXT_debug_utils") ||
        vk_has_extension(extensions, count, "VK_EXT_metal_surface") ||
        vk_has_extension(extensions, count, "VK_MVK_moltenvk")) return 0;
    // Loader-level queries resolve without an instance; instance-level ones do not.
    return vkGetInstanceProcAddr(0, "vkCreateInstance") &&
           vkGetInstanceProcAddr(0, "vkEnumerateInstanceVersion") &&
           !vkGetInstanceProcAddr(0, "vkCreateDevice") && !vkGetInstanceProcAddr(0, "vkNotARealCommand");
}

static int create_instance(void) {
    static const char* names[] = {"VK_KHR_surface", "VK_KHR_win32_surface", "VK_EXT_debug_utils"};
    // Creation-time messenger: its user data differs, so message() ignores it.
    VkDebugUtilsMessengerCreateInfoEXT chained = {ST_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, 0, 0, 0x1111, 7,
                                                   message, &label_seen};
    VkApplicationInfo app = {ST_APPLICATION_INFO, 0, "transmute vulkan fixture", 1, "none", 0,
                             VK_MAKE_API_VERSION(0, 1, 3, 0)};
    VkInstanceCreateInfo info = {ST_INSTANCE_CREATE_INFO, &chained, 0, &app, 0, 0, 3, names};
    const char* missing = "VK_KHR_not_an_extension";
    VkInstanceCreateInfo bad = {ST_INSTANCE_CREATE_INFO, 0, 0, &app, 0, 0, 1, &missing};
    VkInstance unused = 0;
    if (vkCreateInstance(&bad, 0, &unused) != VK_ERROR_EXTENSION_NOT_PRESENT || unused) return 0;
    return !vkCreateInstance(&info, &allocator, &instance) && instance && vk_load_instance(instance);
}

static int messenger_checks(void) {
    VkDebugUtilsMessengerCreateInfoEXT info = {ST_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, 0, 0, 0x1111, 7,
                                               message, &messages};
    VkHandle messenger = 0;
    if (vkCreateDebugUtilsMessengerEXT(instance, &info, &allocator, &messenger) || !messenger) return 0;
    VkDebugUtilsLabelEXT label = {ST_DEBUG_UTILS_LABEL_EXT, 0, "queue label", {1, .25f, .5f, 1}};
    VkDebugUtilsObjectNameInfoEXT object = {ST_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, 0, 1, (u64)instance, "the instance"};
    VkDebugUtilsMessengerCallbackDataEXT data = {ST_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT, 0, 0, "probe-id", 77,
                                                 "transmute probe", 1, &label, 0, 0, 1, &object};
    vkSubmitDebugUtilsMessageEXT(instance, 0x100, 2, &data);
    vkDestroyDebugUtilsMessengerEXT(instance, messenger, &allocator);
    if (messages != 1 || label_seen != 1 || object_seen != 1) return 0;
    // Destroyed messengers stay silent.
    vkSubmitDebugUtilsMessageEXT(instance, 0x100, 2, &data);
    return messages == 1;
}

static int device_checks(void) {
    u32 count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, 0) || !count) return 0;
    count = 1;
    if (vkEnumeratePhysicalDevices(instance, &count, &gpu) > VK_INCOMPLETE || !gpu) return 0;
    VkPhysicalDeviceDriverProperties driver = {ST_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {ST_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(gpu, &properties);
    if (VK_VERSION_MINOR(properties.properties.apiVersion) < 3 || !properties.properties.deviceName[0] ||
        driver.driverID != 14 || !vk_same(driver.driverName, "MoltenVK")) return 0;
    VkPhysicalDeviceVulkan13Features v13 = {ST_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceFeatures2 features = {ST_PHYSICAL_DEVICE_FEATURES_2, &v13};
    vkGetPhysicalDeviceFeatures2(gpu, &features);
    if (!v13.features[FEATURE13_DYNAMIC_RENDERING] || !v13.features[FEATURE13_SYNCHRONIZATION2]) return 0;
    count = 512;
    if (vkEnumerateDeviceExtensionProperties(gpu, 0, &count, extensions) ||
        !vk_has_extension(extensions, count, "VK_KHR_swapchain") ||
        vk_has_extension(extensions, count, "VK_KHR_portability_subset")) return 0;
    VkQueueFamilyProperties families[8];
    count = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families);
    if (!count || !(families[0].queueFlags & 1)) return 0;
    vkGetPhysicalDeviceMemoryProperties(gpu, &memory_types);
    static const float priority = 1;
    static const char* swapchain = "VK_KHR_swapchain";
    VkDeviceQueueCreateInfo queue_info = {ST_DEVICE_QUEUE_CREATE_INFO, 0, 0, 0, 1, &priority};
    VkDeviceCreateInfo info = {ST_DEVICE_CREATE_INFO, 0, 0, 1, &queue_info, 0, 0, 1, &swapchain, 0};
    if (vkCreateDevice(gpu, &info, &allocator, &device) || !device) return 0;
    if (!vkGetDeviceProcAddr || !vk_load_device(device)) return 0;
    vkGetDeviceQueue(device, 0, 0, &queue);
    return queue != 0;
}

typedef struct { float x, y, r, g, b; } vertex;

static int render(void) {
    VkHandle image, image_memory, view, pass, framebuffer, vs, fs, layout, pipeline, pool, fence;
    VkHandle vertices, vertex_memory, readback, readback_memory;
    VkImageCreateInfo image_info = {ST_IMAGE_CREATE_INFO, 0, 0, 1, 37, {WIDTH, HEIGHT, 1}, 1, 1, 1, 0, 0x11, 0, 0, 0, 0};
    if (vkCreateImage(device, &image_info, 0, &image)) return 1;
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(device, image, &need);
    VkMemoryAllocateInfo image_alloc = {ST_MEMORY_ALLOCATE_INFO, 0, need.size, (u32)memory_type(need.memoryTypeBits, 1)};
    if (vkAllocateMemory(device, &image_alloc, 0, &image_memory) || vkBindImageMemory(device, image, image_memory, 0))
        return 2;
    VkImageViewCreateInfo view_info = {ST_IMAGE_VIEW_CREATE_INFO, 0, 0, image, 1, 37, {0, 0, 0, 0}, {1, 0, 1, 0, 1}};
    if (vkCreateImageView(device, &view_info, 0, &view)) return 3;

    VkAttachmentDescription attachment = {0, 37, 1, 1, 0, 2, 1, 0, 6};
    VkAttachmentReference color = {0, 2};
    VkSubpassDescription subpass = {0, 0, 0, 0, 1, &color, 0, 0, 0, 0};
    VkSubpassDependency after = {0, ~0u, 0x400, 0x1000, 0x100, 0x800, 0};
    VkRenderPassCreateInfo pass_info = {ST_RENDER_PASS_CREATE_INFO, 0, 0, 1, &attachment, 1, &subpass, 1, &after};
    if (vkCreateRenderPass(device, &pass_info, 0, &pass)) return 4;
    VkFramebufferCreateInfo fb_info = {ST_FRAMEBUFFER_CREATE_INFO, 0, 0, pass, 1, &view, WIDTH, HEIGHT, 1};
    if (vkCreateFramebuffer(device, &fb_info, 0, &framebuffer)) return 5;

    VkShaderModuleCreateInfo vs_info = {ST_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof vertex_spirv, vertex_spirv};
    VkShaderModuleCreateInfo fs_info = {ST_SHADER_MODULE_CREATE_INFO, 0, 0, sizeof fragment_spirv, fragment_spirv};
    if (vkCreateShaderModule(device, &vs_info, 0, &vs) || vkCreateShaderModule(device, &fs_info, 0, &fs)) return 6;
    VkPipelineLayoutCreateInfo layout_info = {ST_PIPELINE_LAYOUT_CREATE_INFO};
    if (vkCreatePipelineLayout(device, &layout_info, 0, &layout)) return 7;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {ST_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, 1, vs, "main", 0},
        {ST_PIPELINE_SHADER_STAGE_CREATE_INFO, 0, 0, 0x10, fs, "main", 0}};
    VkVertexInputBindingDescription binding = {0, sizeof(vertex), 0};
    VkVertexInputAttributeDescription attributes[2] = {{0, 0, 103, 0}, {1, 0, 106, 8}};
    VkPipelineVertexInputStateCreateInfo input = {ST_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, 0, 0, 1, &binding, 2, attributes};
    VkPipelineInputAssemblyStateCreateInfo assembly = {ST_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, 0, 0, 3, 0};
    VkViewport viewport = {0, 0, WIDTH, HEIGHT, 0, 1};
    VkRect2D scissor = {0, 0, {WIDTH, HEIGHT}};
    VkPipelineViewportStateCreateInfo viewports = {ST_PIPELINE_VIEWPORT_STATE_CREATE_INFO, 0, 0, 1, &viewport, 1, &scissor};
    VkPipelineRasterizationStateCreateInfo raster = {ST_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    VkPipelineMultisampleStateCreateInfo multisample = {ST_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, 0, 0, 1};
    VkPipelineColorBlendAttachmentState blend_attachment = {0, 0, 0, 0, 0, 0, 0, 0xf};
    VkPipelineColorBlendStateCreateInfo blend = {ST_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, 0, 0, 0, 0, 1, &blend_attachment};
    VkGraphicsPipelineCreateInfo pipeline_info = {ST_GRAPHICS_PIPELINE_CREATE_INFO, 0, 0, 2, stages, &input, &assembly, 0,
        &viewports, &raster, &multisample, 0, &blend, 0, layout, pass, 0, 0, -1};
    if (vkCreateGraphicsPipelines(device, 0, 1, &pipeline_info, 0, &pipeline)) return 8;

    // Vertex corners land on pixel coordinates (8,8), (40.25,8), (8,40.25):
    // the pixel centers strictly inside form a 32-row staircase of 528 pixels.
    static const vertex triangle[3] = {
        {-0.75f, -2.f / 3.f, 1, 0, 0}, {40.25f / 32 - 1, -2.f / 3.f, 1, 0, 0}, {-0.75f, 40.25f / 24 - 1, 1, 0, 0}};
    VkBufferCreateInfo vb_info = {ST_BUFFER_CREATE_INFO, 0, 0, sizeof triangle, 0x80, 0, 0, 0};
    VkBufferCreateInfo rb_info = {ST_BUFFER_CREATE_INFO, 0, 0, WIDTH * HEIGHT * 4, 2, 0, 0, 0};
    if (vkCreateBuffer(device, &vb_info, 0, &vertices) || !bind_buffer(vertices, 6, &vertex_memory) ||
        vkCreateBuffer(device, &rb_info, 0, &readback) || !bind_buffer(readback, 6, &readback_memory)) return 9;
    // Writes land in guest memory that aliases the driver's buffer.
    vertex* mapped = 0;
    if (vkMapMemory(device, vertex_memory, 0, ~0ull, 0, (void**)&mapped) || !mapped) return 10;
    for (int i = 0; i < 3; ++i) mapped[i] = triangle[i];
    VkMappedMemoryRange flush = {ST_MAPPED_MEMORY_RANGE, 0, vertex_memory, 0, ~0ull};
    if (vkFlushMappedMemoryRanges(device, 1, &flush)) return 11;
    vkUnmapMemory(device, vertex_memory);
    u32* pixels = 0;
    if (vkMapMemory(device, readback_memory, 0, ~0ull, 0, (void**)&pixels) || !pixels) return 12;
    for (int i = 0; i < WIDTH * HEIGHT; ++i) pixels[i] = 0x12345678;

    VkCommandPoolCreateInfo pool_info = {ST_COMMAND_POOL_CREATE_INFO, 0, 2, 0};
    VkCommandBuffer commands = 0;
    if (vkCreateCommandPool(device, &pool_info, 0, &pool)) return 13;
    VkCommandBufferAllocateInfo command_info = {ST_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, 0, 1};
    if (vkAllocateCommandBuffers(device, &command_info, &commands) || !commands) return 14;
    VkCommandBufferBeginInfo begin = {ST_COMMAND_BUFFER_BEGIN_INFO, 0, 1, 0};
    VkClearValue clear = {{0, 0, 1, 1}};
    VkRenderPassBeginInfo pass_begin = {ST_RENDER_PASS_BEGIN_INFO, 0, pass, framebuffer, {0, 0, {WIDTH, HEIGHT}}, 1, &clear};
    VkDebugUtilsLabelEXT label = {ST_DEBUG_UTILS_LABEL_EXT, 0, "triangle", {1, 0, 0, 1}};
    VkBufferImageCopy region = {0, 0, 0, {1, 0, 0, 1}, {0, 0, 0}, {WIDTH, HEIGHT, 1}};
    VkMemoryBarrier host_read = {ST_MEMORY_BARRIER, 0, 0x1000, 0x2000};
    VkDeviceSize zero = 0;
    if (vkBeginCommandBuffer(commands, &begin)) return 15;
    vkCmdBeginDebugUtilsLabelEXT(commands, &label);
    vkCmdBeginRenderPass(commands, &pass_begin, 0);
    vkCmdBindPipeline(commands, 0, pipeline);
    vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &zero);
    vkCmdDraw(commands, 3, 1, 0, 0);
    vkCmdEndRenderPass(commands);
    vkCmdEndDebugUtilsLabelEXT(commands);
    vkCmdCopyImageToBuffer(commands, image, 6, readback, 1, &region);
    vkCmdPipelineBarrier(commands, 0x1000, 0x4000, 0, 1, &host_read, 0, 0, 0, 0);
    if (vkEndCommandBuffer(commands)) return 16;
    VkFenceCreateInfo fence_info = {ST_FENCE_CREATE_INFO};
    VkSubmitInfo submit = {ST_SUBMIT_INFO, 0, 0, 0, 0, 1, &commands, 0, 0};
    if (vkCreateFence(device, &fence_info, 0, &fence) || vkQueueSubmit(queue, 1, &submit, fence) ||
        vkWaitForFences(device, 1, &fence, 1, ~0ull)) return 17;
    VkMappedMemoryRange invalidate = {ST_MAPPED_MEMORY_RANGE, 0, readback_memory, 0, ~0ull};
    if (vkInvalidateMappedMemoryRanges(device, 1, &invalidate)) return 18;

    u32 red = 0;
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x) {
            u32 pixel = pixels[y * WIDTH + x];
            int inside = x >= 8 && y >= 8 && (x - 8) + (y - 8) <= 31;
            if (pixel != (inside ? RED : CLEAR)) return 19;
            red += inside;
        }
    if (red != COVERED) return 20;
    vkUnmapMemory(device, readback_memory);

    if (vkDeviceWaitIdle(device)) return 21;
    vkDestroyFence(device, fence, 0);
    vkDestroyCommandPool(device, pool, 0);
    vkDestroyBuffer(device, vertices, 0);
    vkDestroyBuffer(device, readback, 0);
    vkFreeMemory(device, vertex_memory, 0);
    vkFreeMemory(device, readback_memory, 0);
    vkDestroyPipeline(device, pipeline, 0);
    vkDestroyPipelineLayout(device, layout, 0);
    vkDestroyShaderModule(device, vs, 0);
    vkDestroyShaderModule(device, fs, 0);
    vkDestroyFramebuffer(device, framebuffer, 0);
    vkDestroyRenderPass(device, pass, 0);
    vkDestroyImageView(device, view, 0);
    vkDestroyImage(device, image, 0);
    vkFreeMemory(device, image_memory, 0);
    return 0;
}

static void print_number(u32 value) {
    char text[12];
    int n = 0;
    do text[11 - n++] = (char)('0' + value % 10); while (value /= 10);
    print_text(text + 12 - n, (u32)n);
}

int entry(void) {
    if (!instance_checks()) return 1;
    if (!create_instance()) return 2;
    if (!messenger_checks()) return 3;
    if (!device_checks()) return 4;
    int status = render();
    if (status) return 100 + status;
    vkDestroyDevice(device, &allocator);
    vkDestroyInstance(instance, &allocator);
    if (frees > allocations) return 5;
    PRINT("Vulkan triangle verified ");
    print_number(COVERED);
    PRINT(" covered pixels across ");
    print_number(WIDTH * HEIGHT);
    PRINT(" pixels\n");
    return 0;
}
