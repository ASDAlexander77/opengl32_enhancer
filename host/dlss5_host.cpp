// dlss5_host.exe - runs DLSS 5 (DLSS 3D-Guided Neural Rendering, "DLSS-NR") on a headless Vulkan
// device for the 32-bit OpenGL proxy. See include/dlss5_ipc.h for why this is a process of its own
// and for the shared-memory contract.
//
//   dlss5_host --serve <game pid>         what the proxy launches
//              [--gl-uuid <32 hex>]       the GL context's GPU: offer zero-copy on that device
//              [--fake-network]           tests: no NGX; "evaluate" is a known image copy
//   dlss5_host --dlaa-jitter-check        offline: which jitter sign DLAA wants (see there)
//   dlss5_host --dump <file> --out <ppm>  offline: run a frame dump through DLSS-NR and write
//              [--frames N] [--model M]   the result, to check NGX works without a game at all
//              [--intensity I]
//
// The NGX calls follow native_ts_graphics' core/donut_interop.cpp (DlssNeuralRendering), minus
// NVRHI: one queue, one command buffer, a fence per frame. CPU frames are synchronous; zero-copy
// frames (see dlss5_ipc.h) return once submitted and are fenced at the next command buffer.

#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_defs_dlssnr.h>
#include <nvsdk_ngx_helpers_dlssnr_vk.h>
#include <nvsdk_ngx_helpers.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#include "dlss5_ipc.h"
#include "frame_dump.h"

namespace {

// The application id native_ts_graphics (Donut's DLSS::DefaultApplicationID) uses for the same
// feature, which is known to be accepted for DLSS-NR on a developer driver.
const unsigned long long kNgxApplicationId = 231313132ull;

FILE* g_log = stderr;

void Log(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fflush(g_log);
}

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceSize size = 0;
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
};

class DlssNrHost {
public:
    ~DlssNrHost() { Destroy(); }
    bool verbose_ = false;
    bool fakeNetwork_ = false;   // --fake-network: no NGX, evaluate = a known copy (tests)
    bool hasGlUuid_ = false;
    uint8_t glUuid_[VK_UUID_SIZE] = {};
    HANDLE game_ = nullptr;      // the game process, PROCESS_DUP_HANDLE

    // True once Init found the GL device and the export extensions.
    bool GpuCapable() const { return gpuCapable_; }
    // Dlss5GpuFn: GpuSetup / GpuFrame on the live control block.
    int32_t Gpu(Dlss5Control* control);

    // Vulkan instance/device with what NGX asks for, NGX itself, and the DLSS-NR capability
    // check. On failure `error` says which step, in words a log reader can act on.
    bool Init(std::string& error);

    // Runs DLSS-NR over one frame in the dlss5_ipc.h layout (GL row order, y-up motion), in place.
    bool Process(const Dlss5Control& req, unsigned char* color, const float* depth,
                 const float* motion);

private:
    bool CreateSizedResources(uint32_t w, uint32_t h);
    int32_t GpuSetup(Dlss5Control* control);
    int32_t GpuFrame(Dlss5Control* control);
    bool ExportToGame(HANDLE local, uint64_t& out);
    void WaitPending();
    void FillEvalParams(NVSDK_NGX_VK_DLSSNR_Eval_Params& p, const Dlss5Control& req, bool reset,
                        NVSDK_NGX_Resource_VK* res);
    // Creates the DLAA feature on first use (its own submit), for the current size.
    bool EnsureDlaa();
    // Records the request's feature into cmd_. False with `nr` set when it could not.
    bool RecordEvaluate(const Dlss5Control& req, bool reset, NVSDK_NGX_Result& nr);
    // Whether that feature can still run (created, never failed).
    bool FeatureUsable(int32_t feature) const;
    void DestroySizedResources();
    void Destroy();
    uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags);
    bool MakeImage(Image& img, VkFormat format, VkImageUsageFlags usage);
    bool MakeBuffer(Buffer& buf, VkDeviceSize bytes, VkBufferUsageFlags usage);
    void DestroyImage(Image& img);
    void DestroyBuffer(Buffer& buf);
    NVSDK_NGX_Resource_VK Resource(const Image& img, bool readWrite);
    bool BeginCommands();
    bool SubmitAndWait();

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t queueFamily_ = 0;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memProps_ = {};
    bool ngxInitialized_ = false;
    NVSDK_NGX_Parameter* params_ = nullptr;
    NVSDK_NGX_Handle* feature_ = nullptr;   // DLSS-NR
    bool evaluateFailed_ = false;
    NVSDK_NGX_Handle* dlaa_ = nullptr;      // DLSS SR at PerfQuality DLAA, made on first use
    bool dlaaFailed_ = false;
    bool dlaaAvailable_ = false;

    uint32_t width_ = 0, height_ = 0;
    Image color_, output_, depth_, motion_;
    Buffer upload_, readback_, probe_;

    bool gpuCapable_ = false;
    bool framePending_ = false;      // a zero-copy submit whose fence nobody waited on yet
    bool sharedFresh_ = false;       // next GpuFrame is the first on these images: reset history
    uint32_t sharedGeneration_ = 0;
    VkSemaphore ready_ = VK_NULL_HANDLE;
    VkSemaphore done_ = VK_NULL_HANDLE;
    VkEvent gate_ = VK_NULL_HANDLE;  // fake network's "slow GPU": work held until the host sets it
    PFN_vkGetMemoryWin32HandleKHR getMemoryHandle_ = nullptr;
    PFN_vkGetSemaphoreWin32HandleKHR getSemaphoreHandle_ = nullptr;
};

