#pragma once
// Minimal Vulkan declarations for the owned Vulkan fixtures, written from the
// public Vulkan specification and registry (https://registry.khronos.org/vulkan/).
// Only the structures and entry points the fixtures use are declared; the
// layouts follow the Win64 (LLP64) C rules and are pinned by static asserts.
#include "api.h"

// Freestanding support the compiler may reference for float code and large
// zero-initialised locals.
int _fltused;
void* memset(void* target, int value, u64 size) {
    volatile u8* bytes = target;
    while (size--) *bytes++ = (u8)value;
    return target;
}

typedef int i32;
typedef u32 VkBool32;
typedef u32 VkFlags;
typedef u64 VkDeviceSize;
typedef struct VkInstance_* VkInstance;
typedef struct VkPhysicalDevice_* VkPhysicalDevice;
typedef struct VkDevice_* VkDevice;
typedef struct VkQueue_* VkQueue;
typedef struct VkCommandBuffer_* VkCommandBuffer;
typedef u64 VkHandle;  // Every non-dispatchable handle is 64-bit.
typedef void (*PFN_vkVoidFunction)(void);

#define VK_SUCCESS 0
#define VK_NOT_READY 1
#define VK_TIMEOUT 2
#define VK_INCOMPLETE 5
#define VK_SUBOPTIMAL_KHR 1000001003
#define VK_ERROR_EXTENSION_NOT_PRESENT (-7)
#define VK_ERROR_OUT_OF_DATE_KHR (-1000001004)
#define VK_MAKE_API_VERSION(v, a, b, c) (((u32)(v) << 29) | ((u32)(a) << 22) | ((u32)(b) << 12) | (u32)(c))
#define VK_VERSION_MAJOR(v) (((v) >> 22) & 0x7f)
#define VK_VERSION_MINOR(v) (((v) >> 12) & 0x3ff)

enum {
    ST_APPLICATION_INFO = 0, ST_INSTANCE_CREATE_INFO = 1, ST_DEVICE_QUEUE_CREATE_INFO = 2,
    ST_DEVICE_CREATE_INFO = 3, ST_SUBMIT_INFO = 4, ST_MEMORY_ALLOCATE_INFO = 5, ST_MAPPED_MEMORY_RANGE = 6,
    ST_FENCE_CREATE_INFO = 8, ST_SEMAPHORE_CREATE_INFO = 9, ST_BUFFER_CREATE_INFO = 12,
    ST_IMAGE_CREATE_INFO = 14, ST_IMAGE_VIEW_CREATE_INFO = 15, ST_SHADER_MODULE_CREATE_INFO = 16,
    ST_PIPELINE_SHADER_STAGE_CREATE_INFO = 18, ST_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19,
    ST_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20, ST_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22,
    ST_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23, ST_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24,
    ST_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26, ST_GRAPHICS_PIPELINE_CREATE_INFO = 28,
    ST_PIPELINE_LAYOUT_CREATE_INFO = 30, ST_FRAMEBUFFER_CREATE_INFO = 37, ST_RENDER_PASS_CREATE_INFO = 38,
    ST_COMMAND_POOL_CREATE_INFO = 39, ST_COMMAND_BUFFER_ALLOCATE_INFO = 40,
    ST_COMMAND_BUFFER_BEGIN_INFO = 42, ST_RENDER_PASS_BEGIN_INFO = 43, ST_IMAGE_MEMORY_BARRIER = 45,
    ST_MEMORY_BARRIER = 46,
    ST_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES = 53,
    ST_SWAPCHAIN_CREATE_INFO_KHR = 1000001000, ST_PRESENT_INFO_KHR = 1000001001,
    ST_WIN32_SURFACE_CREATE_INFO_KHR = 1000009000,
    ST_PHYSICAL_DEVICE_FEATURES_2 = 1000059000, ST_PHYSICAL_DEVICE_PROPERTIES_2 = 1000059001,
    ST_DEBUG_UTILS_OBJECT_NAME_INFO_EXT = 1000128000, ST_DEBUG_UTILS_LABEL_EXT = 1000128002,
    ST_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT = 1000128003,
    ST_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT = 1000128004,
    ST_PHYSICAL_DEVICE_DRIVER_PROPERTIES = 1000196000,
};

