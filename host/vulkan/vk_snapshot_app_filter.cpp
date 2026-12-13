// Copyright 2026 The Android Open Source Project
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

#include "vk_snapshot_app_filter.h"

#include <array>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "gfxstream/host/process_resources.h"
#include "gfxstream/strings.h"
#include "gfxstream/system/System.h"

namespace gfxstream {
namespace host {
namespace vk {
namespace {

constexpr std::array<std::string_view, 3> kDefaultDenyListedPackages = {
    "com.drawelements.deqp",
    "org.khronos.gl_cts",
    "deqp-vk",
};

constexpr std::array<std::string_view, 11> kProtectedSystemProcesses = {
    "surfaceflinger",    "system_server", "zygote",       "zygote64",    "webview_zygote",
    "bootanimation",     "mediaserver",   "cameraserver", "audioserver", "com.android.systemui",
    "com.android.phone",
};

std::string_view trimWhitespace(std::string_view s) {
    while (!s.empty() &&
           (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool isVulkanSnapshotDenylistDisabled() {
    return gfxstream::base::getEnvironmentVariable(kVulkanSnapshotDisableDenylistEnv) == "1";
}

bool matchesExtraDenyList(std::string_view normalizedName) {
    const std::string extra =
        gfxstream::base::getEnvironmentVariable(kVulkanSnapshotExtraDenylistEnv);
    if (extra.empty()) {
        return false;
    }

    for (const std::string& token : gfxstream::Split(extra, ",;")) {
        const std::string normalizedToken = normalizeVulkanAppPackageName(token);
        if (!normalizedToken.empty() && normalizedToken == normalizedName) {
            return true;
        }
    }
    return false;
}

bool isDenyListedSnapshotPackage(std::string_view normalizedName) {
    if (normalizedName.empty() || isVulkanSnapshotDenylistDisabled()) {
        return false;
    }
    for (std::string_view pkg : kDefaultDenyListedPackages) {
        if (normalizedName == pkg) {
            return true;
        }
    }
    return matchesExtraDenyList(normalizedName);
}

bool hasPathTraversalOrBackslash(std::string_view path) {
    if (path.find('\\') != std::string_view::npos) {
        return true;
    }
    size_t segStart = 0;
    while (segStart <= path.size()) {
        const size_t slashPos = path.find('/', segStart);
        const std::string_view seg = (slashPos == std::string_view::npos)
                                         ? path.substr(segStart)
                                         : path.substr(segStart, slashPos - segStart);
        if (seg == "..") {
            return true;
        }
        if (slashPos == std::string_view::npos) {
            break;
        }
        segStart = slashPos + 1;
    }
    return false;
}

}  // namespace

std::string sanitizeVulkanMetadataString(std::string_view raw) {
    static_assert(kMaxVulkanMetadataStringLength == ProcessResources::kMaxProcessNameLength);
    return ProcessResources::sanitizeProcessName(raw);
}

bool isValidGuestPidForSnapshotClose(uint64_t guestPid) {
    return guestPid >= 2 && guestPid <= static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
}

std::string normalizeVulkanAppPackageName(std::string_view rawProcessOrAppName) {
    const std::string sanitized = sanitizeVulkanMetadataString(rawProcessOrAppName);
    std::string_view view = trimWhitespace(sanitized);
    if (view.empty()) {
        return "";
    }

    const size_t colonPos = view.find(':');
    if (colonPos != std::string_view::npos) {
        view = trimWhitespace(view.substr(0, colonPos));
    }

    // For user-writable /data/... paths without '..' traversal (e.g. /data/local/tmp/deqp-vk),
    // extract the binary basename while preserving system paths (/system/..., /vendor/...) and
    // traversal attempts (/data/../system/...) intact so they remain protected.
    if (view.rfind("/data/", 0) == 0 && !hasPathTraversalOrBackslash(view)) {
        const size_t slashPos = view.rfind('/');
        if (slashPos != std::string_view::npos && slashPos + 1 < view.size()) {
            view = view.substr(slashPos + 1);
        }
    }

    return std::string(view);
}

bool isLikelyAndroidPackageName(std::string_view rawName) {
    rawName = trimWhitespace(rawName);
    if (rawName.empty()) {
        return false;
    }
    const size_t colonPos = rawName.find(':');
    const std::string_view pkg =
        (colonPos != std::string_view::npos) ? rawName.substr(0, colonPos) : rawName;
    if (pkg.empty() || pkg.size() > 255) {
        return false;
    }

    auto isAsciiAlpha = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    auto isAsciiAlnum = [&](unsigned char c) { return isAsciiAlpha(c) || (c >= '0' && c <= '9'); };

    size_t segmentCount = 0;
    size_t segStart = 0;
    while (segStart <= pkg.size()) {
        const size_t dotPos = pkg.find('.', segStart);
        const std::string_view seg = (dotPos == std::string_view::npos)
                                         ? pkg.substr(segStart)
                                         : pkg.substr(segStart, dotPos - segStart);
        if (seg.empty() || !isAsciiAlpha(static_cast<unsigned char>(seg.front()))) {
            return false;
        }
        for (char c : seg) {
            if (!isAsciiAlnum(static_cast<unsigned char>(c)) && c != '_') {
                return false;
            }
        }
        ++segmentCount;
        if (dotPos == std::string_view::npos) {
            break;
        }
        segStart = dotPos + 1;
    }
    return segmentCount >= 2;
}

bool isSystemOrProtectedProcess(std::string_view normalizedName) {
    if (normalizedName.empty()) {
        return true;
    }
    if (normalizedName.front() == '/' || normalizedName.rfind("android.hardware.", 0) == 0) {
        return true;
    }
    for (std::string_view sysProc : kProtectedSystemProcesses) {
        if (normalizedName == sysProc) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> evaluateVulkanInstanceSnapshottability(bool vulkanSnapshotsEnabled,
                                                                  std::string_view processName,
                                                                  std::string_view applicationName,
                                                                  uint32_t clientApiVersion) {
    if (!vulkanSnapshotsEnabled) {
        return std::string("VulkanSnapshots disabled");
    }

    const uint32_t effectiveApiVersion =
        clientApiVersion != 0 ? clientApiVersion : VK_API_VERSION_1_0;
    std::vector<std::string> reasons;
    if (effectiveApiVersion >= VK_API_VERSION_1_4) {
        const uint32_t variant = VK_API_VERSION_VARIANT(effectiveApiVersion);
        const uint32_t major = VK_API_VERSION_MAJOR(effectiveApiVersion);
        const uint32_t minor = VK_API_VERSION_MINOR(effectiveApiVersion);
        std::string versionStr = std::to_string(major) + "." + std::to_string(minor);
        if (variant != 0) {
            versionStr = "variant " + std::to_string(variant) + " " + versionStr;
        }
        reasons.push_back("Vulkan API version " + versionStr);
    }

    const std::string normalizedProcessName = normalizeVulkanAppPackageName(processName);
    const std::string normalizedAppName = normalizeVulkanAppPackageName(applicationName);
    if ((!normalizedProcessName.empty() && isDenyListedSnapshotPackage(normalizedProcessName)) ||
        (!normalizedAppName.empty() && isDenyListedSnapshotPackage(normalizedAppName))) {
        reasons.push_back("deny-listed package");
    }

    if (reasons.empty()) {
        return std::nullopt;
    }

    return gfxstream::Join(reasons, ", ");
}

std::string formatNonSnapshottableVulkanApps(
    const std::vector<NonSnapshottableVulkanAppInfo>& apps) {
    std::vector<std::string> descriptions;
    descriptions.reserve(apps.size());
    for (const auto& app : apps) {
        descriptions.push_back((app.packageName.empty() ? "<unknown>" : app.packageName) +
                               " (ctx_id=" + std::to_string(app.contextId) + ", pid=" +
                               std::to_string(app.guestPid) + ", reason=" + app.reason + ")");
    }
    return gfxstream::Join(descriptions, ", ");
}

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
