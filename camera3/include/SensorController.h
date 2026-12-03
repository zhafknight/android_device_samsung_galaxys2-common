#pragma once

#include "CameraMetadata.h"

#include <cstdint>
#include <span>
#include <unordered_map>

namespace smdk4x12 {

class ExynosPipeline;

// Exynos 4210 (galaxys2-common: GT-N7000 / GT-I9100) sensors:
//   Camera 0 (Rear):  Fujitsu M-5MO 8MP ISP
//   Camera 1 (Front): Samsung S5K5BAFX 2MP YUV sensor
enum class SensorKind { M5MO, S5K5BAFX };

struct Size {
  uint32_t width;
  uint32_t height;
};

struct SensorProfile {
  SensorKind kind;
  const char *name;
  bool front;
  bool fixedFocus;
  bool flash;
  bool aeLock;
  bool awbLock;
  int orientation;
  float focalLength;
  float horizontalViewAngle;
  float verticalViewAngle;
  float physicalWidth;
  float physicalHeight;
  uint32_t maxWidth;
  uint32_t maxHeight;
  uint32_t captureFormat;
  std::span<const Size> outputSizes;
  std::span<const Size> nativePreviewSizes;
  std::span<const Size> nativeStillSizes;
};

const SensorProfile &sensorProfile(int cameraId);
Size chooseNativePreviewSize(const SensorProfile &profile, uint32_t width,
                             uint32_t height);
bool isNativeStillSize(const SensorProfile &profile, uint32_t width,
                       uint32_t height);

class SensorController {
public:
  SensorController(int cameraId, ExynosPipeline *pipeline);

  int apply(const CameraMetadata &settings);
  int setSensorMode(bool movieMode);
  int setZoomRatio(float zoomRatio);
  int triggerAf(uint8_t trigger);
  int afStatus(bool continuous);
  int setTorch(bool enabled);
  bool flashWillFire(const CameraMetadata &settings) const;
  void setPreviewSize(uint32_t width, uint32_t height);
  void resetControlCache();
  void resetFlashCache();

  const SensorProfile &profile() const { return profile_; }

private:
  int setBestEffort(uint32_t id, int value);
  int setCached(uint32_t id, int value);
  static int mapAf(uint8_t value);
  static int mapAwb(uint8_t value);
  static int mapScene(uint8_t value);
  static int mapEffect(uint8_t value);
  static int mapAntibanding(uint8_t value);

  ExynosPipeline *pipeline_;
  const SensorProfile &profile_;
  std::unordered_map<uint32_t, int> controlCache_;
  uint32_t previewWidth_ = 0;
  uint32_t previewHeight_ = 0;
  bool touchPointValid_ = false;
  bool touchAfActive_ = false;
  bool aeLocked_ = false;
  bool awbLocked_ = false;
  uint8_t lastAndroidAfMode_ = 0xff;
};

} // namespace smdk4x12
