#include "backends/nvof/nvof_vulkan.hpp"

#include <d3d11_4.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "backends/nvof/nvof_synthesizer.hpp"
#include "common/jsonl_logger.hpp"
#include "core/telemetry_hud.hpp"

namespace fm::nvof_vk {
namespace {

using Microsoft::WRL::ComPtr;

using VkResult = std::int32_t;
using VkBool32 = std::uint32_t;
using VkFlags  = std::uint32_t;
using VkDeviceSize = std::uint64_t;
using VkNonDisp = std::uint64_t;
using PfnVkVoid = void (*)();

constexpr VkResult kVkSuccess = 0;
constexpr VkResult kVkSuboptimalKhr = 1000001003;
constexpr VkResult kVkErrorOutOfDateKhr = -1000001004;

// Minimal Khronos Vulkan x64 ABI structures (zero external Vulkan SDK dependency)
struct VkApplicationInfo {
    std::uint32_t sType;
    const void* pNext;
    const char* pApplicationName;
    std::uint32_t applicationVersion;
    const char* pEngineName;
    std::uint32_t engineVersion;
    std::uint32_t apiVersion;
};

struct VkInstanceCreateInfo {
    std::uint32_t sType;
    const void* pNext;
    VkFlags flags;
    const VkApplicationInfo* pApplicationInfo;
    std::uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    std::uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
};

struct VkDeviceQueueCreateInfo {
    std::uint32_t sType;
    const void* pNext;
    VkFlags flags;
    std::uint32_t queueFamilyIndex;
    std::uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfo {
    std::uint32_t sType;
    const void* pNext;
    VkFlags flags;
    std::uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo* pQueueCreateInfos;
    std::uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    std::uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

struct VkExtent2D {
    std::uint32_t width;
    std::uint32_t height;
};

struct VkSurfaceCapabilitiesKHR {
    std::uint32_t minImageCount;
    std::uint32_t maxImageCount;
    VkExtent2D currentExtent;
    VkExtent2D minImageExtent;
    VkExtent2D maxImageExtent;
    std::uint32_t maxImageArrayLayers;
    VkFlags supportedTransforms;
    VkFlags currentTransform;
    VkFlags supportedCompositeAlpha;
    VkFlags supportedUsageFlags;
};

struct VkSwapchainCreateInfoKHR {
    std::uint32_t sType;
    const void* pNext;
    VkFlags flags;
    VkNonDisp surface;
    std::uint32_t minImageCount;
    std::uint32_t imageFormat;
    std::uint32_t imageColorSpace;
    VkExtent2D imageExtent;
    std::uint32_t imageArrayLayers;
    VkFlags imageUsage;
    std::uint32_t imageSharingMode;
    std::uint32_t queueFamilyIndexCount;
    const std::uint32_t* pQueueFamilyIndices;
    std::uint32_t preTransform;
    std::uint32_t compositeAlpha;
    std::uint32_t presentMode;
    VkBool32 clipped;
    VkNonDisp oldSwapchain;
};

struct VkPresentInfoKHR {
    std::uint32_t sType;
    const void* pNext;
    std::uint32_t waitSemaphoreCount;
    const VkNonDisp* pWaitSemaphores;
    std::uint32_t swapchainCount;
    const VkNonDisp* pSwapchains;
    const std::uint32_t* pImageIndices;
    VkResult* pResults;
};

struct VkAcquireNextImageInfoKHR {
    std::uint32_t sType;
    const void* pNext;
    VkNonDisp swapchain;
    std::uint64_t timeout;
    VkNonDisp semaphore;
    VkNonDisp fence;
    std::uint32_t deviceMask;
};

struct VkPhysicalDeviceIDProperties {
    std::uint32_t sType; // 1000071004
    void* pNext;
    std::uint8_t deviceUUID[16];
    std::uint8_t driverUUID[16];
    std::uint8_t deviceLUID[8];
    std::uint32_t deviceNodeMask;
    VkBool32 deviceLUIDValid;
};

struct VkPhysicalDeviceProperties2 {
    std::uint32_t sType; // 1000059001
    void* pNext;
    std::uint8_t properties_blob[824]; // VkPhysicalDeviceProperties
};

struct VkImageCreateInfo {
    std::uint32_t sType; // 14
    const void* pNext;
    VkFlags flags;
    std::uint32_t imageType; // 1 = 2D
    std::uint32_t format;
    std::uint32_t width, height, depth;
    std::uint32_t mipLevels;
    std::uint32_t arrayLayers;
    std::uint32_t samples; // 1
    std::uint32_t tiling;  // 0 = OPTIMAL
    VkFlags usage;
    std::uint32_t sharingMode;
    std::uint32_t queueFamilyIndexCount;
    const std::uint32_t* pQueueFamilyIndices;
    std::uint32_t initialLayout;
};

struct VkExternalMemoryImageCreateInfo {
    std::uint32_t sType; // 1000072001
    const void* pNext;
    VkFlags handleTypes; // 0x8 = D3D11_TEXTURE_BIT
};

struct VkMemoryRequirements {
    VkDeviceSize size;
    VkDeviceSize alignment;
    std::uint32_t memoryTypeBits;
};

struct VkMemoryType { VkFlags propertyFlags; std::uint32_t heapIndex; };
struct VkMemoryHeap { VkDeviceSize size; VkFlags flags; };
struct VkPhysicalDeviceMemoryProperties {
    std::uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    std::uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkMemoryDedicatedAllocateInfo {
    std::uint32_t sType; // 1000127002
    const void* pNext;
    VkNonDisp image;
    VkNonDisp buffer;
};

struct VkImportMemoryWin32HandleInfoKHR {
    std::uint32_t sType; // 1000073000
    const void* pNext;
    VkFlags handleType; // 0x8 = D3D11_TEXTURE_BIT
    HANDLE handle;
    const wchar_t* name;
};

struct VkMemoryAllocateInfo {
    std::uint32_t sType; // 5
    const void* pNext;
    VkDeviceSize allocationSize;
    std::uint32_t memoryTypeIndex;
};

struct VkSemaphoreTypeCreateInfo {
    std::uint32_t sType; // 1000207002
    const void* pNext;
    std::uint32_t semaphoreType; // 1 = TIMELINE
    std::uint64_t initialValue;
};

struct VkSemaphoreCreateInfo {
    std::uint32_t sType; // 9
    const void* pNext;
    VkFlags flags;
};

struct VkImportSemaphoreWin32HandleInfoKHR {
    std::uint32_t sType; // 1000074000
    const void* pNext;
    VkNonDisp semaphore;
    VkFlags flags;
    VkFlags handleType; // 0x8 = D3D12_FENCE_BIT
    HANDLE handle;
    const wchar_t* name;
};

struct VkCommandPoolCreateInfo {
    std::uint32_t sType; // 39
    const void* pNext;
    VkFlags flags; // 2 = RESET_COMMAND_BUFFER_BIT
    std::uint32_t queueFamilyIndex;
};

struct VkCommandBufferAllocateInfo {
    std::uint32_t sType; // 40
    const void* pNext;
    VkNonDisp commandPool;
    std::uint32_t level; // 0 = PRIMARY
    std::uint32_t commandBufferCount;
};

struct VkCommandBufferBeginInfo {
    std::uint32_t sType; // 42
    const void* pNext;
    VkFlags flags; // 1 = ONE_TIME_SUBMIT_BIT
    const void* pInheritanceInfo;
};

struct VkImageSubresourceRange {
    VkFlags aspectMask;
    std::uint32_t baseMipLevel;
    std::uint32_t levelCount;
    std::uint32_t baseArrayLayer;
    std::uint32_t layerCount;
};

struct VkImageMemoryBarrier {
    std::uint32_t sType; // 45
    const void* pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    std::uint32_t oldLayout;
    std::uint32_t newLayout;
    std::uint32_t srcQueueFamilyIndex;
    std::uint32_t dstQueueFamilyIndex;
    VkNonDisp image;
    VkImageSubresourceRange subresourceRange;
};

struct VkImageSubresourceLayers {
    VkFlags aspectMask;
    std::uint32_t mipLevel;
    std::uint32_t baseArrayLayer;
    std::uint32_t layerCount;
};

struct VkOffset3D { std::int32_t x, y, z; };
struct VkExtent3D { std::uint32_t width, height, depth; };
struct VkImageCopy {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
};

struct VkTimelineSemaphoreSubmitInfo {
    std::uint32_t sType; // 1000207003
    const void* pNext;
    std::uint32_t waitSemaphoreValueCount;
    const std::uint64_t* pWaitSemaphoreValues;
    std::uint32_t signalSemaphoreValueCount;
    const std::uint64_t* pSignalSemaphoreValues;
};

struct VkSubmitInfo {
    std::uint32_t sType; // 4
    const void* pNext;
    std::uint32_t waitSemaphoreCount;
    const VkNonDisp* pWaitSemaphores;
    const VkFlags* pWaitDstStageMask;
    std::uint32_t commandBufferCount;
    const void* const* pCommandBuffers;
    std::uint32_t signalSemaphoreCount;
    const VkNonDisp* pSignalSemaphores;
};

// Vulkan API function pointers
using VkGetInstanceProcAddrFn = PfnVkVoid (WINAPI*)(void*, const char*);
using VkGetDeviceProcAddrFn   = PfnVkVoid (WINAPI*)(void*, const char*);
using VkCreateInstanceFn      = VkResult (WINAPI*)(const VkInstanceCreateInfo*, const void*, void**);
using VkDestroyInstanceFn     = void (WINAPI*)(void*, const void*);
using VkCreateDeviceFn        = VkResult (WINAPI*)(void*, const VkDeviceCreateInfo*, const void*, void**);
using VkDestroyDeviceFn       = void (WINAPI*)(void*, const void*);
using VkGetPhysSurfCapsFn     = VkResult (WINAPI*)(void*, VkNonDisp, VkSurfaceCapabilitiesKHR*);
using VkGetPhysProps2Fn       = void (WINAPI*)(void*, VkPhysicalDeviceProperties2*);
using VkGetPhysMemPropsFn     = void (WINAPI*)(void*, VkPhysicalDeviceMemoryProperties*);
using VkCreateSwapchainFn     = VkResult (WINAPI*)(void*, const VkSwapchainCreateInfoKHR*, const void*, VkNonDisp*);
using VkDestroySwapchainFn    = void (WINAPI*)(void*, VkNonDisp, const void*);
using VkGetSwapchainImagesFn  = VkResult (WINAPI*)(void*, VkNonDisp, std::uint32_t*, VkNonDisp*);
using VkAcquireNextImageFn    = VkResult (WINAPI*)(void*, VkNonDisp, std::uint64_t, VkNonDisp, VkNonDisp, std::uint32_t*);
using VkAcquireNextImage2Fn   = VkResult (WINAPI*)(void*, const VkAcquireNextImageInfoKHR*, std::uint32_t*);
using VkQueuePresentFn        = VkResult (WINAPI*)(void*, const VkPresentInfoKHR*);
using VkCreateImageFn         = VkResult (WINAPI*)(void*, const VkImageCreateInfo*, const void*, VkNonDisp*);
using VkDestroyImageFn        = void (WINAPI*)(void*, VkNonDisp, const void*);
using VkGetImageMemReqFn      = void (WINAPI*)(void*, VkNonDisp, VkMemoryRequirements*);
using VkAllocateMemoryFn      = VkResult (WINAPI*)(void*, const VkMemoryAllocateInfo*, const void*, VkNonDisp*);
using VkFreeMemoryFn          = void (WINAPI*)(void*, VkNonDisp, const void*);
using VkBindImageMemoryFn     = VkResult (WINAPI*)(void*, VkNonDisp, VkNonDisp, VkDeviceSize);
using VkCreateSemaphoreFn     = VkResult (WINAPI*)(void*, const VkSemaphoreCreateInfo*, const void*, VkNonDisp*);
using VkDestroySemaphoreFn    = void (WINAPI*)(void*, VkNonDisp, const void*);
using VkImportSemW32Fn        = VkResult (WINAPI*)(void*, const VkImportSemaphoreWin32HandleInfoKHR*);
using VkCreateCommandPoolFn   = VkResult (WINAPI*)(void*, const VkCommandPoolCreateInfo*, const void*, VkNonDisp*);
using VkDestroyCommandPoolFn  = void (WINAPI*)(void*, VkNonDisp, const void*);
using VkAllocateCmdBufsFn     = VkResult (WINAPI*)(void*, const VkCommandBufferAllocateInfo*, void**);
using VkBeginCmdBufFn         = VkResult (WINAPI*)(void*, const VkCommandBufferBeginInfo*);
using VkEndCmdBufFn           = VkResult (WINAPI*)(void*);
using VkCmdPipelineBarrierFn  = void (WINAPI*)(void*, VkFlags, VkFlags, VkFlags, std::uint32_t, const void*, std::uint32_t, const void*, std::uint32_t, const VkImageMemoryBarrier*);
using VkCmdCopyImageFn        = void (WINAPI*)(void*, VkNonDisp, std::uint32_t, VkNonDisp, std::uint32_t, std::uint32_t, const VkImageCopy*);
using VkQueueSubmitFn         = VkResult (WINAPI*)(void*, std::uint32_t, const VkSubmitInfo*, VkNonDisp);
using VkQueueWaitIdleFn       = VkResult (WINAPI*)(void*);
using VkDeviceWaitIdleFn      = VkResult (WINAPI*)(void*);
using VkGetDeviceQueueFn      = void (WINAPI*)(void*, std::uint32_t, std::uint32_t, void**);

using CreateDXGIFactory1Fn = HRESULT (WINAPI*)(REFIID, void**);
using D3D11CreateDeviceFn  = HRESULT (WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                               const D3D_FEATURE_LEVEL*, UINT, UINT,
                                               ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

struct InstanceRecord {
    void* inst = nullptr;
    VkDestroyInstanceFn destroy_fn = nullptr;
    VkGetDeviceProcAddrFn gdpa_fn = nullptr;
    VkCreateDeviceFn create_device_fn = nullptr;
    VkGetPhysSurfCapsFn get_surf_caps_fn = nullptr;
    VkGetPhysProps2Fn get_props2_fn = nullptr;
    VkGetPhysMemPropsFn get_mem_props_fn = nullptr;
};

struct DeviceRecord {
    void* dev = nullptr;
    void* phys = nullptr;
    void* inst = nullptr;
    std::uint32_t gfx_qfi = 0;
    LUID adapter_luid{};
    bool has_luid = false;

    VkDestroyDeviceFn destroy_fn = nullptr;
    VkGetDeviceQueueFn get_queue_fn = nullptr;
    VkCreateSwapchainFn create_sc_fn = nullptr;
    VkDestroySwapchainFn destroy_sc_fn = nullptr;
    VkGetSwapchainImagesFn get_sc_images_fn = nullptr;
    VkAcquireNextImageFn acq_img_fn = nullptr;
    VkAcquireNextImage2Fn acq_img2_fn = nullptr;
    VkQueuePresentFn queue_present_fn = nullptr;

    VkCreateImageFn create_img_fn = nullptr;
    VkDestroyImageFn destroy_img_fn = nullptr;
    VkGetImageMemReqFn get_img_req_fn = nullptr;
    VkAllocateMemoryFn alloc_mem_fn = nullptr;
    VkFreeMemoryFn free_mem_fn = nullptr;
    VkBindImageMemoryFn bind_img_mem_fn = nullptr;
    VkCreateSemaphoreFn create_sem_fn = nullptr;
    VkDestroySemaphoreFn destroy_sem_fn = nullptr;
    VkImportSemW32Fn import_sem_fn = nullptr;
    VkCreateCommandPoolFn create_pool_fn = nullptr;
    VkDestroyCommandPoolFn destroy_pool_fn = nullptr;
    VkAllocateCmdBufsFn alloc_cb_fn = nullptr;
    VkBeginCmdBufFn begin_cb_fn = nullptr;
    VkEndCmdBufFn end_cb_fn = nullptr;
    VkCmdPipelineBarrierFn cmd_barrier_fn = nullptr;
    VkCmdCopyImageFn cmd_copy_img_fn = nullptr;
    VkQueueSubmitFn queue_submit_fn = nullptr;
    VkQueueWaitIdleFn queue_wait_fn = nullptr;
    VkDeviceWaitIdleFn dev_wait_fn = nullptr;
};

struct SwapchainRecord {
    std::mutex mu;
    VkNonDisp sc = 0;
    DeviceRecord* dev = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t vk_format = 0;
    DXGI_FORMAT dxgi_format = DXGI_FORMAT_UNKNOWN;
    std::vector<VkNonDisp> images;

    // D3D11 + NVOF interop state
    ComPtr<ID3D11Device> d11;
    ComPtr<ID3D11Device5> d11_5;
    ComPtr<ID3D11DeviceContext> ctx11;
    ComPtr<ID3D11DeviceContext4> ctx11_4;
    ComPtr<ID3D11Texture2D> shared_in11;
    ComPtr<ID3D11Texture2D> shared_out11;
    ComPtr<ID3D11RenderTargetView> shared_out11_rtv;
    ComPtr<ID3D11Fence> shared_fence11;
    std::uint64_t fence_val = 0;

    VkNonDisp vk_in_img = 0;
    VkNonDisp vk_in_mem = 0;
    VkNonDisp vk_out_img = 0;
    VkNonDisp vk_out_mem = 0;
    VkNonDisp vk_timeline_sem = 0;

    VkNonDisp cmd_pool = 0;
    void* cmd_bufs[3]{};
    VkNonDisp sem_mid_ready = 0;
    VkNonDisp sem_acq = 0;
    VkNonDisp sem_real_ready = 0;

    fm::nvof::NvofSynthesizer synth;
    bool interop_ready = false;
    bool failed = false;
    bool announced = false;

    ~SwapchainRecord() { cleanup(); }

    void cleanup() noexcept;
    bool init_interop() noexcept;
};

struct VkNvofState {
    fm::config::Config cfg;
    bool timing_enabled = false;
    LARGE_INTEGER qpc_freq{};
    std::atomic_bool hooked{false};
    std::atomic_bool active{false};
    std::atomic_uint64_t generated_frames{0};

    VkGetInstanceProcAddrFn orig_gipa = nullptr;
    VkGetDeviceProcAddrFn   orig_gdpa = nullptr;
    VkCreateInstanceFn      orig_ci   = nullptr;
    VkCreateDeviceFn        orig_cd   = nullptr;
    VkQueuePresentFn        orig_qp   = nullptr;

    std::mutex mu;
    std::unordered_map<void*, std::unique_ptr<InstanceRecord>> instances;
    std::unordered_map<void*, std::unique_ptr<DeviceRecord>> devices;
    std::unordered_map<VkNonDisp, std::unique_ptr<SwapchainRecord>> swapchains;
    std::unordered_map<void*, DeviceRecord*> queue_to_dev;
};

VkNvofState& vk_state() {
    static VkNvofState* s = new VkNvofState();
    return *s;
}
#define g_vk (vk_state())

DXGI_FORMAT vk_to_dxgi_linear(std::uint32_t vk_fmt) noexcept {
    switch (vk_fmt) {
    case 44: // VK_FORMAT_B8G8R8A8_UNORM
    case 50: // VK_FORMAT_B8G8R8A8_SRGB
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 37: // VK_FORMAT_R8G8B8A8_UNORM
    case 43: // VK_FORMAT_R8G8B8A8_SRGB
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 64: // VK_FORMAT_A2B10G10R10_UNORM_PACK32
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

void SwapchainRecord::cleanup() noexcept {
    if (dev && dev->dev_wait_fn) dev->dev_wait_fn(dev->dev);
    synth.reset();
    if (dev && dev->dev) {
        if (sem_mid_ready && dev->destroy_sem_fn) dev->destroy_sem_fn(dev->dev, sem_mid_ready, nullptr);
        if (sem_acq && dev->destroy_sem_fn) dev->destroy_sem_fn(dev->dev, sem_acq, nullptr);
        if (sem_real_ready && dev->destroy_sem_fn) dev->destroy_sem_fn(dev->dev, sem_real_ready, nullptr);
        if (vk_timeline_sem && dev->destroy_sem_fn) dev->destroy_sem_fn(dev->dev, vk_timeline_sem, nullptr);
        if (vk_in_img && dev->destroy_img_fn) dev->destroy_img_fn(dev->dev, vk_in_img, nullptr);
        if (vk_out_img && dev->destroy_img_fn) dev->destroy_img_fn(dev->dev, vk_out_img, nullptr);
        if (vk_in_mem && dev->free_mem_fn) dev->free_mem_fn(dev->dev, vk_in_mem, nullptr);
        if (vk_out_mem && dev->free_mem_fn) dev->free_mem_fn(dev->dev, vk_out_mem, nullptr);
        if (cmd_pool && dev->destroy_pool_fn) dev->destroy_pool_fn(dev->dev, cmd_pool, nullptr);
    }
    sem_mid_ready = sem_acq = sem_real_ready = vk_timeline_sem = 0;
    vk_in_img = vk_out_img = vk_in_mem = vk_out_mem = cmd_pool = 0;
    cmd_bufs[0] = cmd_bufs[1] = cmd_bufs[2] = nullptr;

    shared_fence11.Reset();
    shared_out11_rtv.Reset();
    shared_out11.Reset();
    shared_in11.Reset();
    ctx11_4.Reset();
    ctx11.Reset();
    d11_5.Reset();
    d11.Reset();
    interop_ready = false;
}

bool create_shared_pair(ID3D11Device* d11, DeviceRecord* dv, UINT w, UINT h, DXGI_FORMAT dfmt,
                        std::uint32_t vfmt, ComPtr<ID3D11Texture2D>& out_d11,
                        VkNonDisp& out_vk_img, VkNonDisp& out_vk_mem,
                        const VkPhysicalDeviceMemoryProperties& pmp) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = dfmt;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    if (FAILED(d11->CreateTexture2D(&td, nullptr, &out_d11))) return false;

    ComPtr<IDXGIResource1> r1;
    HANDLE h_tex = nullptr;
    if (FAILED(out_d11.As(&r1)) || FAILED(r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_tex)) || !h_tex) {
        return false;
    }

    VkExternalMemoryImageCreateInfo emi{ 1000072001u, nullptr, 0x8u /*VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT*/ };
    VkImageCreateInfo ici{ 14u, &emi, 0u, 1u, vfmt, w, h, 1u, 1u, 1u, 1u, 0u, 0x3u /*TRANSFER_SRC | TRANSFER_DST*/, 0u, 0u, nullptr, 0u };
    const VkResult rc_img = dv->create_img_fn(dv->dev, &ici, nullptr, &out_vk_img);
    if (rc_img != kVkSuccess || !out_vk_img) {
        CloseHandle(h_tex);
        return false;
    }

    VkMemoryRequirements mr{};
    dv->get_img_req_fn(dv->dev, out_vk_img, &mr);
    std::uint32_t mem_type = UINT32_MAX;
    for (std::uint32_t i = 0; i < pmp.memoryTypeCount; ++i) {
        if ((mr.memoryTypeBits & (1u << i)) && (pmp.memoryTypes[i].propertyFlags & 0x1u)) {
            mem_type = i;
            break;
        }
    }
    if (mem_type == UINT32_MAX) {
        CloseHandle(h_tex);
        return false;
    }

    VkMemoryDedicatedAllocateInfo ded{ 1000127002u, nullptr, out_vk_img, 0 };
    VkImportMemoryWin32HandleInfoKHR imp{ 1000073000u, &ded, 0x8u, h_tex, nullptr };
    VkMemoryAllocateInfo ma{ 5u, &imp, mr.size, mem_type };
    const VkResult rc_alloc = dv->alloc_mem_fn(dv->dev, &ma, nullptr, &out_vk_mem);
    CloseHandle(h_tex);
    if (rc_alloc != kVkSuccess || !out_vk_mem) return false;
    return dv->bind_img_mem_fn(dv->dev, out_vk_img, out_vk_mem, 0) == kVkSuccess;
}

bool SwapchainRecord::init_interop() noexcept {
    if (interop_ready) return true;
    if (failed || !dev || !dev->create_img_fn || !dev->import_sem_fn || width < 320 || height < 240) {
        failed = true;
        return false;
    }
    dxgi_format = vk_to_dxgi_linear(vk_format);
    if (dxgi_format == DXGI_FORMAT_UNKNOWN) {
        failed = true;
        return false;
    }

    InstanceRecord* ir = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        auto it = g_vk.instances.find(dev->inst);
        if (it != g_vk.instances.end()) ir = it->second.get();
    }
    if (!ir || !ir->get_mem_props_fn) {
        failed = true;
        return false;
    }

    HMODULE d3d11_mod = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11_mod) d3d11_mod = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn_d3d11 = d3d11_mod ? reinterpret_cast<D3D11CreateDeviceFn>(GetProcAddress(d3d11_mod, "D3D11CreateDevice")) : nullptr;
    if (!fn_d3d11) { failed = true; return false; }

    ComPtr<IDXGIAdapter> adapter;
    if (dev->has_luid) {
        HMODULE dxgi_mod = GetModuleHandleW(L"dxgi.dll");
        if (!dxgi_mod) dxgi_mod = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto fn_cf1 = dxgi_mod ? reinterpret_cast<CreateDXGIFactory1Fn>(GetProcAddress(dxgi_mod, "CreateDXGIFactory1")) : nullptr;
        if (fn_cf1) {
            ComPtr<IDXGIFactory4> f4;
            if (SUCCEEDED(fn_cf1(IID_PPV_ARGS(&f4))) && f4) {
                f4->EnumAdapterByLuid(dev->adapter_luid, IID_PPV_ARGS(&adapter));
            }
        }
    }

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(fn_d3d11(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                        nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION,
                        &d11, nullptr, &ctx11))) {
        cleanup();
        failed = true;
        return false;
    }
    if (FAILED(d11.As(&d11_5)) || FAILED(ctx11.As(&ctx11_4))) {
        cleanup();
        failed = true;
        return false;
    }

    // Create shared timeline fence between D3D11 and Vulkan
    if (FAILED(d11_5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&shared_fence11)))) {
        cleanup();
        failed = true;
        return false;
    }
    HANDLE h_fence = nullptr;
    if (FAILED(shared_fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h_fence)) || !h_fence) {
        cleanup();
        failed = true;
        return false;
    }

