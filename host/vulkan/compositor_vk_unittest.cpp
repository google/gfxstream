// Copyright 2025 The Android Open Source Project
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

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "compositor_vk.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <glm/gtx/matrix_transform_2d.hpp>
#include <memory>
#include <optional>
#include <unordered_set>

#include "color_buffer_vk.h"
#include "gfxstream/common/testing/graphics_test_environment.h"
#include "gfxstream/host/testing/VkTestUtils.h"
#include "gfxstream/image_utils.h"
#include "gfxstream/synchronization/Lock.h"
#include "gfxstream/system/System.h"
#include "vulkan/vk_format_support.h"
#include "vulkan/vk_utils.h"
#include "vulkan/vulkan_dispatch.h"

#ifdef BAZEL_CURRENT_REPOSITORY
#include "rules_cc/cc/runfiles/runfiles.h"
#endif

namespace gfxstream {
namespace host {
namespace vk {
namespace {

static constexpr const bool kDefaultSaveImageIfComparisonFailed = true;

std::string GetTestDataPath(const std::string& basename) {
#ifdef BAZEL_CURRENT_REPOSITORY
    // https://github.com/bazelbuild/rules_cc/blob/main/cc/runfiles/runfiles.h
    using rules_cc::cc::runfiles::Runfiles;
    static Runfiles* sRunfiles = []() -> Runfiles* {
        std::string error;
        auto* runfiles = Runfiles::CreateForTest(BAZEL_CURRENT_REPOSITORY, &error);
        if (runfiles == nullptr) {
            ADD_FAILURE() << "Failed to load runfiles: " << error;
            return nullptr;
        }
        return runfiles;
    }();
    if (sRunfiles == nullptr) {
        ADD_FAILURE() << "Testdata runfiles not available.";
        return "";
    }
    const std::vector<std::string> possiblePaths = {
        std::string("gfxstream/host/vulkan/testdata/") + basename,
        std::string("_main/host/vulkan/testdata/") + basename,
        std::string("host/vulkan/testdata/") + basename,
    };
    for (const std::string& possiblePath : possiblePaths) {
        const std::string path = sRunfiles->Rlocation(possiblePath);
        if (!path.empty() && std::filesystem::exists(path)) {
            return path;
        }
    }
    ADD_FAILURE() << "Failed to find " << basename << " testdata file.";
    return "";

#else
    const std::filesystem::path currentPath = gfxstream::base::getProgramDirectory();
    return (currentPath / "testdata" / basename).string();
#endif
}

static constexpr const uint32_t kColorBlack = 0xFF000000;
static constexpr const uint32_t kColorRed = 0xFF0000FF;
static constexpr const uint32_t kColorGreen = 0xFF00FF00;
static constexpr const uint32_t kDefaultImageWidth = 256;
static constexpr const uint32_t kDefaultImageHeight = 256;

class CompositorVkTest : public ::testing::Test {
   protected:
    using TargetImage = RenderResourceVk<VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT>;
    using SourceImage = RenderTextureVk;

    static void SetUpTestSuite() {
        ASSERT_THAT(gfxstream::testing::SetupGraphicsTestEnvironment(), ::testing::IsTrue())
            << "Failed to configured graphics test environment!";

        k_globalVk =
            vkDispatch(!gfxstream::testing::IsGraphicsTestEnvironmentProvidingVulkanDriver());
    }

    void SetUp() override {
        ASSERT_NE(k_globalVk, nullptr);
        createInstance();
        pickPhysicalDevice();
        createLogicalDevice();

        if (!supportsFeatures(TargetImage::k_vkFormat, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            GTEST_SKIP() << "Skipping test as format " << TargetImage::k_vkFormat
                         << " does not support VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT";
        }
        if (!supportsFeatures(SourceImage::k_vkFormat, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            GTEST_SKIP() << "Skipping test as format " << SourceImage::k_vkFormat
                         << " does not support VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT";
        }

        const VkCommandPoolCreateInfo commandPoolCi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = m_compositorQueueFamilyIndex,
        };
        ASSERT_EQ(k_vk->vkCreateCommandPool(m_vkDevice, &commandPoolCi, nullptr, &m_vkCommandPool),
                  VK_SUCCESS);

        k_vk->vkGetDeviceQueue(m_vkDevice, m_compositorQueueFamilyIndex, 0, &m_compositorVkQueue);
        ASSERT_NE(m_compositorVkQueue, VK_NULL_HANDLE);

        m_compositorVkQueueLock = std::make_shared<gfxstream::base::Lock>();

        if (m_samplerYcbcrConversionEnabled) {
            m_YcbcrSamplerPool.init(k_vk, k_vk, m_vkPhysicalDevice, m_vkDevice);
        }
    }

    void TearDown() override {
        m_allocatedImages.clear();
        m_YcbcrSamplerPool.destroy();
        if (k_vk != nullptr) {
            if (m_vkDevice != VK_NULL_HANDLE) {
                k_vk->vkDestroyCommandPool(m_vkDevice, m_vkCommandPool, nullptr);
                k_vk->vkDestroyDevice(m_vkDevice, nullptr);
                m_vkDevice = VK_NULL_HANDLE;
            }
            if (m_vkInstance != VK_NULL_HANDLE) {
                k_vk->vkDestroyInstance(m_vkInstance, nullptr);
                m_vkInstance = VK_NULL_HANDLE;
            }
        }
    }

    std::unique_ptr<CompositorVk> createCompositor() {
        return CompositorVk::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                    m_compositorVkQueueLock, m_compositorQueueFamilyIndex,
                                    /*maxFramesInFlight=*/3,
                                    &m_YcbcrSamplerPool,
                                    m_imageSupport,
                                    DebugUtilsHelper::withUtilsDisabled());
    }

    template <typename SourceOrTargetImage>
    std::unique_ptr<const SourceOrTargetImage> createImageWithColor(uint32_t sourceWidth,
                                                                    uint32_t sourceHeight,
                                                                    uint32_t sourceColor) {
        auto source =
            SourceOrTargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                        m_vkCommandPool, sourceWidth, sourceHeight);
        if (source == nullptr) {
            return nullptr;
        }

        std::vector<uint32_t> sourcePixels(sourceWidth * sourceHeight, sourceColor);
        if (!source->write(sourcePixels)) {
            return nullptr;
        }

        return source;
    }

    std::unique_ptr<const SourceImage> createSourceImageFromPng(const std::string& filename) {
        uint32_t sourceWidth;
        uint32_t sourceHeight;
        std::vector<uint32_t> sourcePixels;
        if (!LoadRGBAFromPng(filename, &sourceWidth, &sourceHeight, &sourcePixels)) {
            return nullptr;
        }

        auto source =
            SourceImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                m_vkCommandPool, sourceWidth, sourceHeight);
        if (source == nullptr) {
            return nullptr;
        }

        if (!source->write(sourcePixels)) {
            return nullptr;
        }

        return source;
    }

    bool isRGBAPixelNear(uint32_t actualPixel, uint32_t expectedPixel) {
        const uint8_t* actualRGBA = reinterpret_cast<const uint8_t*>(&actualPixel);
        const uint8_t* expectedRGBA = reinterpret_cast<const uint8_t*>(&expectedPixel);

        constexpr const uint32_t kRGBA8888Tolerance = 4;
        for (uint32_t channel = 0; channel < 4; channel++) {
            const uint8_t actualChannel = actualRGBA[channel];
            const uint8_t expectedChannel = expectedRGBA[channel];

            if ((std::max(actualChannel, expectedChannel) -
                 std::min(actualChannel, expectedChannel)) > kRGBA8888Tolerance) {
                return false;
            }
        }
        return true;
    }

