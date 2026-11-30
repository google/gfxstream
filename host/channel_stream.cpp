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
#include "channel_stream.h"

#include <assert.h>
#include <memory.h>

#include "gfxstream/host/stream_utils.h"
#include "gfxstream/host/dma_device.h"
#include "gfxstream/common/logging.h"
#include "render-utils/RenderChannel.h"

namespace gfxstream {
namespace host {

using IoResult = RenderChannel::IoResult;

ChannelStream::ChannelStream(RenderChannelImpl* channel, size_t bufSize)
    : IOStream(bufSize), mChannel(channel) {
    mWriteBuffer.resize(bufSize);
}

void* ChannelStream::allocBuffer(size_t minSize) {
    if (mWriteBuffer.size() < minSize) {
        // The size is guest-controlled (decoder reply buffers), so report allocation
        // failure to the caller instead of letting SmallVector abort the process.
        if (!mWriteBuffer.try_reserve(minSize)) {
            GFXSTREAM_ERROR("%s: failed to allocate %zu byte write buffer", __func__, minSize);
            return nullptr;
        }
        mWriteBuffer.resize(minSize);
    }
    if (minSize > 0) {
        memset(mWriteBuffer.data(), 0, minSize);
    }
    return mWriteBuffer.data();
}

int ChannelStream::commitBuffer(size_t size) {
    assert(size <= mWriteBuffer.size());
    if (size > mWriteBuffer.size()) {
        size = mWriteBuffer.size();
    }
    if (mWriteBuffer.isAllocated()) {
        mWriteBuffer.resize(size);
        mChannel->writeToGuest(std::move(mWriteBuffer));
    } else {
        mChannel->writeToGuest(
                RenderChannel::Buffer(mWriteBuffer.data(), mWriteBuffer.data() + size));
    }
    return size;
}

const unsigned char* ChannelStream::readRaw(void* buf, size_t* inout_len) {
    size_t wanted = *inout_len;
    size_t count = 0U;
    auto dst = static_cast<uint8_t*>(buf);
    while (count < wanted) {
        if (mReadBufferLeft > 0) {
            size_t avail = std::min<size_t>(wanted - count, mReadBufferLeft);
            memcpy(dst + count,
                   mReadBuffer.data() + (mReadBuffer.size() - mReadBufferLeft),
                   avail);
            count += avail;
            mReadBufferLeft -= avail;
            continue;
        }
        bool blocking = (count == 0);
        auto result = mChannel->readFromGuest(&mReadBuffer, blocking);
        if (result == IoResult::Ok) {
            mReadBufferLeft = mReadBuffer.size();
            continue;
        }
        if (count > 0) {  // There is some data to return.
            break;
        }
        // Result can only be IoResult::Error if |count| == 0
        // since |blocking| was true, it cannot be IoResult::TryAgain.
        assert(result == IoResult::Error);
        return nullptr;
    }
    *inout_len = count;
    return (const unsigned char*)buf;
}

void* ChannelStream::getDmaForReading(uint64_t guest_paddr) {
    return g_gfxstream_dma_get_host_addr(guest_paddr);
}

void ChannelStream::unlockDma(uint64_t guest_paddr) {
    g_gfxstream_dma_unlock(guest_paddr);
}

void ChannelStream::forceStop() {
    mChannel->stopFromHost();
}

int ChannelStream::writeFully(const void* buf, size_t len) {
    if (len == 0) {
        return 0;
    }
    void* dstBuf = alloc(len);
    if (!dstBuf) {
        return -1;
    }
    memcpy(dstBuf, buf, len);
    flush();
    return 0;
}

const unsigned char* ChannelStream::readFully(void *buf, size_t len) {
    GFXSTREAM_FATAL("Not intended for use with ChannelStream");
    return nullptr;
}

void ChannelStream::onSave(gfxstream::Stream* stream) {
    // Write only the data that's left in read buffer, but in the same format
    // as saveBuffer() does.
    stream->putBe32(mReadBufferLeft);
    stream->write(mReadBuffer.data() + mReadBuffer.size() - mReadBufferLeft,
                  mReadBufferLeft);
    gfxstream::host::saveBuffer(stream, mWriteBuffer);
}

unsigned char* ChannelStream::onLoad(gfxstream::Stream* stream) {
    gfxstream::host::loadBuffer(stream, &mReadBuffer);
    mReadBufferLeft = mReadBuffer.size();
    gfxstream::host::loadBuffer(stream, &mWriteBuffer);
    if (m_bufsize > mWriteBuffer.size()) {
        m_bufsize = mWriteBuffer.size();
    }
    if (m_free > m_bufsize) {
        m_free = m_bufsize;
    }
    return reinterpret_cast<unsigned char*>(mWriteBuffer.data());
}

}  // namespace host
}  // namespace gfxstream
