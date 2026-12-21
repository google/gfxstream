/*
* Copyright (C) 2016 The Android Open Source Project
*
* Licensed under the Apache License, Version 2.0 (the "License");
* you may not use this file except in compliance with the License.
* You may obtain a copy of the License at
*
* http://www.apache.org/licenses/LICENSE-2.0
*
* Unless required by applicable law or agreed to in writing, software
* distributed under the License is distributed on an "AS IS" BASIS,
* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
* See the License for the specific language governing permissions and
* limitations under the License.
*/

#include "yuv_converter.h"

#include <stdio.h>

#include <algorithm>
#include <string>

#include "OpenGLESDispatch/DispatchTables.h"
#include "gfxstream/host/guest_operations.h"
#include "gfxstream/common/logging.h"
#include "gfxstream/host/renderer_operations.h"

namespace gfxstream {
namespace host {
namespace gl {

static GLint getGlTextureFormat(GfxstreamFormat format, YuvPlane plane) {
    switch (format) {
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21: {
            switch (plane) {
                case YuvPlane::Y:
                case YuvPlane::U:
                case YuvPlane::V:
                    return GL_R8;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21: {
            switch (plane) {
                case YuvPlane::Y:
                    return GL_R8;
                case YuvPlane::UV:
                    return GL_RG8;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::P010: {
            switch (plane) {
                case YuvPlane::Y:
                    return GL_R16UI;
                case YuvPlane::UV:
                    return GL_RG16UI;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        default: {
            GFXSTREAM_ERROR("Invalid format:%d", static_cast<int>(format));
            return 0;
        }
    }
}

static GLenum getGlPixelFormat(GfxstreamFormat format, YuvPlane plane) {
    switch (format) {
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21: {
            switch (plane) {
                case YuvPlane::Y:
                case YuvPlane::U:
                case YuvPlane::V:
                    return GL_RED;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21: {
            switch (plane) {
                case YuvPlane::Y:
                    return GL_RED;
                case YuvPlane::UV:
                    return GL_RG;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::P010: {
            switch (plane) {
                case YuvPlane::Y:
                    return GL_RED_INTEGER;
                case YuvPlane::UV:
                    return GL_RG_INTEGER;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        default: {
            GFXSTREAM_ERROR("Invalid format:%d", static_cast<int>(format));
            return 0;
        }
    }
}

static GLsizei getGlPixelType(GfxstreamFormat format, YuvPlane plane) {
    switch (format) {
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21: {
            switch (plane) {
                case YuvPlane::Y:
                case YuvPlane::U:
                case YuvPlane::V:
                    return GL_UNSIGNED_BYTE;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21: {
            switch (plane) {
                case YuvPlane::Y:
                case YuvPlane::UV:
                    return GL_UNSIGNED_BYTE;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        case GfxstreamFormat::P010: {
            switch (plane) {
                case YuvPlane::Y:
                case YuvPlane::UV:
                    return GL_UNSIGNED_SHORT;
                default:
                    GFXSTREAM_ERROR("Invalid plane for format:%d", static_cast<int>(format));
                    return 0;
            }
        }
        default: {
            GFXSTREAM_ERROR("Invalid format:%d", static_cast<int>(format));
            return 0;
        }
    }
}

// NV12 and YUV420 are all packed
static void NV12ToYUV420PlanarInPlaceConvert(int nWidth,
                                             int nHeight,
                                             uint8_t* pFrame,
                                             uint8_t* pQuad) {
    std::vector<uint8_t> tmp;
    if (pQuad == nullptr) {
        tmp.resize(nWidth * nHeight / 4);
        pQuad = tmp.data();
    }
    int nPitch = nWidth;
    uint8_t *puv = pFrame + nPitch * nHeight, *pu = puv,
            *pv = puv + nPitch * nHeight / 4;
    for (int y = 0; y < nHeight / 2; y++) {
        for (int x = 0; x < nWidth / 2; x++) {
            pu[y * nPitch / 2 + x] = puv[y * nPitch + x * 2];
            pQuad[y * nWidth / 2 + x] = puv[y * nPitch + x * 2 + 1];
        }
    }
    memcpy(pv, pQuad, nWidth * nHeight / 4);
}

inline uint32_t alignToPower2(uint32_t val, uint32_t align) {
    return (val + (align - 1)) & ~(align - 1);
}

// getYUVOffsets(), given a YUV-formatted buffer that is arranged
// according to the spec
// https://developer.android.com/reference/android/graphics/ImageFormat.html#YUV
// In particular, Android YUV widths are aligned to 16 pixels.
// Inputs:
// |yv12|: the YUV-formatted buffer
// Outputs:
// |yOffsetBytes|: offset into |yv12| of the start of the Y component
// |uOffsetBytes|: offset into |yv12| of the start of the U component
// |vOffsetBytes|: offset into |yv12| of the start of the V component
static bool getYUVOffsets(int width,
                          int height,
                          GfxstreamFormat format,
                          uint32_t* yWidth,
                          uint32_t* yHeight,
                          uint32_t* yOffsetBytes,
                          uint32_t* yStridePixels,
                          uint32_t* yStrideBytes,
                          uint32_t* uWidth,
                          uint32_t* uHeight,
                          uint32_t* uOffsetBytes,
                          uint32_t* uStridePixels,
                          uint32_t* uStrideBytes,
                          uint32_t* vWidth,
                          uint32_t* vHeight,
                          uint32_t* vOffsetBytes,
                          uint32_t* vStridePixels,
                          uint32_t* vStrideBytes) {
    switch (format) {
        case GfxstreamFormat::YV12: {
            *yWidth = width;
            *yHeight = height;
            *yOffsetBytes = 0;
            // Luma stride is 32 bytes aligned in minigbm, 16 in goldfish
            // gralloc.
            *yStridePixels = alignToPower2(width, get_gfxstream_guest_android_gralloc() == MINIGBM
                    ? 32 : 16);
            *yStrideBytes = *yStridePixels;

            // Chroma stride is 16 bytes aligned.
            *vWidth = width / 2;
            *vHeight = height / 2;
            *vOffsetBytes = (*yStrideBytes) * (*yHeight);
            *vStridePixels = alignToPower2((*yStridePixels) / 2, 16);
            *vStrideBytes = (*vStridePixels);

            *uWidth = width / 2;
            *uHeight = height / 2;
            *uOffsetBytes = (*vOffsetBytes) + ((*vStrideBytes) * (*vHeight));
            *uStridePixels = alignToPower2((*yStridePixels) / 2, 16);
            *uStrideBytes = *uStridePixels;
            break;
        }
        case GfxstreamFormat::YV21: {
            *yWidth = width;
            *yHeight = height;
            *yOffsetBytes = 0;
            *yStridePixels = width;
            *yStrideBytes = *yStridePixels;

            *uWidth = width / 2;
            *uHeight = height / 2;
            *uOffsetBytes = (*yStrideBytes) * (*yHeight);
            *uStridePixels = (*yStridePixels) / 2;
            *uStrideBytes = *uStridePixels;

            *vWidth = width / 2;
            *vHeight = height / 2;
            *vOffsetBytes = (*uOffsetBytes) + ((*uStrideBytes) * (*uHeight));
            *vStridePixels = (*yStridePixels) / 2;
            *vStrideBytes = (*vStridePixels);
            break;
        }
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21: {
            *yWidth = width;
            *yHeight = height;
            *yOffsetBytes = 0;
            *yStridePixels = width;
            *yStrideBytes = *yStridePixels;

            *uWidth = width / 2;
            *uHeight = height / 2;
            *uStridePixels = (*yStridePixels) / 2;
            *uStrideBytes = *uStridePixels;

            *vWidth = width / 2;
            *vHeight = height / 2;
            *vStridePixels = (*yStridePixels) / 2;
            *vStrideBytes = (*vStridePixels);

            const uint32_t uvBaseBytes = (*yStrideBytes) * (*yHeight);
            if (format == GfxstreamFormat::NV12) {
                *uOffsetBytes = uvBaseBytes;
                *vOffsetBytes = uvBaseBytes + 1;
            } else {
                *vOffsetBytes = uvBaseBytes;
                *uOffsetBytes = uvBaseBytes + 1;
            }
            break;
        }
        case GfxstreamFormat::P010: {
            *yWidth = width;
            *yHeight = height;
            *yOffsetBytes = 0;
            *yStridePixels = width;
            *yStrideBytes = (*yStridePixels) * /*bytes per pixel=*/2;

            *uWidth = width / 2;
            *uHeight = height / 2;
            *uOffsetBytes = (*yStrideBytes) * (*yHeight);
            *uStridePixels = (*uWidth);
            *uStrideBytes = *uStridePixels  * /*bytes per pixel=*/2;

            *vWidth = width / 2;
            *vHeight = height / 2;
            *vOffsetBytes = (*uOffsetBytes) + 2;
            *vStridePixels = (*vWidth);
            *vStrideBytes = (*vStridePixels)  * /*bytes per pixel=*/2;
            break;
        }
        default: {
            GFXSTREAM_ERROR("Unknown format: 0x%x", static_cast<uint32_t>(format));
            return false;
        }
    }
    return true;
}

// Allocates an OpenGL texture that is large enough for a single plane of
// a YUV buffer of the given format and returns the texture name in the
// `outTextureName` argument.
void YUVConverter::createYUVGLTex(GLenum textureUnit,
                                  GLsizei width,
                                  GLsizei height,
                                  GfxstreamFormat format,
                                  YuvPlane plane,
                                  GLuint* outTextureName) {
    const GLint textureFormat = getGlTextureFormat(format, plane);
    const GLenum pixelFormat = getGlPixelFormat(format, plane);
    const GLenum pixelType = getGlPixelType(format, plane);
    if (textureFormat == 0 || pixelFormat == 0 || pixelType == 0) {
        if (outTextureName) {
            *outTextureName = 0;
        }
        return;
    }
    s_gles2.glActiveTexture(textureUnit);
    s_gles2.glGenTextures(1, outTextureName);
    s_gles2.glBindTexture(GL_TEXTURE_2D, *outTextureName);
    s_gles2.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    s_gles2.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GLint unprevAlignment = 0;
    s_gles2.glGetIntegerv(GL_UNPACK_ALIGNMENT, &unprevAlignment);
    s_gles2.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    s_gles2.glTexImage2D(GL_TEXTURE_2D, 0, textureFormat, width, height, 0, pixelFormat, pixelType, NULL);
    s_gles2.glPixelStorei(GL_UNPACK_ALIGNMENT, unprevAlignment);
    s_gles2.glActiveTexture(GL_TEXTURE0);
}

static bool readYUVTex(GLuint tex, GfxstreamFormat format,
                       YuvPlane plane, void* pixels, uint32_t pixelsStride) {
    const GLenum pixelFormat = getGlPixelFormat(format, plane);
    const GLenum pixelType = getGlPixelType(format, plane);
    if (pixelFormat == 0 || pixelType == 0) {
        return false;
    }
    GLuint prevTexture = 0;
    s_gles2.glGetIntegerv(GL_TEXTURE_BINDING_2D, (GLint*)&prevTexture);
    s_gles2.glBindTexture(GL_TEXTURE_2D, tex);
    GLint prevAlignment = 0;
    s_gles2.glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlignment);
    s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    GLint prevStride = 0;
    s_gles2.glGetIntegerv(GL_PACK_ROW_LENGTH, &prevStride);
    s_gles2.glPixelStorei(GL_PACK_ROW_LENGTH, pixelsStride);

    if (s_gles2.glGetTexImage) {
        s_gles2.glGetTexImage(GL_TEXTURE_2D, 0, pixelFormat, pixelType, pixels);
    }

    s_gles2.glPixelStorei(GL_PACK_ROW_LENGTH, prevStride);
    s_gles2.glPixelStorei(GL_PACK_ALIGNMENT, prevAlignment);
    s_gles2.glBindTexture(GL_TEXTURE_2D, prevTexture);
    return true;
}

// Updates a given YUV buffer's plane texture at the coordinates
// (x, y, width, height), with the raw YUV data in |pixels|.  We
// cannot view the result properly until after conversion; this is
// to be used only as input to the conversion shader.
static void subUpdateYUVGLTex(GLenum texture_unit,
                              GLuint tex,
                              int x,
                              int y,
                              int width,
                              int height,
                              GfxstreamFormat format,
                              YuvPlane plane,
                              const void* pixels) {
    const GLenum pixelFormat = getGlPixelFormat(format, plane);
    const GLenum pixelType = getGlPixelType(format, plane);
    if (pixelFormat == 0 || pixelType == 0) {
        return;
    }

    s_gles2.glActiveTexture(texture_unit);
    s_gles2.glBindTexture(GL_TEXTURE_2D, tex);
    GLint unprevAlignment = 0;
    s_gles2.glGetIntegerv(GL_UNPACK_ALIGNMENT, &unprevAlignment);
    s_gles2.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    s_gles2.glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, pixelFormat, pixelType, pixels);
    s_gles2.glPixelStorei(GL_UNPACK_ALIGNMENT, unprevAlignment);
    s_gles2.glActiveTexture(GL_TEXTURE0);
}

bool YUVConverter::checkAndUpdateColorAspectsChanged(void* metadata) {
    bool needToUpdateConversionShader = false;
    if (metadata) {
        uint64_t type = *(uint64_t*)(metadata);
        uint8_t* pmetadata = (uint8_t*)(metadata);
        if (type == 1) {
            uint64_t primaries = *(uint64_t*)(pmetadata + 8);
            uint64_t range = *(uint64_t*)(pmetadata + 16);
            uint64_t transfer = *(uint64_t*)(pmetadata + 24);
            if (primaries != mColorPrimaries || range != mColorRange ||
                transfer != mColorTransfer) {
                mColorPrimaries = primaries;
                mColorRange = range;
                mColorTransfer = transfer;
                needToUpdateConversionShader = true;
            }
        }
    }

    return needToUpdateConversionShader;
}

void YUVConverter::createYUVGLShader() {
    // P010 needs uint samplers.
    if (mFormat == GfxstreamFormat::P010 && !mHasGlsl3Support) {
        return;
    }

    static const char kVertShader[] = R"(
precision highp float;
attribute mediump vec4 aPosition;
attribute highp vec2 aTexCoord;
varying highp vec2 vTexCoord;
void main(void) {
  gl_Position = aPosition;
  vTexCoord = aTexCoord;
}
    )";

    static const char kFragShaderVersion3[] = R"(#version 300 es)";

    static const char kFragShaderBegin[] = R"(
precision highp float;

varying highp vec2 vTexCoord;

uniform highp float uYWidthCutoff;
uniform highp float uUVWidthCutoff;
    )";
    static const char kFragShaderBeginVersion3[] = R"(
precision highp float;

layout (location = 0) out vec4 FragColor;
in highp vec2 vTexCoord;

uniform highp float uYWidthCutoff;
uniform highp float uUVWidthCutoff;
    )";

    static const char kSamplerUniforms[] = R"(
uniform sampler2D uSamplerY;
uniform sampler2D uSamplerU;
uniform sampler2D uSamplerV;
    )";
    static const char kSamplerUniformsUint[] = R"(
uniform highp usampler2D uSamplerY;
uniform highp usampler2D uSamplerU;
uniform highp usampler2D uSamplerV;
    )";

    static const char kFragShaderMainBegin[] = R"(
void main(void) {
    highp vec2 yTexCoords = vTexCoord;
    highp vec2 uvTexCoords = vTexCoord;

    // For textures with extra padding for alignment (e.g. YV12 pads to 16),
    // scale the coordinates to only sample from the non-padded area.
    yTexCoords.x *= uYWidthCutoff;
    uvTexCoords.x *= uUVWidthCutoff;

    highp vec3 yuv;
)";

    static const char kSampleY[] = R"(
    yuv[0] = texture2D(uSamplerY, yTexCoords).r;
    )";
    static const char kSampleUV[] = R"(
    yuv[1] = texture2D(uSamplerU, uvTexCoords).r;
    yuv[2] = texture2D(uSamplerV, uvTexCoords).r;
    )";
    static const char kSampleInterleavedUV[] = R"(
    // Note: uSamplerU and vSamplerV refer to the same texture.
    yuv[1] = texture2D(uSamplerU, uvTexCoords).r;
    yuv[2] = texture2D(uSamplerV, uvTexCoords).g;
    )";
    static const char kSampleInterleavedVU[] = R"(
    // Note: uSamplerU and vSamplerV refer to the same texture.
    yuv[1] = texture2D(uSamplerU, uvTexCoords).g;
    yuv[2] = texture2D(uSamplerV, uvTexCoords).r;
    )";

    static const char kSample10BitYUV[] = R"(
        uint yRaw = texture(uSamplerY, yTexCoords).r;
        uint uRaw = texture(uSamplerU, uvTexCoords).r;
        uint vRaw = texture(uSamplerV, uvTexCoords).g;

        // P010 values are stored in the upper 10-bits of 16-bit unsigned shorts.
        yuv[0] = float(yRaw >> 6) / 1023.0;
        yuv[1] = float(uRaw >> 6) / 1023.0;
        yuv[2] = float(vRaw >> 6) / 1023.0;
    )";

    // default
    // limited range (2) 601 (4) sRGB transfer (3)
    static const char kFragShaderMain_2_4_3[] = R"(
    yuv[0] = yuv[0] - 0.0625;
    yuv[1] = (yuv[1] - 0.5);
    yuv[2] = (yuv[2] - 0.5);

    highp float yscale = 1.1643835616438356;
    highp vec3 rgb = mat3(            yscale,               yscale,            yscale,
                                           0, -0.39176229009491365, 2.017232142857143,
                          1.5960267857142856,  -0.8129676472377708,                 0) * yuv;

    )";

    // full range (1) 601 (4) sRGB transfer (3)
    static const char kFragShaderMain_1_4_3[] = R"(
    yuv[0] = yuv[0];
    yuv[1] = (yuv[1] - 0.5);
    yuv[2] = (yuv[2] - 0.5);

    highp float yscale = 1.0;
    highp vec3 rgb = mat3(            yscale,               yscale,            yscale,
                                           0, -0.344136* yscale, 1.772* yscale,
                          yscale*1.402,  -0.714136* yscale,                 0) * yuv;

    )";

    // limited range (2) 709 (1) sRGB transfer (3)
    static const char kFragShaderMain_2_1_3[] = R"(
    highp float xscale = 219.0/ 224.0;
    yuv[0] = yuv[0] - 0.0625;
    yuv[1] = xscale* (yuv[1] - 0.5);
    yuv[2] = xscale* (yuv[2] - 0.5);

    highp float yscale = 255.0/219.0;
    highp vec3 rgb = mat3(            yscale,               yscale,            yscale,
                                           0, -0.1873* yscale, 1.8556* yscale,
                          yscale*1.5748,  -0.4681* yscale,                 0) * yuv;

    )";

    static const char kFragShaderMainEnd[] = R"(
    gl_FragColor = vec4(rgb, 1.0);
}
    )";

