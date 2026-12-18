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

#include "gles_version_detector.h"

#include <algorithm>

#include "OpenGLESDispatch/EGLDispatch.h"
#include "gfxstream/strings.h"
#include "gfxstream/host/driver_info.h"
#include "gfxstream/host/renderer_operations.h"
#include "gfxstream/misc/StringUtils.h"
#include "gfxstream/system/System.h"

namespace gfxstream {
namespace host {
namespace gl {

using gfxstream::HasExtension;

// Config + context attributes to query the underlying OpenGL if it is
// a OpenGL ES backend. Only try for OpenGL ES 3, and assume OpenGL ES 2
// exists (if it doesn't, this is the least of our problems).
static const EGLint gles3ConfigAttribs[] =
    { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT, EGL_NONE };

static const EGLint pbufAttribs[] =
    { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };

static const EGLint gles31Attribs[] =
   { EGL_CONTEXT_MAJOR_VERSION_KHR, 3,
     EGL_CONTEXT_MINOR_VERSION_KHR, 1, EGL_NONE };

static const EGLint gles30Attribs[] =
   { EGL_CONTEXT_MAJOR_VERSION_KHR, 3,
     EGL_CONTEXT_MINOR_VERSION_KHR, 0, EGL_NONE };

static bool sTryContextCreation(EGLDisplay dpy, GLESDispatchMaxVersion ver) {
    EGLConfig config;
    EGLSurface surface;

    const EGLint* contextAttribs = nullptr;

    // Assume ES2 capable.
    if (ver == GLES_DISPATCH_MAX_VERSION_2) return true;

    switch (ver) {
    case GLES_DISPATCH_MAX_VERSION_3_0:
        contextAttribs = gles30Attribs;
        break;
    case GLES_DISPATCH_MAX_VERSION_3_1:
        contextAttribs = gles31Attribs;
        break;
    default:
        break;
    }

    if (!contextAttribs) return false;

    int numConfigs;
    if (!s_egl.eglChooseConfig(
            dpy, gles3ConfigAttribs, &config, 1, &numConfigs) ||
        numConfigs == 0) {
        return false;
    }

    surface = s_egl.eglCreatePbufferSurface(dpy, config, pbufAttribs);
    if (surface == EGL_NO_SURFACE) {
        return false;
    }

    EGLContext ctx = s_egl.eglCreateContext(dpy, config, EGL_NO_CONTEXT,
                                            contextAttribs);

    if (ctx == EGL_NO_CONTEXT) {
        s_egl.eglDestroySurface(dpy, surface);
        return false;
    } else {
        s_egl.eglDestroyContext(dpy, ctx);
        s_egl.eglDestroySurface(dpy, surface);
        return true;
    }
}

GLESDispatchMaxVersion calcMaxVersionFromDispatch(const gfxstream::host::FeatureSet& features,
                                                  EGLDisplay dpy) {
    // TODO: 3.1 is the highest
    GLESDispatchMaxVersion maxVersion =
       GLES_DISPATCH_MAX_VERSION_3_1;

    if (get_gfxstream_renderer() == SELECTED_RENDERER_HOST
        || get_gfxstream_renderer() == SELECTED_RENDERER_SWIFTSHADER_INDIRECT
        || get_gfxstream_renderer() == SELECTED_RENDERER_LAVAPIPE
        || get_gfxstream_renderer() == SELECTED_RENDERER_ANGLE_INDIRECT) {
        if (s_egl.eglGetMaxGLESVersion) {
            maxVersion =
                (GLESDispatchMaxVersion)s_egl.eglGetMaxGLESVersion(dpy);
        }
    } else {
        if (!sTryContextCreation(dpy, GLES_DISPATCH_MAX_VERSION_3_1)) {
            maxVersion = GLES_DISPATCH_MAX_VERSION_3_0;
            if (!sTryContextCreation(dpy, GLES_DISPATCH_MAX_VERSION_3_0)) {
                maxVersion = GLES_DISPATCH_MAX_VERSION_2;
            }
        }
    }

    return maxVersion;
}

// For determining whether or not to use core profile OpenGL.
// (Note: This does not affect the detection of possible core profile configs,
// just whether to use them)
bool shouldEnableCoreProfile() {
    static const bool kEglOnEgl =
        gfxstream::base::getEnvironmentVariable("ANDROID_EGL_ON_EGL") == "1";
    if (kEglOnEgl) {
        return false;
    }
    int dispatchMaj, dispatchMin;

    get_gfxstream_gles_version(&dispatchMaj, &dispatchMin);
    return get_gfxstream_renderer() == SELECTED_RENDERER_HOST &&
           dispatchMaj > 2;
}

static void sAddExtensionIfSupported(GLESDispatchMaxVersion currVersion,
                              const std::string& from,
                              GLESDispatchMaxVersion extVersion,
                              const std::string& ext,
                              std::string& to) {
    // If we chose a GLES version less than or equal to
    // the |extVersion| the extension |ext| is tagged with,
    // filter it according to the allowlist.
    if (HasExtension(from.c_str(), ext.c_str()) &&
        currVersion > extVersion) {
        to += ext;
        to += " ";
    }
}

static bool sAllowedExtensionsGLES2(const std::string& hostExt) {

#define ALLOWED(ext) \
    if (hostExt == #ext) return true; \

ALLOWED(GL_OES_compressed_ETC1_RGB8_texture)
ALLOWED(GL_OES_depth24)
ALLOWED(GL_OES_depth32)
ALLOWED(GL_OES_depth_texture)
ALLOWED(GL_OES_depth_texture_cube_map)
ALLOWED(GL_OES_EGL_image)
ALLOWED(GL_OES_EGL_image_external)
ALLOWED(GL_OES_EGL_sync)
ALLOWED(GL_OES_element_index_uint)
ALLOWED(GL_OES_framebuffer_object)
ALLOWED(GL_OES_packed_depth_stencil)
ALLOWED(GL_OES_rgb8_rgba8)
ALLOWED(GL_OES_standard_derivatives)
ALLOWED(GL_OES_texture_float)
ALLOWED(GL_OES_texture_float_linear)
ALLOWED(GL_OES_texture_half_float)
ALLOWED(GL_OES_texture_half_float_linear)
ALLOWED(GL_OES_texture_npot)
ALLOWED(GL_OES_texture_3D)
ALLOWED(GL_OVR_multiview2)
ALLOWED(GL_EXT_multiview_texture_multisample)
ALLOWED(GL_EXT_blend_minmax)
ALLOWED(GL_EXT_color_buffer_half_float)
ALLOWED(GL_EXT_draw_buffers)
ALLOWED(GL_EXT_instanced_arrays)
ALLOWED(GL_EXT_occlusion_query_boolean)
ALLOWED(GL_EXT_read_format_bgra)
ALLOWED(GL_EXT_texture_compression_rgtc)
ALLOWED(GL_EXT_texture_filter_anisotropic)
ALLOWED(GL_EXT_texture_format_BGRA8888)
ALLOWED(GL_EXT_texture_rg)
ALLOWED(GL_ANGLE_framebuffer_blit)
ALLOWED(GL_ANGLE_framebuffer_multisample)
ALLOWED(GL_ANGLE_instanced_arrays)
ALLOWED(GL_CHROMIUM_texture_filtering_hint)
ALLOWED(GL_NV_fence)
ALLOWED(GL_NV_framebuffer_blit)
ALLOWED(GL_NV_read_depth)

#if defined(__linux__)
ALLOWED(GL_EXT_texture_compression_bptc)
ALLOWED(GL_EXT_texture_compression_s3tc)
#endif

#undef ALLOWED

    return false;
}

std::string filterExtensionsBasedOnMaxVersion(const gfxstream::host::FeatureSet& features,
                                              GLESDispatchMaxVersion ver,
                                              const std::string& exts) {
    // We need to advertise ES 2 extensions if:
    // a. the dispatch version on the host is ES 2
    // b. the guest image is not updated for ES 3+
    // (GLESDynamicVersion is disabled)
    if (ver > GLES_DISPATCH_MAX_VERSION_2 && features.GlesDynamicVersion.enabled()) {
        return exts;
    }

    std::string filteredExtensions;
    filteredExtensions.reserve(4096);
    auto add = [&filteredExtensions](const std::string& hostExt) {
        if (!hostExt.empty() &&
            sAllowedExtensionsGLES2(hostExt)) {
            filteredExtensions += hostExt;
            filteredExtensions += " ";
        }
    };

    gfxstream::base::split<std::string>(exts, " ", add);

    return filteredExtensions;
}

// Guest GL2Encoder support for GL_TEXTURE_BUFFER and glTexBuffer*() shipped in
// Android 14 (API 34, b/206367167). Android 13 (API 33, tm-release through
// tm-qpr3-release) and earlier guest encoders reject GL_TEXTURE_BUFFER with
// GL_INVALID_ENUM before anything reaches the host.
static constexpr int kMinGuestApiLevelForTextureBuffer = 34;

std::string filterExtensionsBasedOnGuestApiLevel(int guestApiLevel, const std::string& exts) {
    if (guestApiLevel <= 0 || guestApiLevel >= kMinGuestApiLevelForTextureBuffer) {
        return exts;
    }

    std::string filteredExtensions;
    filteredExtensions.reserve(exts.size());
    auto add = [&filteredExtensions](const std::string& hostExt) {
        if (hostExt.empty() || hostExt == "GL_EXT_texture_buffer" ||
            hostExt == "GL_OES_texture_buffer") {
            return;
        }
        filteredExtensions += hostExt;
        filteredExtensions += " ";
    };

    gfxstream::base::split<std::string>(exts, " ", add);

    return filteredExtensions;
}

}  // namespace gl
}  // namespace host
}  // namespace gfxstream
