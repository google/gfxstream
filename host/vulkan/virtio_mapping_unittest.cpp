// Copyright (C) 2026 The Android Open Source Project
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

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "gfxstream/host/external_object_manager.h"
#include "gfxstream/memory/heap_memory.h"
#include "vk_decoder_internal_structs.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace {

TEST(VirtioMappingTest, MappingOutlivesDecoderTeardownInOrder) {
    std::string order;
    auto instance = std::make_shared<VirtioInstance>();
    auto debugContext = std::make_unique<VVLContext>();
    debugContext->appInfo = " [App: Test]";
    VVLContext* rawDebugContext = debugContext.get();
    instance->debugContext = std::move(debugContext);
    instance->destroyDebugMessenger = [&] {
        // debugContext must still be alive during vkDestroyDebugUtilsMessengerEXT.
        EXPECT_EQ(" [App: Test]", rawDebugContext->appInfo);
        order += "M";
    };
    instance->destroy = [&] {
        // debugContext must still be alive during vkDestroyInstance.
        EXPECT_EQ(" [App: Test]", rawDebugContext->appInfo);
        order += "I";
    };

    auto device = std::make_shared<VirtioDevice>();
    device->instance = instance;
    device->destroy = [&] { order += "D"; };

    auto allocation = std::make_shared<VirtioAllocation>();
    allocation->device = device;
    allocation->heap = std::make_unique<gfxstream::base::HeapMemory>(4096, 4096);
    void* const ptr = allocation->heap->getAddr();
    ASSERT_NE(nullptr, ptr);
    allocation->release = [&] { order += "F"; };

    ExternalObjectManager manager;
    ASSERT_TRUE(manager.addMapping(1, 2, ptr, 0, 4096, allocation));

    auto resource = manager.removeMapping(1, 2);
    ASSERT_TRUE(resource.has_value());
    EXPECT_TRUE(resource->canMap(4096));
    EXPECT_FALSE(resource->canMap(0));
    EXPECT_FALSE(resource->canMap(8192));
#ifdef _WIN32
    EXPECT_FALSE(resource->canMap(256));
    {
        HostMemInfo unaligned = *resource;
        unaligned.addr = static_cast<uint8_t*>(ptr) + 1;
        EXPECT_FALSE(unaligned.canMap(4096));
    }
#endif
    HostMemInfo unowned = *resource;
    unowned.backing.reset();
    EXPECT_FALSE(unowned.canMap(4096));

    // Decoder teardown drops its references before the VMM drops the resource.
    allocation.reset();
    device.reset();
    instance.reset();
    EXPECT_TRUE(order.empty());

    resource.reset();
    EXPECT_EQ("FDMI", order);
}

TEST(VirtioMappingTest, FailedIdleAbandonsBothPendingAndConsumedMappings) {
    for (bool consumed : {false, true}) {
        std::string order;
        auto instance = std::make_shared<VirtioInstance>();
        auto debugContext = std::make_unique<VVLContext>();
        debugContext->appInfo = " [App: Abandoned]";
        VVLContext* rawDebugContext = debugContext.get();
        instance->debugContext = std::move(debugContext);
        instance->destroyDebugMessenger = [&] { order += "M"; };
        instance->destroy = [&] { order += "I"; };
        auto device = std::make_shared<VirtioDevice>();
        device->instance = instance;
        device->destroy = [&] { order += "D"; };
        auto allocation = std::make_shared<VirtioAllocation>();
        allocation->device = device;
        auto heap = std::make_unique<gfxstream::base::HeapMemory>(4096, 4096);
        auto* rawHeap = heap.get();
        auto* heapBytes = static_cast<uint8_t*>(rawHeap->getAddr());
        ASSERT_NE(nullptr, heapBytes);
        heapBytes[0] = 0x5Au;
        heapBytes[4095] = 0xA5u;
        allocation->heap = std::move(heap);
        allocation->release = [&] { order += "F"; };

        ExternalObjectManager manager;
        ASSERT_TRUE(manager.addMapping(1, 2, heapBytes, 0, 4096, allocation));
        std::optional<HostMemInfo> resource;
        if (consumed) {
            resource = manager.removeMapping(1, 2);
        }

        device->abandon();
        manager.cancelMappingsForBacking(allocation);
        allocation.reset();
        device.reset();
        instance.reset();
        resource.reset();

        EXPECT_FALSE(manager.removeMapping(1, 2).has_value());
        EXPECT_TRUE(order.empty());
        // Abandoned VirtioAllocation intentionally releases imported HeapMemory so an un-idled
        // driver referencing those pages does not hit UAF.
        EXPECT_EQ(0x5Au, heapBytes[0]);
        EXPECT_EQ(0xA5u, heapBytes[4095]);
        delete rawHeap;
        // Abandoned VirtioInstance intentionally releases debugContext so any late VVL callback
        // on the leaked native instance/messenger sees valid pUserData.
        EXPECT_EQ(" [App: Abandoned]", rawDebugContext->appInfo);
        delete rawDebugContext;
    }
}