    VkSemaphoreTypeCreateInfo stci{ 1000207002u, nullptr, 1u /*TIMELINE*/, 0 };
    VkSemaphoreCreateInfo sci_tl{ 9u, &stci, 0u };
    if (dev->create_sem_fn(dev->dev, &sci_tl, nullptr, &vk_timeline_sem) != kVkSuccess) {
        CloseHandle(h_fence);
        cleanup();
        failed = true;
        return false;
    }
    VkImportSemaphoreWin32HandleInfoKHR iws{ 1000074000u, nullptr, vk_timeline_sem, 0u, 0x8u /*D3D12_FENCE_BIT*/, h_fence, nullptr };
    const VkResult rc_imp = dev->import_sem_fn(dev->dev, &iws);
    CloseHandle(h_fence);
    if (rc_imp != kVkSuccess) {
        FM_LOG_ERR("[NVOF-Vk] vkImportSemaphoreWin32HandleKHR failed rc=%d.", rc_imp);
        cleanup();
        failed = true;
        return false;
    }

    // Match linear Vulkan format inside same-family byte layout
    const std::uint32_t lin_vk_fmt = (dxgi_format == DXGI_FORMAT_B8G8R8A8_UNORM) ? 44u
                                   : (dxgi_format == DXGI_FORMAT_R8G8B8A8_UNORM) ? 37u : 64u;
    VkPhysicalDeviceMemoryProperties pmp{};
    ir->get_mem_props_fn(dev->phys, &pmp);
    if (!create_shared_pair(d11.Get(), dev, width, height, dxgi_format, lin_vk_fmt,
                            shared_in11, vk_in_img, vk_in_mem, pmp) ||
        !create_shared_pair(d11.Get(), dev, width, height, dxgi_format, lin_vk_fmt,
                            shared_out11, vk_out_img, vk_out_mem, pmp)) {
        FM_LOG_ERR("[NVOF-Vk] Shared D3D11<->Vulkan texture allocation failed (%ux%u).", width, height);
        cleanup();
        failed = true;
        return false;
    }

