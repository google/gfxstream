// Copyright 2018 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
#pragma once

#ifdef __ANDROID__
#include <android/hardware_buffer.h>
#endif

#include <GLES2/gl2.h>
#include <vulkan/vulkan.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vk_vvl_configuration.h"

#include "color_buffer_vk.h"
#include "compositor_vk.h"
#include "debug_utils_helper.h"
#include "device_lost_helper.h"
#include "display_vk.h"
#include "external_memory.h"
#include "gfxstream/ManagedDescriptor.h"
#include "gfxstream/Optional.h"
#include "gfxstream/ThreadAnnotations.h"
#include "gfxstream/host/GfxApiLogger.h"
#include "gfxstream/host/RenderDoc.h"
#include "gfxstream/host/external_object_manager.h"
#include "gfxstream/host/features.h"
#include "gfxstream/host/framework_formats.h"
#include "gfxstream/host/gfxstream_format.h"
#include "gfxstream/host/global_state.h"
#include "gfxstream/host/vk_enums.h"
#include "gfxstream/memory/UdmabufCreator.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer-unstable.h"
#include "gfxstream/virtio-gpu-gfxstream-renderer.h"
#include "goldfish_vk_private_defs.h"
#include "render-utils/Renderer.h"
#include "vk_format_support.h"
#include "vk_utils.h"

#if defined(_WIN32)
typedef void* HANDLE;
// External sync objects are HANDLE on Windows
typedef HANDLE VK_EXT_SYNC_HANDLE;
// corresponds to INVALID_HANDLE_VALUE
#define VK_EXT_SYNC_HANDLE_INVALID (VK_EXT_SYNC_HANDLE)(uintptr_t)(-1)
#else
// External sync objects are fd's on other POSIX systems
typedef int VK_EXT_SYNC_HANDLE;
#define VK_EXT_SYNC_HANDLE_INVALID (-1)
#endif

#ifdef __APPLE__
// MTLTexture_id or MTLBuffer_id for external resource handles
typedef void* MTLResource_id;
#endif

namespace gfxstream {
namespace host {
namespace vk {

using gfxstream::base::UdmabufCreator;

struct VulkanDispatch;

// Returns a consistent answer for which memory type index is best for staging
// memory. This is not the simplest thing in the world because even if a memory
// type index is host visible, that doesn't mean a VkBuffer is allowed to be
// associated with it.
bool getStagingMemoryTypeIndex(VulkanDispatch* vk, VkDevice device,
                               const VkPhysicalDeviceMemoryProperties* memProps,
                               const VkMemoryRequirements& memReqs,
                               uint32_t* typeIndex);

enum class AstcEmulationMode {
    Disabled,  // No ASTC emulation (ie: ASTC not supported unless the GPU supports it natively)
    Cpu,       // Decompress ASTC textures on the CPU
    Gpu,       // Decompress ASTC textures on the GPU
};

#ifdef __ANDROID__
// The AHardwareBuffer_Desc fields that determine an AHB's allocation and property-query result.
// Shared between deferred-layout caching and pending-AHB adoption so a guest image probe and the
// corresponding ColorBuffer allocation compute identical keys.
struct AhbShapeKey {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t layers = 1;
    uint32_t ahbFormat = 0;
    uint64_t ahbUsage = 0;

    bool operator==(const AhbShapeKey& other) const {
        return width == other.width && height == other.height && layers == other.layers &&
               ahbFormat == other.ahbFormat && ahbUsage == other.ahbUsage;
    }
};
struct AhbShapeKeyHash {
    size_t operator()(const AhbShapeKey& key) const {
        return (static_cast<size_t>(key.width) << 48) ^ (static_cast<size_t>(key.height) << 32) ^
               (static_cast<size_t>(key.layers) << 24) ^
               (static_cast<size_t>(key.ahbFormat) << 16) ^ static_cast<size_t>(key.ahbUsage);
    }
};

struct CachedAhbLayout {
    VkDeviceSize size = 0;
    VkDeviceSize alignment = 1;
    uint32_t memoryTypeBits = 0;
    VkDeviceSize rowPitch = 0;
};

bool IsDeferredLayoutAhbSupported(const VkImageCreateInfo* imageCreateInfo);
#endif

std::optional<ExternalHandleInfo> dupExternalMemory(std::optional<ExternalHandleInfo> handleInfo);

// Global state that holds a global Vulkan instance along with globally
// exported memory allocations + images. This is in order to service things
// like AndroidHardwareBuffer/FuchsiaImagePipeHandle. Each such allocation is
// associated with a ColorBuffer handle, and depending on host-side support for
// GL_EXT_memory_object, also be able to zero-copy render into and readback
// with the traditional GL pipeline.
class VkEmulation {
   public:
    ~VkEmulation();

    static std::unique_ptr<VkEmulation> create(VulkanDispatch* vk,
                                               gfxstream::host::GlobalState* globalState,
                                               const gfxstream::host::FeatureSet& features);

    struct Features {
        bool glInteropSupported = false;
        bool deferredCommands = false;
        bool createResourceWithRequirements = false;
        bool useVulkanComposition = false;
        bool useVulkanNativeSwapchain = false;
        std::unique_ptr<gfxstream::host::RenderDocWithMultipleVkInstances> guestRenderDoc = nullptr;
        bool enableYcbcrEmulation = false;
        bool guestVulkanOnly = false;
        bool useDedicatedAllocations = false;
        uint32_t guestVulkanMaxApiVersion = VK_API_VERSION_1_4;
        bool enableProtectedMemoryEmulation;
    };
    void initFeatures(Features features);

