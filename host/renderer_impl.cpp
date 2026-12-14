// Copyright (C) 2016 The Android Open Source Project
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
#include "renderer_impl.h"

#include <assert.h>

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

#include "frame_buffer.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/graphics_driver_lock.h"
#include "gfxstream/host/renderer_operations.h"
#include "gfxstream/host/tracing.h"
#include "gfxstream/system/System.h"
#include "gfxstream/threads/WorkerThread.h"
#if GFXSTREAM_ENABLE_HOST_GLES
#include "host/gl/emulated_egl_fence_sync.h"
#endif
#include "render_channel_impl.h"
#include "render_thread.h"

namespace gfxstream {
namespace host {

// kUseSubwindowThread is used to determine whether the RenderWindow should use
// a separate thread to manage its subwindow GL/GLES context.
// For now, this feature is disabled entirely for the following
// reasons:
//
// - It must be disabled on Windows at all times, otherwise the main window
//   becomes unresponsive after a few seconds of user interaction (e.g. trying
//   to move it over the desktop). Probably due to the subtle issues around
//   input on this platform (input-queue is global, message-queue is
//   per-thread). Also, this messes considerably the display of the
//   main window when running the executable under Wine.
//
// - On Linux/XGL and OSX/Cocoa, this used to be necessary to avoid corruption
//   issues with the GL state of the main window when using the SDL UI.
//   After the switch to Qt, this is no longer necessary and may actually cause
//   undesired interactions between the UI thread and the RenderWindow thread:
//   for example, in a multi-monitor setup the context might be recreated when
//   dragging the window between monitors, triggering a Qt-specific callback
//   in the context of RenderWindow thread, which will become blocked on the UI
//   thread, which may in turn be blocked on something else.
static const bool kUseSubwindowThread = false;
static constexpr auto kCleanupTimeout = FrameBuffer::kDefaultCleanupTimeout;
// Graceful drain window for a closing ASG RenderThread before forcing its
// decoders to stop. Must stay well below kCleanupTimeout so a wedged guest
// stream cannot block snapshot pre-save cleanup waits.
static constexpr auto kAsgGracefulFinishTimeout = std::chrono::milliseconds(5000);

RendererImpl::RendererImpl() = default;

RendererImpl::~RendererImpl() {
    stop(true);
    // We can't finish until the loader render thread has
    // completed else can get a crash at the end of the destructor.
    if (mLoaderRenderThread) {
        mLoaderRenderThread->wait();
    }
    mRenderWindow.reset();
}

bool RendererImpl::initialize(int width, int height, const gfxstream::host::FeatureSet& features,
                              bool useSubWindow) {
    if (mRenderWindow) {
        return false;
    }

    std::unique_ptr<RenderWindow> renderWindow(new RenderWindow(
            width, height, features, kUseSubwindowThread, useSubWindow));
    if (!renderWindow) {
        GFXSTREAM_ERROR("Could not create rendering window class");
        return false;
    }
    if (!renderWindow->isValid()) {
        GFXSTREAM_ERROR("Could not initialize emulated framebuffer\n");
        return false;
    }

    mRenderWindow = std::move(renderWindow);
    GFXSTREAM_DEBUG("Renderer initialized successfully");

    // This render thread won't do anything but will only preload resources
    // for the real threads to start faster.
    mLoaderRenderThread.reset(new RenderThread(nullptr));
    mLoaderRenderThread->start();

    return true;
}

void RendererImpl::stop(bool wait) {
    std::unique_lock<std::mutex> lock(mChannelsMutex);
    mStopped = true;
    auto channels = std::move(mChannels);
    lock.unlock();

    if (const auto fb = FrameBuffer::getFB()) {
        fb->setShuttingDown();
    }
    for (const auto& c : channels) {
        c->stopFromHost();
    }

    mStoppedChannels.insert(mStoppedChannels.end(),
                            std::make_move_iterator(channels.begin()),
                            std::make_move_iterator(channels.end()));

    // Each render channel is referenced in the corresponing pipe object, so
    // even if we clear the |channels| vector they could still be alive
    // for a while. This means we need to make sure to wait for render thread
    // exit explicitly.
    for (const auto& c : mStoppedChannels) {
        c->renderThread()->waitForFinished();
        {
            gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
            c->renderThread()->sendExitSignal();
            c->renderThread()->wait();
        }
    }

    if (!wait) {
        return;
    }

    waitForProcessCleanup();
    mStoppedChannels.clear();
}

void RendererImpl::finish() {
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);
        mRenderWindow->setPaused(true);
    }
    cleanupRenderThreads();
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);
        mRenderWindow->setPaused(false);
    }
}