    VkSemaphoreCreateInfo sci_bin{ 9u, nullptr, 0u };
    if (dev->create_sem_fn(dev->dev, &sci_bin, nullptr, &sem_mid_ready) != kVkSuccess ||
        dev->create_sem_fn(dev->dev, &sci_bin, nullptr, &sem_acq) != kVkSuccess ||
        dev->create_sem_fn(dev->dev, &sci_bin, nullptr, &sem_real_ready) != kVkSuccess) {
        cleanup();
        failed = true;
        return false;
    }

    VkCommandPoolCreateInfo cpci{ 39u, nullptr, 2u /*RESET*/, dev->gfx_qfi };
    if (dev->create_pool_fn(dev->dev, &cpci, nullptr, &cmd_pool) != kVkSuccess) {
        cleanup();
        failed = true;
        return false;
    }
    VkCommandBufferAllocateInfo cbai{ 40u, nullptr, cmd_pool, 0u, 3u };
    if (dev->alloc_cb_fn(dev->dev, &cbai, cmd_bufs) != kVkSuccess) {
        cleanup();
        failed = true;
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = dxgi_format;
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(d11->CreateRenderTargetView(shared_out11.Get(), &rtvd, &shared_out11_rtv))) {
        cleanup();
        failed = true;
        return false;
    }