    static const char kFragShaderMainEndVersion3[] = R"(
    FragColor = vec4(rgb, 1.0);
}
    )";
    std::string vertShaderSource(kVertShader);
    std::string fragShaderSource;

    if (mFormat == GfxstreamFormat::P010) {
        fragShaderSource += kFragShaderVersion3;
        fragShaderSource += kFragShaderBeginVersion3;
    } else {
        fragShaderSource += kFragShaderBegin;
    }

    if (mFormat == GfxstreamFormat::P010) {
        fragShaderSource += kSamplerUniformsUint;
    } else {
        fragShaderSource += kSamplerUniforms;
    }

    fragShaderSource += kFragShaderMainBegin;

    switch (mFormat) {
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21:
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21: {
            fragShaderSource += kSampleY;
            if (IsInterleavedChromaYuvFormat(mFormat)) {
                auto chromaOrderingOpt = GetYuvChromaOrdering(mFormat);
                if (!chromaOrderingOpt) {
                    const std::string formatString = ToString(mFormat);
                    GFXSTREAM_ERROR("Failed to get chroma ordering for format %s",
                                    formatString.c_str());
                    return;
                }
                auto chromaOrdering = *chromaOrderingOpt;
                if (chromaOrdering == YuvChromaOrdering::UV) {
                    fragShaderSource += kSampleInterleavedUV;
                } else {
                    fragShaderSource += kSampleInterleavedVU;
                }
            } else {
                fragShaderSource += kSampleUV;
            }
            break;
        }
        case GfxstreamFormat::P010:
        case GfxstreamFormat::P210: {
            fragShaderSource += kSample10BitYUV;
            break;
        }
        default: {
            GFXSTREAM_ERROR("%s: invalid format:%d", __FUNCTION__, static_cast<int>(mFormat));
            return;
        }
    }