    bool compareRGBAPixels(const uint32_t* actualPixels, const uint32_t* expectedPixels,
                           const uint32_t width, const uint32_t height) {
        bool comparisonFailed = false;

        uint32_t reportedIncorrectPixels = 0;
        constexpr const uint32_t kMaxReportedIncorrectPixels = 10;

        for (uint32_t y = 0; y < width; y++) {
            for (uint32_t x = 0; x < height; x++) {
                const uint32_t actualPixel = actualPixels[y * height + x];
                const uint32_t expectedPixel = expectedPixels[y * width + x];
                if (!isRGBAPixelNear(actualPixel, expectedPixel)) {
                    comparisonFailed = true;
                    if (reportedIncorrectPixels < kMaxReportedIncorrectPixels) {
                        reportedIncorrectPixels++;
                        const uint8_t* actualRGBA = reinterpret_cast<const uint8_t*>(&actualPixel);
                        const uint8_t* expectedRGBA =
                            reinterpret_cast<const uint8_t*>(&expectedPixel);
                        ADD_FAILURE()
                            << "Pixel comparison failed at (" << x << ", " << y << ") "
                            << " with actual "
                            << " r:" << static_cast<int>(actualRGBA[0])
                            << " g:" << static_cast<int>(actualRGBA[1])
                            << " b:" << static_cast<int>(actualRGBA[2])
                            << " a:" << static_cast<int>(actualRGBA[3]) << " but expected "
                            << " r:" << static_cast<int>(expectedRGBA[0])
                            << " g:" << static_cast<int>(expectedRGBA[1])
                            << " b:" << static_cast<int>(expectedRGBA[2])
                            << " a:" << static_cast<int>(expectedRGBA[3]);
                    }
                }
            }
        }
        return comparisonFailed;
    }

    void compareImageWithGoldenPng(const TargetImage* target, const std::string& filename,
                                   const bool saveImageIfComparisonFailed) {
        const uint32_t targetWidth = target->m_width;
        const uint32_t targetHeight = target->m_height;
        const auto targetPixelsOpt = target->read();
        ASSERT_TRUE(targetPixelsOpt.has_value());
        const auto& targetPixels = *targetPixelsOpt;

        uint32_t goldenWidth;
        uint32_t goldenHeight;
        std::vector<uint32_t> goldenPixels;
        const bool loadedGolden =
            LoadRGBAFromPng(filename, &goldenWidth, &goldenHeight, &goldenPixels);
        EXPECT_TRUE(loadedGolden) << "Failed to load golden image from " << filename;

        bool comparisonFailed = !loadedGolden;

        if (loadedGolden) {
            EXPECT_EQ(target->m_width, goldenWidth)
                << "Invalid width comparison with golden image from " << filename;
            EXPECT_EQ(target->m_height, goldenHeight)
                << "Invalid height comparison with golden image from " << filename;
            if (targetWidth != goldenWidth || targetHeight != goldenHeight) {
                comparisonFailed = true;
            }
            if (!comparisonFailed) {
                comparisonFailed = compareRGBAPixels(targetPixels.data(), goldenPixels.data(),
                                                     goldenWidth, goldenHeight);
            }
        }

        if (saveImageIfComparisonFailed && comparisonFailed) {
            const std::string output = (std::filesystem::temp_directory_path() /
                                        std::filesystem::path(filename).filename())
                                           .string();
            SaveRGBAToPng(targetWidth, targetHeight, targetPixels.data(), output);
            ADD_FAILURE() << "Saved composition result to " << output;
        }
    }

    template <typename SourceOrTargetImage>
    const ColorBufferVkImageInfo* createImageTransitionInfo(const SourceOrTargetImage* image) {
        static int sImageId = 0;

        auto ret = std::make_unique<ColorBufferVkImageInfo>();
        ret->id = sImageId++;
        ret->width = image->m_width;
        ret->height = image->m_height;
        ret->image = image->m_vkImage;
        ret->imageCreateInfoShallow = image->m_vkImageCreateInfo;
        ret->imageView = image->m_vkImageView;
        ret->imageFormat = SourceOrTargetImage::k_format;
        ret->preBorrowLayout = SourceOrTargetImage::k_vkImageLayout;
        ret->preBorrowQueueFamilyIndex = m_compositorQueueFamilyIndex;
        ret->postBorrowLayout = SourceOrTargetImage::k_vkImageLayout;
        ret->postBorrowQueueFamilyIndex = m_compositorQueueFamilyIndex;
        const auto* ptr = ret.get();
        m_allocatedImages.push_back(std::move(ret));
        return ptr;
    }

    void checkImageFilledWith(const TargetImage* image, uint32_t expectedColor) {
        auto actualPixelsOpt = image->read();
        ASSERT_TRUE(actualPixelsOpt.has_value());
        auto& actualPixels = *actualPixelsOpt;

        const std::vector<uint32_t> expectedPixels(image->numOfPixels(), expectedColor);
        compareRGBAPixels(actualPixels.data(), expectedPixels.data(), image->m_width,
                          image->m_height);
    }

    void fillImageWith(const TargetImage* image, uint32_t color) {
        const std::vector<uint32_t> pixels(image->numOfPixels(), color);
        ASSERT_TRUE(image->write(pixels)) << "Failed to fill image with color:" << color;
        checkImageFilledWith(image, color);
    }

    static const VulkanDispatch* k_globalVk;
    VulkanDispatch m_vkStorage = {};
    const VulkanDispatch* k_vk = nullptr;
    ImageSupport m_imageSupport = ImageSupport::GetDefaultUnpopulatedImageSupport();
    VkInstance m_vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice m_vkPhysicalDevice = VK_NULL_HANDLE;
    uint32_t m_compositorQueueFamilyIndex = 0;
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    VkCommandPool m_vkCommandPool = VK_NULL_HANDLE;
    VkQueue m_compositorVkQueue = VK_NULL_HANDLE;
    std::shared_ptr<gfxstream::base::Lock> m_compositorVkQueueLock;
    bool m_samplerYcbcrConversionEnabled = false;
    vk_util::YcbcrSamplerPool m_YcbcrSamplerPool;

   protected:
    std::vector<std::unique_ptr<ColorBufferVkImageInfo>> m_allocatedImages;

   private:
    void createInstance() {
        const VkApplicationInfo appInfo = {
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pNext = nullptr,
            .pApplicationName = "emulator CompositorVk unittest",
            .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
            .pEngineName = "No Engine",
            .engineVersion = VK_MAKE_VERSION(1, 0, 0),
            .apiVersion = VK_API_VERSION_1_1,
        };
        const VkInstanceCreateInfo instanceCi = {
            .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
            .pApplicationInfo = &appInfo,
            .enabledExtensionCount = 0,
            .ppEnabledExtensionNames = nullptr,
        };
        ASSERT_NE(k_globalVk->vkCreateInstance, nullptr);
        ASSERT_EQ(k_globalVk->vkCreateInstance(&instanceCi, nullptr, &m_vkInstance), VK_SUCCESS);
        ASSERT_NE(m_vkInstance, VK_NULL_HANDLE);
        init_vulkan_dispatch_from_instance(const_cast<VulkanDispatch*>(k_globalVk), m_vkInstance,
                                           &m_vkStorage);
        k_vk = &m_vkStorage;
    }