    const fm::nvof::NvofProfile profile = fm::nvof::choose_initial_profile(g_vk.cfg, width, height);
    if (!synth.initialize(d11.Get(), ctx11.Get(), width, height, dxgi_format, profile)) {
        cleanup();
        failed = true;
        return false;
    }

    interop_ready = true;
    return true;
}

void record_copy_cmd(DeviceRecord* dv, void* cb, VkNonDisp src, std::uint32_t src_old,
                     VkNonDisp dst, std::uint32_t dst_old, std::uint32_t dst_final,
                     std::uint32_t w, std::uint32_t h) noexcept {
    VkCommandBufferBeginInfo bi{ 42u, nullptr, 1u, nullptr };
    dv->begin_cb_fn(cb, &bi);

    VkImageMemoryBarrier pre[2]{};
    pre[0] = { 45u, nullptr, 0x1000u, 0x800u, src_old, 6u /*TRANSFER_SRC*/, ~0u, ~0u, src, { 1u, 0, 1, 0, 1 } };
    pre[1] = { 45u, nullptr, 0u,      0x1000u, dst_old, 7u /*TRANSFER_DST*/, ~0u, ~0u, dst, { 1u, 0, 1, 0, 1 } };
    dv->cmd_barrier_fn(cb, 0x10000u /*ALL_COMMANDS*/, 0x1000u /*TRANSFER*/, 0u, 0, nullptr, 0, nullptr, 2, pre);

    VkImageCopy region{};
    region.srcSubresource = { 1u, 0, 0, 1 };
    region.dstSubresource = { 1u, 0, 0, 1 };
    region.extent = { w, h, 1 };
    dv->cmd_copy_img_fn(cb, src, 6u, dst, 7u, 1, &region);

    VkImageMemoryBarrier post[2]{};
    post[0] = { 45u, nullptr, 0x800u, 0u, 6u, src_old, ~0u, ~0u, src, { 1u, 0, 1, 0, 1 } };
    post[1] = { 45u, nullptr, 0x1000u, 0u, 7u, dst_final, ~0u, ~0u, dst, { 1u, 0, 1, 0, 1 } };
    dv->cmd_barrier_fn(cb, 0x1000u, 0x10000u, 0u, 0, nullptr, 0, nullptr, 2, post);

    dv->end_cb_fn(cb);
}