void RendererImpl::cleanupRenderThreads() {
    std::unique_lock<std::mutex> lock(mChannelsMutex);
    const auto channels = std::move(mChannels);
    assert(mChannels.empty());
    lock.unlock();
    for (const auto& c : channels) {
        // Please DO NOT notify the guest about this event (DO NOT call
        // stopFromHost() ), because this is used to kill old threads when
        // loading from a snapshot, and the newly loaded guest should not
        // be notified for those behavior.
        c->stop();
    }
    for (const auto& c : channels) {
        c->renderThread()->waitForFinished();
        {
            gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
            c->renderThread()->sendExitSignal();
            c->renderThread()->wait();
        }
    }
}

bool RendererImpl::waitForProcessCleanup() {
    if (auto* fb = FrameBuffer::getFB()) {
        return fb->waitForAllPendingCleanups(kCleanupTimeout);
    }
    return true;
}

RenderChannelPtr RendererImpl::createRenderChannel(
        gfxstream::Stream* loadStream, uint32_t virtioGpuContextId) {
    const auto channel =
        std::make_shared<RenderChannelImpl>(loadStream, virtioGpuContextId);
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);

        if (mStopped) {
            return nullptr;
        }

        // Clean up the stopped channels.
        mChannels.erase(
                std::remove_if(mChannels.begin(), mChannels.end(),
                               [](const std::shared_ptr<RenderChannelImpl>& c) {
                                   return c->renderThread()->isFinished();
                               }),
                mChannels.end());
        mChannels.emplace_back(channel);

        // Take the time to check if our loader thread is done as well.
        if (mLoaderRenderThread && mLoaderRenderThread->isFinished()) {
            mLoaderRenderThread->wait();
            mLoaderRenderThread.reset();
        }

        GFXSTREAM_DEBUG("Started new RenderThread (total %" PRIu64 ") @%p",
                        static_cast<uint64_t>(mChannels.size()), channel->renderThread());
    }

    return channel;
}

void RendererImpl::addListener(FrameBufferChangeEventListener* listener) {
    mRenderWindow->addListener(listener);
}

void RendererImpl::removeListener(FrameBufferChangeEventListener* listener) {
    mRenderWindow->removeListener(listener);
}

void* RendererImpl::addressSpaceGraphicsConsumerCreate(
        const AsgConsumerCreateInfo& info, gfxstream::Stream* loadStream) {
    auto thread = new RenderThread(info, loadStream);
    thread->start();
    std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
    mAddressSpaceRenderThreads.emplace(thread);
    return (void*)thread;
}

void RendererImpl::addressSpaceGraphicsConsumerDestroy(void* consumer) {
    if (!consumer) {
        return;
    }
    RenderThread* thread = (RenderThread*)consumer;
    {
        std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
        mAddressSpaceRenderThreads.erase(thread);
        mAdditionalPostLoadRenderThreads.erase(
            std::remove(mAdditionalPostLoadRenderThreads.begin(),
                        mAdditionalPostLoadRenderThreads.end(),
                        thread),
            mAdditionalPostLoadRenderThreads.end());
    }

    thread->cancelPausePreSnapshot();
    if (!thread->waitForFinishedGracefully(kAsgGracefulFinishTimeout)) {
        GFXSTREAM_WARNING("Timed out after %" PRId64
                          " ms waiting for ASG RenderThread @%p to drain pending commands; "
                          "forcing decoders to stop.",
                          static_cast<int64_t>(kAsgGracefulFinishTimeout.count()), thread);
        thread->waitForFinished();
    }
    {
        gfxstream::base::AutoLock driverLock(*graphicsDriverLock());
        thread->sendExitSignal();
        thread->wait();
    }
    delete thread;
}

void RendererImpl::addressSpaceGraphicsConsumerPreSave(void* consumer) {
    RenderThread* thread = (RenderThread*)consumer;
    thread->pausePreSnapshot();
}

bool RendererImpl::addressSpaceGraphicsConsumerWaitForPause(void* consumer) {
    if (!consumer) {
        GFXSTREAM_ERROR("Null ASG consumer in waitForPause.");
        return false;
    }
    RenderThread* thread = (RenderThread*)consumer;
    thread->waitForPausePreSnapshot();
    return true;
}

