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

#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gfxstream {
namespace host {
namespace vk {

struct NonSnapshottableVulkanAppInfo {
    uint32_t contextId = 0;
    uint64_t guestPid = 0;
    std::string packageName;
    std::string applicationName;
    std::string reason;
};

// Environment variable names controlling snapshot package filtering for debugging:
// - ANDROID_EMU_VULKAN_SNAPSHOT_DISABLE_DENYLIST=1 disables built-in and extra package deny-lists.
// - ANDROID_EMU_VULKAN_SNAPSHOT_DENYLIST="pkg1,pkg2" adds extra comma/semicolon-separated packages
//   or binary basenames to the deny-list.
inline constexpr const char* kVulkanSnapshotDisableDenylistEnv =
    "ANDROID_EMU_VULKAN_SNAPSHOT_DISABLE_DENYLIST";
inline constexpr const char* kVulkanSnapshotExtraDenylistEnv =
    "ANDROID_EMU_VULKAN_SNAPSHOT_DENYLIST";

// Maximum length retained when storing or logging untrusted guest metadata strings.
inline constexpr size_t kMaxVulkanMetadataStringLength = 256;

// Sanitizes an untrusted guest process/application metadata string by capping its length to
// kMaxVulkanMetadataStringLength, replacing ASCII control characters (< 0x20 or 0x7f) with
// spaces, and trimming leading/trailing ASCII whitespace to prevent log injection and host memory
// amplification.
std::string sanitizeVulkanMetadataString(std::string_view raw);

// Returns true if guestPid is within the valid user-process POSIX PID range [2, INT32_MAX]
// (rejecting 0, PID 1 init, and out-of-range 64-bit values).
bool isValidGuestPidForSnapshotClose(uint64_t guestPid);

// Normalizes a raw guest process or application name into an Android package name or native
// binary basename:
// - Sanitizes control characters and trims surrounding ASCII whitespace
// - Strips any subprocess suffix starting with ':' (e.g. "com.drawelements.deqp:testercore" ->
//   "com.drawelements.deqp")
// - Strips directory components for user-writable /data/... paths without '..' traversal
//   (e.g. "/data/local/tmp/deqp-vk" -> "deqp-vk") while preserving system paths ("/system/bin/...")
//   and traversal paths ("/data/../...") intact so they are treated as protected
std::string normalizeVulkanAppPackageName(std::string_view rawProcessOrAppName);

// Returns true if rawName looks like an Android application package name (with optional
// ':subprocess' suffix), e.g. "com.android.vending" or "com.android.chrome:privileged_process0".
// Used on older guest ICDs that do not send vkSetDebugMetadataAsyncGOOGLE so that a context
// retains its package identity across multiple VkInstances (e.g. ANGLE + "android framework").
bool isLikelyAndroidPackageName(std::string_view rawName);

// Returns true if the normalized name is a protected Android system process or native daemon
// that must never be killed.
bool isSystemOrProtectedProcess(std::string_view normalizedName);

// Evaluates whether a Vulkan instance / process is snapshottable.
// Returns a human-readable non-snapshottable reason if the process cannot be snapshotted, or
// std::nullopt if it is snapshottable.
// - When vulkanSnapshotsEnabled is false (legacy path), all Vulkan instances are non-snapshottable.
// - When vulkanSnapshotsEnabled is true (minigbm path), instances requesting Vulkan >= 1.4
//   or matching the package deny-list (unless ANDROID_EMU_VULKAN_SNAPSHOT_DISABLE_DENYLIST=1)
//   are non-snapshottable.
std::optional<std::string> evaluateVulkanInstanceSnapshottability(bool vulkanSnapshotsEnabled,
                                                                  std::string_view processName,
                                                                  std::string_view applicationName,
                                                                  uint32_t clientApiVersion);

// Formats a list of non-snapshottable Vulkan apps for error logs, rendering
// empty package names as "<unknown>".
std::string formatNonSnapshottableVulkanApps(
    const std::vector<NonSnapshottableVulkanAppInfo>& apps);

}  // namespace vk
}  // namespace host
}  // namespace gfxstream