    void pickPhysicalDevice() {
        ASSERT_NE(m_vkInstance, VK_NULL_HANDLE);
        uint32_t physicalDeviceCount = 0;
        ASSERT_EQ(k_vk->vkEnumeratePhysicalDevices(m_vkInstance, &physicalDeviceCount, nullptr),
                  VK_SUCCESS);
        ASSERT_GT(physicalDeviceCount, (uint32_t)0);
        std::vector<VkPhysicalDevice> physicalDevices(physicalDeviceCount);
        ASSERT_EQ(k_vk->vkEnumeratePhysicalDevices(m_vkInstance, &physicalDeviceCount,
                                                   physicalDevices.data()),
                  VK_SUCCESS);
        for (const auto &device : physicalDevices) {
            uint32_t queueFamilyCount = 0;
            k_vk->vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);
            ASSERT_GT(queueFamilyCount, (uint32_t)0);
            std::vector<VkQueueFamilyProperties> queueFamilyProperties(queueFamilyCount);
            k_vk->vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount,
                                                           queueFamilyProperties.data());
            uint32_t queueFamilyIndex = 0;
            for (; queueFamilyIndex < queueFamilyCount; queueFamilyIndex++) {
                if (CompositorVk::queueSupportsComposition(
                        queueFamilyProperties[queueFamilyIndex])) {
                    break;
                }
            }
            if (queueFamilyIndex == queueFamilyCount) {
                continue;
            }

            m_compositorQueueFamilyIndex = queueFamilyIndex;
            m_vkPhysicalDevice = device;
            return;
        }
        FAIL() << "Can't find a suitable VkPhysicalDevice.";
    }

    void createLogicalDevice() {
        const float queuePriority = 1.0f;
        const VkDeviceQueueCreateInfo queueCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = m_compositorQueueFamilyIndex,
            .queueCount = 1,
            .pQueuePriorities = &queuePriority,
        };
        VkPhysicalDeviceSamplerYcbcrConversionFeatures supportedYcbcrFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
            .pNext = nullptr,
        };
        VkPhysicalDeviceFeatures2 supportedFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &supportedYcbcrFeatures,
        };
        k_vk->vkGetPhysicalDeviceFeatures2(m_vkPhysicalDevice, &supportedFeatures);
        m_samplerYcbcrConversionEnabled =
            (supportedYcbcrFeatures.samplerYcbcrConversion == VK_TRUE);

        VkPhysicalDeviceSamplerYcbcrConversionFeatures enabledYcbcrFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
            .pNext = nullptr,
            .samplerYcbcrConversion = supportedYcbcrFeatures.samplerYcbcrConversion,
        };
        const VkPhysicalDeviceFeatures2 features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = m_samplerYcbcrConversionEnabled ? &enabledYcbcrFeatures : nullptr,
        };
        const VkDeviceCreateInfo deviceCi = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
            .pNext = &features,
            .queueCreateInfoCount = 1,
            .pQueueCreateInfos = &queueCi,
            .enabledLayerCount = 0,
            .enabledExtensionCount = 0,
            .ppEnabledExtensionNames = nullptr,
        };
        ASSERT_EQ(k_vk->vkCreateDevice(m_vkPhysicalDevice, &deviceCi, nullptr, &m_vkDevice),
                  VK_SUCCESS);
        ASSERT_NE(m_vkDevice, VK_NULL_HANDLE);
    }

    bool supportsFeatures(VkFormat format, VkFormatFeatureFlags features) {
        VkFormatProperties formatProperties = {};
        k_vk->vkGetPhysicalDeviceFormatProperties(m_vkPhysicalDevice, format, &formatProperties);
        return (formatProperties.optimalTilingFeatures & features) == features;
    }
};

const VulkanDispatch* CompositorVkTest::k_globalVk = nullptr;

TEST_F(CompositorVkTest, QueueSupportsComposition) {
    VkQueueFamilyProperties properties = {};

    properties.queueFlags &= ~VK_QUEUE_GRAPHICS_BIT;
    ASSERT_FALSE(CompositorVk::queueSupportsComposition(properties));

    properties.queueFlags |= VK_QUEUE_GRAPHICS_BIT;
    ASSERT_TRUE(CompositorVk::queueSupportsComposition(properties));
}

TEST_F(CompositorVkTest, Init) { ASSERT_NE(createCompositor(), nullptr); }

// Verifies CompositorVk::create() rejects invalid parameters without crashing and sizes its
// immediate-mode descriptor pool using m_maxFramesInFlight even with only one format layout.
TEST_F(CompositorVkTest, CreateRejectsInvalidParamsAndSizesPoolWithEmptyYcbcrPool) {
    EXPECT_EQ(CompositorVk::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                   m_compositorVkQueueLock, m_compositorQueueFamilyIndex,
                                   /*maxFramesInFlight=*/0, &m_YcbcrSamplerPool, m_imageSupport,
                                   DebugUtilsHelper::withUtilsDisabled()),
              nullptr);
    EXPECT_EQ(CompositorVk::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                   /*queueLock=*/nullptr, m_compositorQueueFamilyIndex,
                                   /*maxFramesInFlight=*/3, &m_YcbcrSamplerPool, m_imageSupport,
                                   DebugUtilsHelper::withUtilsDisabled()),
              nullptr);
    EXPECT_EQ(CompositorVk::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                   m_compositorVkQueueLock, m_compositorQueueFamilyIndex,
                                   /*maxFramesInFlight=*/3, /*ycbcrSamplerPool=*/nullptr,
                                   m_imageSupport, DebugUtilsHelper::withUtilsDisabled()),
              nullptr);

    // An unpopulated YCbCr sampler pool leaves m_formatResources.size() == 1 (< maxFramesInFlight),
    // which previously under-allocated immediate-mode descriptors and failed with
    // VK_ERROR_OUT_OF_POOL_MEMORY.
    vk_util::YcbcrSamplerPool emptyYcbcrPool;
    auto compositor = CompositorVk::create(
        *k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue, m_compositorVkQueueLock,
        m_compositorQueueFamilyIndex, /*maxFramesInFlight=*/3, &emptyYcbcrPool, m_imageSupport,
        DebugUtilsHelper::withUtilsDisabled());
    ASSERT_NE(compositor, nullptr);
}

TEST_F(CompositorVkTest, EmptyCompositionShouldDrawABlackFrame) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    std::vector<std::unique_ptr<const TargetImage>> targets;
    constexpr const uint32_t kNumImages = 10;
    for (uint32_t i = 0; i < kNumImages; i++) {
        auto target =
            TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                m_vkCommandPool, kDefaultImageWidth, kDefaultImageHeight);
        ASSERT_NE(target, nullptr);
        fillImageWith(target.get(), kColorRed);
        targets.emplace_back(std::move(target));
    }

    for (uint32_t i = 0; i < kNumImages; i++) {
        const CompositionRequestVk compositionRequest = {
            .target = createImageTransitionInfo(targets[i].get()),
            .layers = {},  // Note: this is empty!
        };

        auto compositionCompleteWaitable = compositor->compose(compositionRequest);
        compositionCompleteWaitable.wait();
    }

    for (const auto& target : targets) {
        checkImageFilledWith(target.get(), kColorBlack);
    }
}