TEST(VirtioMappingTest, DuplicateKeyWithDistinctBackingIsRejectedAndSameBackingIsIdempotent) {
    ExternalObjectManager manager;
    bool firstDestroyed = false;

    int dummy1 = 0;
    int dummy2 = 0;
    std::shared_ptr<void> first(&dummy1, [&](void*) { firstDestroyed = true; });
    auto second = std::make_shared<int>(dummy2);

    ASSERT_TRUE(manager.addMapping(1, 2, &dummy1, 0, sizeof(dummy1), first));

    // A distinct backing for an existing pending key must be rejected while preserving `first`.
    EXPECT_FALSE(manager.addMapping(1, 2, second.get(), 0, sizeof(dummy2), second));
    EXPECT_FALSE(firstDestroyed);

    // Re-registering the same backing for the same key is idempotent and updates metadata.
    ASSERT_TRUE(manager.addMapping(1, 2, &dummy1, 3, sizeof(dummy1), first));

    auto claimed = manager.removeMapping(1, 2);
    ASSERT_TRUE(claimed.has_value());
    EXPECT_EQ(first, claimed->backing);
    EXPECT_EQ(3u, claimed->caching);

    // Once claimed, reusing (1, 2) for `second` succeeds, and a late cancel of `first` does not
    // disturb `second`.
    ASSERT_TRUE(manager.addMapping(1, 2, second.get(), 0, sizeof(dummy2), second));
    manager.cancelMapping(1, 2, first);
    manager.cancelMappingsForBacking(first);
    auto current = manager.removeMapping(1, 2);
    ASSERT_TRUE(current.has_value());
    EXPECT_EQ(second, current->backing);

    claimed.reset();
    first.reset();
    EXPECT_TRUE(firstDestroyed);
}

TEST(VirtioMappingTest, RemoveMappingsForContextDropsOnlyMatchingContextOutsideLock) {
    ExternalObjectManager manager;
    bool destroyedOutsideLock = false;
    int dummy1 = 0;
    auto ctx1a = std::shared_ptr<void>(&dummy1, [&](void*) {
        EXPECT_FALSE(manager.removeMapping(999, 999).has_value());
        destroyedOutsideLock = true;
    });
    auto ctx1b = std::make_shared<int>();
    auto ctx2a = std::make_shared<int>();

    ASSERT_TRUE(manager.addMapping(1, 10, &dummy1, 0, sizeof(int), ctx1a));
    ASSERT_TRUE(manager.addMapping(1, 20, ctx1b.get(), 0, sizeof(int), ctx1b));
    ASSERT_TRUE(manager.addMapping(2, 10, ctx2a.get(), 0, sizeof(int), ctx2a));
    ctx1a.reset();

    manager.removeMappingsForContext(1);
    EXPECT_TRUE(destroyedOutsideLock);
    EXPECT_FALSE(manager.removeMapping(1, 10).has_value());
    EXPECT_FALSE(manager.removeMapping(1, 20).has_value());
    auto remaining = manager.removeMapping(2, 10);
    ASSERT_TRUE(remaining.has_value());
    EXPECT_EQ(ctx2a, remaining->backing);
}

TEST(VirtioMappingTest, CancelMappingsForBackingPrunesPendingKeysAndHonorsKeepKeyOutsideLock) {
    ExternalObjectManager manager;
    int dummy1 = 0;
    int dummy2 = 0;
    auto backingA = std::make_shared<int>(dummy1);
    auto backingB = std::make_shared<int>(dummy2);

    ASSERT_TRUE(manager.addMapping(1, 10, &dummy1, 0, sizeof(dummy1), backingA));
    ASSERT_TRUE(manager.addMapping(1, 20, &dummy1, 0, sizeof(dummy1), backingA));
    ASSERT_TRUE(manager.addMapping(1, 30, &dummy1, 0, sizeof(dummy1), backingA));
    ASSERT_TRUE(manager.addMapping(1, 40, &dummy2, 0, sizeof(dummy2), backingB));

    // Claim keys (1, 10) and (1, 30), then reuse key (1, 30) for backingB before cancelling
    // backingA.
    ASSERT_TRUE(manager.removeMapping(1, 10).has_value());
    ASSERT_TRUE(manager.removeMapping(1, 30).has_value());
    ASSERT_TRUE(manager.addMapping(1, 30, &dummy2, 0, sizeof(dummy2), backingB));

    // Keep (1, 20), then cancel remaining pending keys for backingA.
    ASSERT_TRUE(manager.addMapping(1, 21, &dummy1, 0, sizeof(dummy1), backingA));
    manager.cancelMappingsForBacking(backingA, std::make_pair(1u, 20u));
    EXPECT_FALSE(manager.removeMapping(1, 21).has_value());
    auto kept = manager.removeMapping(1, 20);
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(backingA, kept->backing);

    // Unrelated backingB entries (including replaced key (1, 30)) remain intact.
    EXPECT_TRUE(manager.removeMapping(1, 30).has_value());
    EXPECT_TRUE(manager.removeMapping(1, 40).has_value());

    // Verify cancelMappingsForBacking drops the map's reference cleanly so releasing probeBacking
    // runs the deleter outside ExternalObjectManager::mMutex.
    bool destroyedOutsideLock = false;
    auto probeBacking = std::shared_ptr<void>(&dummy1, [&](void*) {
        EXPECT_FALSE(manager.removeMapping(999, 999).has_value());
        destroyedOutsideLock = true;
    });
    ASSERT_TRUE(manager.addMapping(2, 50, &dummy1, 0, sizeof(dummy1), probeBacking));
    manager.cancelMappingsForBacking(probeBacking);
    EXPECT_FALSE(manager.removeMapping(2, 50).has_value());
    EXPECT_FALSE(destroyedOutsideLock);
    probeBacking.reset();
    EXPECT_TRUE(destroyedOutsideLock);
}

TEST(VirtioMappingTest, AddMappingRejectsInvalidArgs) {
    ExternalObjectManager manager;
    auto owner = std::make_shared<int>();
    EXPECT_FALSE(manager.addMapping(1, 1, nullptr, 0, 4096, owner));
    EXPECT_FALSE(manager.addMapping(1, 1, owner.get(), 0, 0, owner));
    EXPECT_FALSE(manager.addMapping(1, 1, owner.get(), 0, 4096, nullptr));
    EXPECT_FALSE(manager.removeMapping(1, 1).has_value());
}

}  // namespace
}  // namespace vk
}  // namespace host
}  // namespace gfxstream