bool DlssNrHost::Init(std::string& error) {
    unsigned int instExtCount = 0, devExtCount = 0;
    const char** instExts = nullptr;
    const char** devExts = nullptr;
    NVSDK_NGX_VULKAN_RequiredExtensions(&instExtCount, &instExts, &devExtCount, &devExts);

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "opengl32_enhancer dlss5_host";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = instExtCount;
    ici.ppEnabledExtensionNames = instExts;
    VkResult vr = vkCreateInstance(&ici, nullptr, &instance_);
    if (vr != VK_SUCCESS) {
        error = "vkCreateInstance failed (" + std::to_string(vr) + ")";
        return false;
    }

    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance_, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance_, &count, devices.data());
    // NVIDIA only (NGX runs nowhere else); the GL context's own GPU when the proxy said which
    // one that is - zero-copy needs both APIs on the same device.
    bool uuidMatched = false;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceIDProperties idProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        props2.pNext = &idProps;
        vkGetPhysicalDeviceProperties2(pd, &props2);
        if (props2.properties.vendorID != 0x10DE) {
            continue;
        }
        bool matches = hasGlUuid_ && memcmp(idProps.deviceUUID, glUuid_, VK_UUID_SIZE) == 0;
        if (!physical_ || (matches && !uuidMatched)) {
            physical_ = pd;
            uuidMatched = matches;
        }
    }
    if (physical_) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical_, &props);
        Log("dlss5 host: GPU %s%s\n", props.deviceName,
            uuidMatched ? " (the game's GL device)" : "");
    }
    if (!physical_) {
        error = "no NVIDIA Vulkan device";
        return false;
    }
    vkGetPhysicalDeviceMemoryProperties(physical_, &memProps_);

    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &count, families.data());
    bool found = false;
    for (uint32_t i = 0; i < count && !found; ++i) {
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            queueFamily_ = i;
            found = true;
        }
    }
    if (!found) {
        error = "no graphics+compute queue";
        return false;
    }

    // As Donut's DLSS::GetRequiredVulkanExtensions: VK_EXT_buffer_device_address conflicts with
    // the core 1.2 feature, which is enabled below instead.
    std::vector<const char*> deviceExtensions;
    for (unsigned int i = 0; i < devExtCount; ++i) {
        if (strcmp(devExts[i], VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME) != 0) {
            deviceExtensions.push_back(devExts[i]);
        }
    }
    // Zero-copy: NT-handle export of memory and semaphores (the base external_memory /
    // external_semaphore are core 1.1).
    if (uuidMatched) {
        vkEnumerateDeviceExtensionProperties(physical_, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> available(count);
        vkEnumerateDeviceExtensionProperties(physical_, nullptr, &count, available.data());
        auto has = [&](const char* name) {
            for (const VkExtensionProperties& e : available) {
                if (!strcmp(e.extensionName, name)) return true;
            }
            return false;
        };
        const char* interop[] = {VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
                                 VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME};
        gpuCapable_ = true;
        for (const char* name : interop) {
            if (!has(name)) {
                gpuCapable_ = false;
                Log("dlss5 host: %s missing - CPU frames only\n", name);
            }
        }
        if (gpuCapable_) {
            for (const char* name : interop) {
                bool listed = false;
                for (const char* e : deviceExtensions) listed |= !strcmp(e, name);
                if (!listed) deviceExtensions.push_back(name);
            }
        }
    } else if (hasGlUuid_) {
        Log("dlss5 host: no Vulkan device matches the GL device - CPU frames only\n");
    }
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.bufferDeviceAddress = VK_TRUE;
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.synchronization2 = VK_TRUE;
    f12.pNext = &f13;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f12;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = (uint32_t)deviceExtensions.size();
    dci.ppEnabledExtensionNames = deviceExtensions.data();
    vr = vkCreateDevice(physical_, &dci, nullptr, &device_);
    if (vr != VK_SUCCESS) {
        error = "vkCreateDevice failed (" + std::to_string(vr) + ")";
        return false;
    }
    vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queueFamily_;
    vkCreateCommandPool(device_, &pci, nullptr, &pool_);
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cai, &cmd_);
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(device_, &fci, nullptr, &fence_);
    if (gpuCapable_) {
        getMemoryHandle_ = (PFN_vkGetMemoryWin32HandleKHR)vkGetDeviceProcAddr(
            device_, "vkGetMemoryWin32HandleKHR");
        getSemaphoreHandle_ = (PFN_vkGetSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(
            device_, "vkGetSemaphoreWin32HandleKHR");
        gpuCapable_ = getMemoryHandle_ && getSemaphoreHandle_ && game_;
        Log("dlss5 host: zero-copy %s\n", gpuCapable_ ? "available" : "unavailable");
    }
    if (fakeNetwork_) {
        Log("dlss5 host: FAKE network (tests) - NGX not loaded\n");
        return true;
    }

    std::wstring dir = ExeDirectory();
    NVSDK_NGX_FeatureCommonInfo common = {};
    NVSDK_NGX_Result nr = NVSDK_NGX_VULKAN_Init(kNgxApplicationId, dir.c_str(), instance_,
                                                physical_, device_, nullptr, nullptr, &common);
    if (NVSDK_NGX_FAILED(nr)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "NVSDK_NGX_VULKAN_Init failed (0x%08x)", (unsigned)nr);
        error = buf;
        return false;
    }
    ngxInitialized_ = true;

    nr = NVSDK_NGX_VULKAN_GetCapabilityParameters(&params_);
    if (NVSDK_NGX_FAILED(nr)) {
        error = "cannot get the NGX capability parameters";
        return false;
    }
    int needsDriver = 0;
    if (!NVSDK_NGX_FAILED(params_->Get(NVSDK_NGX_Parameter_DLSSNR_NeedsUpdatedDriver, &needsDriver)) &&
        needsDriver) {
        unsigned int major = 0, minor = 0;
        params_->Get(NVSDK_NGX_Parameter_DLSSNR_MinDriverVersionMajor, &major);
        params_->Get(NVSDK_NGX_Parameter_DLSSNR_MinDriverVersionMinor, &minor);
        char buf[128];
        snprintf(buf, sizeof(buf), "DLSS-NR needs NVIDIA driver %u.%u or newer", major, minor);
        error = buf;
        return false;
    }
    int available = 0;
    if (NVSDK_NGX_FAILED(params_->Get(NVSDK_NGX_Parameter_DLSSNR_Available, &available)) ||
        !available) {
        int initResult = 0;
        params_->Get(NVSDK_NGX_Parameter_DLSSNR_FeatureInitResult, &initResult);
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "DLSS-NR is not available (FeatureInitResult 0x%08x) - is nvngx_dlssnr.dll "
                 "next to dlss5_host.exe?", (unsigned)initResult);
        error = buf;
        return false;
    }
    int srAvailable = 0;
    dlaaAvailable_ = !NVSDK_NGX_FAILED(params_->Get(NVSDK_NGX_Parameter_SuperSampling_Available,
                                                    &srAvailable)) && srAvailable;
    Log("dlss5 host: NGX up, DLSS-NR available, DLAA %s\n",
        dlaaAvailable_ ? "available" : "NOT available (is nvngx_dlss.dll next to the host?)");
    return true;
}