TEST_F(CompositorVkTest, SimpleComposition) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source = createSourceImageFromPng(GetTestDataPath("256x256_android.png"));
    ASSERT_NE(source, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, source->m_width, source->m_height);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 64,
                        .top = 32,
                        .right = 128,
                        .bottom = 160,
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(),
                              GetTestDataPath("256x256_golden_simple_composition.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, BlendPremultiplied) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source =
        createSourceImageFromPng(GetTestDataPath("256x256_android_with_transparency.png"));
    ASSERT_NE(source, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, source->m_width, source->m_height);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(),
                              GetTestDataPath("256x256_golden_blend_premultiplied.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, Crop) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source = createSourceImageFromPng(GetTestDataPath("256x256_android.png"));
    ASSERT_NE(source, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, source->m_width, source->m_height);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width) / 2.0f,
                        .bottom = static_cast<float>(source->m_height) / 2.0f,
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(), GetTestDataPath("256x256_golden_crop.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, SolidColor) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, 256, 256);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = nullptr,
        .props =
            {
                .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .alpha = 0.75f,
                .color =
                    {
                        .r = 255,
                        .g = 255,
                        .b = 0,
                        .a = 255,
                    },
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(), GetTestDataPath("256x256_golden_solid_color.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, SolidColorBelow) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source =
        createSourceImageFromPng(GetTestDataPath("256x256_android_with_transparency.png"));
    ASSERT_NE(source, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, source->m_width, source->m_height);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = nullptr,
        .props =
            {
                .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .alpha = 1.0f,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 255,
                        .a = 255,
                    },
            },
    });
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(), GetTestDataPath("256x256_golden_solid_color_below.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, SolidColorAbove) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source = createSourceImageFromPng(GetTestDataPath("256x256_android.png"));
    ASSERT_NE(source, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, source->m_width, source->m_height);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = nullptr,
        .props =
            {
                .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .alpha = 1.0f,
                .color =
                    {
                        .r = 0,
                        .g = 255,
                        .b = 0,
                        .a = 127,
                    },
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(), GetTestDataPath("256x256_golden_solid_color_above.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

TEST_F(CompositorVkTest, Transformations) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source = createSourceImageFromPng(GetTestDataPath("256x256_android.png"));
    ASSERT_NE(source, nullptr);

    CompositionRequestVk compositionRequest;
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 32,
                        .top = 32,
                        .right = 224,
                        .bottom = 224,
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    const std::unordered_map<hwc_transform_t, std::string> transformToGolden = {
        {HWC_TRANSFORM_NONE, "256x256_golden_transform_none.png"},
        {HWC_TRANSFORM_FLIP_H, "256x256_golden_transform_fliph.png"},
        {HWC_TRANSFORM_FLIP_V, "256x256_golden_transform_flipv.png"},
        {HWC_TRANSFORM_ROT_90, "256x256_golden_transform_rot90.png"},
        {HWC_TRANSFORM_ROT_180, "256x256_golden_transform_rot180.png"},
        {HWC_TRANSFORM_ROT_270, "256x256_golden_transform_rot270.png"},
        {HWC_TRANSFORM_FLIP_H_ROT_90, "256x256_golden_transform_fliphrot90.png"},
        {HWC_TRANSFORM_FLIP_V_ROT_90, "256x256_golden_transform_flipvrot90.png"},
    };

    for (const auto& [transform, golden] : transformToGolden) {
        auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice,
                                          m_compositorVkQueue, m_vkCommandPool, 256, 256);
        ASSERT_NE(target, nullptr);
        fillImageWith(target.get(), kColorBlack);

        compositionRequest.target = createImageTransitionInfo(target.get());
        compositionRequest.layers[0].props.transform = transform;
        compositionRequest.layers[0].source = createImageTransitionInfo(source.get());

        auto compositionCompleteWaitable = compositor->compose(compositionRequest);
        compositionCompleteWaitable.wait();

        compareImageWithGoldenPng(target.get(), GetTestDataPath(golden),
                                  kDefaultSaveImageIfComparisonFailed);
    }
}

TEST_F(CompositorVkTest, MultipleTargetsComposition) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    constexpr const uint32_t kNumCompostions = 10;

    auto source = createImageWithColor<SourceImage>(256, 256, kColorGreen);
    ASSERT_NE(source, nullptr);

    std::vector<std::unique_ptr<const TargetImage>> targets;
    for (uint32_t i = 0; i < kNumCompostions; i++) {
        auto target = createImageWithColor<TargetImage>(256, 256, kColorBlack);
        ASSERT_NE(target, nullptr);
        targets.emplace_back(std::move(target));
    }

    CompositionRequestVk compositionRequest = {};
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = 0,
                        .bottom = static_cast<int>(source->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source->m_width),
                        .bottom = static_cast<float>(source->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });

    const uint32_t displayFrameWidth = 256 / kNumCompostions;
    for (uint32_t i = 0; i < kNumCompostions; i++) {
        const auto& target = targets[i];

        compositionRequest.target = createImageTransitionInfo(target.get());
        compositionRequest.layers[0].source = createImageTransitionInfo(source.get()),
        compositionRequest.layers[0].props.displayFrame.left = (i + 0) * displayFrameWidth;
        compositionRequest.layers[0].props.displayFrame.right = (i + 1) * displayFrameWidth;

        auto compositionCompleteWaitable = compositor->compose(compositionRequest);
        compositionCompleteWaitable.wait();

        compareImageWithGoldenPng(
            target.get(),
            GetTestDataPath("256x256_golden_multiple_targets_" + std::to_string(i) + ".png"),
            kDefaultSaveImageIfComparisonFailed);
    }
}

TEST_F(CompositorVkTest, MultipleLayers) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source1 = createSourceImageFromPng(GetTestDataPath("256x256_android.png"));
    ASSERT_NE(source1, nullptr);

    auto source2 =
        createSourceImageFromPng(GetTestDataPath("256x256_android_with_transparency.png"));
    ASSERT_NE(source2, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, kDefaultImageWidth, kDefaultImageHeight);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorBlack);

    CompositionRequestVk compositionRequest = {
        .target = createImageTransitionInfo(target.get()),
    };
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source1.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 32.0,
                        .top = 32.0,
                        .right = static_cast<float>(source1->m_width) - 32.0f,
                        .bottom = static_cast<float>(source1->m_height) - 32.0f,
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_NONE,
            },
    });
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source2.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source2->m_width) / 2.0f,
                        .bottom = static_cast<float>(source2->m_height) / 2.0f,
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_ROT_90,
            },
    });
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = createImageTransitionInfo(source2.get()),
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width) / 2,
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(source2->m_width),
                        .bottom = static_cast<float>(source2->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0,
                .color =
                    {
                        .r = 0,
                        .g = 0,
                        .b = 0,
                        .a = 0,
                    },
                .transform = HWC_TRANSFORM_FLIP_V_ROT_90,
            },
    });

    auto compositionCompleteWaitable = compositor->compose(compositionRequest);
    compositionCompleteWaitable.wait();

    compareImageWithGoldenPng(target.get(), GetTestDataPath("256x256_golden_multiple_layers.png"),
                              kDefaultSaveImageIfComparisonFailed);
}

struct CreateImageFaultState {
    const VulkanDispatch* origVk = nullptr;
    bool faultArmed = false;
    uint32_t submitCalls = 0;
    uint32_t waitForFencesCalls = 0;
    uint32_t queueWaitIdleCalls = 0;
    VkBuffer createdStagingBuffer = VK_NULL_HANDLE;
    VkImage createdImage = VK_NULL_HANDLE;
    VkImageView createdImageView = VK_NULL_HANDLE;
    VkFence createdFence = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> createdMemories;
    uint32_t destroyedStagingBufferCalls = 0;
    uint32_t destroyedImageCalls = 0;
    uint32_t destroyedImageViewCalls = 0;
    uint32_t freedInFlightMemoryCalls = 0;
    uint32_t destroyedFenceCalls = 0;
    uint32_t freeCommandBufferCalls = 0;