typedef struct { u32 sType; const void* pNext; } VkBaseInStructure;
typedef struct {
    u32 sType; const void* pNext; const char* pApplicationName; u32 applicationVersion;
    const char* pEngineName; u32 engineVersion; u32 apiVersion;
} VkApplicationInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; const VkApplicationInfo* pApplicationInfo;
    u32 enabledLayerCount; const char* const* ppEnabledLayerNames;
    u32 enabledExtensionCount; const char* const* ppEnabledExtensionNames;
} VkInstanceCreateInfo;
typedef void* (*PFN_vkAllocationFunction)(void*, u64, u64, u32);
typedef void* (*PFN_vkReallocationFunction)(void*, void*, u64, u64, u32);
typedef void (*PFN_vkFreeFunction)(void*, void*);
typedef void (*PFN_vkInternalAllocationNotification)(void*, u64, u32, u32);
typedef struct {
    void* pUserData; PFN_vkAllocationFunction pfnAllocation; PFN_vkReallocationFunction pfnReallocation;
    PFN_vkFreeFunction pfnFree; PFN_vkInternalAllocationNotification pfnInternalAllocation;
    PFN_vkInternalAllocationNotification pfnInternalFree;
} VkAllocationCallbacks;
typedef struct { char extensionName[256]; u32 specVersion; } VkExtensionProperties;
typedef struct {
    u32 apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[256]; u8 pipelineCacheUUID[16];
    u64 limits[63];  // VkPhysicalDeviceLimits, 504 bytes, 8-byte aligned.
    u32 sparseProperties[5];
} VkPhysicalDeviceProperties;
typedef struct { u32 sType; void* pNext; VkPhysicalDeviceProperties properties; } VkPhysicalDeviceProperties2;
typedef struct {
    u32 sType; void* pNext; u32 driverID; char driverName[256]; char driverInfo[256]; u8 conformanceVersion[4];
} VkPhysicalDeviceDriverProperties;
typedef struct { u32 sType; void* pNext; VkBool32 features[55]; } VkPhysicalDeviceFeatures2;
typedef struct { u32 sType; void* pNext; VkBool32 features[15]; } VkPhysicalDeviceVulkan13Features;
enum { FEATURE13_DYNAMIC_RENDERING = 12, FEATURE13_SYNCHRONIZATION2 = 9 };
typedef struct { u32 queueFlags, queueCount, timestampValidBits, granularity[3]; } VkQueueFamilyProperties;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 queueFamilyIndex; u32 queueCount;
    const float* pQueuePriorities;
} VkDeviceQueueCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos; u32 enabledLayerCount; const char* const* ppEnabledLayerNames;
    u32 enabledExtensionCount; const char* const* ppEnabledExtensionNames; const void* pEnabledFeatures;
} VkDeviceCreateInfo;
typedef struct { VkDeviceSize size, alignment; u32 memoryTypeBits; } VkMemoryRequirements;
typedef struct {
    u32 memoryTypeCount; struct { u32 propertyFlags, heapIndex; } memoryTypes[32];
    u32 memoryHeapCount; struct { VkDeviceSize size; u32 flags; } memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;
typedef struct { u32 sType; const void* pNext; VkDeviceSize allocationSize; u32 memoryTypeIndex; } VkMemoryAllocateInfo;
typedef struct { u32 sType; const void* pNext; VkHandle memory; VkDeviceSize offset, size; } VkMappedMemoryRange;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkDeviceSize size; VkFlags usage; u32 sharingMode;
    u32 queueFamilyIndexCount; const u32* pQueueFamilyIndices;
} VkBufferCreateInfo;
typedef struct { u32 width, height, depth; } VkExtent3D;
typedef struct { u32 width, height; } VkExtent2D;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 imageType; u32 format; VkExtent3D extent;
    u32 mipLevels, arrayLayers, samples, tiling; VkFlags usage; u32 sharingMode;
    u32 queueFamilyIndexCount; const u32* pQueueFamilyIndices; u32 initialLayout;
} VkImageCreateInfo;
typedef struct { VkFlags aspectMask; u32 baseMipLevel, levelCount, baseArrayLayer, layerCount; } VkImageSubresourceRange;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkHandle image; u32 viewType; u32 format;
    u32 components[4]; VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;