    if (mColorRange == 1 && mColorPrimaries == 4) {
        fragShaderSource += kFragShaderMain_1_4_3;
    } else if (mColorRange == 2 && mColorPrimaries == 1) {
        fragShaderSource += kFragShaderMain_2_1_3;
    } else {
        fragShaderSource += kFragShaderMain_2_4_3;
    }

    if (mFormat == GfxstreamFormat::P010) {
        fragShaderSource += kFragShaderMainEndVersion3;
    } else {
        fragShaderSource += kFragShaderMainEnd;
    }

    const GLchar* const vertShaderSourceChars = vertShaderSource.c_str();
    const GLchar* const fragShaderSourceChars = fragShaderSource.c_str();
    const GLint vertShaderSourceLen = vertShaderSource.length();
    const GLint fragShaderSourceLen = fragShaderSource.length();

    GLuint vertShader = s_gles2.glCreateShader(GL_VERTEX_SHADER);
    GLuint fragShader = s_gles2.glCreateShader(GL_FRAGMENT_SHADER);
    s_gles2.glShaderSource(vertShader, 1, &vertShaderSourceChars, &vertShaderSourceLen);
    s_gles2.glShaderSource(fragShader, 1, &fragShaderSourceChars, &fragShaderSourceLen);
    s_gles2.glCompileShader(vertShader);
    s_gles2.glCompileShader(fragShader);