void RendererImpl::addressSpaceGraphicsConsumerCancelPreSave(void* consumer) {
    if (!consumer) {
        return;
    }
    RenderThread* thread = (RenderThread*)consumer;
    thread->cancelPausePreSnapshot();
}

void RendererImpl::addressSpaceGraphicsConsumerSave(void* consumer, gfxstream::Stream* stream) {
    RenderThread* thread = (RenderThread*)consumer;
    thread->save(stream);
}

void RendererImpl::addressSpaceGraphicsConsumerPostSave(void* consumer) {
    RenderThread* thread = (RenderThread*)consumer;
    thread->resume();
}

void RendererImpl::addressSpaceGraphicsConsumerRegisterPostLoadRenderThread(void* consumer) {
    if (!consumer) {
        return;
    }
    RenderThread* thread = (RenderThread*)consumer;
    std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
    mAdditionalPostLoadRenderThreads.push_back(thread);
}

void RendererImpl::addressSpaceGraphicsConsumerReloadRingConfig(void* consumer) {
    RenderThread* thread = (RenderThread*)consumer;
    thread->addressSpaceGraphicsReloadRingConfig();
}

bool RendererImpl::pauseAllPreSave() {
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);
        if (mStopped) {
            return true;
        }
    }
    if (!waitForProcessCleanup()) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);
        if (mStopped) {
            return true;
        }
        for (const auto& c : mChannels) {
            c->renderThread()->pausePreSnapshot();
        }
    }
    return true;
}

void RendererImpl::resumeAll() {
    bool stopped = false;
    {
        std::lock_guard<std::mutex> lock(mChannelsMutex);
        stopped = mStopped;
        if (!stopped) {
            for (const auto& c : mChannels) {
                c->renderThread()->resume();
            }
        }
    }
    if (stopped) {
        std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
        mAdditionalPostLoadRenderThreads.clear();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
        for (RenderThread* t : mAdditionalPostLoadRenderThreads) {
            t->resume();
        }
        mAdditionalPostLoadRenderThreads.clear();
        for (RenderThread* thread : mAddressSpaceRenderThreads) {
            thread->resume();
        }
    }

    repaintOpenGLDisplay();
}

bool RendererImpl::save(gfxstream::Stream* stream,
                        const ITextureSaverPtr& textureSaver) {
    stream->putByte(mStopped);
    if (mStopped) {
        return true;
    }

    // pauseAllPreSave() only asks the render threads to stop; they finish
    // the packet they are decoding first. FrameBuffer::onSave reads texture
    // contents back from its own context, so wait until every paused thread
    // has actually stopped and drained its GPU work (see
    // RenderThread::saveSnapshot), otherwise the readback can race with
    // in-flight uploads and draws and capture stale or partial textures.
    {
        std::vector<std::shared_ptr<RenderChannelImpl>> channels;
        {
            std::lock_guard<std::mutex> lock(mChannelsMutex);
            channels = mChannels;
        }
        for (const auto& c : channels) {
            c->renderThread()->waitForPausePreSnapshot();
        }
    }
    {
        // Hold the lock while waiting: the threads are owned by the address
        // space device and freed by addressSpaceGraphicsConsumerDestroy(),
        // which must not run concurrently with this iteration.
        std::lock_guard<std::mutex> lock(mAddressSpaceRenderThreadMutex);
        for (RenderThread* thread : mAddressSpaceRenderThreads) {
            thread->waitForPausePreSnapshot();
        }
    }

    auto fb = FrameBuffer::getFB();
    assert(fb);
    return fb->onSave(stream, textureSaver);
}

bool RendererImpl::load(gfxstream::Stream* stream,
                        const ITextureLoaderPtr& textureLoader) {
    if (!waitForProcessCleanup()) {
        GFXSTREAM_ERROR("Failed to load snapshot: timed out waiting for process cleanup.");
        return false;
    }

    mStopped = stream->getByte();
    if (mStopped) {
        return true;
    }
    auto fb = FrameBuffer::getFB();
    assert(fb);
    return fb->onLoad(stream, textureLoader);
}

void RendererImpl::fillGLESUsages(android_studio::EmulatorGLESUsages* usages) {
    auto fb = FrameBuffer::getFB();
#if GFXSTREAM_ENABLE_HOST_GLES
    if (fb) fb->fillGLESUsages(usages);
#endif
}