typedef struct { u32 sType; const void* pNext; VkFlags flags; u64 codeSize; const u32* pCode; } VkShaderModuleCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 stage; VkHandle module; const char* pName;
    const void* pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;
typedef struct { u32 binding, stride, inputRate; } VkVertexInputBindingDescription;
typedef struct { u32 location, binding, format, offset; } VkVertexInputAttributeDescription;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription* pVertexBindingDescriptions; u32 vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 topology; VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;
typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct { i32 x, y; VkExtent2D extent; } VkRect2D;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 viewportCount; const VkViewport* pViewports;
    u32 scissorCount; const VkRect2D* pScissors;
} VkPipelineViewportStateCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkBool32 depthClampEnable, rasterizerDiscardEnable;
    u32 polygonMode; VkFlags cullMode; u32 frontFace; VkBool32 depthBiasEnable;
    float depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor, lineWidth;
} VkPipelineRasterizationStateCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 rasterizationSamples; VkBool32 sampleShadingEnable;
    float minSampleShading; const u32* pSampleMask; VkBool32 alphaToCoverageEnable, alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;
typedef struct {
    VkBool32 blendEnable; u32 srcColorBlendFactor, dstColorBlendFactor, colorBlendOp;
    u32 srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp; VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkBool32 logicOpEnable; u32 logicOp; u32 attachmentCount;
    const VkPipelineColorBlendAttachmentState* pAttachments; float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 stageCount; const VkPipelineShaderStageCreateInfo* pStages;
    const VkPipelineVertexInputStateCreateInfo* pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo* pInputAssemblyState; const void* pTessellationState;
    const VkPipelineViewportStateCreateInfo* pViewportState;
    const VkPipelineRasterizationStateCreateInfo* pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo* pMultisampleState; const void* pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo* pColorBlendState; const void* pDynamicState;
    VkHandle layout, renderPass; u32 subpass; VkHandle basePipelineHandle; i32 basePipelineIndex;
} VkGraphicsPipelineCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 setLayoutCount; const VkHandle* pSetLayouts;
    u32 pushConstantRangeCount; const void* pPushConstantRanges;
} VkPipelineLayoutCreateInfo;
typedef struct {
    VkFlags flags; u32 format, samples, loadOp, storeOp, stencilLoadOp, stencilStoreOp, initialLayout, finalLayout;
} VkAttachmentDescription;
typedef struct { u32 attachment, layout; } VkAttachmentReference;
typedef struct {
    VkFlags flags; u32 pipelineBindPoint; u32 inputAttachmentCount; const VkAttachmentReference* pInputAttachments;
    u32 colorAttachmentCount; const VkAttachmentReference* pColorAttachments;
    const VkAttachmentReference* pResolveAttachments; const VkAttachmentReference* pDepthStencilAttachment;
    u32 preserveAttachmentCount; const u32* pPreserveAttachments;
} VkSubpassDescription;
typedef struct {
    u32 srcSubpass, dstSubpass; VkFlags srcStageMask, dstStageMask, srcAccessMask, dstAccessMask, dependencyFlags;
} VkSubpassDependency;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; u32 attachmentCount; const VkAttachmentDescription* pAttachments;
    u32 subpassCount; const VkSubpassDescription* pSubpasses; u32 dependencyCount;
    const VkSubpassDependency* pDependencies;
} VkRenderPassCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkHandle renderPass; u32 attachmentCount;
    const VkHandle* pAttachments; u32 width, height, layers;
} VkFramebufferCreateInfo;
typedef struct { u32 sType; const void* pNext; VkFlags flags; u32 queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct {
    u32 sType; const void* pNext; VkHandle commandPool; u32 level; u32 commandBufferCount;
} VkCommandBufferAllocateInfo;
typedef struct { u32 sType; const void* pNext; VkFlags flags; const void* pInheritanceInfo; } VkCommandBufferBeginInfo;
typedef union { float color[4]; u32 uint32[4]; } VkClearValue;
typedef struct {
    u32 sType; const void* pNext; VkHandle renderPass, framebuffer; VkRect2D renderArea;
    u32 clearValueCount; const VkClearValue* pClearValues;
} VkRenderPassBeginInfo;
typedef struct {
    VkDeviceSize bufferOffset; u32 bufferRowLength, bufferImageHeight;
    struct { VkFlags aspectMask; u32 mipLevel, baseArrayLayer, layerCount; } imageSubresource;
    i32 imageOffset[3]; VkExtent3D imageExtent;
} VkBufferImageCopy;
typedef struct { u32 sType; const void* pNext; VkFlags srcAccessMask, dstAccessMask; } VkMemoryBarrier;
typedef struct {
    u32 sType; const void* pNext; VkFlags srcAccessMask, dstAccessMask; u32 oldLayout, newLayout;
    u32 srcQueueFamilyIndex, dstQueueFamilyIndex; VkHandle image; VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;
typedef struct {
    u32 sType; const void* pNext; u32 waitSemaphoreCount; const VkHandle* pWaitSemaphores;
    const VkFlags* pWaitDstStageMask; u32 commandBufferCount; const VkCommandBuffer* pCommandBuffers;
    u32 signalSemaphoreCount; const VkHandle* pSignalSemaphores;
} VkSubmitInfo;
typedef struct { u32 sType; const void* pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct { u32 sType; const void* pNext; VkFlags flags; } VkSemaphoreCreateInfo;

typedef struct { u32 sType; const void* pNext; const char* pLabelName; float color[4]; } VkDebugUtilsLabelEXT;
typedef struct {
    u32 sType; const void* pNext; u32 objectType; u64 objectHandle; const char* pObjectName;
} VkDebugUtilsObjectNameInfoEXT;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; const char* pMessageIdName; i32 messageIdNumber;
    const char* pMessage; u32 queueLabelCount; const VkDebugUtilsLabelEXT* pQueueLabels;
    u32 cmdBufLabelCount; const VkDebugUtilsLabelEXT* pCmdBufLabels; u32 objectCount;
    const VkDebugUtilsObjectNameInfoEXT* pObjects;
} VkDebugUtilsMessengerCallbackDataEXT;
typedef VkBool32 (*PFN_vkDebugUtilsMessengerCallbackEXT)(u32, VkFlags, const VkDebugUtilsMessengerCallbackDataEXT*, void*);
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkFlags messageSeverity, messageType;
    PFN_vkDebugUtilsMessengerCallbackEXT pfnUserCallback; void* pUserData;
} VkDebugUtilsMessengerCreateInfoEXT;

typedef struct { u32 sType; const void* pNext; VkFlags flags; handle hinstance; handle hwnd; } VkWin32SurfaceCreateInfoKHR;
typedef struct {
    u32 minImageCount, maxImageCount; VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    u32 maxImageArrayLayers; VkFlags supportedTransforms, currentTransform, supportedCompositeAlpha, supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;
typedef struct { u32 format, colorSpace; } VkSurfaceFormatKHR;
typedef struct {
    u32 sType; const void* pNext; VkFlags flags; VkHandle surface; u32 minImageCount; u32 imageFormat;
    u32 imageColorSpace; VkExtent2D imageExtent; u32 imageArrayLayers; VkFlags imageUsage; u32 imageSharingMode;
    u32 queueFamilyIndexCount; const u32* pQueueFamilyIndices; VkFlags preTransform, compositeAlpha;
    u32 presentMode; VkBool32 clipped; VkHandle oldSwapchain;
} VkSwapchainCreateInfoKHR;
typedef struct {
    u32 sType; const void* pNext; u32 waitSemaphoreCount; const VkHandle* pWaitSemaphores; u32 swapchainCount;
    const VkHandle* pSwapchains; const u32* pImageIndices; i32* pResults;
} VkPresentInfoKHR;

#define VK_LAYOUT(type, size) _Static_assert(sizeof(type) == size, #type " Win64 layout")
VK_LAYOUT(VkApplicationInfo, 48); VK_LAYOUT(VkInstanceCreateInfo, 64); VK_LAYOUT(VkAllocationCallbacks, 48);
VK_LAYOUT(VkExtensionProperties, 260); VK_LAYOUT(VkPhysicalDeviceProperties, 824);
VK_LAYOUT(VkPhysicalDeviceProperties2, 840); VK_LAYOUT(VkPhysicalDeviceDriverProperties, 536);
VK_LAYOUT(VkPhysicalDeviceFeatures2, 240); VK_LAYOUT(VkPhysicalDeviceVulkan13Features, 80);
VK_LAYOUT(VkQueueFamilyProperties, 24); VK_LAYOUT(VkDeviceQueueCreateInfo, 40);
VK_LAYOUT(VkDeviceCreateInfo, 72); VK_LAYOUT(VkMemoryRequirements, 24);
VK_LAYOUT(VkPhysicalDeviceMemoryProperties, 520); VK_LAYOUT(VkMemoryAllocateInfo, 32);
VK_LAYOUT(VkMappedMemoryRange, 40); VK_LAYOUT(VkBufferCreateInfo, 56); VK_LAYOUT(VkImageCreateInfo, 88);
VK_LAYOUT(VkImageViewCreateInfo, 80); VK_LAYOUT(VkShaderModuleCreateInfo, 40);
VK_LAYOUT(VkPipelineShaderStageCreateInfo, 48); VK_LAYOUT(VkPipelineVertexInputStateCreateInfo, 48);
VK_LAYOUT(VkPipelineInputAssemblyStateCreateInfo, 32); VK_LAYOUT(VkPipelineViewportStateCreateInfo, 48);
VK_LAYOUT(VkPipelineRasterizationStateCreateInfo, 64); VK_LAYOUT(VkPipelineMultisampleStateCreateInfo, 48);
VK_LAYOUT(VkPipelineColorBlendAttachmentState, 32); VK_LAYOUT(VkPipelineColorBlendStateCreateInfo, 56);
VK_LAYOUT(VkGraphicsPipelineCreateInfo, 144); VK_LAYOUT(VkPipelineLayoutCreateInfo, 48);
VK_LAYOUT(VkAttachmentDescription, 36); VK_LAYOUT(VkSubpassDescription, 72); VK_LAYOUT(VkSubpassDependency, 28);
VK_LAYOUT(VkRenderPassCreateInfo, 64); VK_LAYOUT(VkFramebufferCreateInfo, 64);
VK_LAYOUT(VkCommandPoolCreateInfo, 24); VK_LAYOUT(VkCommandBufferAllocateInfo, 32);
VK_LAYOUT(VkCommandBufferBeginInfo, 32); VK_LAYOUT(VkRenderPassBeginInfo, 64); VK_LAYOUT(VkBufferImageCopy, 56);
VK_LAYOUT(VkMemoryBarrier, 24); VK_LAYOUT(VkImageMemoryBarrier, 72); VK_LAYOUT(VkSubmitInfo, 72);
VK_LAYOUT(VkDebugUtilsLabelEXT, 40); VK_LAYOUT(VkDebugUtilsObjectNameInfoEXT, 40);
VK_LAYOUT(VkDebugUtilsMessengerCallbackDataEXT, 96); VK_LAYOUT(VkDebugUtilsMessengerCreateInfoEXT, 48);
VK_LAYOUT(VkWin32SurfaceCreateInfoKHR, 40); VK_LAYOUT(VkSurfaceCapabilitiesKHR, 52);
VK_LAYOUT(VkSwapchainCreateInfoKHR, 104); VK_LAYOUT(VkPresentInfoKHR, 64);

// Entry points resolved through vkGetInstanceProcAddr / vkGetDeviceProcAddr.
#define VK_INSTANCE_FUNCTIONS(X) \
    X(void, vkDestroyInstance, (VkInstance, const VkAllocationCallbacks*)) \
    X(i32, vkEnumeratePhysicalDevices, (VkInstance, u32*, VkPhysicalDevice*)) \
    X(void, vkGetPhysicalDeviceProperties2, (VkPhysicalDevice, VkPhysicalDeviceProperties2*)) \
    X(void, vkGetPhysicalDeviceFeatures2, (VkPhysicalDevice, VkPhysicalDeviceFeatures2*)) \
    X(void, vkGetPhysicalDeviceQueueFamilyProperties, (VkPhysicalDevice, u32*, VkQueueFamilyProperties*)) \
    X(void, vkGetPhysicalDeviceMemoryProperties, (VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*)) \
    X(i32, vkEnumerateDeviceExtensionProperties, (VkPhysicalDevice, const char*, u32*, VkExtensionProperties*)) \
    X(i32, vkCreateDevice, (VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice*)) \
    X(PFN_vkVoidFunction, vkGetDeviceProcAddr, (VkDevice, const char*)) \
    X(i32, vkCreateDebugUtilsMessengerEXT, (VkInstance, const VkDebugUtilsMessengerCreateInfoEXT*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyDebugUtilsMessengerEXT, (VkInstance, VkHandle, const VkAllocationCallbacks*)) \
    X(void, vkSubmitDebugUtilsMessageEXT, (VkInstance, u32, VkFlags, const VkDebugUtilsMessengerCallbackDataEXT*)) \
    X(i32, vkCreateWin32SurfaceKHR, (VkInstance, const VkWin32SurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroySurfaceKHR, (VkInstance, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkGetPhysicalDeviceSurfaceSupportKHR, (VkPhysicalDevice, u32, VkHandle, VkBool32*)) \
    X(i32, vkGetPhysicalDeviceSurfaceCapabilitiesKHR, (VkPhysicalDevice, VkHandle, VkSurfaceCapabilitiesKHR*)) \
    X(i32, vkGetPhysicalDeviceSurfaceFormatsKHR, (VkPhysicalDevice, VkHandle, u32*, VkSurfaceFormatKHR*)) \
    X(i32, vkGetPhysicalDeviceSurfacePresentModesKHR, (VkPhysicalDevice, VkHandle, u32*, u32*)) \
    X(VkBool32, vkGetPhysicalDeviceWin32PresentationSupportKHR, (VkPhysicalDevice, u32))

#define VK_DEVICE_FUNCTIONS(X) \
    X(void, vkDestroyDevice, (VkDevice, const VkAllocationCallbacks*)) \
    X(void, vkGetDeviceQueue, (VkDevice, u32, u32, VkQueue*)) \
    X(i32, vkDeviceWaitIdle, (VkDevice)) \
    X(i32, vkAllocateMemory, (VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkFreeMemory, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkMapMemory, (VkDevice, VkHandle, VkDeviceSize, VkDeviceSize, VkFlags, void**)) \
    X(void, vkUnmapMemory, (VkDevice, VkHandle)) \
    X(i32, vkFlushMappedMemoryRanges, (VkDevice, u32, const VkMappedMemoryRange*)) \
    X(i32, vkInvalidateMappedMemoryRanges, (VkDevice, u32, const VkMappedMemoryRange*)) \
    X(i32, vkCreateBuffer, (VkDevice, const VkBufferCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyBuffer, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(void, vkGetBufferMemoryRequirements, (VkDevice, VkHandle, VkMemoryRequirements*)) \
    X(i32, vkBindBufferMemory, (VkDevice, VkHandle, VkHandle, VkDeviceSize)) \
    X(i32, vkCreateImage, (VkDevice, const VkImageCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyImage, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(void, vkGetImageMemoryRequirements, (VkDevice, VkHandle, VkMemoryRequirements*)) \
    X(i32, vkBindImageMemory, (VkDevice, VkHandle, VkHandle, VkDeviceSize)) \
    X(i32, vkCreateImageView, (VkDevice, const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyImageView, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateShaderModule, (VkDevice, const VkShaderModuleCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyShaderModule, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreatePipelineLayout, (VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyPipelineLayout, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateRenderPass, (VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyRenderPass, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateGraphicsPipelines, (VkDevice, VkHandle, u32, const VkGraphicsPipelineCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyPipeline, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateFramebuffer, (VkDevice, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyFramebuffer, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateCommandPool, (VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyCommandPool, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkAllocateCommandBuffers, (VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*)) \
    X(i32, vkResetCommandBuffer, (VkCommandBuffer, VkFlags)) \
    X(i32, vkBeginCommandBuffer, (VkCommandBuffer, const VkCommandBufferBeginInfo*)) \
    X(i32, vkEndCommandBuffer, (VkCommandBuffer)) \
    X(void, vkCmdBeginRenderPass, (VkCommandBuffer, const VkRenderPassBeginInfo*, u32)) \
    X(void, vkCmdEndRenderPass, (VkCommandBuffer)) \
    X(void, vkCmdBindPipeline, (VkCommandBuffer, u32, VkHandle)) \
    X(void, vkCmdBindVertexBuffers, (VkCommandBuffer, u32, u32, const VkHandle*, const VkDeviceSize*)) \
    X(void, vkCmdDraw, (VkCommandBuffer, u32, u32, u32, u32)) \
    X(void, vkCmdSetViewport, (VkCommandBuffer, u32, u32, const VkViewport*)) \
    X(void, vkCmdSetScissor, (VkCommandBuffer, u32, u32, const VkRect2D*)) \
    X(void, vkCmdCopyImageToBuffer, (VkCommandBuffer, VkHandle, u32, VkHandle, u32, const VkBufferImageCopy*)) \
    X(void, vkCmdPipelineBarrier, (VkCommandBuffer, VkFlags, VkFlags, VkFlags, u32, const VkMemoryBarrier*, u32, const void*, u32, const VkImageMemoryBarrier*)) \
    X(void, vkCmdClearColorImage, (VkCommandBuffer, VkHandle, u32, const VkClearValue*, u32, const VkImageSubresourceRange*)) \
    X(void, vkCmdBeginDebugUtilsLabelEXT, (VkCommandBuffer, const VkDebugUtilsLabelEXT*)) \
    X(void, vkCmdEndDebugUtilsLabelEXT, (VkCommandBuffer)) \
    X(i32, vkQueueSubmit, (VkQueue, u32, const VkSubmitInfo*, VkHandle)) \
    X(i32, vkQueueWaitIdle, (VkQueue)) \
    X(i32, vkCreateFence, (VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroyFence, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkWaitForFences, (VkDevice, u32, const VkHandle*, VkBool32, u64)) \
    X(i32, vkResetFences, (VkDevice, u32, const VkHandle*)) \
    X(i32, vkCreateSemaphore, (VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroySemaphore, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkCreateSwapchainKHR, (VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkHandle*)) \
    X(void, vkDestroySwapchainKHR, (VkDevice, VkHandle, const VkAllocationCallbacks*)) \
    X(i32, vkGetSwapchainImagesKHR, (VkDevice, VkHandle, u32*, VkHandle*)) \
    X(i32, vkAcquireNextImageKHR, (VkDevice, VkHandle, u64, VkHandle, VkHandle, u32*)) \
    X(i32, vkQueuePresentKHR, (VkQueue, const VkPresentInfoKHR*))

#define VK_DECLARE(ret, name, args) typedef ret (*PFN_##name) args; static PFN_##name name;
VK_INSTANCE_FUNCTIONS(VK_DECLARE)
VK_DEVICE_FUNCTIONS(VK_DECLARE)

// The loader exports of vulkan-1.dll that the fixtures import statically.
IMPORT PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance, const char*);
IMPORT i32 vkEnumerateInstanceVersion(u32*);
IMPORT i32 vkEnumerateInstanceExtensionProperties(const char*, u32*, VkExtensionProperties*);
IMPORT i32 vkEnumerateInstanceLayerProperties(u32*, void*);
IMPORT i32 vkCreateInstance(const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance*);

static __attribute__((unused)) int vk_same(const char* a, const char* b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static int vk_load_instance(VkInstance instance) {
    int ok = 1;
#define VK_LOAD(ret, name, args) ok &= (name = (PFN_##name)vkGetInstanceProcAddr(instance, #name)) != 0;
    VK_INSTANCE_FUNCTIONS(VK_LOAD)
#undef VK_LOAD
    return ok;
}

static int vk_load_device(VkDevice device) {
    int ok = 1;
#define VK_LOAD(ret, name, args) ok &= (name = (PFN_##name)vkGetDeviceProcAddr(device, #name)) != 0;
    VK_DEVICE_FUNCTIONS(VK_LOAD)
#undef VK_LOAD
    return ok;
}

static __attribute__((unused)) int vk_has_extension(const VkExtensionProperties* list, u32 count, const char* name) {
    for (u32 i = 0; i < count; ++i)
        if (vk_same(list[i].extensionName, name)) return 1;
    return 0;
}