    // Bounded fence wait helper for internal VkEmulation transfers/barriers.
    // Retries transient VK_TIMEOUT without calling unbounded vkQueueWaitIdle()
    // under VkEmulation::mMutex, and stops immediately on non-timeout errors
    // such as VK_ERROR_DEVICE_LOST.
    static VkResult waitForInternalFence(const VulkanDispatch* vk, VkDevice device, VkFence fence,
                                         const char* callerName, uint32_t resourceHandle);
    static VkResult waitForInternalFence(const VulkanDispatch* vk, VkDevice device, VkFence fence,
                                         const char* callerName, uint32_t resourceHandle,
                                         uint64_t initialTimeoutNs, uint64_t retryTimeoutNs,
                                         uint32_t maxRetries);

    bool isYcbcrEmulationEnabled() const;

    bool isEtc2EmulationEnabled() const;

    bool isProtectedMemoryEmulationEnabled() const;

    bool deferredCommandsEnabled() const;
    bool createResourcesWithRequirementsEnabled() const;

    bool supportsExternalMemoryCapabilities() const;
    bool supportsExternalSemaphoreCapabilities() const;
    bool supportsExternalFenceCapabilities() const;
    bool supportsSurfaces() const;
    bool supportsMoltenVk() const;
    bool supportsPortabilityEnumeration() const;

    bool supportsGetPhysicalDeviceProperties2() const;

    bool supportsPhysicalDeviceIDProperties() const;

    std::optional<std::array<uint8_t, VK_UUID_SIZE>> getDeviceUuid();
    std::optional<std::array<uint8_t, VK_UUID_SIZE>> getDriverUuid();
    VulkanInfo getVulkanInfo(uint32_t memoryTypeIndex);

    bool supportsPrivateData() const;

    bool supportsFrameBoundary() const;

    bool supportsExternalMemoryImport() const;
    bool supportsExternalMemoryExport() const;

    bool supportsDmaBuf() const;

    bool supportsDrmFormatModifier() const;

    bool supportsExternalMemoryHostProperties() const;

    bool isSwapchainEnabled() const;

    bool isLavapipe() const;
    bool isImg() const;
    bool isArm() const;

    bool isShaderFloatControls2Disabled() const;

    std::optional<VkPhysicalDeviceRobustness2FeaturesEXT> getRobustness2Features() const;

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT externalMemoryHostProperties() const;

    bool isGuestVulkanOnly() const;

    bool isGlInteropSupported() const;

    std::unique_ptr<VVLContext> createVVLContext(
        const std::string& appName, const std::string& engineName,
        VkDebugUtilsMessengerCreateInfoEXT* outCreateInfo = nullptr) const;

    bool commandBufferCheckpointsEnabled() const;

    bool supportsSamplerYcbcrConversion() const;

    bool debugUtilsEnabled() const;

    DebugUtilsHelper& getDebugUtilsHelper();

    DeviceLostHelper& getDeviceLostHelper();

    const gfxstream::host::FeatureSet& getFeatures() const;

    gfxstream::host::GlobalState* getGlobalState() const;

    AstcEmulationMode getAstcLdrEmulationMode() const;

    gfxstream::host::RenderDocWithMultipleVkInstances* getRenderDoc();

    Compositor* getCompositor();

    DisplayVk* getDisplay();

    UdmabufCreator* getUdmabufCreator();

    VkInstance getInstance();
    VulkanDispatch* getGlobalVkDispatch() const { return mGvk; }

    std::string getGpuVendor() const;
    std::string getGpuName() const;
    std::string getGpuDriverVersion() const;
    std::string getGpuDriverInfo() const;
    std::string getGpuVersionString() const;
    std::string getInstanceExtensionsString() const;
    std::string getDeviceExtensionsString() const;
    bool getVulkanEmulationDeviceInfo(char** device_name, char** driver_info,
                                      uint32_t* driver_version, uint32_t* api_version,
                                      uint32_t* vendor_id, uint32_t* device_id,
                                      uint32_t* device_type, uint64_t* device_memory);

    const VkPhysicalDeviceProperties getPhysicalDeviceProperties() const;

    host::RepresentativeColorBufferMemoryTypeInfo getRepresentativeColorBufferMemoryTypeInfo()
        const;

    void onVkDeviceLost();

    VkExternalMemoryHandleTypeFlagBits getDefaultExternalMemoryHandleType();
    VkExternalMemoryHandleTypeFlagBits getExternalMemoryHandleTypeForFormat(VkFormat format) const;
    std::optional<VkImageTiling> getDmaBufFallbackTilingForFormat(VkFormat format) const;

    void appendExternalMemoryModeDeviceExtensions(std::vector<const char*>& outDeviceExtensions);
    ExternalMemory::Mode getExternalMemoryMode() const;
    bool supportsExternalMemory() {
        return (getExternalMemoryMode() != ExternalMemory::Mode::NotSupported);
    }

    std::unique_ptr<DisplaySurface> createDisplaySurface(FBNativeWindowType window,
                                                                    uint32_t width,
                                                                    uint32_t height);

    // ColorBuffer operations

    bool getColorBufferShareInfo(uint32_t colorBufferHandle, bool* glExported,
                                 bool* externalMemoryCompatible);

