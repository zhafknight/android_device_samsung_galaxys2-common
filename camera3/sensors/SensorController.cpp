#define LOG_TAG "Exynos4CameraSensor"

#include "SensorController.h"

#include "ExynosCameraControls.h"
#include "ExynosPipeline.h"

#include <log/log.h>
#include <system/camera_metadata.h>

#include <algorithm>
#include <cerrno>
#include <cmath>

namespace smdk4x12 {

SensorController::SensorController(int cameraId, ExynosPipeline *pipeline)
    : pipeline_(pipeline), profile_(sensorProfile(cameraId)) {}

int SensorController::setBestEffort(uint32_t id, int value) {
  if (!pipeline_)
    return -ENODEV;
  const int status = pipeline_->setControl(id, value);
  if (status == -EINVAL || status == -ENOTTY || status == -ENOSYS) {
    ALOGV("%s does not implement control 0x%x", profile_.name, id);
    return 0;
  }
  return status;
}

int SensorController::setCached(uint32_t id, int value) {
  const auto previous = controlCache_.find(id);
  if (previous != controlCache_.end() && previous->second == value)
    return 0;
  const int status = setBestEffort(id, value);
  if (!status)
    controlCache_[id] = value;
  return status;
}

void SensorController::resetControlCache() {
  controlCache_.clear();
  lastAndroidAfMode_ = 0xff;
  touchPointValid_ = false;
  touchAfActive_ = false;
  aeLocked_ = false;
  awbLocked_ = false;
}

void SensorController::resetFlashCache() {
  controlCache_.erase(V4L2_CID_CAMERA_FLASH_MODE);
}

void SensorController::setPreviewSize(uint32_t width, uint32_t height) {
  previewWidth_ = width;
  previewHeight_ = height;
  touchPointValid_ = false;
  touchAfActive_ = false;
}

int SensorController::setSensorMode(bool movieMode) {
  return setCached(V4L2_CID_CAMERA_SENSOR_MODE,
                   movieMode ? SENSOR_MOVIE : SENSOR_CAMERA);
}

int SensorController::setZoomRatio(float zoomRatio) {
  if (profile_.kind != SensorKind::M5MO)
    return 0;
  // M5MO supports discrete hardware ISP zoom indices 0..30 (1.0x..4.0x).
  const float clamped = std::clamp(zoomRatio, 1.0f, 4.0f);
  const int level =
      std::clamp<int>(static_cast<int>(std::lround((clamped - 1.0f) * 10.0f)),
                      0, 30);
  return setCached(V4L2_CID_CAMERA_ZOOM, level);
}

int SensorController::mapAf(uint8_t value) {
  // m5mo_set_af_mode() accepts AUTO(0), MACRO(1), CONTINOUS(8),
  // FACEDETECT(2), TOUCH(12), INFINITY(6).
  switch (value) {
  case ANDROID_CONTROL_AF_MODE_MACRO:
    return FOCUS_MODE_MACRO;
  case ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO:
  case ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE:
    return FOCUS_MODE_CONTINOUS;
  case ANDROID_CONTROL_AF_MODE_OFF:
    return FOCUS_MODE_INFINITY;
  default:
    return FOCUS_MODE_AUTO;
  }
}

int SensorController::mapAwb(uint8_t value) {
  // m5mo_set_whitebalance() uses WHITE_BALANCE_TUNGSTEN (4) for incandescent.
  switch (value) {
  case ANDROID_CONTROL_AWB_MODE_INCANDESCENT:
    return WHITE_BALANCE_TUNGSTEN;
  case ANDROID_CONTROL_AWB_MODE_FLUORESCENT:
    return WHITE_BALANCE_FLUORESCENT;
  case ANDROID_CONTROL_AWB_MODE_DAYLIGHT:
    return WHITE_BALANCE_SUNNY;
  case ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT:
    return WHITE_BALANCE_CLOUDY;
  default:
    return WHITE_BALANCE_AUTO;
  }
}

int SensorController::mapScene(uint8_t value) {
  switch (value) {
  case ANDROID_CONTROL_SCENE_MODE_PORTRAIT:
    return SCENE_MODE_PORTRAIT;
  case ANDROID_CONTROL_SCENE_MODE_LANDSCAPE:
    return SCENE_MODE_LANDSCAPE;
  case ANDROID_CONTROL_SCENE_MODE_NIGHT:
    return SCENE_MODE_NIGHTSHOT;
  case ANDROID_CONTROL_SCENE_MODE_SUNSET:
    return SCENE_MODE_SUNSET;
  case ANDROID_CONTROL_SCENE_MODE_SPORTS:
    return SCENE_MODE_SPORTS;
  case ANDROID_CONTROL_SCENE_MODE_BEACH:
  case ANDROID_CONTROL_SCENE_MODE_SNOW:
    return SCENE_MODE_BEACH_SNOW;
  case ANDROID_CONTROL_SCENE_MODE_FIREWORKS:
    return SCENE_MODE_FIREWORKS;
  case ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT:
    return SCENE_MODE_CANDLE_LIGHT;
  default:
    return SCENE_MODE_NONE;
  }
}

int SensorController::mapEffect(uint8_t value) {
  switch (value) {
  case ANDROID_CONTROL_EFFECT_MODE_MONO:
    return IMAGE_EFFECT_BNW;
  case ANDROID_CONTROL_EFFECT_MODE_NEGATIVE:
    return IMAGE_EFFECT_NEGATIVE;
  case ANDROID_CONTROL_EFFECT_MODE_SEPIA:
    return IMAGE_EFFECT_SEPIA;
  case ANDROID_CONTROL_EFFECT_MODE_AQUA:
    return IMAGE_EFFECT_AQUA;
  default:
    return IMAGE_EFFECT_NONE;
  }
}

int SensorController::mapAntibanding(uint8_t value) {
  switch (value) {
  case ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ:
    return ANTI_BANDING_50HZ;
  case ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ:
    return ANTI_BANDING_60HZ;
  case ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF:
    return ANTI_BANDING_OFF;
  default:
    return ANTI_BANDING_AUTO;
  }
}

int SensorController::apply(const CameraMetadata &settings) {
  if (!pipeline_)
    return -ENODEV;
  int firstError = 0;
  auto applyControl = [&](uint32_t id, int value) {
    const int status = setCached(id, value);
    if (status && !firstError)
      firstError = status;
  };

  // Exposure compensation (EV -4..+4) and antibanding are supported by both
  // M5MO and S5K5BAFX.
  auto entry = settings.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION);
  if (entry.count) {
    applyControl(V4L2_CID_CAMERA_BRIGHTNESS,
                 std::clamp(entry.data.i32[0], -4, 4));
  }
  entry = settings.find(ANDROID_CONTROL_AE_ANTIBANDING_MODE);
  if (entry.count) {
    applyControl(V4L2_CID_CAMERA_ANTI_BANDING,
                 mapAntibanding(entry.data.u8[0]));
  }