    for (GLuint shader : {vertShader, fragShader}) {
        GLint status = GL_FALSE;
        s_gles2.glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
        if (status == GL_FALSE) {
            GLchar error[1024];
            s_gles2.glGetShaderInfoLog(shader, sizeof(error), nullptr, &error[0]);
            GFXSTREAM_FATAL("Failed to compile YUV conversion shader: %s", error);
            s_gles2.glDeleteShader(shader);
            return;
        }
    }

    mProgram = s_gles2.glCreateProgram();
    s_gles2.glAttachShader(mProgram, vertShader);
    s_gles2.glAttachShader(mProgram, fragShader);
    s_gles2.glLinkProgram(mProgram);

    GLint status = GL_FALSE;
    s_gles2.glGetProgramiv(mProgram, GL_LINK_STATUS, &status);
    if (status == GL_FALSE) {
        GLchar error[1024];
        s_gles2.glGetProgramInfoLog(mProgram, sizeof(error), 0, &error[0]);
        GFXSTREAM_FATAL("Failed to link YUV conversion program: %s", error);
        s_gles2.glDeleteProgram(mProgram);
        mProgram = 0;
        return;
    }

    mUniformLocYWidthCutoff = s_gles2.glGetUniformLocation(mProgram, "uYWidthCutoff");
    mUniformLocUVWidthCutoff = s_gles2.glGetUniformLocation(mProgram, "uUVWidthCutoff");
    mUniformLocSamplerY = s_gles2.glGetUniformLocation(mProgram, "uSamplerY");
    mUniformLocSamplerU = s_gles2.glGetUniformLocation(mProgram, "uSamplerU");
    mUniformLocSamplerV = s_gles2.glGetUniformLocation(mProgram, "uSamplerV");
    mAttributeLocPos = s_gles2.glGetAttribLocation(mProgram, "aPosition");
    mAttributeLocTexCoord = s_gles2.glGetAttribLocation(mProgram, "aTexCoord");