    // Track all Vulkan handles created via wrappedVk so the test can release
    // intentionally retained handles after draining the queue (keeping LSan clean).
    std::unordered_set<VkBuffer> liveBuffers;
    std::unordered_set<VkImage> liveImages;
    std::unordered_set<VkImageView> liveImageViews;
    std::unordered_set<VkDeviceMemory> liveMemories;
    std::unordered_set<VkFence> liveFences;
    std::unordered_set<VkDescriptorPool> liveDescriptorPools;
    std::unordered_set<VkPipeline> livePipelines;
    std::unordered_set<VkRenderPass> liveRenderPasses;
    std::unordered_set<VkPipelineLayout> livePipelineLayouts;
    std::unordered_set<VkDescriptorSetLayout> liveDescriptorSetLayouts;
    std::unordered_set<VkSampler> liveSamplers;
    std::unordered_set<VkCommandPool> liveCommandPools;
};

CreateImageFaultState* gCreateImageFaultState = nullptr;

TEST_F(CompositorVkTest, CreateImageWaitOutOfHostMemoryDoesNotDestroyInFlightStagingOrImage) {
    CreateImageFaultState state;
    state.origVk = k_vk;
    gCreateImageFaultState = &state;
    struct StateReset {
        ~StateReset() { gCreateImageFaultState = nullptr; }
    } stateReset;

    VulkanDispatch wrappedVk = *k_vk;
    wrappedVk.vkCreateBuffer = [](VkDevice device, const VkBufferCreateInfo* createInfo,
                                  const VkAllocationCallbacks* allocator,
                                  VkBuffer* buffer) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkCreateBuffer(device, createInfo, allocator, buffer);
        if (res == VK_SUCCESS && buffer != nullptr) {
            gCreateImageFaultState->liveBuffers.insert(*buffer);
            if (gCreateImageFaultState->faultArmed) {
                gCreateImageFaultState->createdStagingBuffer = *buffer;
            }
        }
        return res;
    };
    wrappedVk.vkDestroyBuffer = [](VkDevice device, VkBuffer buffer,
                                   const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveBuffers.erase(buffer);
        if (gCreateImageFaultState->faultArmed &&
            buffer == gCreateImageFaultState->createdStagingBuffer && buffer != VK_NULL_HANDLE) {
            ++gCreateImageFaultState->destroyedStagingBufferCalls;
        }
        gCreateImageFaultState->origVk->vkDestroyBuffer(device, buffer, allocator);
    };
    wrappedVk.vkCreateImage = [](VkDevice device, const VkImageCreateInfo* createInfo,
                                 const VkAllocationCallbacks* allocator,
                                 VkImage* image) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkCreateImage(device, createInfo, allocator, image);
        if (res == VK_SUCCESS && image != nullptr) {
            gCreateImageFaultState->liveImages.insert(*image);
            if (gCreateImageFaultState->faultArmed) {
                gCreateImageFaultState->createdImage = *image;
            }
        }
        return res;
    };
    wrappedVk.vkDestroyImage = [](VkDevice device, VkImage image,
                                  const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveImages.erase(image);
        if (gCreateImageFaultState->faultArmed && image == gCreateImageFaultState->createdImage &&
            image != VK_NULL_HANDLE) {
            ++gCreateImageFaultState->destroyedImageCalls;
        }
        gCreateImageFaultState->origVk->vkDestroyImage(device, image, allocator);
    };
    wrappedVk.vkCreateImageView = [](VkDevice device, const VkImageViewCreateInfo* createInfo,
                                     const VkAllocationCallbacks* allocator,
                                     VkImageView* view) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkCreateImageView(device, createInfo, allocator, view);
        if (res == VK_SUCCESS && view != nullptr) {
            gCreateImageFaultState->liveImageViews.insert(*view);
            if (gCreateImageFaultState->faultArmed) {
                gCreateImageFaultState->createdImageView = *view;
            }
        }
        return res;
    };
    wrappedVk.vkDestroyImageView = [](VkDevice device, VkImageView view,
                                      const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveImageViews.erase(view);
        if (gCreateImageFaultState->faultArmed &&
            view == gCreateImageFaultState->createdImageView && view != VK_NULL_HANDLE) {
            ++gCreateImageFaultState->destroyedImageViewCalls;
        }
        gCreateImageFaultState->origVk->vkDestroyImageView(device, view, allocator);
    };
    wrappedVk.vkAllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo* allocInfo,
                                    const VkAllocationCallbacks* allocator,
                                    VkDeviceMemory* memory) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkAllocateMemory(device, allocInfo, allocator, memory);
        if (res == VK_SUCCESS && memory != nullptr) {
            gCreateImageFaultState->liveMemories.insert(*memory);
            if (gCreateImageFaultState->faultArmed) {
                gCreateImageFaultState->createdMemories.push_back(*memory);
            }
        }
        return res;
    };
    wrappedVk.vkFreeMemory = [](VkDevice device, VkDeviceMemory memory,
                                const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveMemories.erase(memory);
        if (gCreateImageFaultState->faultArmed && memory != VK_NULL_HANDLE &&
            std::find(gCreateImageFaultState->createdMemories.begin(),
                      gCreateImageFaultState->createdMemories.end(),
                      memory) != gCreateImageFaultState->createdMemories.end()) {
            ++gCreateImageFaultState->freedInFlightMemoryCalls;
        }
        gCreateImageFaultState->origVk->vkFreeMemory(device, memory, allocator);
    };
    wrappedVk.vkCreateFence = [](VkDevice device, const VkFenceCreateInfo* createInfo,
                                 const VkAllocationCallbacks* allocator,
                                 VkFence* fence) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkCreateFence(device, createInfo, allocator, fence);
        if (res == VK_SUCCESS && fence != nullptr) {
            gCreateImageFaultState->liveFences.insert(*fence);
            if (gCreateImageFaultState->faultArmed) {
                gCreateImageFaultState->createdFence = *fence;
            }
        }
        return res;
    };
    wrappedVk.vkDestroyFence = [](VkDevice device, VkFence fence,
                                  const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveFences.erase(fence);
        if (gCreateImageFaultState->faultArmed && fence == gCreateImageFaultState->createdFence &&
            fence != VK_NULL_HANDLE) {
            ++gCreateImageFaultState->destroyedFenceCalls;
        }
        gCreateImageFaultState->origVk->vkDestroyFence(device, fence, allocator);
    };
    wrappedVk.vkCreateDescriptorPool =
        [](VkDevice device, const VkDescriptorPoolCreateInfo* createInfo,
           const VkAllocationCallbacks* allocator, VkDescriptorPool* pool) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreateDescriptorPool(
            device, createInfo, allocator, pool);
        if (res == VK_SUCCESS && pool != nullptr) {
            gCreateImageFaultState->liveDescriptorPools.insert(*pool);
        }
        return res;
    };
    wrappedVk.vkDestroyDescriptorPool = [](VkDevice device, VkDescriptorPool pool,
                                           const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveDescriptorPools.erase(pool);
        gCreateImageFaultState->origVk->vkDestroyDescriptorPool(device, pool, allocator);
    };
    wrappedVk.vkCreateGraphicsPipelines =
        [](VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
           const VkGraphicsPipelineCreateInfo* createInfos, const VkAllocationCallbacks* allocator,
           VkPipeline* pipelines) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreateGraphicsPipelines(
            device, pipelineCache, createInfoCount, createInfos, allocator, pipelines);
        if (res == VK_SUCCESS && pipelines != nullptr) {
            for (uint32_t i = 0; i < createInfoCount; ++i) {
                gCreateImageFaultState->livePipelines.insert(pipelines[i]);
            }
        }
        return res;
    };
    wrappedVk.vkDestroyPipeline = [](VkDevice device, VkPipeline pipeline,
                                     const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->livePipelines.erase(pipeline);
        gCreateImageFaultState->origVk->vkDestroyPipeline(device, pipeline, allocator);
    };
    wrappedVk.vkCreateRenderPass = [](VkDevice device, const VkRenderPassCreateInfo* createInfo,
                                      const VkAllocationCallbacks* allocator,
                                      VkRenderPass* renderPass) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreateRenderPass(
            device, createInfo, allocator, renderPass);
        if (res == VK_SUCCESS && renderPass != nullptr) {
            gCreateImageFaultState->liveRenderPasses.insert(*renderPass);
        }
        return res;
    };
    wrappedVk.vkDestroyRenderPass = [](VkDevice device, VkRenderPass renderPass,
                                       const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveRenderPasses.erase(renderPass);
        gCreateImageFaultState->origVk->vkDestroyRenderPass(device, renderPass, allocator);
    };
    wrappedVk.vkCreatePipelineLayout =
        [](VkDevice device, const VkPipelineLayoutCreateInfo* createInfo,
           const VkAllocationCallbacks* allocator, VkPipelineLayout* pipelineLayout) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreatePipelineLayout(
            device, createInfo, allocator, pipelineLayout);
        if (res == VK_SUCCESS && pipelineLayout != nullptr) {
            gCreateImageFaultState->livePipelineLayouts.insert(*pipelineLayout);
        }
        return res;
    };
    wrappedVk.vkDestroyPipelineLayout = [](VkDevice device, VkPipelineLayout pipelineLayout,
                                           const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->livePipelineLayouts.erase(pipelineLayout);
        gCreateImageFaultState->origVk->vkDestroyPipelineLayout(device, pipelineLayout, allocator);
    };
    wrappedVk.vkCreateDescriptorSetLayout =
        [](VkDevice device, const VkDescriptorSetLayoutCreateInfo* createInfo,
           const VkAllocationCallbacks* allocator, VkDescriptorSetLayout* setLayout) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreateDescriptorSetLayout(
            device, createInfo, allocator, setLayout);
        if (res == VK_SUCCESS && setLayout != nullptr) {
            gCreateImageFaultState->liveDescriptorSetLayouts.insert(*setLayout);
        }
        return res;
    };
    wrappedVk.vkDestroyDescriptorSetLayout = [](VkDevice device, VkDescriptorSetLayout setLayout,
                                                const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveDescriptorSetLayouts.erase(setLayout);
        gCreateImageFaultState->origVk->vkDestroyDescriptorSetLayout(device, setLayout, allocator);
    };
    wrappedVk.vkCreateSampler = [](VkDevice device, const VkSamplerCreateInfo* createInfo,
                                   const VkAllocationCallbacks* allocator,
                                   VkSampler* sampler) -> VkResult {
        const VkResult res =
            gCreateImageFaultState->origVk->vkCreateSampler(device, createInfo, allocator, sampler);
        if (res == VK_SUCCESS && sampler != nullptr) {
            gCreateImageFaultState->liveSamplers.insert(*sampler);
        }
        return res;
    };
    wrappedVk.vkDestroySampler = [](VkDevice device, VkSampler sampler,
                                    const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveSamplers.erase(sampler);
        gCreateImageFaultState->origVk->vkDestroySampler(device, sampler, allocator);
    };
    wrappedVk.vkCreateCommandPool = [](VkDevice device, const VkCommandPoolCreateInfo* createInfo,
                                       const VkAllocationCallbacks* allocator,
                                       VkCommandPool* commandPool) -> VkResult {
        const VkResult res = gCreateImageFaultState->origVk->vkCreateCommandPool(
            device, createInfo, allocator, commandPool);
        if (res == VK_SUCCESS && commandPool != nullptr) {
            gCreateImageFaultState->liveCommandPools.insert(*commandPool);
        }
        return res;
    };
    wrappedVk.vkDestroyCommandPool = [](VkDevice device, VkCommandPool commandPool,
                                        const VkAllocationCallbacks* allocator) {
        gCreateImageFaultState->liveCommandPools.erase(commandPool);
        gCreateImageFaultState->origVk->vkDestroyCommandPool(device, commandPool, allocator);
    };
    wrappedVk.vkFreeCommandBuffers = [](VkDevice device, VkCommandPool pool, uint32_t count,
                                        const VkCommandBuffer* commandBuffers) {
        if (gCreateImageFaultState->faultArmed) {
            ++gCreateImageFaultState->freeCommandBufferCalls;
        }
        gCreateImageFaultState->origVk->vkFreeCommandBuffers(device, pool, count, commandBuffers);
    };
    wrappedVk.vkQueueSubmit = [](VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits,
                                 VkFence fence) -> VkResult {
        if (gCreateImageFaultState->faultArmed) {
            ++gCreateImageFaultState->submitCalls;
        }
        return gCreateImageFaultState->origVk->vkQueueSubmit(queue, submitCount, submits, fence);
    };
    wrappedVk.vkWaitForFences = [](VkDevice device, uint32_t fenceCount, const VkFence* fences,
                                   VkBool32 waitAll, uint64_t timeout) -> VkResult {
        if (gCreateImageFaultState->faultArmed) {
            ++gCreateImageFaultState->waitForFencesCalls;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return gCreateImageFaultState->origVk->vkWaitForFences(device, fenceCount, fences, waitAll,
                                                               timeout);
    };
    wrappedVk.vkQueueWaitIdle = [](VkQueue queue) -> VkResult {
        if (gCreateImageFaultState->faultArmed) {
            ++gCreateImageFaultState->queueWaitIdleCalls;
        }
        return gCreateImageFaultState->origVk->vkQueueWaitIdle(queue);
    };

    auto compositor = CompositorVk::create(
        wrappedVk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue, m_compositorVkQueueLock,
        m_compositorQueueFamilyIndex, /*maxFramesInFlight=*/3, &m_YcbcrSamplerPool, m_imageSupport,
        DebugUtilsHelper::withUtilsDisabled());
    ASSERT_NE(compositor, nullptr);

    state.faultArmed = true;
    const std::array<uint8_t, 16> pixels = {
        0xFF, 0x00, 0x00, 0xFF,  //
        0x00, 0xFF, 0x00, 0xFF,  //
        0x00, 0x00, 0xFF, 0xFF,  //
        0xFF, 0xFF, 0xFF, 0xFF,  //
    };
    compositor->setScreenMask(/*width=*/2, /*height=*/2, pixels.data());

    EXPECT_FALSE(compositor->hasScreenMask());
    EXPECT_EQ(state.submitCalls, 1u);
    EXPECT_EQ(state.waitForFencesCalls, 1u);
    EXPECT_NE(state.createdStagingBuffer, VK_NULL_HANDLE);
    EXPECT_NE(state.createdImage, VK_NULL_HANDLE);
    EXPECT_NE(state.createdImageView, VK_NULL_HANDLE);
    EXPECT_NE(state.createdFence, VK_NULL_HANDLE);
    EXPECT_EQ(state.destroyedStagingBufferCalls, 0u);
    EXPECT_EQ(state.destroyedImageCalls, 0u);
    EXPECT_EQ(state.destroyedImageViewCalls, 0u);
    EXPECT_EQ(state.freedInFlightMemoryCalls, 0u);
    EXPECT_EQ(state.destroyedFenceCalls, 0u);
    EXPECT_EQ(state.freeCommandBufferCalls, 0u);

    // Destroying CompositorVk after a post-submit wait error must not call vkQueueWaitIdle
    // or tear down resources while the submission may still be in flight.
    compositor.reset();
    EXPECT_EQ(state.queueWaitIdleCalls, 0u);
    EXPECT_EQ(state.destroyedStagingBufferCalls, 0u);
    EXPECT_EQ(state.destroyedImageCalls, 0u);
    EXPECT_EQ(state.destroyedImageViewCalls, 0u);

    // Drain the real test queue before TearDown destroys the device, and free all
    // intentionally retained handles cleanly now that the GPU is idle.
    ASSERT_EQ(k_vk->vkQueueWaitIdle(m_compositorVkQueue), VK_SUCCESS);
    for (VkCommandPool pool : state.liveCommandPools) {
        k_vk->vkDestroyCommandPool(m_vkDevice, pool, nullptr);
    }
    for (VkFence fence : state.liveFences) {
        k_vk->vkDestroyFence(m_vkDevice, fence, nullptr);
    }
    for (VkSampler sampler : state.liveSamplers) {
        k_vk->vkDestroySampler(m_vkDevice, sampler, nullptr);
    }
    for (VkPipeline pipeline : state.livePipelines) {
        k_vk->vkDestroyPipeline(m_vkDevice, pipeline, nullptr);
    }
    for (VkPipelineLayout layout : state.livePipelineLayouts) {
        k_vk->vkDestroyPipelineLayout(m_vkDevice, layout, nullptr);
    }
    for (VkDescriptorSetLayout layout : state.liveDescriptorSetLayouts) {
        k_vk->vkDestroyDescriptorSetLayout(m_vkDevice, layout, nullptr);
    }
    for (VkRenderPass rp : state.liveRenderPasses) {
        k_vk->vkDestroyRenderPass(m_vkDevice, rp, nullptr);
    }
    for (VkDescriptorPool pool : state.liveDescriptorPools) {
        k_vk->vkDestroyDescriptorPool(m_vkDevice, pool, nullptr);
    }
    for (VkImageView view : state.liveImageViews) {
        k_vk->vkDestroyImageView(m_vkDevice, view, nullptr);
    }
    for (VkImage image : state.liveImages) {
        k_vk->vkDestroyImage(m_vkDevice, image, nullptr);
    }
    for (VkBuffer buffer : state.liveBuffers) {
        k_vk->vkDestroyBuffer(m_vkDevice, buffer, nullptr);
    }
    for (VkDeviceMemory mem : state.liveMemories) {
        k_vk->vkFreeMemory(m_vkDevice, mem, nullptr);
    }
}