int RendererImpl::getScreenshot(unsigned int nChannels, unsigned int* width, unsigned int* height,
                                uint8_t* pixels, size_t* cPixels, int displayId = 0,
                                int desiredWidth = 0, int desiredHeight = 0,
                                int desiredRotation = 0, Rect rect = {{0, 0}, {0, 0}}) {
    auto fb = FrameBuffer::getFB();
    if (fb) {
        return fb->getScreenshot(nChannels, width, height, pixels, cPixels,
                                 displayId, desiredWidth, desiredHeight,
                                 desiredRotation, rect);
    }
    *cPixels = 0;
    return -1;
}

void RendererImpl::setMultiDisplay(uint32_t id,
                                   int32_t x,
                                   int32_t y,
                                   uint32_t w,
                                   uint32_t h,
                                   uint32_t dpi,
                                   bool add) {
    auto fb = FrameBuffer::getFB();
    if (fb) {
        if (add) {
            fb->createDisplay(&id);
            fb->setDisplayPose(id, x, y, w, h, dpi);
        } else {
            fb->destroyDisplay(id);
        }
    }
}

void RendererImpl::setMultiDisplayColorBuffer(uint32_t id, uint32_t cb) {
    auto fb = FrameBuffer::getFB();
    if (fb) {
        fb->setDisplayColorBuffer(id, cb);
    }
}

RendererImpl::HardwareStrings RendererImpl::getHardwareStrings() {
    assert(mRenderWindow);

    const char* vendor = nullptr;
    const char* renderer = nullptr;
    const char* version = nullptr;
    if (!mRenderWindow->getHardwareStrings(&vendor, &renderer, &version)) {
        return {};
    }
    HardwareStrings res;
    res.vendor = vendor ? vendor : "";
    res.renderer = renderer ? renderer : "";
    res.version = version ? version : "";
    return res;
}

bool RendererImpl::getVulkanEmulationDeviceInfo(char** device_name, char** driver_info,
                                                uint32_t* driver_version, uint32_t* api_version,
                                                uint32_t* vendor_id, uint32_t* device_id,
                                                uint32_t* device_type, uint64_t* device_memory) {
    if (!mRenderWindow) {
        GFXSTREAM_ERROR("%s: invalid state", __func__);
        return false;
    }
    return mRenderWindow->getVulkanEmulationDeviceInfo(device_name, driver_info, driver_version,
                                                       api_version, vendor_id, device_id,
                                                       device_type, device_memory);
}

void RendererImpl::setPostCallback(RendererImpl::OnPostCallback onPost,
                                   void* context,
                                   bool useBgraReadback,
                                   uint32_t displayId) {
    assert(mRenderWindow);
    mRenderWindow->setPostCallback(onPost, context, displayId, useBgraReadback);
}

bool RendererImpl::asyncReadbackSupported() {
    assert(mRenderWindow);
    return mRenderWindow->asyncReadbackSupported();
}

RendererImpl::ReadPixelsCallback
RendererImpl::getReadPixelsCallback() {
    assert(mRenderWindow);
    return mRenderWindow->getReadPixelsCallback();
}

RendererImpl::FlushReadPixelPipeline
RendererImpl::getFlushReadPixelPipeline() {
    assert(mRenderWindow);
    return mRenderWindow->getFlushReadPixelPipeline();
}

bool RendererImpl::showOpenGLSubwindow(FBNativeWindowType window,
                                       int wx,
                                       int wy,
                                       int ww,
                                       int wh,
                                       int fbw,
                                       int fbh,
                                       float dpr,
                                       float zRot,
                                       bool deleteExisting,
                                       bool hideWindow) {
    assert(mRenderWindow);
    return mRenderWindow->setupSubWindow(window, wx, wy, ww, wh, fbw, fbh, dpr,
                                         zRot, deleteExisting, hideWindow);
}

bool RendererImpl::destroyOpenGLSubwindow() {
    assert(mRenderWindow);
    return mRenderWindow->removeSubWindow();
}

void RendererImpl::setOpenGLDisplayRotation(float zRot) {
    assert(mRenderWindow);
    mRenderWindow->setRotation(zRot);
}

void RendererImpl::setOpenGLDisplayTranslation(float px, float py) {
    assert(mRenderWindow);
    mRenderWindow->setTranslation(px, py);
}

void RendererImpl::repaintOpenGLDisplay() {
    if (mRenderWindow) {
        mRenderWindow->repaint();
    }
}