    s_gles2.glDeleteShader(vertShader);
    s_gles2.glDeleteShader(fragShader);
}

void YUVConverter::createYUVGLFullscreenQuad() {
    s_gles2.glGenBuffers(1, &mQuadVertexBuffer);
    s_gles2.glGenBuffers(1, &mQuadIndexBuffer);

    static const float kVertices[] = {
        +1, -1, +0, +1, +0,
        +1, +1, +0, +1, +1,
        -1, +1, +0, +0, +1,
        -1, -1, +0, +0, +0,
    };

    static const GLubyte kIndices[] = { 0, 1, 2, 2, 3, 0 };

    s_gles2.glBindBuffer(GL_ARRAY_BUFFER, mQuadVertexBuffer);
    s_gles2.glBufferData(GL_ARRAY_BUFFER, sizeof(kVertices), kVertices, GL_STATIC_DRAW);
    s_gles2.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mQuadIndexBuffer);
    s_gles2.glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(kIndices), kIndices, GL_STATIC_DRAW);
}

static void doYUVConversionDraw(GLuint program,
                                GLint uniformLocYWidthCutoff,
                                GLint uniformLocUVWidthCutoff,
                                GLint uniformLocYSampler,
                                GLint uniformLocUSampler,
                                GLint uniformLocVSampler,
                                GLint attributeLocTexCoord,
                                GLint attributeLocPos,
                                GLuint quadVertexBuffer,
                                GLuint quadIndexBuffer,
                                float uYWidthCutoff,
                                float uUVWidthCutoff) {
    const GLsizei kVertexAttribStride = 5 * sizeof(GL_FLOAT);
    const GLvoid* kVertexAttribPosOffset = (GLvoid*)0;
    const GLvoid* kVertexAttribCoordOffset = (GLvoid*)(3 * sizeof(GL_FLOAT));

    s_gles2.glUseProgram(program);

    s_gles2.glUniform1f(uniformLocYWidthCutoff, uYWidthCutoff);
    s_gles2.glUniform1f(uniformLocUVWidthCutoff, uUVWidthCutoff);

    s_gles2.glUniform1i(uniformLocYSampler, 0);
    s_gles2.glUniform1i(uniformLocUSampler, 1);
    s_gles2.glUniform1i(uniformLocVSampler, 2);

    s_gles2.glBindBuffer(GL_ARRAY_BUFFER, quadVertexBuffer);
    s_gles2.glEnableVertexAttribArray(attributeLocPos);
    s_gles2.glEnableVertexAttribArray(attributeLocTexCoord);

    s_gles2.glVertexAttribPointer(attributeLocPos, 3, GL_FLOAT, false,
                                  kVertexAttribStride,
                                  kVertexAttribPosOffset);
    s_gles2.glVertexAttribPointer(attributeLocTexCoord, 2, GL_FLOAT, false,
                                  kVertexAttribStride,
                                  kVertexAttribCoordOffset);

    s_gles2.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, quadIndexBuffer);
    s_gles2.glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_BYTE, 0);

    s_gles2.glDisableVertexAttribArray(attributeLocPos);
    s_gles2.glDisableVertexAttribArray(attributeLocTexCoord);
}