  // S5K5BAFX (front sensor) only implements EV, antibanding, sensor mode, and
  // VT mode in s5k5bafx_s_ctrl(); avoid spamming unsupported controls.
  if (profile_.kind == SensorKind::S5K5BAFX)
    return firstError;

  // M5MO Rear ISP controls.
  entry = settings.find(ANDROID_CONTROL_AF_MODE);
  if (entry.count && !profile_.fixedFocus) {
    const uint8_t androidMode = entry.data.u8[0];
    const int driverMode = mapAf(androidMode);
    if (touchAfActive_) {
      if (driverMode != FOCUS_MODE_AUTO) {
        // Exit M5MO touch AF cleanly before changing focus mode, otherwise
        // m5mo_set_af_mode() blocks up to 1.5s waiting for touch AF to finish.
        (void)setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_OFF);
        (void)setBestEffort(V4L2_CID_CAMERA_TOUCH_AF_START_STOP, TOUCH_AF_STOP);
        touchAfActive_ = false;
        controlCache_.erase(V4L2_CID_CAMERA_FOCUS_MODE);
        applyControl(V4L2_CID_CAMERA_FOCUS_MODE, driverMode);
      }
    } else {
      applyControl(V4L2_CID_CAMERA_FOCUS_MODE, driverMode);
    }
    if (androidMode != lastAndroidAfMode_) {
      if (driverMode == FOCUS_MODE_CONTINOUS) {
        // M5MO requires explicit AUTO_FOCUS_ON (0x02) to engage CAF.
        (void)setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_ON);
      } else if (lastAndroidAfMode_ ==
                     ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
                 lastAndroidAfMode_ ==
                     ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO) {
        (void)setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_OFF);
      }
    }
    lastAndroidAfMode_ = androidMode;
  }

  entry = settings.find(ANDROID_CONTROL_AF_REGIONS);
  if (entry.count >= 5 && !profile_.fixedFocus && previewWidth_ &&
      previewHeight_) {
    touchPointValid_ = false;
    const size_t regionCount = entry.count / 5;
    size_t selected = 0;
    for (size_t i = 1; i < regionCount; ++i) {
      if (entry.data.i32[i * 5 + 4] > entry.data.i32[selected * 5 + 4])
        selected = i;
    }
    const int32_t *region = entry.data.i32 + selected * 5;
    if (region[4] > 0 && region[2] > region[0] && region[3] > region[1]) {
      const int64_t centerX =
          static_cast<int64_t>(region[0]) + (region[2] - region[0]) / 2;
      const int64_t centerY =
          static_cast<int64_t>(region[1]) + (region[3] - region[1]) / 2;
      const int x = std::clamp<int>(
          static_cast<int>(centerX * previewWidth_ / profile_.maxWidth), 16,
          std::max<int>(16, static_cast<int>(previewWidth_) - 16));
      const int y = std::clamp<int>(
          static_cast<int>(centerY * previewHeight_ / profile_.maxHeight), 16,
          std::max<int>(16, static_cast<int>(previewHeight_) - 16));
      applyControl(V4L2_CID_CAMERA_OBJECT_POSITION_X, x);
      applyControl(V4L2_CID_CAMERA_OBJECT_POSITION_Y, y);
      touchPointValid_ = true;
    }
  }

  entry = settings.find(ANDROID_CONTROL_AWB_MODE);
  if (entry.count)
    applyControl(V4L2_CID_CAMERA_WHITE_BALANCE, mapAwb(entry.data.u8[0]));

  entry = settings.find(ANDROID_CONTROL_SCENE_MODE);
  if (entry.count)
    applyControl(V4L2_CID_CAMERA_SCENE_MODE, mapScene(entry.data.u8[0]));

  entry = settings.find(ANDROID_CONTROL_EFFECT_MODE);
  if (entry.count)
    applyControl(V4L2_CID_CAMERA_EFFECT, mapEffect(entry.data.u8[0]));

  // M5MO combines AE and AWB lock in V4L2_CID_CAMERA_AEAWB_LOCK_UNLOCK.
  bool lockChanged = false;
  entry = settings.find(ANDROID_CONTROL_AE_LOCK);
  if (entry.count && profile_.aeLock) {
    const bool locked = entry.data.u8[0] == ANDROID_CONTROL_AE_LOCK_ON;
    if (locked != aeLocked_) {
      aeLocked_ = locked;
      lockChanged = true;
    }
  }
  entry = settings.find(ANDROID_CONTROL_AWB_LOCK);
  if (entry.count && profile_.awbLock) {
    const bool locked = entry.data.u8[0] == ANDROID_CONTROL_AWB_LOCK_ON;
    if (locked != awbLocked_) {
      awbLocked_ = locked;
      lockChanged = true;
    }
  }
  if (lockChanged) {
    int lockVal = AE_UNLOCK_AWB_UNLOCK;
    if (aeLocked_ && awbLocked_)
      lockVal = AE_LOCK_AWB_LOCK;
    else if (aeLocked_)
      lockVal = AE_LOCK_AWB_UNLOCK;
    else if (awbLocked_)
      lockVal = AE_UNLOCK_AWB_LOCK;
    applyControl(V4L2_CID_CAMERA_AEAWB_LOCK_UNLOCK, lockVal);
  }

  int flashMode = FLASH_MODE_OFF;
  entry = settings.find(ANDROID_FLASH_MODE);
  if (entry.count && entry.data.u8[0] == ANDROID_FLASH_MODE_TORCH) {
    flashMode = FLASH_MODE_TORCH;
  } else if (entry.count && entry.data.u8[0] == ANDROID_FLASH_MODE_SINGLE) {
    flashMode = FLASH_MODE_ON;
  } else {
    entry = settings.find(ANDROID_CONTROL_AE_MODE);
    if (entry.count) {
      if (entry.data.u8[0] == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH) {
        flashMode = FLASH_MODE_ON;
      } else if (entry.data.u8[0] == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH ||
                 entry.data.u8[0] ==
                     ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE) {
        flashMode = FLASH_MODE_AUTO;
      }
    }
  }
  if (profile_.flash)
    applyControl(V4L2_CID_CAMERA_FLASH_MODE, flashMode);

  return firstError;
}