VkResult WINAPI hooked_vkCreateSwapchainKHR(void* device, const VkSwapchainCreateInfoKHR* pCreateInfo,
                                          const void* pAllocator, VkNonDisp* pSwapchain) {
    DeviceRecord* dv = nullptr;
    InstanceRecord* ir = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (auto dit = g_vk.devices.find(device); dit != g_vk.devices.end()) {
            dv = dit->second.get();
            if (auto iit = g_vk.instances.find(dv->inst); iit != g_vk.instances.end()) {
                ir = iit->second.get();
            }
        }
    }
    if (!dv || !dv->create_sc_fn) return -13;

    VkSwapchainCreateInfoKHR mod{};
    const VkSwapchainCreateInfoKHR* eff = pCreateInfo;
    if (pCreateInfo && pCreateInfo->imageExtent.width >= 320 && pCreateInfo->imageExtent.height >= 240) {
        mod = *pCreateInfo;
        VkFlags sup_usage = 0x3u;
        std::uint32_t max_imgs = 0;
        if (ir && ir->get_surf_caps_fn) {
            VkSurfaceCapabilitiesKHR caps{};
            if (ir->get_surf_caps_fn(dv->phys, pCreateInfo->surface, &caps) == kVkSuccess) {
                sup_usage = caps.supportedUsageFlags;
                max_imgs = caps.maxImageCount;
                if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width >= 320 && caps.currentExtent.height >= 240) {
                    mod.imageExtent = caps.currentExtent;
                }
            }
        }
        mod.imageUsage |= (sup_usage & 0x3u); // TRANSFER_SRC | TRANSFER_DST
        if (mod.minImageCount < 3) {
            mod.minImageCount = (max_imgs > 0 && max_imgs < 3) ? max_imgs : 3u;
        }
        eff = &mod;
    }

    VkResult rc = dv->create_sc_fn(device, eff, pAllocator, pSwapchain);
    if (rc != kVkSuccess && eff != pCreateInfo) {
        eff = pCreateInfo;
        rc = dv->create_sc_fn(device, pCreateInfo, pAllocator, pSwapchain);
    }
    if (rc == kVkSuccess && pSwapchain && *pSwapchain && pCreateInfo && dv->get_sc_images_fn) {
        auto rec = std::make_unique<SwapchainRecord>();
        rec->sc = *pSwapchain;
        rec->dev = dv;
        rec->width = eff->imageExtent.width;
        rec->height = eff->imageExtent.height;
        rec->vk_format = pCreateInfo->imageFormat;
        std::uint32_t cnt = 0;
        dv->get_sc_images_fn(device, *pSwapchain, &cnt, nullptr);
        if (cnt > 0) {
            rec->images.resize(cnt);
            dv->get_sc_images_fn(device, *pSwapchain, &cnt, rec->images.data());
        }
        FM_LOG_INF("[Checklist 5/6] NVOF observed Vulkan SwapChain SC=0x%llX %ux%u fmt=%u imgs=%u (minBuf=%u)",
                   rec->sc, rec->width, rec->height, rec->vk_format, cnt, eff->minImageCount);
        std::lock_guard<std::mutex> lk(g_vk.mu);
        g_vk.swapchains[*pSwapchain] = std::move(rec);
    }
    return rc;
}

void WINAPI hooked_vkDestroySwapchainKHR(void* device, VkNonDisp swapchain, const void* pAllocator) {
    DeviceRecord* dv = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (auto dit = g_vk.devices.find(device); dit != g_vk.devices.end()) dv = dit->second.get();
        g_vk.swapchains.erase(swapchain);
    }
    if (dv && dv->destroy_sc_fn) dv->destroy_sc_fn(device, swapchain, pAllocator);
}