// initialize(): allocate GPU memory for YUV components,
// and create shaders and vertex data.
YUVConverter::YUVConverter(int width, int height, GfxstreamFormat format)
    : mWidth(width),
      mHeight(height),
      mFormat(format),
      mColorBufferFormat(format) {}

static bool isSupportedConverterFormat(GfxstreamFormat format) {
    switch (format) {
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21:
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21:
        case GfxstreamFormat::P010:
            return true;
        default:
            return false;
    }
}

bool YUVConverter::init(int width, int height, GfxstreamFormat format) {
    uint32_t yWidth = 0, yHeight = 0, yOffsetBytes = 0, yStridePixels = 0, yStrideBytes = 0;
    uint32_t uWidth = 0, uHeight = 0, uOffsetBytes = 0, uStridePixels = 0, uStrideBytes = 0;
    uint32_t vWidth = 0, vHeight = 0, vOffsetBytes = 0, vStridePixels = 0, vStrideBytes = 0;
    if (!getYUVOffsets(width, height, format,
                       &yWidth, &yHeight, &yOffsetBytes, &yStridePixels, &yStrideBytes,
                       &uWidth, &uHeight, &uOffsetBytes, &uStridePixels, &uStrideBytes,
                       &vWidth, &vHeight, &vOffsetBytes, &vStridePixels, &vStrideBytes)) {
        return false;
    }

    int glesMajor = 0;
    int glesMinor = 0;
    get_gfxstream_gles_version(&glesMajor, &glesMinor);
    mHasGlsl3Support = glesMajor >= 3;
    if (format == GfxstreamFormat::P010 && !mHasGlsl3Support) {
        // TODO: perhaps fallback to just software conversion.
        GFXSTREAM_ERROR("P010 requires GLES 3 support (have %d.%d).", glesMajor, glesMinor);
        return false;
    }

    mFormat = format;
    mWidth = width;
    mHeight = height;
    if (!mTextureY) {
        createYUVGLTex(GL_TEXTURE0, yStridePixels, yHeight, format, YuvPlane::Y, &mTextureY);
    }
    if (IsInterleavedChromaYuvFormat(format)) {
        if (!mTextureU) {
            createYUVGLTex(GL_TEXTURE1, uStridePixels, uHeight, format, YuvPlane::UV, &mTextureU);
            mTextureV = mTextureU;
        }
    } else {
        if (!mTextureU) {
            createYUVGLTex(GL_TEXTURE1, uStridePixels, uHeight, format, YuvPlane::U, &mTextureU);
        }
        if (!mTextureV) {
            createYUVGLTex(GL_TEXTURE2, vStridePixels, vHeight, format, YuvPlane::V, &mTextureV);
        }
    }
    if (!mTextureY || !mTextureU || (!IsInterleavedChromaYuvFormat(format) && !mTextureV)) {
        reset();
        return false;
    }

    if (mProgram) {
        s_gles2.glDeleteProgram(mProgram);
        mProgram = 0;
    }
    createYUVGLShader();
    if (mProgram == 0) {
        reset();
        return false;
    }
    if (!mQuadVertexBuffer || !mQuadIndexBuffer) {
        createYUVGLFullscreenQuad();
    }
    return true;
}

void YUVConverter::saveGLState() {
    s_gles2.glGetFloatv(GL_VIEWPORT, mCurrViewport);
    s_gles2.glGetIntegerv(GL_ACTIVE_TEXTURE, &mCurrTexUnit);
    s_gles2.glGetIntegerv(GL_TEXTURE_BINDING_2D, &mCurrTexBind);
    s_gles2.glGetIntegerv(GL_CURRENT_PROGRAM, &mCurrProgram);
    s_gles2.glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &mCurrVbo);
    s_gles2.glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &mCurrIbo);
}

void YUVConverter::restoreGLState() {
    s_gles2.glViewport(mCurrViewport[0], mCurrViewport[1],
                       mCurrViewport[2], mCurrViewport[3]);
    s_gles2.glActiveTexture(mCurrTexUnit);
    s_gles2.glUseProgram(mCurrProgram);
    s_gles2.glBindBuffer(GL_ARRAY_BUFFER, mCurrVbo);
    s_gles2.glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mCurrIbo);
}

uint32_t YUVConverter::getDataSize() {
    uint32_t yWidth = 0, yHeight = 0, yOffsetBytes = 0, yStridePixels = 0, yStrideBytes = 0;
    uint32_t uWidth = 0, uHeight = 0, uOffsetBytes = 0, uStridePixels = 0, uStrideBytes = 0;
    uint32_t vWidth = 0, vHeight = 0, vOffsetBytes = 0, vStridePixels = 0, vStrideBytes = 0;
    if (!getYUVOffsets(mWidth, mHeight, mFormat,
                       &yWidth, &yHeight, &yOffsetBytes, &yStridePixels, &yStrideBytes,
                       &uWidth, &uHeight, &uOffsetBytes, &uStridePixels, &uStrideBytes,
                       &vWidth, &vHeight, &vOffsetBytes, &vStridePixels, &vStrideBytes)) {
        return 0;
    }

    return yStrideBytes * yHeight + uStrideBytes * uHeight + vStrideBytes * vHeight;
}