// Verifies that CompositorVk composes requests up to kMaxLayersPerFrame (64, exceeding the
// previous 48-layer limit from b/598062655) across multiple frames without aborting.
TEST_F(CompositorVkTest, ComposeUpToMaxLayersPerFrame) {
    static_assert(kMaxLayersPerFrame == 64);
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto greenSource = createImageWithColor<SourceImage>(64, 64, kColorGreen);
    ASSERT_NE(greenSource, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, 64, 64);
    ASSERT_NE(target, nullptr);

    const ColorBufferVkImageInfo* targetInfo = createImageTransitionInfo(target.get());
    const ColorBufferVkImageInfo* sourceInfo = createImageTransitionInfo(greenSource.get());

    CompositionRequestVk compositionRequest = {
        .target = targetInfo,
    };
    for (uint32_t i = 0; i < kMaxLayersPerFrame - 1; ++i) {
        compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
            .source = nullptr,
            .props =
                {
                    .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                    .displayFrame =
                        {
                            .left = 0,
                            .top = 0,
                            .right = static_cast<int>(target->m_width),
                            .bottom = static_cast<int>(target->m_height),
                        },
                    .alpha = 1.0f,
                    .color = {.r = 255, .g = 0, .b = 0, .a = 255},
                },
        });
    }
    // Top layer (index 63) samples from the green source image to exercise the highest descriptor
    // slot and UBO binding.
    compositionRequest.layers.emplace_back(CompositionRequestLayerVk{
        .source = sourceInfo,
        .props =
            {
                .composeMode = HWC2_COMPOSITION_DEVICE,
                .displayFrame =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<int>(target->m_width),
                        .bottom = static_cast<int>(target->m_height),
                    },
                .crop =
                    {
                        .left = 0,
                        .top = 0,
                        .right = static_cast<float>(greenSource->m_width),
                        .bottom = static_cast<float>(greenSource->m_height),
                    },
                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                .alpha = 1.0f,
                .color = {.r = 0, .g = 0, .b = 0, .a = 0},
                .transform = HWC_TRANSFORM_NONE,
            },
    });
    ASSERT_EQ(compositionRequest.layers.size(), kMaxLayersPerFrame);

    for (uint32_t frame = 0; frame < 5; ++frame) {
        fillImageWith(target.get(), kColorBlack);
        auto waitable = compositor->compose(compositionRequest);
        waitable.wait();
        checkImageFilledWith(target.get(), kColorGreen);
    }
}

