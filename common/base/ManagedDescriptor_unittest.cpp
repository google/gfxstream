// Copyright 2022 The Android Open Source Project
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

#include "gfxstream/ManagedDescriptor.h"

namespace gfxstream {
namespace base {
namespace {

using ::testing::_;
using ::testing::AtLeast;

struct PlatformTraitTest {
    using DescriptorType = int;
    MOCK_METHOD(void, closeDescriptor, (DescriptorType));
    MOCK_METHOD(std::optional<DescriptorType>, dupDescriptor, (DescriptorType));
};

using ManagedDescriptorForTesting = ManagedDescriptorBase<PlatformTraitTest>;

TEST(ManagedDescriptorTest, ShouldCloseAnInitializedDescriptorOutOfScope) {
    PlatformTraitTest::DescriptorType rawDescriptor = 42;
    PlatformTraitTest platformTrait;
    {
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        { ManagedDescriptorForTesting descriptor(rawDescriptor, platformTrait); }
    }
    {
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        {
            ManagedDescriptorForTesting descriptor(rawDescriptor, platformTrait);
            descriptor = ManagedDescriptorForTesting(platformTrait);
        }
    }
}

TEST(ManagedDescriptorTest, ShouldNotCloseForAnUninitializedDescriptorOutOfScope) {
    PlatformTraitTest platformTrait;
    EXPECT_CALL(platformTrait, closeDescriptor(_)).Times(0);
    { ManagedDescriptorForTesting descriptor(platformTrait); }
    {
        ManagedDescriptorForTesting descriptor(42, platformTrait);
        descriptor.release();
    }
}

TEST(ManagedDescriptorTest, ShouldGetTheCorrectRawDescriptor) {
    PlatformTraitTest platformTrait;
    PlatformTraitTest::DescriptorType rawDescriptor = 42;
    EXPECT_CALL(platformTrait, closeDescriptor(_)).Times(AtLeast(1));
    {
        ManagedDescriptorForTesting descriptor(rawDescriptor, platformTrait);
        EXPECT_EQ(descriptor.release(), rawDescriptor);
    }
    {
        ManagedDescriptorForTesting descriptor(rawDescriptor, platformTrait);
        EXPECT_EQ(descriptor.get(), rawDescriptor);
    }
    {
        ManagedDescriptorForTesting descriptor(platformTrait);
        EXPECT_EQ(descriptor.release(), std::nullopt);
    }
    {
        ManagedDescriptorForTesting descriptor(platformTrait);
        EXPECT_EQ(descriptor.get(), std::nullopt);
    }
}

TEST(ManagedDescriptorTest, ShouldCloseOnceIfMoved) {
    PlatformTraitTest platformTrait;
    PlatformTraitTest::DescriptorType rawDescriptor = 42;
    {
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        {
            ManagedDescriptorForTesting descriptor1(rawDescriptor, platformTrait),
                descriptor2(platformTrait);
            descriptor2 = std::move(descriptor1);
        }
    }
    {
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        {
            ManagedDescriptorForTesting descriptor1(rawDescriptor, platformTrait);
            ManagedDescriptorForTesting descriptor2(std::move(descriptor1));
        }
    }
    {
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        {
            ManagedDescriptorForTesting descriptor(rawDescriptor, platformTrait);
// Self moves are discouraged but want to test that it still works:
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wself-move"
#endif
            descriptor = std::move(descriptor);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
        }
    }

    {
        PlatformTraitTest::DescriptorType anotherRawDescriptor = 2871;
        EXPECT_CALL(platformTrait, closeDescriptor(rawDescriptor)).Times(1);
        EXPECT_CALL(platformTrait, closeDescriptor(anotherRawDescriptor)).Times(1);
        {
            ManagedDescriptorForTesting descriptor1(rawDescriptor, platformTrait);
            ManagedDescriptorForTesting descriptor2(anotherRawDescriptor, platformTrait);
            descriptor1 = std::move(descriptor2);
        }
    }
}

TEST(ManagedDescriptorTest, DupDuplicatesAndClosesBoth) {
    PlatformTraitTest platformTrait;
    EXPECT_CALL(platformTrait, dupDescriptor(42)).WillOnce(::testing::Return(43));
    EXPECT_CALL(platformTrait, closeDescriptor(43)).Times(1);
    EXPECT_CALL(platformTrait, closeDescriptor(42)).Times(1);

    ManagedDescriptorForTesting original(42, platformTrait);
    auto duplicated = original.dup();
    ASSERT_TRUE(duplicated.has_value());
    EXPECT_EQ(duplicated->get(), 43);
    EXPECT_EQ(original.get(), 42);
}

TEST(ManagedDescriptorTest, DupReturnsNulloptWhenEmptyOrFailed) {
    PlatformTraitTest platformTrait;
    EXPECT_CALL(platformTrait, dupDescriptor(_)).Times(0);
    ManagedDescriptorForTesting empty(platformTrait);
    EXPECT_FALSE(empty.dup().has_value());

    ::testing::Mock::VerifyAndClearExpectations(&platformTrait);
    EXPECT_CALL(platformTrait, dupDescriptor(42)).WillOnce(::testing::Return(std::nullopt));
    EXPECT_CALL(platformTrait, closeDescriptor(42)).Times(1);
    ManagedDescriptorForTesting descriptor(42, platformTrait);
    EXPECT_FALSE(descriptor.dup().has_value());
}

struct RefCountedHandle {
    int refs = 0;
};

struct RefCountedPointerTrait {
    using DescriptorType = RefCountedHandle*;
    void closeDescriptor(DescriptorType handle) {
        if (handle != nullptr) {
            --handle->refs;
        }
    }
    std::optional<DescriptorType> dupDescriptor(DescriptorType handle) {
        if (handle == nullptr) {
            return std::nullopt;
        }
        ++handle->refs;
        return handle;
    }
};

TEST(ManagedDescriptorTest, RefCountedPointerTraitBalancesAcquireAndRelease) {
    RefCountedHandle obj{.refs = 1};
    {
        ManagedDescriptorBase<RefCountedPointerTrait> owned(&obj);
        auto duped = owned.dup();
        ASSERT_TRUE(duped.has_value());
        EXPECT_EQ(obj.refs, 2);

        auto released = duped->release();
        ASSERT_TRUE(released.has_value());
        EXPECT_EQ(*released, &obj);
        EXPECT_EQ(duped->release(), std::nullopt);
    }
    // `owned` released its ref; the manually `release()`d ref remains until explicitly dropped.
    EXPECT_EQ(obj.refs, 1);
    RefCountedPointerTrait{}.closeDescriptor(&obj);
    EXPECT_EQ(obj.refs, 0);

    // Null handle cannot be duplicated and is a no-op to close.
    ManagedDescriptorBase<RefCountedPointerTrait> nullHandle(nullptr);
    EXPECT_FALSE(nullHandle.dup().has_value());
}

}  // namespace
}  // namespace base
}  // namespace gfxstream