bool YUVConverter::canReadPixels() { return s_gles2.glGetTexImage != nullptr; }

bool YUVConverter::readPixels(uint8_t* pixels, uint32_t pixels_size) {
    uint32_t yWidth = 0, yHeight = 0, yOffsetBytes = 0, yStridePixels = 0, yStrideBytes = 0;
    uint32_t uWidth = 0, uHeight = 0, uOffsetBytes = 0, uStridePixels = 0, uStrideBytes = 0;
    uint32_t vWidth = 0, vHeight = 0, vOffsetBytes = 0, vStridePixels = 0, vStrideBytes = 0;
    if (!getYUVOffsets(mWidth, mHeight, mFormat,
                       &yWidth, &yHeight, &yOffsetBytes, &yStridePixels, &yStrideBytes,
                       &uWidth, &uHeight, &uOffsetBytes, &uStridePixels, &uStrideBytes,
                       &vWidth, &vHeight, &vOffsetBytes, &vStridePixels, &vStrideBytes)) {
        return false;
    }

    const uint32_t needed = yStrideBytes * yHeight + uStrideBytes * uHeight + vStrideBytes * vHeight;
    if (pixels_size < needed) {
        const std::string formatString = ToString(mFormat);
        GFXSTREAM_ERROR(
            "YUVConverter::readPixels failed for %dx%d (%s): output buffer size %u bytes is "
            "smaller than required %u bytes.",
            mWidth, mHeight, formatString.c_str(), pixels_size, needed);
        return false;
    }

    if (IsInterleavedChromaYuvFormat(mFormat)) {
        if (!readYUVTex(mTextureV, mFormat, YuvPlane::UV,
                        pixels + std::min(uOffsetBytes, vOffsetBytes), uStridePixels)) {
            return false;
        }
    } else {
        if (!readYUVTex(mTextureU, mFormat, YuvPlane::U, pixels + uOffsetBytes, uStridePixels) ||
            !readYUVTex(mTextureV, mFormat, YuvPlane::V, pixels + vOffsetBytes, vStridePixels)) {
            return false;
        }
    }

    if (mFormat == GfxstreamFormat::NV12 && mColorBufferFormat == GfxstreamFormat::YV21) {
        NV12ToYUV420PlanarInPlaceConvert(mWidth, mHeight, pixels, pixels);
    }

    // Read the Y plane last because so that we can use it as a scratch space.
    return readYUVTex(mTextureY, mFormat, YuvPlane::Y, pixels + yOffsetBytes, yStridePixels);
}

void YUVConverter::swapTextures(GfxstreamFormat format, GLuint* textures, void* metadata) {
    if (!textures) {
        GFXSTREAM_ERROR("YUVConverter::swapTextures: null textures.");
        return;
    }
    if (!isSupportedConverterFormat(format)) {
        GFXSTREAM_ERROR("YUVConverter::swapTextures: unsupported format 0x%x",
                        static_cast<uint32_t>(format));
        return;
    }
    const bool wasInterleaved = (mTextureV == mTextureU);
    if (IsInterleavedChromaYuvFormat(format)) {
        std::swap(textures[0], mTextureY);
        std::swap(textures[1], mTextureU);
        if (!wasInterleaved && mTextureV) {
            s_gles2.glDeleteTextures(1, &mTextureV);
        }
        mTextureV = mTextureU;
    } else {
        if (wasInterleaved) {
            mTextureV = 0;
        }
        std::swap(textures[0], mTextureY);
        std::swap(textures[1], mTextureU);
        std::swap(textures[2], mTextureV);
    }

    mFormat = format;

    const bool needToUpdateConversionShader = checkAndUpdateColorAspectsChanged(metadata);
    if (needToUpdateConversionShader) {
        saveGLState();
        if (!init(mWidth, mHeight, mFormat)) {
            GFXSTREAM_ERROR("YUVConverter::swapTextures: failed to reinitialize shader for 0x%x",
                            static_cast<uint32_t>(mFormat));
        }
        restoreGLState();
    }

    mTexturesSwapped = true;
}

// drawConvert: per-frame updates.
// Update YUV textures, then draw the fullscreen
// quad set up above, which results in a framebuffer
// with the RGB colors.
void YUVConverter::drawConvert(int x, int y, int width, int height, const char* pixels) {
    drawConvertFromFormat(mFormat, x, y, width, height, pixels);
}