bool RendererImpl::hasGuestPostedAFrame() {
    if (mRenderWindow) {
        return mRenderWindow->hasGuestPostedAFrame();
    }
    return false;
}

void RendererImpl::resetGuestPostedAFrame() {
    if (mRenderWindow) {
        mRenderWindow->resetGuestPostedAFrame();
    }
}

void RendererImpl::setScreenMask(int width, int height, const uint8_t* rgbaData) {
    assert(mRenderWindow);
    mRenderWindow->setScreenMask(width, height, rgbaData);
}

void RendererImpl::setScreenBackground(int width, int height, const uint8_t* rgbaData) {
    assert(mRenderWindow);
    mRenderWindow->setScreenBackground(width, height, rgbaData);
}

void RendererImpl::setDisplayLayout(int screenWidth, int screenHeight, const Rect& displayRect) {
    if(!mRenderWindow) {
        GFXSTREAM_ERROR("%s: invalid render window!", __func__);
        return;
    }
    mRenderWindow->setDisplayLayout(screenWidth, screenHeight, displayRect);
}

void RendererImpl::onGuestGraphicsProcessCreate(uint64_t puid) {
    FrameBuffer::getFB()->createGraphicsProcessResources(puid);
}

void RendererImpl::cleanupProcGLObjects(uint64_t puid) {
    if (auto* fb = FrameBuffer::getFB()) {
        fb->signalGuestProcessDead(puid);
    }
}

static struct AndroidVirtioGpuOps sVirtioGpuOps = {
    .create_buffer_with_handle =
        [](uint64_t size, uint32_t handle) {
            FrameBuffer::getFB()->createBufferWithResourceHandle(size, handle);
        },
    .create_color_buffer_with_handle =
        [](uint32_t width, uint32_t height, uint32_t format, uint32_t fwkFormat, uint32_t handle) {
            FrameBuffer::getFB()->createColorBufferWithResourceHandleDeprecated(
                width, height, (GLenum)format, (FrameworkFormat)fwkFormat, handle);
        },
    .open_color_buffer = [](uint32_t handle) { FrameBuffer::getFB()->openColorBuffer(handle); },
    .close_buffer = [](uint32_t handle) { FrameBuffer::getFB()->closeBuffer(handle); },
    .close_color_buffer = [](uint32_t handle) { FrameBuffer::getFB()->closeColorBuffer(handle); },
    .update_buffer =
        [](uint32_t handle, uint64_t offset, uint64_t size, void* bytes) {
            FrameBuffer::getFB()->updateBuffer(handle, offset, size, bytes);
        },
    .update_color_buffer =
        [](uint32_t handle, int x, int y, int width, int height, uint32_t format, uint32_t type,
           void* pixels) {
            FrameBuffer::getFB()->updateColorBufferDeprecated(handle, x, y, width, height, format, type,
                                                              pixels);
        },
    .read_buffer =
        [](uint32_t handle, uint64_t offset, uint64_t size, void* bytes) {
            FrameBuffer::getFB()->readBuffer(handle, offset, size, bytes);
        },
    .read_color_buffer =
        [](uint32_t handle, int x, int y, int width, int height, uint32_t format, uint32_t type,
           void* pixels) {
            FrameBuffer::getFB()->readColorBufferDeprecated(handle, x, y, width, height, format,
                                                            type, pixels,
                                                            std::numeric_limits<uint64_t>::max());
        },
    .read_color_buffer2 =
        [](uint32_t handle, int x, int y, int width, int height, uint32_t format, uint32_t type,
           void* pixels, uint64_t pixels_size) {
            FrameBuffer::getFB()->readColorBufferDeprecated(handle, x, y, width, height, format, type,
                                                            pixels, pixels_size);
        },
    .read_color_buffer_yuv =
        [](uint32_t handle, int x, int y, int width, int height, void* pixels,
           uint32_t pixels_size) {
            FrameBuffer::getFB()->readColorBufferYUV(handle, x, y, width, height, pixels,
                                                     pixels_size);
        },
    .post_color_buffer = [](uint32_t handle) { FrameBuffer::getFB()->post(handle); },
    .async_post_color_buffer =
        [](uint32_t handle, CpuCompletionCallback cb) {
            FrameBuffer::getFB()->postWithCallback(handle, cb);
        },
    .repost = []() { FrameBuffer::getFB()->repost(); },
#if GFXSTREAM_ENABLE_HOST_GLES
    .create_yuv_textures =
        [](uint32_t type, uint32_t count, int width, int height, uint32_t* output) {
            FrameBuffer::getFB()->createYUVTextures(type, count, width, height, output);
        },
    .destroy_yuv_textures =
        [](uint32_t type, uint32_t count, uint32_t* textures) {
            FrameBuffer::getFB()->destroyYUVTextures(type, count, textures);
        },
    .update_yuv_textures =
        [](uint32_t type, uint32_t* textures, void* privData, void* func) {
            FrameBuffer::getFB()->updateYUVTextures(type, textures, privData, func);
        },
    .swap_textures_and_update_color_buffer =
        [](uint32_t colorbufferhandle, int x, int y, int width, int height, uint32_t format,
           uint32_t type, uint32_t texture_type, uint32_t* textures, void* metadata) {
            FrameBuffer::getFB()->swapTexturesAndUpdateColorBuffer(
                colorbufferhandle, x, y, width, height, format, type, texture_type, textures);
        },
#endif
    .get_last_posted_color_buffer =
        []() { return FrameBuffer::getFB()->getLastPostedColorBuffer(); },
#if GFXSTREAM_ENABLE_HOST_GLES
    .bind_color_buffer_to_texture =
        [](uint32_t handle) { FrameBuffer::getFB()->bindColorBufferToTexture2(handle); },
    .get_global_egl_context = []() { return FrameBuffer::getFB()->getGlobalEGLContext(); },
#endif
    .set_guest_managed_color_buffer_lifetime =
        [](bool guestManaged) {
            FrameBuffer::getFB()->setGuestManagedColorBufferLifetime(guestManaged);
        },
#if GFXSTREAM_ENABLE_HOST_GLES
    .async_wait_for_gpu_with_cb =
        [](uint64_t eglsync, FenceCompletionCallback cb) {
            FrameBuffer::getFB()->asyncWaitForGpuWithCb(eglsync, cb);
        },
#endif
    .async_wait_for_gpu_vulkan_with_cb =
        [](uint64_t device, uint64_t fence, FenceCompletionCallback cb) {
            FrameBuffer::getFB()->asyncWaitForGpuVulkanWithCb(device, fence, cb);
        },
    .async_wait_for_gpu_vulkan_qsri_with_cb =
        [](uint64_t image, FenceCompletionCallback cb) {
            FrameBuffer::getFB()->asyncWaitForGpuVulkanQsriWithCb(image, cb);
        },
    .update_color_buffer_from_framework_format =
        [](uint32_t handle, int x, int y, int width, int height, uint32_t fwkFormat,
           uint32_t format, uint32_t type, void* pixels, void*) {
            FrameBuffer::getFB()->updateColorBufferDeprecated(
                handle, x, y, width, height, format, (FrameworkFormat)fwkFormat, pixels);
        },
};