int SensorController::triggerAf(uint8_t trigger) {
  if (profile_.fixedFocus)
    return 0;
  if (trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL) {
    const int stopStatus =
        setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_OFF);
    if (touchAfActive_ || touchPointValid_) {
      (void)setBestEffort(V4L2_CID_CAMERA_TOUCH_AF_START_STOP, TOUCH_AF_STOP);
      touchAfActive_ = false;
      touchPointValid_ = false;
      controlCache_.erase(V4L2_CID_CAMERA_FOCUS_MODE);
    }
    return stopStatus;
  }
  if (trigger == ANDROID_CONTROL_AF_TRIGGER_START) {
    const int cancelStatus =
        setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_OFF);
    if (cancelStatus)
      return cancelStatus;
    if (touchPointValid_) {
      // m5mo_set_touch_auto_focus(1) switches M5MO into FOCUS_MODE_TOUCH and
      // writes the touch window coordinates. Keep FOCUS_MODE cached so the
      // next frame's apply() does not call m5mo_set_af_mode(AUTO) while M5MO
      // is mid-focus in touch mode (which stalls up to 1.5s in the ISP).
      const int touchStatus =
          setBestEffort(V4L2_CID_CAMERA_TOUCH_AF_START_STOP, TOUCH_AF_START);
      if (touchStatus)
        return touchStatus;
      touchAfActive_ = true;
    }
    return setBestEffort(V4L2_CID_CAMERA_SET_AUTO_FOCUS, AUTO_FOCUS_ON);
  }
  return 0;
}