bool YUVConverter::drawConvertFromFormat(GfxstreamFormat format, int x, int y, int width,
                                         int height, const char* pixels, void* metadata) {
    const bool uploadFormatChanged = !mTexturesSwapped && pixels && (format != mFormat);
    const GfxstreamFormat targetFormat = uploadFormatChanged ? format : mFormat;

    if (!pixels && targetFormat != GfxstreamFormat::NV12) {
        // special case: draw from texture, only support NV12 for now
        // as cuvid's native format is NV12.
        // TODO: add more formats if there are such needs in the future.
        GFXSTREAM_ERROR("Unsupported YUV format for texture draw: 0x%x",
                        static_cast<uint32_t>(targetFormat));
        return false;
    }

    uint32_t yWidth = 0, yHeight = 0, yOffsetBytes = 0, yStridePixels = 0, yStrideBytes = 0;
    uint32_t uWidth = 0, uHeight = 0, uOffsetBytes = 0, uStridePixels = 0, uStrideBytes = 0;
    uint32_t vWidth = 0, vHeight = 0, vOffsetBytes = 0, vStridePixels = 0, vStrideBytes = 0;
    if (!getYUVOffsets(width, height, targetFormat,
                       &yWidth, &yHeight, &yOffsetBytes, &yStridePixels, &yStrideBytes,
                       &uWidth, &uHeight, &uOffsetBytes, &uStridePixels, &uStrideBytes,
                       &vWidth, &vHeight, &vOffsetBytes, &vStridePixels, &vStrideBytes)) {
        return false;
    }

    if (targetFormat == GfxstreamFormat::P010) {
        int glesMajor = 0;
        int glesMinor = 0;
        get_gfxstream_gles_version(&glesMajor, &glesMinor);
        mHasGlsl3Support = glesMajor >= 3;
        if (!mHasGlsl3Support) {
            // TODO: perhaps fallback to just software conversion.
            return false;
        }
    }

    saveGLState();
    const bool needToUpdateConversionShader = checkAndUpdateColorAspectsChanged(metadata);
    const bool dimensionsChanged = pixels && (width != mWidth || height != mHeight);

    if (dimensionsChanged || uploadFormatChanged) {
        reset();
    }

    const bool initNeeded = (mProgram == 0) || uploadFormatChanged || needToUpdateConversionShader;
    if (initNeeded && !init(width, height, targetFormat)) {
        restoreGLState();
        return false;
    }

    s_gles2.glViewport(x, y, width, height);

    if (!updateCutoffs(static_cast<float>(yWidth),
                       static_cast<float>(yStridePixels),
                       static_cast<float>(uWidth),
                       static_cast<float>(uStridePixels))) {
        restoreGLState();
        return false;
    }

    if (pixels) {
        subUpdateYUVGLTex(GL_TEXTURE0, mTextureY, x, y, yStridePixels, yHeight, mFormat, YuvPlane::Y, pixels + yOffsetBytes);
        if (IsInterleavedChromaYuvFormat(mFormat)) {
            subUpdateYUVGLTex(GL_TEXTURE1, mTextureU, x, y, uStridePixels, uHeight, mFormat, YuvPlane::UV, pixels + std::min(uOffsetBytes, vOffsetBytes));
        } else {
            subUpdateYUVGLTex(GL_TEXTURE1, mTextureU, x, y, uStridePixels, uHeight, mFormat, YuvPlane::U, pixels + uOffsetBytes);
            subUpdateYUVGLTex(GL_TEXTURE2, mTextureV, x, y, vStridePixels, vHeight, mFormat, YuvPlane::V, pixels + vOffsetBytes);
        }
    }

    s_gles2.glActiveTexture(GL_TEXTURE0);
    s_gles2.glBindTexture(GL_TEXTURE_2D, mTextureY);
    s_gles2.glActiveTexture(GL_TEXTURE1);
    s_gles2.glBindTexture(GL_TEXTURE_2D, mTextureU);
    s_gles2.glActiveTexture(GL_TEXTURE2);
    s_gles2.glBindTexture(GL_TEXTURE_2D, mTextureV);

    doYUVConversionDraw(mProgram,
                        mUniformLocYWidthCutoff,
                        mUniformLocUVWidthCutoff,
                        mUniformLocSamplerY,
                        mUniformLocSamplerU,
                        mUniformLocSamplerV,
                        mAttributeLocTexCoord,
                        mAttributeLocPos,
                        mQuadVertexBuffer,
                        mQuadIndexBuffer,
                        mYWidthCutoff,
                        mUVWidthCutoff);

    restoreGLState();
    return true;
}

bool YUVConverter::updateCutoffs(float yWidth, float yStridePixels,
                                 float uvWidth, float uvStridePixels) {
    switch (mFormat) {
        case GfxstreamFormat::YV12:
        case GfxstreamFormat::YV21:
            mYWidthCutoff = yWidth / yStridePixels;
            mUVWidthCutoff = uvWidth / uvStridePixels;
            return true;
        case GfxstreamFormat::NV12:
        case GfxstreamFormat::NV21:
        case GfxstreamFormat::P010:
            mYWidthCutoff = 1.0f;
            mUVWidthCutoff = 1.0f;
            return true;
        default:
            GFXSTREAM_ERROR("Input not a YUV format: 0x%x", static_cast<uint32_t>(mFormat));
            return false;
    }
}

void YUVConverter::reset() {
    if (mQuadIndexBuffer) s_gles2.glDeleteBuffers(1, &mQuadIndexBuffer);
    if (mQuadVertexBuffer) s_gles2.glDeleteBuffers(1, &mQuadVertexBuffer);
    if (mProgram) s_gles2.glDeleteProgram(mProgram);
    if (mTextureY) s_gles2.glDeleteTextures(1, &mTextureY);
    if (mTextureU) s_gles2.glDeleteTextures(1, &mTextureU);
    if (mTextureV && mTextureV != mTextureU) s_gles2.glDeleteTextures(1, &mTextureV);
    mQuadIndexBuffer = 0;
    mQuadVertexBuffer = 0;
    mProgram = 0;
    mTextureY = 0;
    mTextureU = 0;
    mTextureV = 0;
}

YUVConverter::~YUVConverter() {
    reset();
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