VkResult WINAPI hooked_vkQueuePresentKHR(void* queue, const VkPresentInfoKHR* pPresentInfo) {
    DeviceRecord* dv = nullptr;
    SwapchainRecord* sc_rec = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (auto qit = g_vk.queue_to_dev.find(queue); qit != g_vk.queue_to_dev.end()) dv = qit->second;
        if (pPresentInfo && pPresentInfo->swapchainCount == 1 && pPresentInfo->pSwapchains) {
            if (auto sit = g_vk.swapchains.find(pPresentInfo->pSwapchains[0]); sit != g_vk.swapchains.end()) {
                sc_rec = sit->second.get();
                if (!dv) dv = sc_rec->dev;
            }
        }
    }
    if (!dv || !dv->queue_present_fn) return -13;
    if (!sc_rec || !pPresentInfo || pPresentInfo->swapchainCount != 1 || !pPresentInfo->pImageIndices) {
        return dv->queue_present_fn(queue, pPresentInfo);
    }

    LARGE_INTEGER t0{}, t1{};
    QueryPerformanceCounter(&t0);

    VkResult final_rc = kVkSuccess;
    bool handled = false;

    {
        std::lock_guard<std::mutex> lk(sc_rec->mu);
        const std::uint32_t idx0 = pPresentInfo->pImageIndices[0];
        if (!sc_rec->failed && idx0 < sc_rec->images.size() && sc_rec->init_interop()) {
            const VkNonDisp img0 = sc_rec->images[idx0];
            if (!sc_rec->announced) {
                sc_rec->announced = true;
                g_vk.active.store(true, std::memory_order_release);
                fm::telemetry::notify_api_activity("Vulkan", nullptr, true);
                FM_LOG_INF("[Checklist 5/6] NVOF Vulkan 2x frame generation ACTIVE (%ux%u, Zero-Copy D3D11 Interop)!",
                           sc_rec->width, sc_rec->height);
            }

            // 1. Copy swapchain img0 -> shared_in, signal vk_timeline_sem = fence_val + 1
            record_copy_cmd(dv, sc_rec->cmd_bufs[0], img0, 1000001002u /*PRESENT_SRC*/,
                            sc_rec->vk_in_img, 0u /*UNDEFINED*/, 8u /*GENERAL*/, sc_rec->width, sc_rec->height);

            const std::uint64_t val_vk_done = ++sc_rec->fence_val;
            std::vector<VkFlags> wait_stages(pPresentInfo->waitSemaphoreCount, 0x1000u);
            std::vector<std::uint64_t> wait_vals(pPresentInfo->waitSemaphoreCount, 0);
            VkTimelineSemaphoreSubmitInfo tsi1{ 1000207003u, nullptr,
                                                static_cast<std::uint32_t>(wait_vals.size()),
                                                wait_vals.empty() ? nullptr : wait_vals.data(),
                                                1u, &val_vk_done };
            VkSubmitInfo si1{ 4u, &tsi1,
                              pPresentInfo->waitSemaphoreCount, pPresentInfo->pWaitSemaphores,
                              wait_stages.empty() ? nullptr : wait_stages.data(),
                              1u, &sc_rec->cmd_bufs[0],
                              1u, &sc_rec->vk_timeline_sem };
            if (dv->queue_submit_fn(queue, 1u, &si1, 0) == kVkSuccess) {
                // 2. GPU wait on D3D11 -> NVOF synthesize midpoint directly into shared_out11_rtv -> signal val_d3d_done
                sc_rec->ctx11_4->Wait(sc_rec->shared_fence11.Get(), val_vk_done);
                const bool gen = sc_rec->synth.process_frame(sc_rec->shared_in11.Get(),
                                                             sc_rec->shared_out11_rtv.Get());
                if (gen) {
                    const std::uint64_t val_d3d_done = ++sc_rec->fence_val;
                    sc_rec->ctx11_4->Signal(sc_rec->shared_fence11.Get(), val_d3d_done);
                    sc_rec->ctx11->Flush();

                    // 3. Copy generated t=0.5 -> img0 and Present midpoint frame
                    record_copy_cmd(dv, sc_rec->cmd_bufs[1], sc_rec->vk_out_img, 8u /*GENERAL*/,
                                    img0, 1000001002u, 1000001002u, sc_rec->width, sc_rec->height);
                    VkFlags stg_tl = 0x1000u;
                    VkTimelineSemaphoreSubmitInfo tsi2{ 1000207003u, nullptr, 1u, &val_d3d_done, 1u, nullptr };
                    std::uint64_t sig_dummy[1]{ 0 };
                    tsi2.pSignalSemaphoreValues = sig_dummy;
                    VkSubmitInfo si2{ 4u, &tsi2, 1u, &sc_rec->vk_timeline_sem, &stg_tl,
                                      1u, &sc_rec->cmd_bufs[1], 1u, &sc_rec->sem_mid_ready };
                    if (dv->queue_submit_fn(queue, 1u, &si2, 0) == kVkSuccess) {
                        VkPresentInfoKHR pi_mid{ 1000001001u, nullptr, 1u, &sc_rec->sem_mid_ready,
                                                 1u, &sc_rec->sc, &idx0, nullptr };
                        final_rc = dv->queue_present_fn(queue, &pi_mid);
                        if (final_rc == kVkSuccess || final_rc == kVkSuboptimalKhr) {
                            // 4. Acquire next WSI image -> copy original t=1.0 back -> Present
                            std::uint32_t idx1 = 0;
                            const VkResult acq_rc = dv->acq_img_fn(dv->dev, sc_rec->sc, ~0ULL, sc_rec->sem_acq, 0, &idx1);
                            if (acq_rc == kVkSuccess && idx1 < sc_rec->images.size()) {
                                record_copy_cmd(dv, sc_rec->cmd_bufs[2], sc_rec->vk_in_img, 8u /*GENERAL*/,
                                                sc_rec->images[idx1], 0u /*UNDEFINED*/, 1000001002u,
                                                sc_rec->width, sc_rec->height);
                                VkFlags stg_acq = 0x1000u;
                                VkSubmitInfo si3{ 4u, nullptr, 1u, &sc_rec->sem_acq, &stg_acq,
                                                  1u, &sc_rec->cmd_bufs[2], 1u, &sc_rec->sem_real_ready };
                                if (dv->queue_submit_fn(queue, 1u, &si3, 0) == kVkSuccess) {
                                    VkPresentInfoKHR pi_real{ 1000001001u, nullptr, 1u, &sc_rec->sem_real_ready,
                                                              1u, &sc_rec->sc, &idx1, pPresentInfo->pResults };
                                    final_rc = dv->queue_present_fn(queue, &pi_real);
                                    g_vk.generated_frames.fetch_add(1, std::memory_order_relaxed);
                                    handled = true;
                                } else {
                                    FM_LOG_ERR("[NVOF-Vk] si3 submit failed.");
                                }
                            } else {
                                FM_LOG_ERR("[NVOF-Vk] acq_img_fn failed on real frame rc=%d.", acq_rc);
                                if (acq_rc < 0) final_rc = acq_rc;
                                handled = true; // Swapchain out of date or resizing; return cleanly
                            }
                        } else {
                            FM_LOG_ERR("[NVOF-Vk] midpoint queue_present_fn failed rc=%d.", final_rc);
                            handled = true;
                        }
                    } else {
                        FM_LOG_ERR("[NVOF-Vk] si2 submit failed.");
                    }
                } else {
                    // Frame #1 seeded history; restore wait on timeline and pass original img0 through
                    const std::uint64_t val_seed = val_vk_done;
                    VkFlags stg_tl = 0x1000u;
                    std::uint64_t sig0 = 0;
                    VkTimelineSemaphoreSubmitInfo tsi_seed{ 1000207003u, nullptr, 1u, &val_seed, 1u, &sig0 };
                    VkSubmitInfo si_seed{ 4u, &tsi_seed, 1u, &sc_rec->vk_timeline_sem, &stg_tl,
                                          0u, nullptr, 1u, &sc_rec->sem_real_ready };
                    const VkResult s_rc = dv->queue_submit_fn(queue, 1u, &si_seed, 0);
                    if (s_rc == kVkSuccess) {
                        VkPresentInfoKHR pi_seed{ 1000001001u, nullptr, 1u, &sc_rec->sem_real_ready,
                                                  1u, &sc_rec->sc, &idx0, pPresentInfo->pResults };
                        final_rc = dv->queue_present_fn(queue, &pi_seed);
                        if (final_rc < 0) FM_LOG_ERR("[NVOF-Vk] seed present failed rc=%d.", final_rc);
                        handled = true;
                    } else {
                        FM_LOG_ERR("[NVOF-Vk] si_seed submit failed rc=%d.", s_rc);
                    }
                }
            } else {
                FM_LOG_ERR("[NVOF-Vk] si1 submit failed.");
            }
        }
    }

    if (!handled) {
        final_rc = dv->queue_present_fn(queue, pPresentInfo);
    }

    QueryPerformanceCounter(&t1);
    if (g_vk.timing_enabled && g_vk.qpc_freq.QuadPart > 0 && final_rc >= 0) {
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                          static_cast<double>(g_vk.qpc_freq.QuadPart);
        fm::telemetry::record_present_sample(ms, "Vulkan", nullptr);
    }
    return final_rc;
}