    bool getColorBufferAllocationInfo(uint32_t colorBufferHandle, VkDeviceSize* outSize,
                                      uint32_t* outMemoryTypeIndex, bool* outMemoryIsDedicatedAlloc,
                                      void** outMappedPtr);
    std::optional<VulkanInfo> getColorBufferVulkanInfo(uint32_t colorBufferHandle);
    // Like getColorBufferAllocationInfo(), but if the ColorBuffer is not registered yet,
    // blocks the calling thread for up to `timeout` until importColorBuffer() adds it.
    // Returns false on timeout, or without waiting further once setShuttingDown() has run.
    bool waitForImportedColorBufferAllocationInfo(uint32_t colorBufferHandle, VkDeviceSize* outSize,
                                                  uint32_t* outMemoryTypeIndex,
                                                  bool* outMemoryIsDedicatedAlloc,
                                                  void** outMappedPtr,
                                                  std::chrono::milliseconds timeout);
    // Marks this VkEmulation as shutting down (one-way) and wakes every thread blocked in
    // waitForImportedColorBufferAllocationInfo().
    void setShuttingDown();

    /// Callback invoked with no VkEmulation mutex held when a ColorBuffer or Buffer handle is
    /// not yet registered in this process. Returns 0 after importing |handle|, or negative errno.
    using MissingResourceCallback = int (*)(void* userData, uint32_t handle);

    /// Registers or clears (when |cb| is nullptr) the missing-resource callback. Clearing or
    /// replacing waits for any in-flight callback invocations to finish and must not be called
    /// from inside the callback itself. Thread-safe.
    void setMissingResourceCallback(MissingResourceCallback cb, void* userData);

    /// Invokes the registered missing-resource callback (if any) for |handle| without holding
    /// any VkEmulation mutex. Deduplicates concurrent requests for the same |handle| while
    /// allowing distinct handles to run concurrently. Must not be called while holding
    /// VkEmulation::mMutex or VkDecoderGlobalState::mMutex. Returns true if |handle| is already
    /// present or the callback reported success (0).
    bool tryImportMissingResource(uint32_t handle);

    // Returns the VkImageTiling of ColorBuffer |colorBufferHandle|'s image, or std::nullopt if
    // the ColorBuffer is unknown. Thread-safe.
    std::optional<VkImageTiling> getColorBufferTiling(uint32_t colorBufferHandle);

    std::unique_ptr<VkImageCreateInfo> generateColorBufferVkImageCreateInfo(VkFormat format,
                                                                            uint32_t width,
                                                                            uint32_t height,
                                                                            VkImageTiling tiling,
                                                                            uint32_t mipLevels);

    bool isFormatSupported(GfxstreamFormat format);

    bool createVkColorBuffer(uint32_t width, uint32_t height, GfxstreamFormat format, uint32_t colorBufferHandle,
                             bool vulkanOnly, uint32_t memoryProperty, uint32_t mipLevels);

    bool teardownVkColorBuffer(uint32_t colorBufferHandle);

    struct ExternalMemoryInfo {
        // Input fields
        VkDeviceSize size;
        uint32_t typeIndex;

        // Output fields
        VkDeviceMemory memory = VK_NULL_HANDLE;

        // host-mapping fields
        // host virtual address (hva).
        void* mappedPtr = nullptr;
        // host virtual address, aligned to 4KB page.
        void* pageAlignedHva = nullptr;
        // the offset of |mappedPtr| off its memory page.
        uint32_t pageOffset = 0u;
        // the offset set in |vkBindImageMemory| or |vkBindBufferMemory|.
        uint32_t bindOffset = 0u;
        // the size of all the pages the memory uses.
        size_t sizeToPage = 0u;
        // guest physical address.
        uintptr_t gpa = 0u;

        std::optional<ExternalHandleInfo> handleInfo = std::nullopt;
#ifdef __APPLE__
        // This is used as an external handle with ExternalMemory::Mode::Metal
        MTLResource_id externalMetalHandle = nullptr;
#endif
#if defined(__QNX__)
        // Note: The stream handle is the parent of the buffer handle
        screen_stream_t qnxScreenStreamHandle = nullptr;
        screen_buffer_t qnxScreenBufferHandle = nullptr;
#endif

        // Used with ExternalMemory::Mode::HostAllocation
        // TODO: refactor to be able to change handle type based on external memory mode
        // and move it into ExternalHandleInfo to support external memory exports or use
        // mappedPtr directly instead, if that's guaranteed to be the same
        void* hostAllocationPtr = nullptr;

        bool dedicatedAllocation = false;
    };

    enum class VulkanMode {
        // Default: ColorBuffers can still be used with the existing GL-based
        // API.  Synchronization with (if it exists) Vulkan images happens on
        // every one of the GL-based API calls:
        //
        // rcReadColorBuffer
        // rcUpdateColorBuffer
        // rcBindTexture
        // rcBindRenderbuffer
        // rcFlushWindowColorBuffer
        //
        // either through explicit CPU copies or implicit in the host driver
        // if OpenGL interop is supported.
        //
        // When images are posted (rcFBPost),
        // eglSwapBuffers is used, even if that requires a CPU readback.

        Default = 0,

        // VulkanOnly: It is assumed that the guest interacts entirely with
        // the underlying Vulkan image in the guest and does not use the
        // GL-based API.  This means we can assume those APIs are not called:
        //
        // rcReadColorBuffer
        // rcUpdateColorBuffer
        // rcBindTexture
        // rcBindRenderbuffer
        // rcFlushWindowColorBuffer
        //
        // and thus we skip a lot of GL/Vk synchronization.
        //
        // When images are posted, eglSwapBuffers is only used if OpenGL
        // interop is supported. If OpenGL interop is not supported, then we
        // use a host platform-specific Vulkan swapchain to display the
        // results.