uint32_t DlssNrHost::MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool DlssNrHost::MakeImage(Image& img, VkFormat format, VkImageUsageFlags usage) {
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width_, height_, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // Exportable when zero-copy is possible: GL writes the inputs with imageStore and samples
    // the output, and the CPU path still copies through them, hence the wide usage.
    VkExternalMemoryImageCreateInfo external = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    if (gpuCapable_) {
        ici.pNext = &external;
        ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }
    if (vkCreateImage(device_, &ici, nullptr, &img.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, img.image, &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    // Dedicated, as GL imports it (GL_DEDICATED_MEMORY_OBJECT_EXT) - see the proxy's import.
    VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.image = img.image;
    VkExportMemoryAllocateInfo exportInfo = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    exportInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    exportInfo.pNext = &dedicated;
    if (gpuCapable_) {
        mai.pNext = &exportInfo;
    }
    img.size = req.size;
    if (vkAllocateMemory(device_, &mai, nullptr, &img.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindImageMemory(device_, img.image, img.memory, 0);
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = img.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    img.format = format;
    return vkCreateImageView(device_, &vci, nullptr, &img.view) == VK_SUCCESS;
}

bool DlssNrHost::MakeBuffer(Buffer& buf, VkDeviceSize bytes, VkBufferUsageFlags usage) {
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = usage;
    if (vkCreateBuffer(device_, &bci, nullptr, &buf.buffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device_, buf.buffer, &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    // Readback wants CACHED memory: reading a frame out of write-combined memory runs at a
    // fraction of normal speed and costs more than the network itself.
    uint32_t type = UINT32_MAX;
    if (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
        type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    }
    if (type == UINT32_MAX) {
        type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory(device_, &mai, nullptr, &buf.memory) != VK_SUCCESS) {
        return false;
    }
    vkBindBufferMemory(device_, buf.buffer, buf.memory, 0);
    return vkMapMemory(device_, buf.memory, 0, VK_WHOLE_SIZE, 0, &buf.mapped) == VK_SUCCESS;
}

void DlssNrHost::DestroyImage(Image& img) {
    if (img.view) vkDestroyImageView(device_, img.view, nullptr);
    if (img.image) vkDestroyImage(device_, img.image, nullptr);
    if (img.memory) vkFreeMemory(device_, img.memory, nullptr);
    img = Image();
}

void DlssNrHost::DestroyBuffer(Buffer& buf) {
    if (buf.buffer) vkDestroyBuffer(device_, buf.buffer, nullptr);
    if (buf.memory) vkFreeMemory(device_, buf.memory, nullptr);
    buf = Buffer();
}

void DlssNrHost::DestroySizedResources() {
    if (!device_) return;
    vkDeviceWaitIdle(device_);
    if (feature_) {
        NVSDK_NGX_VULKAN_ReleaseFeature(feature_);
        feature_ = nullptr;
    }
    if (dlaa_) {
        NVSDK_NGX_VULKAN_ReleaseFeature(dlaa_);
        dlaa_ = nullptr;
    }
    dlaaFailed_ = false;
    DestroyImage(color_);
    DestroyImage(output_);
    DestroyImage(depth_);
    DestroyImage(motion_);
    DestroyBuffer(upload_);
    DestroyBuffer(readback_);
    DestroyBuffer(probe_);
    if (ready_) vkDestroySemaphore(device_, ready_, nullptr);
    if (done_) vkDestroySemaphore(device_, done_, nullptr);
    ready_ = done_ = VK_NULL_HANDLE;
    framePending_ = false;
    width_ = height_ = 0;
}

void DlssNrHost::Destroy() {
    DestroySizedResources();
    if (params_) {
        NVSDK_NGX_VULKAN_DestroyParameters(params_);
        params_ = nullptr;
    }
    if (ngxInitialized_) {
        NVSDK_NGX_VULKAN_Shutdown1(device_);
        ngxInitialized_ = false;
    }
    if (gate_) vkDestroyEvent(device_, gate_, nullptr);
    gate_ = VK_NULL_HANDLE;
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
    if (device_) vkDestroyDevice(device_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
    fence_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
}

void DlssNrHost::WaitPending() {
    if (framePending_) {
        vkWaitForFences(device_, 1, &fence_, VK_TRUE, 5ull * 1000 * 1000 * 1000);
        framePending_ = false;
    }
}

bool DlssNrHost::BeginCommands() {
    WaitPending();
    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    return vkBeginCommandBuffer(cmd_, &bi) == VK_SUCCESS;
}

bool DlssNrHost::SubmitAndWait() {
    vkEndCommandBuffer(cmd_);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    vkResetFences(device_, 1, &fence_);
    if (vkQueueSubmit(queue_, 1, &si, fence_) != VK_SUCCESS) {
        return false;
    }
    return vkWaitForFences(device_, 1, &fence_, VK_TRUE, 5ull * 1000 * 1000 * 1000) == VK_SUCCESS;
}

bool DlssNrHost::CreateSizedResources(uint32_t w, uint32_t h) {
    DestroySizedResources();
    width_ = w;
    height_ = h;
    const VkImageUsageFlags in = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!MakeImage(color_, VK_FORMAT_R8G8B8A8_UNORM, in) ||
        !MakeImage(output_, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !MakeImage(depth_, VK_FORMAT_R32_SFLOAT, in) ||
        !MakeImage(motion_, VK_FORMAT_R32G32_SFLOAT, in) ||
        !MakeBuffer(upload_, Dlss5DataBytes(w, h), VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !MakeBuffer(readback_, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT) ||
        !MakeBuffer(probe_, 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        Log("dlss5 host: cannot allocate %ux%u resources\n", w, h);
        DestroySizedResources();
        return false;
    }

    if (fakeNetwork_) {
        Log("dlss5 host: %ux%u resources (fake network)\n", w, h);
        return true;
    }
    // Preset B, the lightweight network, as RTX Remix and native_ts_graphics use.
    NVSDK_NGX_Parameter_SetI(params_, NVSDK_NGX_Parameter_DLSSNR_Hint_Render_Preset,
                             NVSDK_NGX_DLSSNR_Hint_Render_Preset_B);
    NVSDK_NGX_DLSSNR_Create_Params create = {};
    create.Width = w;
    create.Height = h;
    if (!BeginCommands()) return false;
    NVSDK_NGX_Result nr =
        NGX_VULKAN_CREATE_DLSSNR_EXT1(device_, cmd_, 1, 1, &feature_, params_, &create);
    if (!SubmitAndWait() || NVSDK_NGX_FAILED(nr)) {
        Log("dlss5 host: cannot create the DLSS-NR feature for %ux%u (0x%08x)\n", w, h,
            (unsigned)nr);
        feature_ = nullptr;
        DestroySizedResources();
        return false;
    }
    evaluateFailed_ = false;
    Log("dlss5 host: DLSS-NR feature created for %ux%u\n", w, h);
    return true;
}

NVSDK_NGX_Resource_VK DlssNrHost::Resource(const Image& img, bool readWrite) {
    NVSDK_NGX_Resource_VK r = {};
    r.ReadWrite = readWrite;
    r.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
    r.Resource.ImageViewInfo.Image = img.image;
    r.Resource.ImageViewInfo.ImageView = img.view;
    r.Resource.ImageViewInfo.Format = img.format;
    r.Resource.ImageViewInfo.Width = width_;
    r.Resource.ImageViewInfo.Height = height_;
    r.Resource.ImageViewInfo.SubresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return r;
}

void Barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
             VkAccessFlags srcAccess, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from;
    b.newLayout = to;
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void CopyToImage(VkCommandBuffer cmd, VkBuffer src, VkDeviceSize offset, VkImage dst, uint32_t w,
                 uint32_t h) {
    VkBufferImageCopy c = {};
    c.bufferOffset = offset;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

bool DlssNrHost::Process(const Dlss5Control& req, unsigned char* color, const float* depth,
                         const float* motion) {
    const uint32_t w = req.width, h = req.height;
    bool resized = false;
    if (fakeNetwork_) return false;  // the fake network is zero-copy only
    if (w != width_ || h != height_ || !feature_) {
        if (!CreateSizedResources(w, h)) return false;
        resized = true;
    }
    if (!FeatureUsable(req.feature) && !(req.feature == kDlss5FeatureDlaa && EnsureDlaa())) {
        return false;
    }

    // GL rows (bottom-up) to top-down, while copying into the staging buffer. Motion vectors
    // change sign in y with the axis: "previous minus current" measured downwards.
    unsigned char* up = (unsigned char*)upload_.mapped;
    unsigned char* upColor = up + Dlss5ColorOffset(w, h);
    float* upDepth = (float*)(up + Dlss5DepthOffset(w, h));
    float* upMotion = (float*)(up + Dlss5MotionOffset(w, h));
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t srcRow = h - 1 - y;
        memcpy(upColor + (size_t)y * w * 4, color + (size_t)srcRow * w * 4, (size_t)w * 4);
        memcpy(upDepth + (size_t)y * w, depth + (size_t)srcRow * w, (size_t)w * 4);
        const float* m = motion + (size_t)srcRow * w * 2;
        float* o = upMotion + (size_t)y * w * 2;
        for (uint32_t x = 0; x < w; ++x) {
            o[2 * x] = m[2 * x];
            o[2 * x + 1] = -m[2 * x + 1];
        }
    }

    LARGE_INTEGER tFreq, tA, tB, tC;
    QueryPerformanceFrequency(&tFreq);
    QueryPerformanceCounter(&tA);
    if (!BeginCommands()) return false;
    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout td = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    Image* inputs[3] = {&color_, &depth_, &motion_};
    VkDeviceSize offsets[3] = {Dlss5ColorOffset(w, h), Dlss5DepthOffset(w, h),
                               Dlss5MotionOffset(w, h)};
    for (int i = 0; i < 3; ++i) {
        Barrier(cmd_, inputs[i]->image, VK_IMAGE_LAYOUT_UNDEFINED, td, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT);
        CopyToImage(cmd_, upload_.buffer, offsets[i], inputs[i]->image, w, h);
        Barrier(cmd_, inputs[i]->image, td, ro, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT);
    }
    Barrier(cmd_, output_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
            VK_ACCESS_SHADER_WRITE_BIT);

    NVSDK_NGX_Result nr = NVSDK_NGX_Result_Fail;
    RecordEvaluate(req, req.reset || resized, nr);

    Barrier(cmd_, output_.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    VkBufferImageCopy c = {};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(cmd_, output_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           readback_.buffer, 1, &c);
    VkMemoryBarrier hb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                         &hb, 0, nullptr, 0, nullptr);
    bool submitted = SubmitAndWait();
    QueryPerformanceCounter(&tB);
    if (NVSDK_NGX_FAILED(nr) || !submitted) {
        Log("dlss5 host: %s evaluate failed (0x%08x, submit %d) - giving up on it\n",
            req.feature == kDlss5FeatureDlaa ? "DLAA" : "DLSS-NR", (unsigned)nr, submitted ? 1 : 0);
        (req.feature == kDlss5FeatureDlaa ? dlaaFailed_ : evaluateFailed_) = true;
        return false;
    }

    const unsigned char* out = (const unsigned char*)readback_.mapped;
    for (uint32_t y = 0; y < h; ++y) {
        // Keep the game's alpha: the network's output alpha means nothing to the proxy.
        const unsigned char* s = out + (size_t)y * w * 4;
        unsigned char* d = color + (size_t)(h - 1 - y) * w * 4;
        for (uint32_t x = 0; x < w; ++x) {
            d[4 * x + 0] = s[4 * x + 0];
            d[4 * x + 1] = s[4 * x + 1];
            d[4 * x + 2] = s[4 * x + 2];
        }
    }
    QueryPerformanceCounter(&tC);
    if (verbose_) {
        Log("  gpu+submit %.2f ms, readback copy %.2f ms\n",
            1000.0 * (tB.QuadPart - tA.QuadPart) / tFreq.QuadPart,
            1000.0 * (tC.QuadPart - tB.QuadPart) / tFreq.QuadPart);
    }
    return true;
}

void DlssNrHost::FillEvalParams(NVSDK_NGX_VK_DLSSNR_Eval_Params& p, const Dlss5Control& req,
                                bool reset, NVSDK_NGX_Resource_VK* res) {
    res[0] = Resource(color_, false);
    res[1] = Resource(output_, true);
    res[2] = Resource(depth_, false);
    res[3] = Resource(motion_, false);
    const NVSDK_NGX_Dimensions size = {width_, height_};
    p.pInColor = &res[0];
    p.pInOutput = &res[1];
    p.pInDepth = &res[2];
    p.pInMVec = &res[3];
    p.InEnabled = 1;
    p.InReset = reset ? 1 : 0;
    p.InDepthInverted = 0;  // GL: near = 0
    p.InIntensity = req.intensity;
    p.InLocalToneStrength = req.toneStrength;
    p.InLocalStructureStrength = req.structureStrength;
    p.InStyle = (unsigned)req.model;
    p.InUseAutoMask = req.useAutoMask;
    p.InMaskBlendMode = req.useAutoMask ? NVSDK_NGX_DLSSNR_Mask_Blend_Mode_Min
                                        : NVSDK_NGX_DLSSNR_Mask_Blend_Mode_None;
    p.InSkinStructureStrength = req.useAutoMask ? req.skinStructureStrength : 0.0f;
    p.InMVecScaleX = 1.0f;  // already in pixels
    p.InMVecScaleY = 1.0f;
    p.InColorSubrectSize = size;
    p.InOutputSubrectSize = size;
    p.InDepthSubrectSize = size;
    p.InMVecSubrectSize = size;
    // The request carries GL's y-up jitter; the network's frame is top-down.
    NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_Parameter_Jitter_Offset_X, req.jitterX);
    NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_Parameter_Jitter_Offset_Y, -req.jitterY);
}

bool DlssNrHost::FeatureUsable(int32_t feature) const {
    if (feature == kDlss5FeatureDlaa) return dlaa_ && !dlaaFailed_;
    return feature_ && !evaluateFailed_;
}

bool DlssNrHost::EnsureDlaa() {
    if (dlaa_ || dlaaFailed_ || !width_) return dlaa_ != nullptr;
    if (!dlaaAvailable_) {
        dlaaFailed_ = true;
        Log("dlss5 host: DLAA requested but DLSS Super Resolution is not available\n");
        return false;
    }
    // Native resolution in and out. LDR, gamma-encoded color (no IsHDR), GL depth (not
    // inverted), motion vectors at render size without jitter in them.
    NVSDK_NGX_DLSS_Create_Params create = {};
    create.Feature.InWidth = width_;
    create.Feature.InHeight = height_;
    create.Feature.InTargetWidth = width_;
    create.Feature.InTargetHeight = height_;
    create.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_DLAA;
    create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (!BeginCommands()) return false;
    NVSDK_NGX_Result nr =
        NGX_VULKAN_CREATE_DLSS_EXT1(device_, cmd_, 1, 1, &dlaa_, params_, &create);
    if (!SubmitAndWait() || NVSDK_NGX_FAILED(nr)) {
        Log("dlss5 host: cannot create the DLAA feature for %ux%u (0x%08x)\n", width_, height_,
            (unsigned)nr);
        dlaa_ = nullptr;
        dlaaFailed_ = true;
        return false;
    }
    Log("dlss5 host: DLAA feature created for %ux%u\n", width_, height_);
    return true;
}

bool DlssNrHost::RecordEvaluate(const Dlss5Control& req, bool reset, NVSDK_NGX_Result& nr) {
    NVSDK_NGX_Resource_VK res[4];
    if (req.feature != kDlss5FeatureDlaa) {
        NVSDK_NGX_VK_DLSSNR_Eval_Params p = {};
        FillEvalParams(p, req, reset, res);
        nr = NGX_VULKAN_EVALUATE_DLSSNR_EXT(cmd_, feature_, params_, &p);
        return !NVSDK_NGX_FAILED(nr);
    }
    res[0] = Resource(color_, false);
    res[1] = Resource(output_, true);
    res[2] = Resource(depth_, false);
    res[3] = Resource(motion_, false);
    NVSDK_NGX_VK_DLSS_Eval_Params p = {};
    p.Feature.pInColor = &res[0];
    p.Feature.pInOutput = &res[1];
    p.pInDepth = &res[2];
    p.pInMotionVectors = &res[3];
    // The request's jitter is the sample point's offset from the pixel centre in GL pixels (y
    // up). DLSS wants the opposite of that offset in its top-down frame: (-x, -(-y)). Measured
    // with --dlaa-jitter-check on an RTX 5080 (error vs a supersampled truth, /255): this 14.4,
    // x flipped 16.8, y flipped 20.0, both flipped 21.8, no jitter and no DLAA 25.8.
    p.InJitterOffsetX = -req.jitterX;
    p.InJitterOffsetY = req.jitterY;
    p.InRenderSubrectDimensions = {width_, height_};
    p.InReset = reset ? 1 : 0;
    p.InMVScaleX = 1.0f;  // already in pixels
    p.InMVScaleY = 1.0f;
    p.InPreExposure = 1.0f;
    p.InExposureScale = 1.0f;
    nr = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd_, dlaa_, params_, &p);
    return !NVSDK_NGX_FAILED(nr);
}

bool DlssNrHost::ExportToGame(HANDLE local, uint64_t& out) {
    HANDLE remote = nullptr;
    bool ok = DuplicateHandle(GetCurrentProcess(), local, game_, &remote, 0, FALSE,
                              DUPLICATE_SAME_ACCESS) != 0;
    CloseHandle(local);
    out = (uint64_t)(uintptr_t)remote;
    return ok;
}

int32_t DlssNrHost::Gpu(Dlss5Control* control) {
    if (!gpuCapable_) return 0;
    return control->op == kDlss5OpGpuSetup ? GpuSetup(control) : GpuFrame(control);
}

int32_t DlssNrHost::GpuSetup(Dlss5Control* control) {
    const uint32_t w = control->width, h = control->height;
    if (!CreateSizedResources(w, h)) return 0;

    // Fresh binary semaphores with every set: whatever state the old pair was left in (a proxy
    // that lost its GL context mid-frame, say) goes with it.
    VkExportSemaphoreCreateInfo esci = {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
    esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &esci;
    if (vkCreateSemaphore(device_, &sci, nullptr, &ready_) != VK_SUCCESS ||
        vkCreateSemaphore(device_, &sci, nullptr, &done_) != VK_SUCCESS) {
        Log("dlss5 host: cannot create exportable semaphores\n");
        DestroySizedResources();
        return 0;
    }

    // Rest layouts the proxy's first `ready` signal will claim: inputs read-only, output general.
    if (!BeginCommands()) return 0;
    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    Barrier(cmd_, color_.image, VK_IMAGE_LAYOUT_UNDEFINED, ro, 0, VK_ACCESS_SHADER_READ_BIT);
    Barrier(cmd_, depth_.image, VK_IMAGE_LAYOUT_UNDEFINED, ro, 0, VK_ACCESS_SHADER_READ_BIT);
    Barrier(cmd_, motion_.image, VK_IMAGE_LAYOUT_UNDEFINED, ro, 0, VK_ACCESS_SHADER_READ_BIT);
    Barrier(cmd_, output_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
            VK_ACCESS_SHADER_WRITE_BIT);
    if (!SubmitAndWait()) return 0;

    Image* images[kDlss5SharedImageCount];
    images[kDlss5Color] = &color_;
    images[kDlss5Depth] = &depth_;
    images[kDlss5Motion] = &motion_;
    images[kDlss5Output] = &output_;
    uint64_t handles[kDlss5SharedImageCount] = {};
    bool ok = true;
    for (int i = 0; i < kDlss5SharedImageCount && ok; ++i) {
        VkMemoryGetWin32HandleInfoKHR info = {VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        info.memory = images[i]->memory;
        info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE local = nullptr;
        ok = getMemoryHandle_(device_, &info, &local) == VK_SUCCESS &&
             ExportToGame(local, handles[i]);
    }
    uint64_t readyHandle = 0, doneHandle = 0;
    VkSemaphore sems[2] = {ready_, done_};
    uint64_t* semOut[2] = {&readyHandle, &doneHandle};
    for (int i = 0; i < 2 && ok; ++i) {
        VkSemaphoreGetWin32HandleInfoKHR info = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
        info.semaphore = sems[i];
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        HANDLE local = nullptr;
        ok = getSemaphoreHandle_(device_, &info, &local) == VK_SUCCESS &&
             ExportToGame(local, *semOut[i]);
    }
    if (!ok) {
        Log("dlss5 host: cannot export the shared set to the game (error %lu)\n", GetLastError());
        DestroySizedResources();
        return 0;
    }
    for (int i = 0; i < kDlss5SharedImageCount; ++i) {
        control->memoryHandle[i] = handles[i];
        control->memorySize[i] = images[i]->size;
    }
    control->readySemaphore = readyHandle;
    control->doneSemaphore = doneHandle;
    control->sharedWidth = w;
    control->sharedHeight = h;
    MemoryBarrier();
    control->sharedGeneration = ++sharedGeneration_;
    sharedFresh_ = true;
    evaluateFailed_ = false;
    Log("dlss5 host: zero-copy set %u shared for %ux%u\n", sharedGeneration_, w, h);
    return 1;
}

int32_t DlssNrHost::GpuFrame(Dlss5Control* control) {
    // 0 = nothing signalled (see dlss5_ipc.h): only before the submit below.
    if (!ready_ || control->width != width_ || control->height != height_) {
        return 0;  // no shared set this request could be about
    }
    const Dlss5Control req = *control;
    if (!fakeNetwork_ && req.feature == kDlss5FeatureDlaa) {
        EnsureDlaa();  // its own submit, before this frame's command buffer; failure = no evaluate
    }
    if (!BeginCommands()) return 0;
    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout gen = VK_IMAGE_LAYOUT_GENERAL;
    // GL handed over: inputs SHADER_READ_ONLY, output GENERAL (the `ready` signal's layouts).
    bool evaluated = false;
    NVSDK_NGX_Result nr = NVSDK_NGX_Result_Success;
    // Fake network knobs (tests only, by model number): 99 = skip the evaluate (answer 1), 98 =
    // hold the GPU work back until 50 ms AFTER answering, as a slow real GPU would - a proxy
    // that does not wait `done` on the GPU then reads the previous frame's output.
    const bool fakeSkip = fakeNetwork_ && req.model == 99;
    const bool fakeSlow = fakeNetwork_ && req.model == 98;
    if (fakeSlow) {
        if (!gate_) {
            VkEventCreateInfo eci = {VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
            vkCreateEvent(device_, &eci, nullptr, &gate_);
        }
        vkResetEvent(device_, gate_);  // BeginCommands waited out its last use
        vkCmdWaitEvents(cmd_, 1, &gate_, VK_PIPELINE_STAGE_HOST_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
    }
    if (fakeSkip) {
        // nothing: `done` is still signalled below, the output left as it was
    } else if (fakeNetwork_) {
        // Known, checkable "network": output = color moved 2 rows DOWN the screen (top-down
        // +2), so orientation mistakes on either side show; and probe = depth/motion at (1,2).
        Barrier(cmd_, color_.image, ro, gen, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkImageCopy c = {};
        c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.dstSubresource = c.srcSubresource;
        c.dstOffset = {0, 2, 0};
        c.extent = {width_, height_ - 2, 1};
        vkCmdCopyImage(cmd_, color_.image, gen, output_.image, gen, 1, &c);
        Barrier(cmd_, color_.image, gen, ro, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
        Image* probed[2] = {&depth_, &motion_};
        VkDeviceSize offsets[2] = {0, 4};
        for (int i = 0; i < 2; ++i) {
            Barrier(cmd_, probed[i]->image, ro, gen, VK_ACCESS_SHADER_READ_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy bc = {};
            bc.bufferOffset = offsets[i];
            bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bc.imageOffset = {1, 2, 0};
            bc.imageExtent = {1, 1, 1};
            vkCmdCopyImageToBuffer(cmd_, probed[i]->image, gen, probe_.buffer, 1, &bc);
            Barrier(cmd_, probed[i]->image, gen, ro, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_SHADER_READ_BIT);
        }
        evaluated = true;
    } else if (FeatureUsable(req.feature)) {
        evaluated = RecordEvaluate(req, req.reset || sharedFresh_, nr);
    }
    // Hand everything back read-only, whether or not anything ran - the layouts GL's wait names.
    Barrier(cmd_, output_.image, gen, ro, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT);
    vkEndCommandBuffer(cmd_);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &ready_;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &done_;
    vkResetFences(device_, 1, &fence_);
    if (vkQueueSubmit(queue_, 1, &si, fence_) != VK_SUCCESS) {
        // The pairing is broken now; the proxy times out and the next setup starts clean.
        Log("dlss5 host: zero-copy submit failed\n");
        evaluateFailed_ = true;
        return 0;
    }
    framePending_ = true;
    sharedFresh_ = false;
    if (!evaluated && !fakeNetwork_ && FeatureUsable(req.feature)) {
        Log("dlss5 host: %s evaluate failed (0x%08x) - giving up on it\n",
            req.feature == kDlss5FeatureDlaa ? "DLAA" : "DLSS-NR", (unsigned)nr);
        (req.feature == kDlss5FeatureDlaa ? dlaaFailed_ : evaluateFailed_) = true;
    }
    if (fakeSlow) {
        VkDevice device = device_;
        VkEvent gate = gate_;
        std::thread([device, gate] {
            Sleep(50);
            vkSetEvent(device, gate);
        }).detach();
    } else if (fakeNetwork_ && !fakeSkip) {
        WaitPending();  // tests read the probe now; speed is not the point there
        const float* pr = (const float*)probe_.mapped;
        control->probe[0] = pr[0];
        control->probe[1] = pr[1];
        control->probe[2] = pr[2];
        control->probe[3] = (float)req.feature;
    }
    return evaluated ? 2 : 1;  // `done` is signalled either way from here
}

bool ProcessThunk(void* user, const Dlss5Control& req, unsigned char* color, const float* depth,
                  const float* motion) {
    return ((DlssNrHost*)user)->Process(req, color, depth, motion);
}

int32_t GpuThunk(void* user, Dlss5Control* control) {
    return ((DlssNrHost*)user)->Gpu(control);
}

bool WritePpm(const char* path, const unsigned char* rgba, int w, int h) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; --y) {  // GL rows: bottom first in memory, top first in a PPM
        for (int x = 0; x < w; ++x) {
            fwrite(rgba + ((size_t)y * w + x) * 4, 1, 3, f);
        }
    }
    fclose(f);
    return true;
}

// --dlaa-jitter-check: which sign of the request's jitter DLAA wants, measured rather than read
// off documentation. An analytic hard-edged scene (a rotated checker) is "rendered" the way the
// game is under taa's jitter - each pixel sampled at its centre plus this frame's offset, in GL
// pixels with y up, exactly what the proxy reports as jitterPixels - and 32 frames go through
// the real DLAA via Process(), the same conversions the proxy's frames get. The result is
// compared with a 16x16-supersampled ground truth for each of the four sign combinations. The
// right one resolves the jitter into antialiasing; a wrong one smears.
float Halton(int index, int base) {
    float f = 1.0f, r = 0.0f;
    while (index > 0) {
        f /= (float)base;
        r += f * (float)(index % base);
        index /= base;
    }
    return r;
}

float CheckerScene(float x, float y) {
    const float c = cosf(0.23f), s = sinf(0.23f);
    float u = (x * c + y * s) / 3.7f;
    float v = (-x * s + y * c) / 3.7f;
    return (((int)floorf(u) + (int)floorf(v)) & 1) ? 0.9f : 0.1f;
}

int RunDlaaJitterCheck(int32_t feature) {
    const int w = 256, h = 256, frames = 32;
    DlssNrHost host;
    std::string error;
    if (!host.Init(error)) {
        Log("dlss5 host: %s\n", error.c_str());
        return 1;
    }
    std::vector<float> truth((size_t)w * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float sum = 0.0f;
            for (int sy = 0; sy < 16; ++sy) {
                for (int sx = 0; sx < 16; ++sx) {
                    sum += CheckerScene(x + (sx + 0.5f) / 16.0f, y + (sy + 0.5f) / 16.0f);
                }
            }
            truth[(size_t)y * w + x] = sum / 256.0f;
        }
    }
    auto meanError = [&](const std::vector<unsigned char>& rgba) {
        double sum = 0.0;
        int n = 0;
        for (int y = 16; y < h - 16; ++y) {
            for (int x = 16; x < w - 16; ++x) {
                sum += fabs(rgba[((size_t)y * w + x) * 4] / 255.0 - truth[(size_t)y * w + x]);
                ++n;
            }
        }
        return 255.0 * sum / n;
    };
    std::vector<unsigned char> color((size_t)w * h * 4);
    std::vector<float> depth((size_t)w * h, 0.5f);
    std::vector<float> motion((size_t)w * h * 2, 0.0f);
    auto render = [&](float jx, float jy) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                unsigned char v = (unsigned char)(255.0f * CheckerScene(x + 0.5f + jx, y + 0.5f + jy) + 0.5f);
                unsigned char* p = &color[((size_t)y * w + x) * 4];
                p[0] = p[1] = p[2] = v;
                p[3] = 255;
            }
        }
    };
    render(0.0f, 0.0f);
    Log("no jitter, no DLAA (aliased): mean |error| %.2f / 255\n", meanError(color));
    const int signs[4][2] = {{1, 1}, {1, -1}, {-1, 1}, {-1, -1}};
    for (const auto& sign : signs) {
        Dlss5Control req = {};
        req.width = w;
        req.height = h;
        req.feature = feature;
        req.intensity = 1.0f;
        req.toneStrength = 0.5f;
        req.structureStrength = 0.5f;
        double last = 0.0;
        bool ok = true;
        for (int f = 0; f < frames && ok; ++f) {
            float jx = Halton(f % 8 + 1, 2) - 0.5f;
            float jy = Halton(f % 8 + 1, 3) - 0.5f;
            render(jx, jy);
            req.jitterX = sign[0] * jx;
            req.jitterY = sign[1] * jy;
            req.reset = f == 0 ? 1 : 0;
            ok = host.Process(req, color.data(), depth.data(), motion.data());
            if (f >= frames - 8) last += meanError(color) / 8.0;
        }
        Log("jitter sign x%+d y%+d: %s, mean |error| over the last 8 frames %.2f / 255\n",
            sign[0], sign[1], ok ? "ok" : "FAILED", last);
    }
    return 0;
}

int RunOffline(const char* dumpPath, const char* outPath, int frames, int model,
               float intensity) {
    FrameDumpHeader header;
    unsigned char* color = nullptr;
    float* depth = nullptr;
    if (!ReadFrameDump(dumpPath, header, &color, &depth)) {
        Log("cannot read %s\n", dumpPath);
        return 1;
    }
    const int w = header.width, h = header.height;
    Log("dump %s: %dx%d\n", dumpPath, w, h);
    std::vector<unsigned char> original(color, color + (size_t)w * h * 4);
    std::vector<unsigned char> work;
    std::vector<float> motion((size_t)w * h * 2, 0.0f);  // a still camera

    DlssNrHost host;
    host.verbose_ = true;
    std::string error;
    if (!host.Init(error)) {
        Log("dlss5 host: %s\n", error.c_str());
        FreeFrameDump(color, depth);
        return 1;
    }
    Dlss5Control req = {};
    req.width = (uint32_t)w;
    req.height = (uint32_t)h;
    req.intensity = intensity;
    req.toneStrength = 0.5f;
    req.structureStrength = 0.5f;
    req.model = model;
    bool ok = false;
    for (int i = 0; i < frames; ++i) {
        work = original;  // each frame is the same input, as a static scene would be
        req.reset = i == 0 ? 1 : 0;
        LARGE_INTEGER t0, t1, freq;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        ok = host.Process(req, work.data(), depth, motion.data());
        QueryPerformanceCounter(&t1);
        Log("frame %d: %s, %.2f ms\n", i, ok ? "ok" : "FAILED",
            1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart);
        if (!ok) break;
    }
    if (ok) {
        double sum = 0.0;
        int maxDiff = 0;
        for (size_t i = 0; i < original.size(); i += 4) {
            for (int c = 0; c < 3; ++c) {
                int d = abs((int)work[i + c] - (int)original[i + c]);
                sum += d;
                if (d > maxDiff) maxDiff = d;
            }
        }
        Log("mean |out - in| = %.3f / 255, max %d\n", sum / ((double)w * h * 3), maxDiff);
        if (!WritePpm(outPath, work.data(), w, h)) {
            Log("cannot write %s\n", outPath);
            ok = false;
        } else {
            Log("wrote %s\n", outPath);
        }
    }
    FreeFrameDump(color, depth);
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* dump = nullptr;
    const char* out = "dlss5_out.ppm";
    int frames = 8;
    int model = 0;
    float intensity = 1.0f;
    long servePid = 0;
    const char* glUuid = nullptr;
    bool fakeNetwork = false;
    bool dlaaJitterCheck = false;
    int32_t jitterCheckFeature = kDlss5FeatureDlaa;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--serve") && i + 1 < argc) servePid = strtol(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) model = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--intensity") && i + 1 < argc) intensity = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--gl-uuid") && i + 1 < argc) glUuid = argv[++i];
        else if (!strcmp(argv[i], "--fake-network")) fakeNetwork = true;
        else if (!strcmp(argv[i], "--dlaa-jitter-check")) dlaaJitterCheck = true;
        else if (!strcmp(argv[i], "--jitter-check-nr")) jitterCheckFeature = kDlss5FeatureNeuralRendering;
    }

    if (dump) {
        return RunOffline(dump, out, frames, model, intensity);
    }
    if (dlaaJitterCheck) {
        return RunDlaaJitterCheck(jitterCheckFeature);
    }
    if (servePid <= 0) {
        fprintf(stderr, "usage: dlss5_host --serve <pid> | --dump <file> [--out <ppm>] "
                        "[--frames N] [--model 0..2] [--intensity I]\n");
        return 2;
    }

    // Launched with no console: log next to the exe, one file per game process.
    std::wstring logPath = ExeDirectory() + L"\\dlss5_host.log";
    FILE* f = _wfopen(logPath.c_str(), L"w");
    if (f) g_log = f;
    Log("dlss5 host: serving game process %ld\n", servePid);

    DlssNrHost host;
    host.fakeNetwork_ = fakeNetwork;
    if (glUuid && strlen(glUuid) == 2 * VK_UUID_SIZE) {
        host.hasGlUuid_ = true;
        for (int i = 0; i < VK_UUID_SIZE; ++i) {
            char byte[3] = {glUuid[2 * i], glUuid[2 * i + 1], 0};
            host.glUuid_[i] = (uint8_t)strtoul(byte, nullptr, 16);
        }
    }
    // For duplicating the shared set's handles into the game. Without it: CPU frames only.
    host.game_ = OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)servePid);
    std::string error;
    bool ok = host.Init(error);
    if (!ok) Log("dlss5 host: %s\n", error.c_str());
    int rc = Dlss5ServeGame((uint32_t)servePid, ok ? kDlss5HostReady : kDlss5HostFailed,
                            error.c_str(), ProcessThunk, &host, GpuThunk,
                            host.GpuCapable() ? 1 : 0);
    Log("dlss5 host: exiting (%d)\n", rc);
    return rc;
}