void WINAPI hooked_vkGetDeviceQueue(void* device, std::uint32_t qfi, std::uint32_t qidx, void** pQueue) {
    DeviceRecord* dv = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (auto it = g_vk.devices.find(device); it != g_vk.devices.end()) dv = it->second.get();
    }
    if (dv && dv->get_queue_fn) dv->get_queue_fn(device, qfi, qidx, pQueue);
    if (dv && pQueue && *pQueue && qfi == dv->gfx_qfi) {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        g_vk.queue_to_dev[*pQueue] = dv;
    }
}

void WINAPI hooked_vkDestroyDevice(void* device, const void* pAllocator) {
    VkDestroyDeviceFn destroy_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        for (auto it = g_vk.swapchains.begin(); it != g_vk.swapchains.end();) {
            if (it->second && it->second->dev && it->second->dev->dev == device) it = g_vk.swapchains.erase(it);
            else ++it;
        }
        for (auto it = g_vk.queue_to_dev.begin(); it != g_vk.queue_to_dev.end();) {
            if (it->second && it->second->dev == device) it = g_vk.queue_to_dev.erase(it);
            else ++it;
        }
        if (auto dit = g_vk.devices.find(device); dit != g_vk.devices.end()) {
            destroy_fn = dit->second->destroy_fn;
            g_vk.devices.erase(dit);
        }
    }
    if (destroy_fn) destroy_fn(device, pAllocator);
}

VkResult WINAPI hooked_vkCreateDevice(void* physDev, const VkDeviceCreateInfo* pCreateInfo,
                                     const void* pAllocator, void** pDevice) {
    // Match physical device -> InstanceRecord and adapter LUID
    InstanceRecord* ir = nullptr;
    LUID luid{};
    bool has_luid = false;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (!g_vk.instances.empty()) ir = g_vk.instances.begin()->second.get();
    }
    if (ir && ir->get_props2_fn) {
        VkPhysicalDeviceIDProperties idp{ 1000071004u, nullptr };
        VkPhysicalDeviceProperties2 p2{ 1000059001u, &idp };
        ir->get_props2_fn(physDev, &p2);
        if (idp.deviceLUIDValid) {
            std::memcpy(&luid, idp.deviceLUID, sizeof(luid));
            has_luid = true;
        }
    }

    // Ensure required external interop & timeline semaphore extensions are enabled
    std::vector<const char*> exts;
    VkDeviceCreateInfo mod{};
    const VkDeviceCreateInfo* eff = pCreateInfo;
    if (pCreateInfo) {
        mod = *pCreateInfo;
        for (std::uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
            exts.push_back(pCreateInfo->ppEnabledExtensionNames[i]);
        }
        auto add_ext = [&](const char* e) {
            for (const char* x : exts) if (std::strcmp(x, e) == 0) return;
            exts.push_back(e);
        };
        add_ext("VK_KHR_external_memory");
        add_ext("VK_KHR_external_memory_win32");
        add_ext("VK_KHR_external_semaphore");
        add_ext("VK_KHR_external_semaphore_win32");
        add_ext("VK_KHR_timeline_semaphore");
        mod.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
        mod.ppEnabledExtensionNames = exts.data();
        eff = &mod;
    }

    VkResult rc = g_vk.orig_cd(physDev, eff, pAllocator, pDevice);
    if (rc != kVkSuccess && eff != pCreateInfo) {
        rc = g_vk.orig_cd(physDev, pCreateInfo, pAllocator, pDevice);
    }
    if (rc == kVkSuccess && pDevice && *pDevice && ir && ir->gdpa_fn) {
        auto dv = std::make_unique<DeviceRecord>();
        dv->dev = *pDevice;
        dv->phys = physDev;
        dv->inst = ir->inst;
        dv->adapter_luid = luid;
        dv->has_luid = has_luid;
        if (pCreateInfo && pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
            dv->gfx_qfi = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
        }

        void* raw_qp = reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkQueuePresentKHR"));
        auto gp = [&](const char* n) -> PfnVkVoid {
            PfnVkVoid f = g_vk.orig_gdpa(*pDevice, n);
            if (raw_qp && reinterpret_cast<void*>(f) == raw_qp && g_vk.orig_qp) {
                return reinterpret_cast<PfnVkVoid>(g_vk.orig_qp);
            }
            return f;
        };
        dv->destroy_fn      = reinterpret_cast<VkDestroyDeviceFn>(gp("vkDestroyDevice"));
        dv->get_queue_fn    = reinterpret_cast<VkGetDeviceQueueFn>(gp("vkGetDeviceQueue"));
        dv->create_sc_fn    = reinterpret_cast<VkCreateSwapchainFn>(gp("vkCreateSwapchainKHR"));
        dv->destroy_sc_fn   = reinterpret_cast<VkDestroySwapchainFn>(gp("vkDestroySwapchainKHR"));
        dv->get_sc_images_fn= reinterpret_cast<VkGetSwapchainImagesFn>(gp("vkGetSwapchainImagesKHR"));
        dv->acq_img_fn      = reinterpret_cast<VkAcquireNextImageFn>(gp("vkAcquireNextImageKHR"));
        dv->acq_img2_fn     = reinterpret_cast<VkAcquireNextImage2Fn>(gp("vkAcquireNextImage2KHR"));
        dv->queue_present_fn= reinterpret_cast<VkQueuePresentFn>(gp("vkQueuePresentKHR"));
        dv->create_img_fn   = reinterpret_cast<VkCreateImageFn>(gp("vkCreateImage"));
        dv->destroy_img_fn  = reinterpret_cast<VkDestroyImageFn>(gp("vkDestroyImage"));
        dv->get_img_req_fn  = reinterpret_cast<VkGetImageMemReqFn>(gp("vkGetImageMemoryRequirements"));
        dv->alloc_mem_fn    = reinterpret_cast<VkAllocateMemoryFn>(gp("vkAllocateMemory"));
        dv->free_mem_fn     = reinterpret_cast<VkFreeMemoryFn>(gp("vkFreeMemory"));
        dv->bind_img_mem_fn = reinterpret_cast<VkBindImageMemoryFn>(gp("vkBindImageMemory"));
        dv->create_sem_fn   = reinterpret_cast<VkCreateSemaphoreFn>(gp("vkCreateSemaphore"));
        dv->destroy_sem_fn  = reinterpret_cast<VkDestroySemaphoreFn>(gp("vkDestroySemaphore"));
        dv->import_sem_fn   = reinterpret_cast<VkImportSemW32Fn>(gp("vkImportSemaphoreWin32HandleKHR"));
        dv->create_pool_fn  = reinterpret_cast<VkCreateCommandPoolFn>(gp("vkCreateCommandPool"));
        dv->destroy_pool_fn = reinterpret_cast<VkDestroyCommandPoolFn>(gp("vkDestroyCommandPool"));
        dv->alloc_cb_fn     = reinterpret_cast<VkAllocateCmdBufsFn>(gp("vkAllocateCommandBuffers"));
        dv->begin_cb_fn     = reinterpret_cast<VkBeginCmdBufFn>(gp("vkBeginCommandBuffer"));
        dv->end_cb_fn       = reinterpret_cast<VkEndCmdBufFn>(gp("vkEndCommandBuffer"));
        dv->cmd_barrier_fn  = reinterpret_cast<VkCmdPipelineBarrierFn>(gp("vkCmdPipelineBarrier"));
        dv->cmd_copy_img_fn = reinterpret_cast<VkCmdCopyImageFn>(gp("vkCmdCopyImage"));
        dv->queue_submit_fn = reinterpret_cast<VkQueueSubmitFn>(gp("vkQueueSubmit"));
        dv->queue_wait_fn   = reinterpret_cast<VkQueueWaitIdleFn>(gp("vkQueueWaitIdle"));
        dv->dev_wait_fn     = reinterpret_cast<VkDeviceWaitIdleFn>(gp("vkDeviceWaitIdle"));

        std::lock_guard<std::mutex> lk(g_vk.mu);
        g_vk.devices[*pDevice] = std::move(dv);
    }
    return rc;
}