        VulkanOnly = 1,
    };

    struct ColorBufferInfo {
        ExternalMemoryInfo memory;

        uint32_t handle;
        uint32_t width;
        uint32_t height;
        GfxstreamFormat format;
        // May be different than `format` if the host Vulkan driver does not
        // directly support `format` (e.g. emulating RGB888 with RGBA8888).
        GfxstreamFormat internalFormat;

        uint32_t memoryProperty;
        bool initialized = false;

        VkImage image = VK_NULL_HANDLE;
        VkImageView imageView = VK_NULL_HANDLE;
        VkImageCreateInfo imageCreateInfoShallow = {};
        VkMemoryRequirements imageMemReqs = {};

        VkImageLayout currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t currentQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;

        bool glExported = false;
        bool externalMemoryCompatible = false;
        bool useDmaBufBacking = false;
        bool dmaBufExportable = false;

        VulkanMode vulkanMode = VulkanMode::Default;
    };

    bool allocExternalMemory(
        VulkanDispatch* vk, ExternalMemoryInfo* info,
        gfxstream::base::Optional<uint64_t> deviceAlignment = gfxstream::base::kNullopt,
        gfxstream::base::Optional<VkBuffer> bufferForDedicatedAllocation =
            gfxstream::base::kNullopt,
        gfxstream::base::Optional<VkImage> imageForDedicatedAllocation = gfxstream::base::kNullopt,
        gfxstream::base::Optional<ColorBufferInfo*> colorBufferInfo = gfxstream::base::kNullopt);

    bool importExternalMemory(VulkanDispatch* vk, VkDevice targetDevice,
                              const ExternalMemoryInfo* info,
                              VkMemoryDedicatedAllocateInfo* dedicatedAllocInfo,
                              VkDeviceMemory* out);

    std::optional<VkEmulation::ColorBufferInfo> getColorBufferInfo(uint32_t colorBufferHandle);

    struct BufferInfo {
        ExternalMemoryInfo memory;
        uint32_t handle;

        VkDeviceSize size;
        VkBufferCreateFlags createFlags;
        VkBufferUsageFlags usageFlags;
        VkSharingMode sharingMode;

        VkBuffer buffer = VK_NULL_HANDLE;

        bool glExported = false;
        VulkanMode vulkanMode = VulkanMode::Default;
    };

    std::optional<ExternalHandleInfo> dupColorBufferExtMemoryHandle(uint32_t colorBufferHandle);
#if defined(__ANDROID__)
    // Like dupColorBufferExtMemoryHandle(), but acquires an AHardwareBuffer reference while
    // holding mMutex for STREAM_HANDLE_TYPE_PLATFORM_AHB handles. Callers must release the
    // returned AHardwareBuffer reference once import completes.
    std::optional<ExternalHandleInfo> acquireColorBufferExtMemoryHandle(uint32_t colorBufferHandle);
#endif
    void* getColorBufferHostPointer(uint32_t colorBuffer);
#ifdef __APPLE__
    MTLResource_id getColorBufferMetalMemoryHandle(uint32_t colorBufferHandle);
#endif
#if defined(__QNX__)
    screen_buffer_t getColorBufferScreenBufferQnxHandle(uint32_t colorBufferHandle);
#endif

    struct VkColorBufferMemoryExport {
        ExternalHandleInfo handleInfo;
        uint64_t size = 0;
        bool linearTiling = false;
        bool dedicatedAllocation = false;
    };
    std::optional<VkColorBufferMemoryExport> exportColorBufferMemory(uint32_t colorBufferHandle);
    void setColorBufferGlExported(uint32_t colorBufferHandle, bool glExported);

    bool setColorBufferVulkanMode(uint32_t colorBufferHandle, uint32_t vulkanMode);
    int32_t mapGpaToBufferHandle(uint32_t bufferHandle, uint64_t gpa, uint64_t size = 0);

    bool colorBufferNeedsUpdateBetweenGlAndVk(uint32_t colorBufferHandle);

    bool readColorBufferToBytes(uint32_t colorBufferHandle, std::vector<uint8_t>* bytes);
    bool readColorBufferToBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y, uint32_t w,
                                uint32_t h, void* outPixels, uint64_t outPixelsSize);
    bool readColorBufferPixelsScaled(uint32_t colorBufferHandle, int pixelsWidth, int pixelsHeight,
                                     GFXSTREAM_ROTATION pixelsRotation, const Rect& rect,
                                     GfxstreamFormat pixelsFormat, void* outPixels,
                                     const std::optional<std::array<float, 16>>& colorTransform);

    bool updateColorBufferFromBytes(uint32_t colorBufferHandle, const std::vector<uint8_t>& bytes);
    bool updateColorBufferFromBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y, uint32_t w,
                                    uint32_t h, const void* pixels);
    bool updateColorBufferFromBytes(uint32_t colorBufferHandle, uint32_t x, uint32_t y, uint32_t w,
                                    uint32_t h, const void* pixels, size_t pixelsSize);
    bool clearColorBuffer(uint32_t colorBufferHandle);

    // Data buffer operations
    bool getBufferAllocationInfo(uint32_t bufferHandle, VkDeviceSize* outSize,
                                 uint32_t* outMemoryTypeIndex, bool* outMemoryIsDedicatedAlloc);
    std::optional<VulkanInfo> getBufferVulkanInfo(uint32_t bufferHandle);