int SensorController::afStatus(bool continuous) {
  if (profile_.fixedFocus)
    return CAMERA_AF_STATUS_SUCCESS;
  int value = 0;
  if (!pipeline_ ||
      pipeline_->getControl(V4L2_CID_CAMERA_AUTO_FOCUS_RESULT, &value) < 0) {
    return CAMERA_AF_STATUS_IN_PROGRESS;
  }
  // M5MO M5MO_LENS_AF_STATUS register values:
  //   0x00: AF Fail
  //   0x01: Focusing (busy)
  //   0x02: AF Success
  //   0x04: Idle (settled in CAF)
  //   0x05: CAF Busy / scanning
  switch (value) {
  case 0x02:
    return CAMERA_AF_STATUS_SUCCESS;
  case 0x04:
    return continuous ? CAMERA_AF_STATUS_SUCCESS : CAMERA_AF_STATUS_FAIL;
  case 0x00:
    return CAMERA_AF_STATUS_FAIL;
  case 0x01:
  case 0x05:
  default:
    return CAMERA_AF_STATUS_IN_PROGRESS;
  }
}

int SensorController::setTorch(bool enabled) {
  if (!profile_.flash)
    return -ENOSYS;
  const int mode = enabled ? FLASH_MODE_TORCH : FLASH_MODE_OFF;
  const int status = setBestEffort(V4L2_CID_CAMERA_FLASH_MODE, mode);
  if (!status)
    controlCache_[V4L2_CID_CAMERA_FLASH_MODE] = mode;
  return status;
}

bool SensorController::flashWillFire(const CameraMetadata &settings) const {
  if (!profile_.flash)
    return false;
  auto entry = settings.find(ANDROID_FLASH_MODE);
  if (entry.count) {
    if (entry.data.u8[0] == ANDROID_FLASH_MODE_SINGLE ||
        entry.data.u8[0] == ANDROID_FLASH_MODE_TORCH) {
      return true;
    }
  }
  entry = settings.find(ANDROID_CONTROL_AE_MODE);
  if (entry.count &&
      entry.data.u8[0] == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH) {
    return true;
  }
  return false;
}

} // namespace smdk4x12
