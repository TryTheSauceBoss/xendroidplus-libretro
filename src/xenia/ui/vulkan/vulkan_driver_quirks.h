/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// From Xendroid+ (vulkan_driver_quirks.h): which Vulkan driver this is, and
// the workarounds the Arm Mali drivers need. Only the parts the core uses.

#ifndef XENIA_UI_VULKAN_VULKAN_DRIVER_QUIRKS_H_
#define XENIA_UI_VULKAN_VULKAN_DRIVER_QUIRKS_H_

#include <cstdint>
#include <cstring>

namespace xe {
namespace ui {
namespace vulkan {

// Numerical VkDriverId / PCI vendor constants kept header-only so both the
// Vulkan backend and dependency-free C++20 host tests share one source of
// truth (#81).
inline constexpr uint32_t kVkDriverIdMesaRadv = 3;
inline constexpr uint32_t kVkDriverIdQualcommProprietary = 8;
inline constexpr uint32_t kVkDriverIdArmProprietary = 9;
inline constexpr uint32_t kVkDriverIdMesaTurnip = 18;
inline constexpr uint32_t kVkDriverIdMesaPanvk = 20;
inline constexpr uint32_t kVkDriverIdSamsungProprietary = 21;

inline constexpr uint32_t kVendorIdImagination = 0x1010;
inline constexpr uint32_t kVendorIdArm = 0x13B5;
inline constexpr uint32_t kVendorIdSamsung = 0x144D;
inline constexpr uint32_t kVendorIdQualcomm = 0x5143;

inline constexpr char AsciiToLower(char c) {
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

inline bool ContainsCaseInsensitive(const char* haystack, const char* needle) {
  if (!haystack || !needle || needle[0] == '\0') {
    return false;
  }
  const size_t needle_len = std::strlen(needle);
  for (const char* p = haystack; *p != '\0'; ++p) {
    size_t i = 0;
    while (i < needle_len && p[i] != '\0' &&
           AsciiToLower(p[i]) == AsciiToLower(needle[i])) {
      ++i;
    }
    if (i == needle_len) {
      return true;
    }
  }
  return false;
}

// Parses Arm Mali proprietary driver version strings ("r34p0-01eac0",
// "r40p0", "r54p1-00rel0") into (major, minor). Returns false and zeroes
// outputs if no r<M>p<N> token is present.
inline bool ParseArmMaliDriverVersion(const char* version_source,
                                      uint32_t& major_out,
                                      uint32_t& minor_out) {
  major_out = 0u;
  minor_out = 0u;
  if (!version_source) {
    return false;
  }
  for (const char* p = version_source; *p != '\0'; ++p) {
    if (*p != 'r' || p[1] < '0' || p[1] > '9') {
      continue;
    }
    const char* q = p + 1;
    uint32_t major = 0u;
    while (*q >= '0' && *q <= '9') {
      if (major < 100000u) {
        major = major * 10u + uint32_t(*q - '0');
      }
      ++q;
    }
    if (*q != 'p' || q[1] < '0' || q[1] > '9') {
      continue;
    }
    ++q;
    uint32_t minor = 0u;
    while (*q >= '0' && *q <= '9') {
      if (minor < 100000u) {
        minor = minor * 10u + uint32_t(*q - '0');
      }
      ++q;
    }
    major_out = major;
    minor_out = minor;
    return true;
  }
  return false;
}

struct DriverClassification {
  bool is_panvk = false;
  bool is_malisx2 = false;
  bool is_arm_proprietary = false;
  bool is_armsx2_turnip = false;
  bool is_qualcomm_proprietary = false;
  uint32_t mali_driver_major = 0u;
  uint32_t mali_driver_minor = 0u;
};

// Pure driver identity classification distinguishing Mesa PanVK / malisx2
// (even when a kbase wrapper reports driverID == 0), Arm Mali proprietary
// blobs, armsx2-turnip custom builds, and Qualcomm proprietary blobs.
inline DriverClassification ClassifyVulkanDriver(
    uint32_t vendor_id, uint32_t driver_id, const char* driver_name,
    const char* driver_info, const char* mali_driver_override = nullptr) {
  DriverClassification out;
  out.is_panvk = driver_id == kVkDriverIdMesaPanvk ||
                 ContainsCaseInsensitive(driver_name, "panvk") ||
                 ContainsCaseInsensitive(driver_info, "malisx2") ||
                 ContainsCaseInsensitive(driver_name, "malisx2");
  out.is_malisx2 =
      out.is_panvk && (ContainsCaseInsensitive(driver_info, "malisx2") ||
                       ContainsCaseInsensitive(driver_name, "malisx2") ||
                       ContainsCaseInsensitive(driver_info, "kbase"));
  out.is_arm_proprietary =
      !out.is_panvk && (driver_id == kVkDriverIdArmProprietary ||
                        (driver_id == 0u && vendor_id == kVendorIdArm));
  out.is_armsx2_turnip =
      driver_id == kVkDriverIdMesaTurnip &&
      (ContainsCaseInsensitive(driver_info, "armsx2") ||
       ContainsCaseInsensitive(driver_name, "armsx2"));
  out.is_qualcomm_proprietary =
      driver_id == kVkDriverIdQualcommProprietary ||
      (driver_id == 0u && vendor_id == kVendorIdQualcomm);

  if (mali_driver_override && mali_driver_override[0] != '\0') {
    ParseArmMaliDriverVersion(mali_driver_override, out.mali_driver_major,
                              out.mali_driver_minor);
    out.is_arm_proprietary = true;
    out.is_panvk = false;
    out.is_malisx2 = false;
  } else if (out.is_arm_proprietary) {
    ParseArmMaliDriverVersion(driver_info, out.mali_driver_major,
                              out.mali_driver_minor);
  }
  return out;
}

struct MaliDriverQuirks {
  bool cap_spirv_13 = false;
  bool allow_dynamic_rendering = true;
  bool allow_extended_dynamic_state = true;
  bool enforce_host_coherent_readback = false;
  bool allow_ps_hw_rtz = true;
  bool allow_external_memory_host = true;
};

// Arm Mali proprietary errata matrix (r34p0 / r40p0 / r47p0 / r52p0 / r54p1),
// as in Xendroid+, vs Mesa PanVK / malisx2:
// - Both: host-visible memory for readback only from HOST_COHERENT types
//   (#168). vkInvalidateMappedMemoryRanges is DC CIVAC on Mali, which can
//   overwrite bytes the GPU has just written in a line the CPU dirtied.
// - Proprietary below r47: SPIR-V 1.3 at most (SDEN-3735689), no hardware
//   round-toward-zero in pixel shaders.
// - Proprietary below r52: no VK_KHR_dynamic_rendering (secondary command
//   buffer, occlusion query and depth/stencil suspension bugs), classic render
//   passes instead.
// - Proprietary below r44p1, r44, and r46 to r50 on Job Manager GPUs: no
//   extended dynamic state.
// - Unknown proprietary version: all of these.
// - PanVK: no VK_EXT_external_memory_host guest RAM import, which hangs at the
//   first frame on Mali-G77.
inline MaliDriverQuirks ComputeMaliQuirks(bool is_arm_proprietary,
                                          bool is_panvk, uint32_t major,
                                          uint32_t minor,
                                          bool is_job_manager) {
  MaliDriverQuirks q;
  if (is_panvk) {
    q.enforce_host_coherent_readback = true;
    q.allow_external_memory_host = false;
    return q;
  }
  if (!is_arm_proprietary) {
    return q;
  }
  const uint32_t rp = major * 100u + minor;
  const bool unknown_version = (major == 0u);
  q.cap_spirv_13 = unknown_version || major < 47u;
  q.allow_dynamic_rendering = !unknown_version && major >= 52u;
  q.allow_extended_dynamic_state =
      !unknown_version && rp >= 4401u && major != 44u &&
      !(is_job_manager && major >= 46u && major <= 50u);
  q.enforce_host_coherent_readback = true;
  q.allow_ps_hw_rtz = !unknown_version && major >= 47u;
  return q;
}

// Adreno 8xx under Turnip: a burst of resolves in one submission can run into
// the kgsl GPU timeout (VK_ERROR_DEVICE_LOST, Forza Horizon 2 in Xendroid+).
inline bool IsAdreno8xxDeviceName(const char* device_name) {
  if (!device_name) {
    return false;
  }
  return ContainsCaseInsensitive(device_name, "adreno (tm) 8") ||
         ContainsCaseInsensitive(device_name, "adreno 8") ||
         ContainsCaseInsensitive(device_name, "a830") ||
         ContainsCaseInsensitive(device_name, "a825") ||
         ContainsCaseInsensitive(device_name, "a840");
}

// The resolves a submission may hold at most, 0 for no limit:
// vulkan_submission_max_resolves, or with -1, 24 on Adreno 8xx under Turnip.
inline uint32_t EffectiveSubmissionMaxResolves(uint32_t driver_id,
                                               const char* device_name,
                                               int32_t cvar_max_resolves) {
  if (cvar_max_resolves >= 0) {
    return static_cast<uint32_t>(cvar_max_resolves);
  }
  if (driver_id == kVkDriverIdMesaTurnip &&
      IsAdreno8xxDeviceName(device_name)) {
    return 24u;
  }
  return 0u;
}

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_VULKAN_VULKAN_DRIVER_QUIRKS_H_