    bool setupVkBuffer(uint64_t size, uint32_t bufferHandle, bool vulkanOnly = false,
                       uint32_t memoryProperty = 0);
    bool teardownVkBuffer(uint32_t bufferHandle);

    bool importBuffer(uint32_t handle, const struct ::stream_renderer_handle* importHandle,
                      const struct ::stream_renderer_import_data* importData);
    bool importColorBuffer(uint32_t handle, const struct ::stream_renderer_handle* importHandle,
                           const struct ::stream_renderer_import_data* importData);

    std::optional<ExternalHandleInfo> dupBufferExtMemoryHandle(uint32_t bufferHandle);
    void* getBufferHostPointer(uint32_t bufferHandle);
#ifdef __APPLE__
    MTLResource_id getBufferMetalMemoryHandle(uint32_t bufferHandle);
    MTLResource_id getMtlResourceFromVkDeviceMemory(VulkanDispatch* vk, VkDeviceMemory memory);
#endif

    bool readBufferToBytes(uint32_t bufferHandle, uint64_t offset, uint64_t size, void* outBytes);
    bool updateBufferFromBytes(uint32_t bufferHandle, uint64_t offset, uint64_t size,
                               const void* bytes);

    VkExternalMemoryHandleTypeFlags transformExternalMemoryHandleTypeFlags_tohost(
        VkExternalMemoryHandleTypeFlags bits);

    VkExternalMemoryHandleTypeFlags transformExternalMemoryHandleTypeFlags_fromhost(
        VkExternalMemoryHandleTypeFlags hostBits,
        VkExternalMemoryHandleTypeFlags wantedGuestHandleType);

    VkExternalMemoryProperties transformExternalMemoryProperties_tohost(
        VkExternalMemoryProperties props);

    VkExternalMemoryProperties transformExternalMemoryProperties_fromhost(
        VkExternalMemoryProperties props, VkExternalMemoryHandleTypeFlags wantedGuestHandleType);

    void setColorBufferCurrentLayout(uint32_t colorBufferHandle, VkImageLayout);

    VkImageLayout getColorBufferCurrentLayout(uint32_t colorBufferHandle);

    bool needsImageLayoutAdjustment() const;
    VkImageLayout adjustImageLayout(VkImageLayout layout) const;

    void releaseColorBufferForGuestUse(uint32_t colorBufferHandle);

    std::unique_ptr<ColorBufferVkImageInfo> prepareColorBufferForComposition(
        uint32_t colorBufferHandle, bool colorBufferIsTarget);
    std::unique_ptr<ColorBufferVkImageInfo> prepareColorBufferForDisplay(
        uint32_t colorBufferHandle);
    void updateColorBufferLayoutAndQueue(uint32_t colorBufferHandle, VkImageLayout layout,
                                         uint32_t queueFamilyIndex);

    void applyApiVersionLimits(uint32_t& apiVersion) const {
        if (apiVersion > mGuestVulkanMaxApiVersion) {
            apiVersion = mGuestVulkanMaxApiVersion;
        }
    }

    uint32_t vulkanInstanceVersion() const;

#ifdef __ANDROID__
    std::optional<CachedAhbLayout> findCachedDeferredLayout(
        const VkImageCreateInfo* imageCreateInfo) const;
    void recordCachedDeferredLayout(const VkImageCreateInfo* imageCreateInfo,
                                    const CachedAhbLayout& layout);
    AHardwareBuffer* allocAhb(const VkImageCreateInfo* imageCreateInfo) const;

    // Takes ownership of |ahb|'s reference (without calling AHardwareBuffer_acquire) so a
    // matching ColorBuffer allocation can adopt it instead of allocating a second AHB. If an AHB
    // for the same shape is already pending, |ahb| is released immediately.
    void stashPendingDeferredLayoutAhb(const VkImageCreateInfo* imageCreateInfo,
                                       AHardwareBuffer* ahb);
#endif

   private:
    friend struct AndroidNativeBufferInfoTestPeer;
    VkEmulation() = default;

    std::optional<host::RepresentativeColorBufferMemoryTypeInfo>
    findRepresentativeColorBufferMemoryTypeIndexLocked() REQUIRES(mMutex);

    struct DeviceSupportInfo {
        bool hasGraphicsQueueFamily = false;
        bool hasComputeQueueFamily = false;
        bool supportsExternalMemoryImport = false;
        bool supportsExternalMemoryExport = false;
        bool supportsDmaBuf = false;
        bool supportsDriverProperties = false;
        bool supportsExternalMemoryHostProps = false;
        bool supportsSwapchain = false;
        bool isLavapipe = false;
        bool hasSamplerYcbcrConversionExtension = false;
        bool supportsSamplerYcbcrConversion = false;
        bool glInteropSupported = false;
        bool hasNvidiaDeviceDiagnosticCheckpointsExtension = false;
        bool supportsNvidiaDeviceDiagnosticCheckpoints = false;
        bool supportsPrivateData = false;
        bool supportsFrameBoundary = false;

        std::vector<VkExtensionProperties> extensions;

        std::vector<uint32_t> graphicsQueueFamilyIndices;
        std::vector<uint32_t> computeQueueFamilyIndices;