VkResult WINAPI hooked_vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                       const void* pAllocator, void** pInstance) {
    const VkResult rc = g_vk.orig_ci(pCreateInfo, pAllocator, pInstance);
    if (rc == kVkSuccess && pInstance && *pInstance) {
        auto ir = std::make_unique<InstanceRecord>();
        ir->inst = *pInstance;
        ir->destroy_fn = reinterpret_cast<VkDestroyInstanceFn>(g_vk.orig_gipa(*pInstance, "vkDestroyInstance"));
        ir->gdpa_fn = g_vk.orig_gdpa;
        ir->create_device_fn = reinterpret_cast<VkCreateDeviceFn>(g_vk.orig_gipa(*pInstance, "vkCreateDevice"));
        ir->get_surf_caps_fn = reinterpret_cast<VkGetPhysSurfCapsFn>(g_vk.orig_gipa(*pInstance, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR"));
        ir->get_props2_fn = reinterpret_cast<VkGetPhysProps2Fn>(g_vk.orig_gipa(*pInstance, "vkGetPhysicalDeviceProperties2"));
        if (!ir->get_props2_fn) {
            ir->get_props2_fn = reinterpret_cast<VkGetPhysProps2Fn>(g_vk.orig_gipa(*pInstance, "vkGetPhysicalDeviceProperties2KHR"));
        }
        ir->get_mem_props_fn = reinterpret_cast<VkGetPhysMemPropsFn>(g_vk.orig_gipa(*pInstance, "vkGetPhysicalDeviceMemoryProperties"));
        std::lock_guard<std::mutex> lk(g_vk.mu);
        g_vk.instances[*pInstance] = std::move(ir);
    }
    return rc;
}

void WINAPI hooked_vkDestroyInstance(void* instance, const void* pAllocator) {
    VkDestroyInstanceFn destroy_fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vk.mu);
        if (auto it = g_vk.instances.find(instance); it != g_vk.instances.end()) {
            destroy_fn = it->second->destroy_fn;
            g_vk.instances.erase(it);
        }
    }
    if (destroy_fn) destroy_fn(instance, pAllocator);
}

PfnVkVoid intercept_vk_proc(const char* name, PfnVkVoid orig) noexcept {
    if (!name || !orig) return orig;
    if (std::strcmp(name, "vkCreateInstance") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkCreateInstance);
    if (std::strcmp(name, "vkDestroyInstance") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkDestroyInstance);
    if (std::strcmp(name, "vkCreateDevice") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkCreateDevice);
    if (std::strcmp(name, "vkDestroyDevice") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkDestroyDevice);
    if (std::strcmp(name, "vkGetDeviceQueue") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkGetDeviceQueue);
    if (std::strcmp(name, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkCreateSwapchainKHR);
    if (std::strcmp(name, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkDestroySwapchainKHR);
    if (std::strcmp(name, "vkQueuePresentKHR") == 0) return reinterpret_cast<PfnVkVoid>(&hooked_vkQueuePresentKHR);
    return orig;
}

PfnVkVoid WINAPI hooked_vkGetDeviceProcAddr(void* device, const char* name) {
    return intercept_vk_proc(name, g_vk.orig_gdpa(device, name));
}

PfnVkVoid WINAPI hooked_vkGetInstanceProcAddr(void* instance, const char* name) {
    PfnVkVoid fn = g_vk.orig_gipa(instance, name);
    if (name && std::strcmp(name, "vkGetDeviceProcAddr") == 0 && fn) {
        return reinterpret_cast<PfnVkVoid>(&hooked_vkGetDeviceProcAddr);
    }
    return intercept_vk_proc(name, fn);
}

} // namespace

void initialize(bool enable_present_timing, const fm::config::Config& cfg) {
    g_vk.cfg = cfg;
    g_vk.timing_enabled = enable_present_timing;
    QueryPerformanceFrequency(&g_vk.qpc_freq);
    if (HMODULE vk = GetModuleHandleW(L"vulkan-1.dll")) {
        on_module_loaded(vk);
    }
}

void on_module_loaded(HMODULE mod) {
    if (!mod || g_vk.hooked.load(std::memory_order_acquire)) return;
    HMODULE vk = GetModuleHandleW(L"vulkan-1.dll");
    if (!vk) return;
    if (g_vk.hooked.exchange(true)) return;

    auto hook_exp = [&](const char* name, void* detour, void** orig) {
        if (void* fn = reinterpret_cast<void*>(GetProcAddress(vk, name))) {
            if (MH_CreateHook(fn, detour, orig) == MH_OK) {
                MH_EnableHook(fn);
                return true;
            }
        }
        return false;
    };

    const bool ok_gipa = hook_exp("vkGetInstanceProcAddr", reinterpret_cast<void*>(&hooked_vkGetInstanceProcAddr),
                                  reinterpret_cast<void**>(&g_vk.orig_gipa));
    const bool ok_gdpa = hook_exp("vkGetDeviceProcAddr", reinterpret_cast<void*>(&hooked_vkGetDeviceProcAddr),
                                  reinterpret_cast<void**>(&g_vk.orig_gdpa));
    const bool ok_ci   = hook_exp("vkCreateInstance", reinterpret_cast<void*>(&hooked_vkCreateInstance),
                                  reinterpret_cast<void**>(&g_vk.orig_ci));
    const bool ok_cd   = hook_exp("vkCreateDevice", reinterpret_cast<void*>(&hooked_vkCreateDevice),
                                  reinterpret_cast<void**>(&g_vk.orig_cd));
    hook_exp("vkQueuePresentKHR", reinterpret_cast<void*>(&hooked_vkQueuePresentKHR),
             reinterpret_cast<void**>(&g_vk.orig_qp));

    if (!ok_gipa || !ok_gdpa || !ok_ci || !ok_cd) {
        FM_LOG_ERR("[NVOF-Vk] Failed to hook essential vulkan-1.dll entrypoints.");
        g_vk.hooked.store(false);
        return;
    }
    FM_LOG_INF("[NVOF-Vk] Hooked vulkan-1.dll for RTX 20 / fallback Vulkan NVOF frame generation.");
}

bool is_active() noexcept {
    return g_vk.active.load(std::memory_order_acquire);
}

std::uint64_t generated_frames() noexcept {
    return g_vk.generated_frames.load(std::memory_order_acquire);
}

void shutdown() {
    std::lock_guard<std::mutex> lk(g_vk.mu);
    g_vk.swapchains.clear();
    g_vk.queue_to_dev.clear();
    g_vk.devices.clear();
    g_vk.instances.clear();
}

} // namespace fm::nvof_vk