// Verifies that requests exceeding kMaxLayersPerFrame log an error and skip composition instead
// of aborting, leave the target untouched, and preserve per-frame slots for subsequent frames.
TEST_F(CompositorVkTest, ExceedingMaxLayersPerFrameSkipsComposition) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, 64, 64);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorRed);

    const ColorBufferVkImageInfo* targetInfo = createImageTransitionInfo(target.get());

    CompositionRequestVk oversizedRequest = {
        .target = targetInfo,
    };
    for (uint32_t i = 0; i < kMaxLayersPerFrame + 1; ++i) {
        oversizedRequest.layers.emplace_back(CompositionRequestLayerVk{
            .source = nullptr,
            .props =
                {
                    .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                    .displayFrame = {0, 0, 64, 64},
                    .alpha = 1.0f,
                    .color = {.r = 0, .g = 255, .b = 0, .a = 255},
                },
        });
    }

    // Submit more oversized frames than maxFramesInFlight to verify no frame slots are leaked.
    for (uint32_t i = 0; i < 5; ++i) {
        auto waitable = compositor->compose(oversizedRequest);
        waitable.wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // Follow-up valid composition must still succeed.
    CompositionRequestVk validRequest = {
        .target = targetInfo,
        .layers = {oversizedRequest.layers.front()},
    };
    auto validWaitable = compositor->compose(validRequest);
    validWaitable.wait();
    checkImageFilledWith(target.get(), kColorGreen);
}