        VkPhysicalDeviceProperties physdevProps;
        VkPhysicalDeviceMemoryProperties memProps;
        VkPhysicalDeviceIDPropertiesKHR idProps;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT externalMemoryHostProps;
        ExternalMemory::Mode externalMemoryMode = ExternalMemory::Mode::Unknown;

        std::string driverVendor;
        std::string driverVersion;
        std::string driverInfo;

        // Set only if requested and supported
        std::optional<VkPhysicalDeviceRobustness2FeaturesEXT> robustness2Features;
    };

    std::optional<uint32_t> findValidMemoryTypeIndex(uint32_t requiredMemoryTypeBits,
                                                     VkMemoryPropertyFlags memoryProperty = 0) const;
    uint32_t getValidMemoryTypeIndex(uint32_t requiredMemoryTypeBits,
                                     VkMemoryPropertyFlags memoryProperty = 0);

    int getSelectedGpuIndex(const std::vector<DeviceSupportInfo>& deviceInfos);

    bool getColorBufferAllocationInfoLocked(uint32_t colorBufferHandle, VkDeviceSize* outSize,
                                            uint32_t* outMemoryTypeIndex,
                                            bool* outMemoryIsDedicatedAlloc, void** outMappedPtr)
        REQUIRES(mMutex);

    std::unique_ptr<VkImageCreateInfo> generateColorBufferVkImageCreateInfoLocked(
        VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling, uint32_t mipLevels)
        REQUIRES(mMutex);

    std::unique_ptr<VkImageCreateInfo> generateColorBufferVkImageCreateInfoLocked(
        VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling, uint32_t mipLevels,
        bool allowLinearFallback) REQUIRES(mMutex);

    std::optional<GfxstreamFormat> GetInternalFormatLocked(GfxstreamFormat format)
        REQUIRES(mMutex);

    bool createVkColorBufferLocked(uint32_t width, uint32_t height, GfxstreamFormat format,
                                   uint32_t colorBufferHandle,
                                   bool vulkanOnly, uint32_t memoryProperty, uint32_t mipLevels)
        REQUIRES(mMutex);

    bool teardownVkColorBufferLocked(uint32_t colorBufferHandle) REQUIRES(mMutex);

    bool colorBufferNeedsUpdateBetweenGlAndVk(const VkEmulation::ColorBufferInfo& colorBufferInfo);

    bool readColorBufferToBytesLocked(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                      uint32_t w, uint32_t h, void* outPixels,
                                      uint64_t outPixelsSize) REQUIRES(mMutex);

    bool updateColorBufferFromBytesLocked(uint32_t colorBufferHandle, uint32_t x, uint32_t y,
                                          uint32_t w, uint32_t h, const void* pixels,
                                          std::optional<size_t> inputPixelsSize,
                                          bool requireExactSize) REQUIRES(mMutex);

    VkResult waitAndResetCommandBufferFenceLocked(const char* callerName, uint32_t resourceHandle)
        REQUIRES(mMutex);

    std::tuple<VkCommandBuffer, VkFence> allocateQueueTransferCommandBufferLocked() REQUIRES(mMutex);

    void freeExternalMemoryLocked(VulkanDispatch* vk, ExternalMemoryInfo* info) REQUIRES(mMutex);

#ifdef __ANDROID__
    struct PreparedUdmabufImport {
        gfxstream::base::ManagedDescriptor importFd;
        gfxstream::base::ManagedDescriptor exportFd;
        VkDeviceSize size = 0;
        uint32_t memoryTypeIndex = 0;
    };
    std::optional<PreparedUdmabufImport> prepareUdmabufDmaBufImportLocked(
        VulkanDispatch* vk, ColorBufferInfo* cbInfoPtr, VkDeviceSize minSize);
#endif

    // Validates size, Vulkan device/driver UUID match, and memory type index for an imported
    // Buffer or ColorBuffer descriptor.
    bool validateImportedVulkanMetadataLocked(
        const char* resourceLabel, uint32_t handle,
        const struct ::stream_renderer_import_data* importData) const REQUIRES(mMutex);

    // Creates the external VkBuffer, imports its backing ExternalMemoryInfo, and binds it.
    // Rejects imports whose |importSize| is smaller than the VkBuffer memory requirements.
    // On failure, destroys any allocated Vulkan objects and restores |bufInfo->memory.size|.
    bool createAndBindImportedBufferLocked(uint32_t handle, uint32_t streamHandleType,
                                           VkDeviceSize importSize, BufferInfo* bufInfo)
        REQUIRES(mMutex);

    // Queries image memory requirements and whether the driver requires or prefers a dedicated
    // allocation for the imported VkImage.
    void queryImportedImageMemoryRequirementsLocked(VulkanDispatch* vk, VkImage image,
                                                    VkMemoryRequirements* outReqs,
                                                    bool* outRequiresDedicated,
                                                    bool* outPrefersDedicated) const
        REQUIRES(mMutex);

    // Creates a VkImageView for an imported ColorBuffer, attaching a YCbCr sampler conversion
    // when required by the image's VkFormat. Returns VK_NULL_HANDLE on failure.
    VkImageView createImportedColorBufferImageViewLocked(VulkanDispatch* vk, uint32_t handle,
                                                         GfxstreamFormat format,
                                                         const ColorBufferInfo& cbInfo)
        REQUIRES(mMutex);

    // Creates the external VkImage, imports and binds its backing memory, maps host-visible
    // memory when needed, creates the VkImageView, and sets initial external layout/queue state.
    bool createAndBindImportedColorBufferImageLocked(uint32_t handle, uint32_t streamHandleType,
                                                     VkDeviceSize importSize, bool isHostVisible,
                                                     bool allowDrmModifierFallback,
                                                     ColorBufferInfo* cbInfo) REQUIRES(mMutex);

