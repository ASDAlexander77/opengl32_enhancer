// dlss5_host.exe - runs DLSS 5 (DLSS 3D-Guided Neural Rendering, "DLSS-NR") on a headless Vulkan
// device for the 32-bit OpenGL proxy. See include/dlss5_ipc.h for why this is a process of its own
// and for the shared-memory contract.
//
//   dlss5_host --serve <game pid>         what the proxy launches
//   dlss5_host --dump <file> --out <ppm>  offline: run a frame dump through DLSS-NR and write
//              [--frames N] [--model M]   the result, to check NGX works without a game at all
//              [--intensity I]
//
// The NGX calls follow native_ts_graphics' core/donut_interop.cpp (DlssNeuralRendering), minus
// NVRHI: one queue, one command buffer, a fence per frame, everything synchronous.

#include <windows.h>

#include <vulkan/vulkan.h>
#include <nvsdk_ngx_vk.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_defs_dlssnr.h>
#include <nvsdk_ngx_helpers_dlssnr_vk.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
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

    // Vulkan instance/device with what NGX asks for, NGX itself, and the DLSS-NR capability
    // check. On failure `error` says which step, in words a log reader can act on.
    bool Init(std::string& error);

    // Runs DLSS-NR over one frame in the dlss5_ipc.h layout (GL row order, y-up motion), in place.
    bool Process(const Dlss5Control& req, unsigned char* color, const float* depth,
                 const float* motion);

private:
    bool CreateSizedResources(uint32_t w, uint32_t h);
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
    NVSDK_NGX_Handle* feature_ = nullptr;
    bool evaluateFailed_ = false;

    uint32_t width_ = 0, height_ = 0;
    Image color_, output_, depth_, motion_;
    Buffer upload_, readback_;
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
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.vendorID == 0x10DE) {  // NVIDIA - NGX runs nowhere else
            physical_ = pd;
            Log("dlss5 host: GPU %s\n", props.deviceName);
            break;
        }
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
    Log("dlss5 host: NGX up, DLSS-NR available\n");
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
    if (vkCreateImage(device_, &ici, nullptr, &img.image) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, img.image, &req);
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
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
    DestroyImage(color_);
    DestroyImage(output_);
    DestroyImage(depth_);
    DestroyImage(motion_);
    DestroyBuffer(upload_);
    DestroyBuffer(readback_);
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
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    if (pool_) vkDestroyCommandPool(device_, pool_, nullptr);
    if (device_) vkDestroyDevice(device_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
    fence_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
}

bool DlssNrHost::BeginCommands() {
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
        !MakeBuffer(readback_, (VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        Log("dlss5 host: cannot allocate %ux%u resources\n", w, h);
        DestroySizedResources();
        return false;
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
    if (w != width_ || h != height_ || !feature_) {
        if (!CreateSizedResources(w, h)) return false;
        resized = true;
    }
    if (evaluateFailed_) return false;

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

    NVSDK_NGX_Resource_VK colorRes = Resource(color_, false);
    NVSDK_NGX_Resource_VK outputRes = Resource(output_, true);
    NVSDK_NGX_Resource_VK depthRes = Resource(depth_, false);
    NVSDK_NGX_Resource_VK motionRes = Resource(motion_, false);
    const NVSDK_NGX_Dimensions size = {w, h};
    NVSDK_NGX_VK_DLSSNR_Eval_Params p = {};
    p.pInColor = &colorRes;
    p.pInOutput = &outputRes;
    p.pInDepth = &depthRes;
    p.pInMVec = &motionRes;
    p.InEnabled = 1;
    p.InReset = (req.reset || resized) ? 1 : 0;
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
    NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_Parameter_Jitter_Offset_X, req.jitterX);
    NVSDK_NGX_Parameter_SetF(params_, NVSDK_NGX_Parameter_Jitter_Offset_Y, -req.jitterY);
    NVSDK_NGX_Result nr = NGX_VULKAN_EVALUATE_DLSSNR_EXT(cmd_, feature_, params_, &p);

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
        Log("dlss5 host: DLSS-NR evaluate failed (0x%08x, submit %d) - giving up on it\n",
            (unsigned)nr, submitted ? 1 : 0);
        evaluateFailed_ = true;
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

bool ProcessThunk(void* user, const Dlss5Control& req, unsigned char* color, const float* depth,
                  const float* motion) {
    return ((DlssNrHost*)user)->Process(req, color, depth, motion);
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
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--serve") && i + 1 < argc) servePid = strtol(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dump = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--model") && i + 1 < argc) model = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--intensity") && i + 1 < argc) intensity = (float)atof(argv[++i]);
    }

    if (dump) {
        return RunOffline(dump, out, frames, model, intensity);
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
    std::string error;
    bool ok = host.Init(error);
    if (!ok) Log("dlss5 host: %s\n", error.c_str());
    int rc = Dlss5ServeGame((uint32_t)servePid, ok ? kDlss5HostReady : kDlss5HostFailed,
                            error.c_str(), ProcessThunk, &host);
    Log("dlss5 host: exiting (%d)\n", rc);
    return rc;
}