// Verifies that invalid targets, null image views, and unsupported render-target or sampled
// formats skip composition without aborting and allow subsequent valid frames to succeed.
TEST_F(CompositorVkTest, InvalidCompositionRequestsSkipWithoutAborting) {
    // Use an empty YCbCr sampler pool so YUV sampled formats have no pipeline regardless of host
    // Vulkan YCbCr support, and to verify descriptor pool sizing with a single format layout.
    vk_util::YcbcrSamplerPool emptyYcbcrPool;
    auto compositor = CompositorVk::create(
        *k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue, m_compositorVkQueueLock,
        m_compositorQueueFamilyIndex, /*maxFramesInFlight=*/3, &emptyYcbcrPool, m_imageSupport,
        DebugUtilsHelper::withUtilsDisabled());
    ASSERT_NE(compositor, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, 64, 64);
    ASSERT_NE(target, nullptr);
    auto source = createImageWithColor<SourceImage>(64, 64, kColorGreen);
    ASSERT_NE(source, nullptr);
    fillImageWith(target.get(), kColorRed);

    const ColorBufferVkImageInfo* validTargetInfo = createImageTransitionInfo(target.get());
    const ColorBufferVkImageInfo* validSourceInfo = createImageTransitionInfo(source.get());

    // 1. Null target.
    {
        CompositionRequestVk req = {.target = nullptr};
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // 2. Unsupported render-target format (no VkRenderPass).
    {
        ColorBufferVkImageInfo badFormatTarget = *validTargetInfo;
        badFormatTarget.id = 10001;
        badFormatTarget.imageFormat = GfxstreamFormat::R16G16B16A16_FLOAT;
        CompositionRequestVk req = {.target = &badFormatTarget};
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // 3. Target with null VkImageView (RenderTarget creation fails).
    {
        ColorBufferVkImageInfo nullViewTarget = *validTargetInfo;
        nullViewTarget.id = 10002;
        nullViewTarget.imageView = VK_NULL_HANDLE;
        CompositionRequestVk req = {.target = &nullViewTarget};
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // 4. Source layer with unsupported YUV sampled format (no pipeline).
    {
        ColorBufferVkImageInfo unsupportedYuvSource = *validSourceInfo;
        unsupportedYuvSource.id = 10003;
        unsupportedYuvSource.imageFormat = GfxstreamFormat::NV12;
        CompositionRequestVk req = {
            .target = validTargetInfo,
            .layers =
                {
                    CompositionRequestLayerVk{
                        .source = &unsupportedYuvSource,
                        .props =
                            {
                                .composeMode = HWC2_COMPOSITION_DEVICE,
                                .displayFrame = {0, 0, 64, 64},
                                .crop = {0.0f, 0.0f, 64.0f, 64.0f},
                                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                                .alpha = 1.0f,
                                .transform = HWC_TRANSFORM_NONE,
                            },
                    },
                },
        };
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // 5. Source layer with null VkImageView.
    {
        ColorBufferVkImageInfo nullViewSource = *validSourceInfo;
        nullViewSource.id = 10004;
        nullViewSource.imageView = VK_NULL_HANDLE;
        CompositionRequestVk req = {
            .target = validTargetInfo,
            .layers =
                {
                    CompositionRequestLayerVk{
                        .source = &nullViewSource,
                        .props =
                            {
                                .composeMode = HWC2_COMPOSITION_DEVICE,
                                .displayFrame = {0, 0, 64, 64},
                                .crop = {0.0f, 0.0f, 64.0f, 64.0f},
                                .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                                .alpha = 1.0f,
                                .transform = HWC_TRANSFORM_NONE,
                            },
                    },
                },
        };
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorRed);
    }

    // Follow-up valid composition must still succeed.
    CompositionRequestVk validReq = {
        .target = validTargetInfo,
        .layers =
            {
                CompositionRequestLayerVk{
                    .source = validSourceInfo,
                    .props =
                        {
                            .composeMode = HWC2_COMPOSITION_DEVICE,
                            .displayFrame = {0, 0, 64, 64},
                            .crop = {0.0f, 0.0f, 64.0f, 64.0f},
                            .blendMode = HWC2_BLEND_MODE_PREMULTIPLIED,
                            .alpha = 1.0f,
                            .transform = HWC_TRANSFORM_NONE,
                        },
                },
            },
    };
    compositor->compose(validReq).wait();
    checkImageFilledWith(target.get(), kColorGreen);
}

// Verifies that drawImage skips invalid target formats and null image views without aborting or
// consuming immediate-mode draw slots.
TEST_F(CompositorVkTest, DrawImageInvalidParamsSkipWithoutAborting) {
    auto compositor = createCompositor();
    ASSERT_NE(compositor, nullptr);

    auto source = createImageWithColor<SourceImage>(64, 64, kColorGreen);
    ASSERT_NE(source, nullptr);

    auto* imResources = compositor->acquireImmediateModeResources();
    ASSERT_NE(imResources, nullptr);

    CompositorVk::ImageDrawParams params = {
        .commandBuffer = VK_NULL_HANDLE,
        .targetFormat = static_cast<VkFormat>(0x7fffffff),
        .targetWidth = 64,
        .targetHeight = 64,
        .targetRenderPass = VK_NULL_HANDLE,
        .targetFramebuffer = VK_NULL_HANDLE,
        .frameResources = imResources,
    };

    // Unconvertible VkFormat.
    compositor->drawImage(params, source->m_vkImageView);
    EXPECT_EQ(imResources->m_curDataIndex, 0u);

    // Convertible VkFormat with no matching graphics pipeline.
    params.targetFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
    compositor->drawImage(params, source->m_vkImageView);
    EXPECT_EQ(imResources->m_curDataIndex, 0u);

    // Null image view.
    params.targetFormat = VK_FORMAT_R8G8B8A8_UNORM;
    compositor->drawImage(params, VK_NULL_HANDLE);
    EXPECT_EQ(imResources->m_curDataIndex, 0u);

    compositor->releaseImmediateModeResources(imResources);
}

struct ComposeFaultState {
    const VulkanDispatch* origVk = nullptr;
    bool failNextQueueSubmit = false;
    uint32_t submitCalls = 0;
};

ComposeFaultState* gComposeFaultState = nullptr;

// Verifies that a transient vkQueueSubmit error skips composition, returns per-frame resources,
// and allows subsequent frames to render normally.
TEST_F(CompositorVkTest, ComposeQueueSubmitErrorSkipsAndRecovers) {
    ComposeFaultState state;
    state.origVk = k_vk;
    gComposeFaultState = &state;
    struct StateReset {
        ~StateReset() { gComposeFaultState = nullptr; }
    } stateReset;

    VulkanDispatch wrappedVk = *k_vk;
    wrappedVk.vkQueueSubmit = [](VkQueue queue, uint32_t submitCount, const VkSubmitInfo* submits,
                                 VkFence fence) -> VkResult {
        ++gComposeFaultState->submitCalls;
        if (gComposeFaultState->failNextQueueSubmit) {
            gComposeFaultState->failNextQueueSubmit = false;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return gComposeFaultState->origVk->vkQueueSubmit(queue, submitCount, submits, fence);
    };

    auto compositor = CompositorVk::create(
        wrappedVk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue, m_compositorVkQueueLock,
        m_compositorQueueFamilyIndex, /*maxFramesInFlight=*/3, &m_YcbcrSamplerPool, m_imageSupport,
        DebugUtilsHelper::withUtilsDisabled());
    ASSERT_NE(compositor, nullptr);

    auto target = TargetImage::create(*k_vk, m_vkDevice, m_vkPhysicalDevice, m_compositorVkQueue,
                                      m_vkCommandPool, 64, 64);
    ASSERT_NE(target, nullptr);
    fillImageWith(target.get(), kColorRed);

    CompositionRequestVk req = {
        .target = createImageTransitionInfo(target.get()),
        .layers =
            {
                CompositionRequestLayerVk{
                    .source = nullptr,
                    .props =
                        {
                            .composeMode = HWC2_COMPOSITION_SOLID_COLOR,
                            .displayFrame = {0, 0, 64, 64},
                            .alpha = 1.0f,
                            .color = {.r = 0, .g = 255, .b = 0, .a = 255},
                        },
                },
            },
    };

    const uint32_t submitCallsBefore = state.submitCalls;
    state.failNextQueueSubmit = true;
    compositor->compose(req).wait();
    EXPECT_FALSE(state.failNextQueueSubmit);
    EXPECT_EQ(state.submitCalls, submitCallsBefore + 1u);
    checkImageFilledWith(target.get(), kColorRed);

    // Run more frames than maxFramesInFlight to verify the failed slot was returned.
    for (uint32_t i = 0; i < 5; ++i) {
        fillImageWith(target.get(), kColorRed);
        compositor->compose(req).wait();
        checkImageFilledWith(target.get(), kColorGreen);
    }
    EXPECT_EQ(state.submitCalls, submitCallsBefore + 6u);
}

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