    bool readColorBufferPixelsScaledGpu(uint32_t colorBufferHandle, int pixelsWidth,
                                        int pixelsHeight, GFXSTREAM_ROTATION pixelsRotation,
                                        const Rect& rect, GfxstreamFormat pixelsFormat,
                                        void* outPixels,
                                        const std::optional<std::array<float, 16>>& colorTransform);
    bool readColorBufferPixelsScaledCpu(uint32_t colorBufferHandle, int pixelsWidth,
                                        int pixelsHeight, GFXSTREAM_ROTATION pixelsRotation,
                                        const Rect& rect, GfxstreamFormat pixelsFormat,
                                        void* outPixels,
                                        const std::optional<std::array<float, 16>>& colorTransform);

    void setFeatures(const gfxstream::host::FeatureSet& features);

    std::mutex mMutex;
    std::condition_variable mImportCv;
    bool mShuttingDown GUARDED_BY(mMutex) = false;

    gfxstream::host::GlobalState* m_globalState = nullptr;

    gfxstream::host::FeatureSet mFeatures;

    gfxstream::host::RepresentativeColorBufferMemoryTypeInfo
        mRepresentativeColorBufferMemoryTypeInfo;

    // Whether to use deferred command submission.
    bool mUseDeferredCommands = false;

    // Whether to fuse memory requirements getting with resource creation.
    bool mUseCreateResourcesWithRequirements = false;

    // RenderDoc integration for guest VkInstances.
    std::unique_ptr<gfxstream::host::RenderDocWithMultipleVkInstances> mGuestRenderDoc;

    // Whether to use ASTC emulation. Our current ASTC decoder implementation may lead to device
    // lost on certain device on Windows.
    AstcEmulationMode mAstcLdrEmulationMode = AstcEmulationMode::Disabled;

    // Whether to use ETC2 emulation.
    bool mEnableEtc2Emulation = false;

    // Whether to use Ycbcr emulation. If this feature is turned on, Ycbcr request will always use
    // the emulation path regardless of whether the host Vulkan driver actually supports Ycbcr
    // conversion or not.
    bool mEnableYcbcrEmulation = false;

    bool mGuestVulkanOnly = false;

    bool mUseDedicatedAllocations = false;

    // This represents the maximum vulkan api version that should be reported to the guest and is
    // not related to the host vulkan level available or used.
    uint32_t mGuestVulkanMaxApiVersion = VK_API_VERSION_1_3;

    bool mEnableProtectedMemoryEmulation = true;
    bool mSwapchainEnabled = false;

    // Instance and device for creating the system-wide shareable objects.
    VkInstance mInstance = VK_NULL_HANDLE;
    uint32_t mVulkanApiVersionInUse = 0;
    uint32_t mVulkanInstanceVersion = 0;
    std::vector<VkExtensionProperties> mInstanceExtensions;

    uint32_t mPhysicalDeviceIndex = 0;
    VkPhysicalDevice mPhysicalDevice = VK_NULL_HANDLE;

    VkDevice mDevice = VK_NULL_HANDLE;

    // Global, instance and device dispatch tables.
    VulkanDispatch* mGvk = nullptr;
    VulkanDispatch* mIvk = nullptr;
    VulkanDispatch* mDvk = nullptr;

    bool mInstanceSupportsPhysicalDeviceIDProperties = false;
    bool mInstanceSupportsGetPhysicalDeviceProperties2 = false;
    bool mInstanceSupportsExternalMemoryCapabilities = false;
    bool mInstanceSupportsExternalSemaphoreCapabilities = false;
    bool mInstanceSupportsExternalFenceCapabilities = false;
    bool mInstanceSupportsSurface = false;
#if defined(__APPLE__)
    bool mInstanceSupportsMoltenVK = false;
    bool mInstanceSupportsPortabilityEnumeration = false;
#else
    static const bool mInstanceSupportsMoltenVK = false;
    static const bool mInstanceSupportsPortabilityEnumeration = false;
#endif

    PFN_vkGetPhysicalDeviceImageFormatProperties2KHR mGetImageFormatProperties2Func = nullptr;
    PFN_vkGetPhysicalDeviceProperties2KHR mGetPhysicalDeviceProperties2Func = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 mGetPhysicalDeviceFeatures2Func = nullptr;

    bool mDebugUtilsAvailableAndRequested = false;
    DebugUtilsHelper mDebugUtilsHelper = DebugUtilsHelper::withUtilsDisabled();

    bool mCommandBufferCheckpointsSupportedAndRequested = false;
    DeviceLostHelper mDeviceLostHelper{};

    // Queue, command pool, and command buffer
    // for running commands to sync stuff system-wide.
    // TODO(b/197362803): Encapsulate host side VkQueue and the lock.
    VkQueue mQueue = VK_NULL_HANDLE;
    std::shared_ptr<gfxstream::base::Lock> mQueueLock = nullptr;
    uint32_t mQueueFamilyIndex = 0;

    VkCommandPool mCommandPool = VK_NULL_HANDLE;
    VkCommandBuffer mCommandBuffer = VK_NULL_HANDLE;
    VkFence mCommandBufferFence = VK_NULL_HANDLE;

    ImageSupport mImageSupportInfo = ImageSupport::GetDefaultUnpopulatedImageSupport();