struct AndroidVirtioGpuOps* RendererImpl::getVirtioGpuOps() {
    return &sVirtioGpuOps;
}

void RendererImpl::preLoad() {
    mRenderWindow->setPaused(true);
    cleanupRenderThreads();
}

void RendererImpl::postLoad() {
    mRenderWindow->setPaused(false);
}

void RendererImpl::setVsyncHz(int vsyncHz) {
    if (mRenderWindow) {
        mRenderWindow->setVsyncHz(vsyncHz);
    }
}

void RendererImpl::setDisplayConfigs(int configId, int w, int h,
                                     int dpiX, int dpiY) {
    if (mRenderWindow) {
        mRenderWindow->setDisplayConfigs(configId, w, h, dpiX, dpiY);
    }
}

void RendererImpl::setDisplayActiveConfig(int configId) {
    if (mRenderWindow) {
        mRenderWindow->setDisplayActiveConfig(configId);
    }
}

const void* RendererImpl::getEglDispatch() {
#if GFXSTREAM_ENABLE_HOST_GLES
    return FrameBuffer::getFB()->getEglDispatch();
#else
    return nullptr;
#endif
}

const void* RendererImpl::getGles2Dispatch() {
#if GFXSTREAM_ENABLE_HOST_GLES
    return FrameBuffer::getFB()->getGles2Dispatch();
#else
    return nullptr;
#endif
}

void RendererImpl::setShouldSkipDraw(bool skip) {
    set_gfxstream_should_skip_draw(skip);
}

bool RendererImpl::getShouldSkipDraw() const {
    return get_gfxstream_should_skip_draw();
}

}  // namespace host
}  // namespace gfxstream
