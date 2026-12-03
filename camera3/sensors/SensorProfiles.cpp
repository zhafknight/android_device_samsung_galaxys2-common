#include "SensorController.h"

#include <android-base/properties.h>
#include <linux/videodev2.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <string>

namespace smdk4x12 {
namespace {

// All advertised resolutions are 16-pixel aligned in width and 8-pixel aligned
// in height so FIMC1/FIMC2 DMA and /dev/s5p-jpeg MCU constraints are always
// satisfied without CPU scaling.
constexpr std::array kM5moOutputSizes = {
    Size{3264, 2448}, // 8MP 4:3  (M5MO native capture)
    Size{3264, 1968}, // 6.4MP    (M5MO native capture)
    Size{2048, 1536}, // 3MP 4:3  (M5MO native capture)
    Size{2048, 1232}, // 2.5MP    (M5MO native capture)
    Size{1920, 1080}, // 1080p    (M5MO native preview)
    Size{1280, 960},  // 1.2MP    (M5MO native capture)
    Size{1280, 720},  // 720p     (M5MO native preview)
    Size{800, 480},   // WVGA     (M5MO native preview & capture)
    Size{720, 480},   // D1       (M5MO native preview)
    Size{640, 480},   // VGA      (M5MO native preview & capture)
    Size{320, 240},   // QVGA     (M5MO native preview)
    Size{176, 144},   // QCIF     (M5MO native preview)
};

// Matches preview_frmsizes[] in drivers/media/video/m5mo.c (common U1 + Q1).
constexpr std::array kM5moU1PreviewSizes = {
    Size{1920, 1080}, Size{1280, 720}, Size{800, 480}, Size{720, 480},
    Size{640, 480},   Size{320, 240},  Size{176, 144},
};

// Matches preview_frmsizes[] in drivers/media/video/m5mo.c with CONFIG_MACH_Q1_BD.
constexpr std::array kM5moQ1PreviewSizes = {
    Size{1920, 1080}, Size{1280, 800}, Size{1280, 768}, Size{1280, 720},
    Size{1200, 800},  Size{1072, 800}, Size{980, 800},  Size{880, 720},
    Size{800, 480},   Size{720, 480},  Size{640, 480},  Size{320, 240},
    Size{176, 144},
};

// Matches capture_frmsizes[] in drivers/media/video/m5mo.c.
constexpr std::array kM5moCaptureSizes = {
    Size{3264, 2448}, Size{3264, 1968}, Size{2048, 1536}, Size{2048, 1232},
    Size{1280, 960},  Size{800, 480},   Size{640, 480},
};

constexpr std::array kS5k5bafxOutputSizes = {
    Size{1600, 1200}, // 2MP 4:3  (S5K5BAFX native capture)
    Size{1280, 960},  // 1.2MP 4:3
    Size{1280, 720},  // 720p 16:9
    Size{720, 480},   // D1
    Size{640, 480},   // VGA 4:3  (S5K5BAFX native preview)
    Size{320, 240},   // QVGA 4:3
    Size{176, 144},   // QCIF
};

constexpr std::array kS5k5bafxPreviewSizes = {
    Size{640, 480},
};

constexpr std::array kS5k5bafxCaptureSizes = {
    Size{1600, 1200},
};

const SensorProfile kM5moU1{
    .kind = SensorKind::M5MO,
    .name = "M5MO",
    .front = false,
    .fixedFocus = false,
    .flash = true,
    .aeLock = true,
    .awbLock = true,
    .orientation = 90,
    .focalLength = 4.03f,
    .horizontalViewAngle = 60.5f,
    .verticalViewAngle = 47.0f,
    .physicalWidth = 4.54f,
    .physicalHeight = 3.42f,
    .maxWidth = 3264,
    .maxHeight = 2448,
    .captureFormat = V4L2_PIX_FMT_NV21,
    .outputSizes = kM5moOutputSizes,
    .nativePreviewSizes = kM5moU1PreviewSizes,
    .nativeStillSizes = kM5moCaptureSizes,
};

const SensorProfile kM5moQ1 = [] {
  SensorProfile profile = kM5moU1;
  profile.nativePreviewSizes = kM5moQ1PreviewSizes;
  return profile;
}();

const SensorProfile kS5k5bafx{
    .kind = SensorKind::S5K5BAFX,
    .name = "S5K5BAFX",
    .front = true,
    .fixedFocus = true,
    .flash = false,
    .aeLock = false,
    .awbLock = false,
    .orientation = 270,
    .focalLength = 2.79f,
    .horizontalViewAngle = 62.0f,
    .verticalViewAngle = 48.0f,
    .physicalWidth = 3.2f,
    .physicalHeight = 2.4f,
    .maxWidth = 1600,
    .maxHeight = 1200,
    .captureFormat = V4L2_PIX_FMT_NV21,
    .outputSizes = kS5k5bafxOutputSizes,
    .nativePreviewSizes = kS5k5bafxPreviewSizes,
    .nativeStillSizes = kS5k5bafxCaptureSizes,
};

bool isQ1Device() {
  static const bool q1 = [] {
    const std::array properties = {
        "ro.product.device",       "ro.product.vendor.device",
        "ro.product.odm.device",   "ro.product.model",
        "ro.product.vendor.model", "ro.lineage.device",
    };
    for (const char *property : properties) {
      std::string value = android::base::GetProperty(property, "");
      std::transform(value.begin(), value.end(), value.begin(),
                     [](unsigned char c) { return std::tolower(c); });
      if (value.find("n7000") != std::string::npos ||
          value.find("q1") != std::string::npos) {
        return true;
      }
    }
    return false;
  }();
  return q1;
}

} // namespace

const SensorProfile &sensorProfile(int cameraId) {
  if (cameraId == 0)
    return isQ1Device() ? kM5moQ1 : kM5moU1;
  return kS5k5bafx;
}

Size chooseNativePreviewSize(const SensorProfile &profile, uint32_t width,
                             uint32_t height) {
  if (profile.nativePreviewSizes.empty())
    return {640, 480};

  // Exact match in the kernel's native preview table always wins.
  for (const Size &candidate : profile.nativePreviewSizes) {
    if (candidate.width == width && candidate.height == height)
      return candidate;
  }

  // Otherwise pick the smallest native preview size that covers the requested
  // resolution while minimizing aspect-ratio distortion, letting FIMC1/FIMC2
  // hardware perform the final scale to the exact stream dimensions.
  const double targetAspect =
      height ? static_cast<double>(width) / height : 4.0 / 3.0;
  const uint64_t targetPixels = static_cast<uint64_t>(width) * height;

  Size best = profile.nativePreviewSizes.front();
  double bestScore = std::numeric_limits<double>::max();
  for (const Size &candidate : profile.nativePreviewSizes) {
    const double aspect =
        static_cast<double>(candidate.width) / candidate.height;
    const double aspectDiff = std::fabs(aspect - targetAspect);
    const uint64_t pixels =
        static_cast<uint64_t>(candidate.width) * candidate.height;
    // Prefer candidates >= requested size; penalize undersized candidates.
    const double sizePenalty =
        pixels >= targetPixels
            ? static_cast<double>(pixels - targetPixels) / 4000000.0
            : 2.0 + static_cast<double>(targetPixels - pixels) / 1000000.0;
    const double score = aspectDiff * 4.0 + sizePenalty;
    if (score < bestScore) {
      bestScore = score;
      best = candidate;
    }
  }
  return best;
}

bool isNativeStillSize(const SensorProfile &profile, uint32_t width,
                       uint32_t height) {
  return std::any_of(
      profile.nativeStillSizes.begin(), profile.nativeStillSizes.end(),
      [&](const Size &s) { return s.width == width && s.height == height; });
}

} // namespace smdk4x12