    vk_util::YcbcrSamplerPool mYcbcrSamplerPool;

    // 128 mb staging buffer (really, just a few 4K frames or one 4k HDR frame)
    // ought to be big enough for anybody!
    static constexpr VkDeviceSize kDefaultStagingBufferSize = 128ULL * 1048576ULL;

    struct StagingBuffer {
        VkDeviceMemory mMemory = VK_NULL_HANDLE;
        VkBuffer mBuffer = VK_NULL_HANDLE;
        VkDeviceSize mAllocationSize;
        void* mMappedPtr = nullptr;
        bool mIsHostCoherent = false;

        bool create(VulkanDispatch* vk, VkDevice device,
            const VkPhysicalDeviceMemoryProperties* memProps,
            const DebugUtilsHelper& debugUtilsHelper,
            const VkDeviceSize size);
        void destroy(VulkanDispatch* dvk, VkDevice device);
    };

    // Track what is supported on whatever device was selected.
    DeviceSupportInfo mDeviceInfo;

    // Staging buffer to perform reads and updates on color buffers.
    StagingBuffer mStaging GUARDED_BY(mMutex);

    // ColorBuffers are intended to back the guest's shareable images.
    // For example:
    // Android: gralloc
    // Fuchsia: ImagePipeHandle
    // Linux: dmabuf
    std::unordered_map<uint32_t, ColorBufferInfo> mColorBuffers GUARDED_BY(mMutex);

    // Buffers are intended to back the guest's shareable Vulkan buffers.
    std::unordered_map<uint32_t, BufferInfo> mBuffers GUARDED_BY(mMutex);

    // Protects registration, clearing, and in-flight tracking of mMissingResourceCallback.
    // Released before invoking the callback itself so distinct handles run concurrently and no
    // VkEmulation mutex is held across the callback.
    // Lock order: mMissingResourceMutex is always acquired before mMutex (never while holding
    // mMutex).
    std::mutex mMissingResourceMutex;
    std::condition_variable mMissingResourceCv;
    MissingResourceCallback mMissingResourceCallback GUARDED_BY(mMissingResourceMutex) = nullptr;
    void* mMissingResourceUserData GUARDED_BY(mMissingResourceMutex) = nullptr;
    size_t mInFlightMissingResourceCalls GUARDED_BY(mMissingResourceMutex) = 0;
    std::unordered_set<uint32_t> mInFlightMissingResourceHandles GUARDED_BY(mMissingResourceMutex);

    // In order to support VK_KHR_external_memory_(fd|win32) we need also to
    // support the concept of plain external memories that are just memory and
    // not necessarily images. These are then intended to pass through to the
    // guest in some way, with 1:1 mapping between guest and host external
    // memory handles.
    std::unordered_map<uint32_t, ExternalMemoryInfo> mExternalMemories GUARDED_BY(mMutex);

#ifdef __ANDROID__
    AhbShapeKey computeAhbShapeKey(const VkImageCreateInfo* imageCreateInfo) const;
    AHardwareBuffer* takePendingDeferredLayoutAhb(const VkImageCreateInfo* imageCreateInfo);

    mutable std::mutex mDeferredLayoutMutex;
    std::unordered_map<AhbShapeKey, CachedAhbLayout, AhbShapeKeyHash> mDeferredLayoutCache
        GUARDED_BY(mDeferredLayoutMutex);
    // At most one unclaimed probe AHB per canonical AhbShapeKey (single-owned, refcount 1),
    // waiting for a matching ColorBuffer allocation to adopt in allocExternalMemory(). Any left
    // unclaimed are released at VkEmulation teardown.
    std::unordered_map<AhbShapeKey, AHardwareBuffer*, AhbShapeKeyHash> mPendingDeferredLayoutAhbs
        GUARDED_BY(mDeferredLayoutMutex);
#endif

    // The host keeps a set of occupied guest memory addresses to avoid a
    // host memory address mapped to guest twice.
    std::unordered_set<uint64_t> mOccupiedGpas GUARDED_BY(mMutex);

    // We can also consider using a single external memory object to back all
    // host visible allocations in the guest. This would save memory, but we
    // would also need to automatically add
    // VkExternalMemory(Image|Buffer)CreateInfo, or if it is already there, OR
    // it with the handle types on the host.
    // A rough sketch: Some memories/images/buffers in the guest
    // are backed by host visible memory:
    // There is already a virtual memory type for those things in the current
    // implementation. The guest doesn't know whether the pointer or the
    // VkDeviceMemory object is backed by host external or non external.
    // TODO: are all possible buffer / image usages compatible with
    // external backing?
    // TODO: try switching to this
    ExternalMemoryInfo mVirtualHostVisibleHeap;

    // Every command buffer in the pool is associated with a VkFence which is
    // signaled only if the command buffer completes.
    std::vector<std::tuple<VkCommandBuffer, VkFence>> mTransferQueueCommandBufferPool GUARDED_BY(mMutex);

    std::unique_ptr<CompositorVk> mCompositorVk;
    std::atomic<bool> mGpuScaledReadbackFailed = false;

    // The implementation for Vulkan native swapchain. Only initialized in initVkEmulationFeatures
    // if useVulkanNativeSwapchain is set.
    std::unique_ptr<DisplayVk> mDisplayVk;

    // UdmabufCreator
    std::unique_ptr<UdmabufCreator> mUdmabufCreator;

    std::optional<VVLConfiguration> mVVLConfig;
};

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
