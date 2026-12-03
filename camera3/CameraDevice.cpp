#define LOG_TAG "Exynos4Camera3"

#include "SmdkCamera.h"

#include "ExynosCameraControls.h"
#include "JpegEncoder.h"
#include "sec_format.h"

#include <log/log.h>

#include "gralloc_priv.h"
#include "gralloc_usage.h"

#include <hardware/gralloc.h>
#include <sync/sync.h>
#include <system/camera_metadata.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/Rect.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <inttypes.h>
#include <unistd.h>

namespace smdk4x12 {
namespace {

constexpr int kFenceTimeoutMs = 3000;
constexpr auto kFlushTimeout = std::chrono::milliseconds(4000);

int closeDevice(hw_device_t *hardwareDevice) {
  if (!hardwareDevice)
    return -EINVAL;
  auto *device = reinterpret_cast<camera3_device_t *>(hardwareDevice);
  auto *camera = CameraDevice::from(device);
  if (!camera)
    return -EINVAL;
  camera->close();
  delete camera;
  return 0;
}

uint8_t captureIntentForTemplate(int type) {
  switch (type) {
  case CAMERA3_TEMPLATE_STILL_CAPTURE:
    return ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
  case CAMERA3_TEMPLATE_VIDEO_RECORD:
    return ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
  case CAMERA3_TEMPLATE_VIDEO_SNAPSHOT:
    return ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
  case CAMERA3_TEMPLATE_ZERO_SHUTTER_LAG:
    return ANDROID_CONTROL_CAPTURE_INTENT_ZERO_SHUTTER_LAG;
  case CAMERA3_TEMPLATE_MANUAL:
    return ANDROID_CONTROL_CAPTURE_INTENT_MANUAL;
  default:
    return ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
  }
}

float requestedZoomRatio(const CameraMetadata &settings,
                         const SensorProfile &profile) {
  const auto zoomEntry = settings.find(ANDROID_CONTROL_ZOOM_RATIO);
  if (zoomEntry.count && std::isfinite(zoomEntry.data.f[0]) &&
      zoomEntry.data.f[0] > 1.01f) {
    return std::clamp(zoomEntry.data.f[0], 1.0f, 4.0f);
  }
  const auto cropEntry = settings.find(ANDROID_SCALER_CROP_REGION);
  if (cropEntry.count >= 4 && cropEntry.data.i32[2] > 0 &&
      cropEntry.data.i32[3] > 0 &&
      (static_cast<uint32_t>(cropEntry.data.i32[2]) < profile.maxWidth ||
       static_cast<uint32_t>(cropEntry.data.i32[3]) < profile.maxHeight)) {
    const float rx =
        static_cast<float>(profile.maxWidth) / cropEntry.data.i32[2];
    const float ry =
        static_cast<float>(profile.maxHeight) / cropEntry.data.i32[3];
    return std::clamp(std::min(rx, ry), 1.0f, 4.0f);
  }
  return 1.0f;
}

CropRegion cropForFrame(const CameraMetadata &settings,
                        const SensorProfile &profile, const Frame &frame) {
  int64_t left = 0;
  int64_t top = 0;
  int64_t right = profile.maxWidth;
  int64_t bottom = profile.maxHeight;

  const auto zoomEntry = settings.find(ANDROID_CONTROL_ZOOM_RATIO);
  const float requestedZoom =
      zoomEntry.count && std::isfinite(zoomEntry.data.f[0])
          ? std::clamp(zoomEntry.data.f[0], 1.0f, 4.0f)
          : 1.0f;
  if (requestedZoom > 1.0f) {
    const int64_t width =
        static_cast<int64_t>(profile.maxWidth / requestedZoom);
    const int64_t height =
        static_cast<int64_t>(profile.maxHeight / requestedZoom);
    left = (profile.maxWidth - width) / 2;
    top = (profile.maxHeight - height) / 2;
    right = left + width;
    bottom = top + height;
  } else {
    const auto cropEntry = settings.find(ANDROID_SCALER_CROP_REGION);
    if (cropEntry.count >= 4 && cropEntry.data.i32[2] > 0 &&
        cropEntry.data.i32[3] > 0) {
      left =
          std::clamp<int64_t>(cropEntry.data.i32[0], 0, profile.maxWidth - 2);
      top =
          std::clamp<int64_t>(cropEntry.data.i32[1], 0, profile.maxHeight - 2);
      right = std::clamp<int64_t>(left + cropEntry.data.i32[2], left + 2,
                                  profile.maxWidth);
      bottom = std::clamp<int64_t>(top + cropEntry.data.i32[3], top + 2,
                                   profile.maxHeight);
    }
  }

  CropRegion crop;
  crop.left =
      static_cast<uint32_t>(left * frame.width / profile.maxWidth) & ~1U;
  crop.top =
      static_cast<uint32_t>(top * frame.height / profile.maxHeight) & ~1U;
  uint32_t mappedRight =
      static_cast<uint32_t>(right * frame.width / profile.maxWidth) & ~1U;
  uint32_t mappedBottom =
      static_cast<uint32_t>(bottom * frame.height / profile.maxHeight) & ~1U;
  mappedRight = std::clamp(mappedRight, crop.left + 2, frame.width);
  mappedBottom = std::clamp(mappedBottom, crop.top + 2, frame.height);

  // Exynos 4210 FIMC v5.1 requires 16-pixel-aligned source crop width.
  const uint32_t unalignedWidth = mappedRight - crop.left;
  crop.width = unalignedWidth & ~15U;
  if (crop.width < 16)
    crop.width = std::min<uint32_t>(16, frame.width & ~15U);
  const uint32_t centerX = crop.left + unalignedWidth / 2;
  crop.left = centerX > crop.width / 2 ? centerX - crop.width / 2 : 0;
  crop.left &= ~1U;
  if (crop.left + crop.width > frame.width)
    crop.left = (frame.width - crop.width) & ~1U;
  crop.height = (mappedBottom - crop.top) & ~1U;
  if (crop.height < 8)
    crop.height = std::min<uint32_t>(8, frame.height & ~1U);
  return crop;
}

int jpegQualityFromSettings(const CameraMetadata &settings) {
  int quality = 95;
  const auto entry = settings.find(ANDROID_JPEG_QUALITY);
  if (entry.count)
    quality = std::clamp<int>(entry.data.u8[0], 1, 100);
  return quality;
}

} // namespace

CameraDevice *CameraDevice::from(const camera3_device_t *device) {
  return device ? static_cast<CameraDevice *>(device->priv) : nullptr;
}

CameraDevice::CameraDevice(int id, std::function<void()> onClosed)
    : id_(id), onClosed_(std::move(onClosed)) {
  sensor_ = std::make_unique<SensorController>(id_, &pipeline_);
  threeA_.reset(sensor_->profile().fixedFocus);
  initializeDefaultRequests();
}

CameraDevice::~CameraDevice() {
  close();
  for (size_t i = 1; i < defaultRequestPointers_.size(); ++i) {
    if (defaultRequestPointers_[i]) {
      defaultRequests_[i].unlock(defaultRequestPointers_[i]);
      defaultRequestPointers_[i] = nullptr;
    }
  }
}

int CameraDevice::open(const hw_module_t *module, camera3_device_t **output) {
  if (!module || !output)
    return -EINVAL;

  operations_.initialize = [](const camera3_device_t *device,
                              const camera3_callback_ops_t *callbacks) {
    return from(device)->initialize(callbacks);
  };
  operations_.configure_streams =
      [](const camera3_device_t *device,
         camera3_stream_configuration_t *configuration) {
        return from(device)->configureStreams(configuration);
      };
  operations_.register_stream_buffers = nullptr;
  operations_.construct_default_request_settings =
      [](const camera3_device_t *device, int type) {
        return from(device)->defaultRequest(type);
      };
  operations_.process_capture_request = [](const camera3_device_t *device,
                                           camera3_capture_request_t *request) {
    return from(device)->processCaptureRequest(request);
  };
  operations_.get_metadata_vendor_tag_ops = nullptr;
  operations_.dump = [](const camera3_device_t *device, int fd) {
    from(device)->dump(fd);
  };
  operations_.flush = [](const camera3_device_t *device) {
    return from(device)->flush();
  };

  device_.common.tag = HARDWARE_DEVICE_TAG;
  device_.common.version = CAMERA_DEVICE_API_VERSION_3_5;
  device_.common.module = const_cast<hw_module_t *>(module);
  device_.common.close = closeDevice;
  device_.ops = &operations_;
  device_.priv = this;
  *output = &device_;
  return 0;
}

int CameraDevice::initialize(const camera3_callback_ops_t *callbacks) {
  if (!callbacks || !callbacks->notify || !callbacks->process_capture_result)
    return -EINVAL;
  std::lock_guard<std::mutex> guard(lock_);
  if (state_ != State::Open)
    return -ENODEV;

  const int status = pipeline_.open(id_);
  if (status)
    return status;
  callbacks_ = callbacks;
  resultWorker_ = std::thread(&CameraDevice::resultLoop, this);
  worker_ = std::thread(&CameraDevice::workerLoop, this);
  state_ = State::Initialized;
  return 0;
}

int CameraDevice::configureStreams(
    camera3_stream_configuration_t *configuration) {
  if (!configuration || !configuration->streams ||
      !configuration->num_streams ||
      configuration->operation_mode !=
          CAMERA3_STREAM_CONFIGURATION_NORMAL_MODE) {
    return -EINVAL;
  }
  if (configuration->num_streams > 3)
    return -EINVAL;

  uint32_t processedStreams = 0;
  uint32_t blobStreams = 0;
  uint32_t requestedWidth = 0;
  uint32_t requestedHeight = 0;
  uint32_t blobWidth = 0;
  uint32_t blobHeight = 0;
  bool hasVideoStream = false;
  std::vector<camera3_stream_t *> streams;
  streams.reserve(configuration->num_streams);
  for (uint32_t i = 0; i < configuration->num_streams; ++i) {
    camera3_stream_t *stream = configuration->streams[i];
    if (!stream || !isSupportedStream(id_, *stream))
      return -EINVAL;
    if (stream->format == HAL_PIXEL_FORMAT_BLOB) {
      ++blobStreams;
      if (static_cast<uint64_t>(stream->width) * stream->height >
          static_cast<uint64_t>(blobWidth) * blobHeight) {
        blobWidth = stream->width;
        blobHeight = stream->height;
      }
    } else {
      ++processedStreams;
      if ((stream->usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) != 0)
        hasVideoStream = true;
      // Size continuous sensor capture for live preview/video streams.
      if (static_cast<uint64_t>(stream->width) * stream->height >
          static_cast<uint64_t>(requestedWidth) * requestedHeight) {
        requestedWidth = stream->width;
        requestedHeight = stream->height;
      }
    }
    streams.push_back(stream);
  }
  if (processedStreams > 2 || blobStreams > 1)
    return -EINVAL;
  if (!requestedWidth || !requestedHeight) {
    requestedWidth = blobWidth;
    requestedHeight = blobHeight;
  }

  // Pick a native kernel preview resolution so M5MO / S5K5BAFX never silently
  // fall back to VGA; FIMC1/FIMC2 hardware handles final stream scaling.
  const Size nativePreview = chooseNativePreviewSize(
      sensor_->profile(), requestedWidth, requestedHeight);
  const uint32_t sourceWidth = nativePreview.width;
  const uint32_t sourceHeight = nativePreview.height;

  bool wasConfigured;
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (state_ != State::Initialized && state_ != State::Configured)
      return -ENODEV;
    wasConfigured = state_ == State::Configured;
  }
  if (wasConfigured) {
    const int flushStatus = flush();
    if (flushStatus)
      return flushStatus;
  }

  processor_.reset();
  {
    std::lock_guard<std::mutex> guard(lock_);
    streams_.clear();
    sourceWidth_ = 0;
    sourceHeight_ = 0;
    configuredFps_ = 0;
    videoSession_ = false;
    haveFrameNumber_ = false;
    state_ = State::Initialized;
  }

  int status = pipeline_.open(id_);
  const int fps =
      sensor_->profile().kind == SensorKind::S5K5BAFX ? 25 : 30;
  // Exynos 4210 fimc_dev_u1 stops capture (FIMC_BUFFER_STOP) whenever only 1
  // buffer remains queued. Requesting 6 ring buffers keeps FIMC0 streaming
  // continuously during dual preview+video recording; REQBUFS auto-scales down
  // for 1080p within the FIMC0 pool.
  const int desiredCaptureBuffers = 6;
  if (!status) {
    sensor_->resetControlCache();
    if (sensor_->profile().flash)
      (void)sensor_->setTorch(false);
    (void)sensor_->setSensorMode(hasVideoStream);
    status = pipeline_.configure(sourceWidth, sourceHeight,
                                 sensor_->profile().captureFormat, fps,
                                 V4L2_PIX_FMT_MODE_PREVIEW,
                                 desiredCaptureBuffers);
  }
  if (!status)
    status = pipeline_.start();
  if (status)
    return status;
  sensor_->setPreviewSize(sourceWidth, sourceHeight);

  for (camera3_stream_t *stream : streams) {
    const bool videoStream = (stream->usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) != 0;
    stream->max_buffers = stream->format == HAL_PIXEL_FORMAT_BLOB ? 1
                         : videoStream ? 4 : 3;
    // CAMERA_OUTPUT + EXYNOS4_CONTIGUOUS guarantees physically contiguous ION
    // buffers for zero-CPU FIMC DMA output. Only BLOB needs SW_WRITE_OFTEN
    // to write EXIF orientation and the camera3_jpeg_blob_t trailer.
    stream->usage |=
        GRALLOC_USAGE_HW_CAMERA_WRITE | GRALLOC_USAGE_EXYNOS4_CONTIGUOUS;
    if (stream->format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED) {
      stream->format = videoStream
                           ? HAL_PIXEL_FORMAT_YCbCr_420_SP
                           : HAL_PIXEL_FORMAT_YCrCb_420_SP;
    }
    if (stream->format == HAL_PIXEL_FORMAT_BLOB) {
      stream->usage |= GRALLOC_USAGE_SW_WRITE_OFTEN;
    }
  }

  std::lock_guard<std::mutex> guard(lock_);
  streams_ = std::move(streams);
  sourceWidth_ = sourceWidth;
  sourceHeight_ = sourceHeight;
  configuredFps_ = fps;
  videoSession_ = hasVideoStream;
  haveFrameNumber_ = false;
  state_ = State::Configured;
  return 0;
}

void CameraDevice::initializeDefaultRequests() {
  for (int type = CAMERA3_TEMPLATE_PREVIEW; type < CAMERA3_TEMPLATE_COUNT;
       ++type) {
    auto &metadata = defaultRequests_[type];
    const uint8_t controlMode = ANDROID_CONTROL_MODE_AUTO;
    const uint8_t aeMode = ANDROID_CONTROL_AE_MODE_ON;
    const uint8_t aeLock = ANDROID_CONTROL_AE_LOCK_OFF;
    const uint8_t aeTrigger = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
    const uint8_t antibanding = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    const int32_t exposureCompensation = 0;
    const int32_t maxFps =
        sensor_->profile().kind == SensorKind::S5K5BAFX ? 25 : 30;
    const int32_t fps[] = {15, type == CAMERA3_TEMPLATE_STILL_CAPTURE ? 15
                                                                      : maxFps};
    const uint8_t awbMode = ANDROID_CONTROL_AWB_MODE_AUTO;
    const uint8_t awbLock = ANDROID_CONTROL_AWB_LOCK_OFF;
    const uint8_t afMode =
        sensor_->profile().fixedFocus
            ? ANDROID_CONTROL_AF_MODE_OFF
            : (type == CAMERA3_TEMPLATE_VIDEO_RECORD
                   ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO
                   : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE);
    const uint8_t afTrigger = ANDROID_CONTROL_AF_TRIGGER_IDLE;
    const uint8_t intent = captureIntentForTemplate(type);
    const uint8_t scene = ANDROID_CONTROL_SCENE_MODE_DISABLED;
    const uint8_t effect = ANDROID_CONTROL_EFFECT_MODE_OFF;
    const uint8_t stabilization = ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF;
    const uint8_t flashMode = ANDROID_FLASH_MODE_OFF;
    const uint8_t jpegQuality =
        type == CAMERA3_TEMPLATE_STILL_CAPTURE ? 95 : 90;
    const uint8_t thumbnailQuality = 90;
    const int32_t thumbnailSize[] = {0, 0};
    const int32_t jpegOrientation = 0;
    const uint8_t faceDetect = ANDROID_STATISTICS_FACE_DETECT_MODE_OFF;
    const int32_t crop[] = {0, 0,
                            static_cast<int32_t>(sensor_->profile().maxWidth),
                            static_cast<int32_t>(sensor_->profile().maxHeight)};
    const float zoomRatio = 1.0f;
    const uint8_t aberration = ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF;
    const uint8_t edge = type == CAMERA3_TEMPLATE_STILL_CAPTURE
                             ? ANDROID_EDGE_MODE_HIGH_QUALITY
                             : ANDROID_EDGE_MODE_FAST;
    const uint8_t hotPixel = type == CAMERA3_TEMPLATE_STILL_CAPTURE
                                 ? ANDROID_HOT_PIXEL_MODE_HIGH_QUALITY
                                 : ANDROID_HOT_PIXEL_MODE_FAST;
    const uint8_t noiseReduction =
        type == CAMERA3_TEMPLATE_STILL_CAPTURE
            ? ANDROID_NOISE_REDUCTION_MODE_HIGH_QUALITY
            : ANDROID_NOISE_REDUCTION_MODE_FAST;
    const uint8_t shading = type == CAMERA3_TEMPLATE_STILL_CAPTURE
                                ? ANDROID_SHADING_MODE_HIGH_QUALITY
                                : ANDROID_SHADING_MODE_FAST;
    const uint8_t tonemap = type == CAMERA3_TEMPLATE_STILL_CAPTURE
                                ? ANDROID_TONEMAP_MODE_HIGH_QUALITY
                                : ANDROID_TONEMAP_MODE_FAST;
    const float aperture = 2.65f;
    const float focalLength = sensor_->profile().focalLength;
    const float filterDensity = 0.0f;
    const uint8_t opticalStabilization =
        ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;

    metadata.update(ANDROID_CONTROL_MODE, &controlMode, 1);
    metadata.update(ANDROID_CONTROL_AE_MODE, &aeMode, 1);
    metadata.update(ANDROID_CONTROL_AE_LOCK, &aeLock, 1);
    metadata.update(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &aeTrigger, 1);
    metadata.update(ANDROID_CONTROL_AE_ANTIBANDING_MODE, &antibanding, 1);
    metadata.update(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
                    &exposureCompensation, 1);
    metadata.update(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps, 2);
    metadata.update(ANDROID_CONTROL_AWB_MODE, &awbMode, 1);
    metadata.update(ANDROID_CONTROL_AWB_LOCK, &awbLock, 1);
    metadata.update(ANDROID_CONTROL_AF_MODE, &afMode, 1);
    metadata.update(ANDROID_CONTROL_AF_TRIGGER, &afTrigger, 1);
    metadata.update(ANDROID_CONTROL_CAPTURE_INTENT, &intent, 1);
    metadata.update(ANDROID_CONTROL_SCENE_MODE, &scene, 1);
    metadata.update(ANDROID_CONTROL_EFFECT_MODE, &effect, 1);
    metadata.update(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, &stabilization,
                    1);
    metadata.update(ANDROID_FLASH_MODE, &flashMode, 1);
    metadata.update(ANDROID_JPEG_QUALITY, &jpegQuality, 1);
    metadata.update(ANDROID_JPEG_THUMBNAIL_QUALITY, &thumbnailQuality, 1);
    metadata.update(ANDROID_JPEG_THUMBNAIL_SIZE, thumbnailSize, 2);
    metadata.update(ANDROID_JPEG_ORIENTATION, &jpegOrientation, 1);
    metadata.update(ANDROID_STATISTICS_FACE_DETECT_MODE, &faceDetect, 1);
    metadata.update(ANDROID_SCALER_CROP_REGION, crop, 4);
    metadata.update(ANDROID_CONTROL_ZOOM_RATIO, &zoomRatio, 1);
    metadata.update(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, &aberration, 1);
    metadata.update(ANDROID_EDGE_MODE, &edge, 1);
    metadata.update(ANDROID_HOT_PIXEL_MODE, &hotPixel, 1);
    metadata.update(ANDROID_NOISE_REDUCTION_MODE, &noiseReduction, 1);
    metadata.update(ANDROID_SHADING_MODE, &shading, 1);
    metadata.update(ANDROID_TONEMAP_MODE, &tonemap, 1);
    metadata.update(ANDROID_LENS_APERTURE, &aperture, 1);
    metadata.update(ANDROID_LENS_FOCAL_LENGTH, &focalLength, 1);
    metadata.update(ANDROID_LENS_FILTER_DENSITY, &filterDensity, 1);
    metadata.update(ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
                    &opticalStabilization, 1);
    defaultRequestPointers_[type] = metadata.getAndLock();
  }
}

const camera_metadata_t *CameraDevice::defaultRequest(int type) {
  if (type < CAMERA3_TEMPLATE_PREVIEW || type >= CAMERA3_TEMPLATE_COUNT ||
      type == CAMERA3_TEMPLATE_MANUAL)
    return nullptr;
  return defaultRequestPointers_[type];
}

int CameraDevice::processCaptureRequest(camera3_capture_request_t *request) {
  if (!request || request->input_buffer || !request->output_buffers ||
      !request->num_output_buffers) {
    return -EINVAL;
  }

  CaptureRequest pending;
  bool cancelImmediately = false;
  pending.frameNumber = request->frame_number;
  pending.outputBuffers.assign(request->output_buffers,
                               request->output_buffers +
                                   request->num_output_buffers);
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (state_ != State::Configured)
      return -ENODEV;
    for (const auto &buffer : pending.outputBuffers) {
      if (!buffer.stream || !buffer.buffer || !*buffer.buffer ||
          std::find(streams_.begin(), streams_.end(), buffer.stream) ==
              streams_.end()) {
        return -EINVAL;
      }
    }
    if (haveFrameNumber_ && request->frame_number <= lastFrameNumber_)
      return -EINVAL;
    if (request->settings) {
      pending.settings = request->settings;
      lastSettings_ = pending.settings;
      const uint8_t afIdle = ANDROID_CONTROL_AF_TRIGGER_IDLE;
      const uint8_t aeIdle = ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE;
      lastSettings_.update(ANDROID_CONTROL_AF_TRIGGER, &afIdle, 1);
      lastSettings_.update(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, &aeIdle, 1);
    } else if (!lastSettings_.isEmpty()) {
      pending.settings = lastSettings_;
    } else {
      return -EINVAL;
    }
    pending.generation = generation_;
    lastFrameNumber_ = request->frame_number;
    haveFrameNumber_ = true;
    if (flushing_)
      cancelImmediately = true;
    else
      queue_.push_back(std::move(pending));
  }
  if (cancelImmediately) {
    returnResult(&pending, -ECANCELED, 0, false);
    return 0;
  }
  queueChanged_.notify_one();
  return 0;
}

int CameraDevice::waitAcquireFence(camera3_stream_buffer_t *buffer) {
  if (!buffer || buffer->acquire_fence < 0)
    return 0;
  const int fence = buffer->acquire_fence;
  buffer->acquire_fence = -1;
  const int result = sync_wait(fence, kFenceTimeoutMs);
  const int savedErrno = errno;
  ::close(fence);
  return result < 0 ? -savedErrno : 0;
}

int CameraDevice::writeJpegBuffer(camera3_stream_buffer_t *output,
                                  const CameraMetadata &settings,
                                  std::vector<uint8_t> *encoded) {
  if (!output || !output->buffer || !*output->buffer || !encoded ||
      encoded->size() < 2) {
    return -EINVAL;
  }
  auto *handle = private_handle_t::dynamicCast(*output->buffer);
  if (!handle || handle->format != HAL_PIXEL_FORMAT_BLOB || handle->width <= 0 ||
      static_cast<size_t>(handle->width) <= sizeof(camera3_jpeg_blob_t) ||
      handle->size < handle->width) {
    return -ENOSPC;
  }
  const size_t jpegCapacity =
      static_cast<size_t>(handle->width) - sizeof(camera3_jpeg_blob_t);

  int orientation = 0;
  const auto orientationEntry = settings.find(ANDROID_JPEG_ORIENTATION);
  if (orientationEntry.count)
    orientation = orientationEntry.data.i32[0];
  if (!addExifOrientation(orientation, encoded))
    return -EINVAL;
  if (encoded->size() > jpegCapacity) {
    ALOGE("encoded JPEG (%zu bytes) exceeds BLOB capacity (%zu bytes)",
          encoded->size(), jpegCapacity);
    return -ENOSPC;
  }

  void *destination = nullptr;
  const android::Rect bounds(std::max(handle->width, 1),
                             std::max(handle->height, 1));
  const auto status = android::GraphicBufferMapper::get().lock(
      *output->buffer, GRALLOC_USAGE_SW_WRITE_OFTEN, bounds, &destination);
  if (status != android::NO_ERROR || !destination)
    return -EIO;

  memcpy(destination, encoded->data(), encoded->size());
  static_assert(sizeof(camera3_jpeg_blob_t) == 2 * sizeof(uint32_t));
  auto *blob = static_cast<uint8_t *>(destination) + handle->width -
               sizeof(camera3_jpeg_blob_t);
  const uint32_t blobId = CAMERA3_JPEG_BLOB_ID;
  const uint32_t jpegSize = static_cast<uint32_t>(encoded->size());
  memcpy(blob, &blobId, sizeof(blobId));
  memcpy(blob + sizeof(blobId), &jpegSize, sizeof(jpegSize));
  android::GraphicBufferMapper::get().unlock(*output->buffer);
  return 0;
}

int CameraDevice::writeJpegFromFrame(const Frame &frame,
                                     camera3_stream_buffer_t *output,
                                     const CameraMetadata &settings,
                                     const CropRegion &crop) {
  if (!output || !output->stream)
    return -EINVAL;
  std::vector<uint8_t> encoded;
  const int quality = jpegQualityFromSettings(settings);
  const auto converter = [this](const Frame &src, const CropRegion &srcCrop,
                                uint32_t w, uint32_t h, uint32_t stride,
                                int fmt, uint32_t physY) {
    return processor_.convertToPhysical(src, srcCrop, w, h, stride, fmt, physY);
  };
  if (!encodeJpegHardware(converter, frame, crop, output->stream->width,
                          output->stream->height, quality, &encoded)) {
    return -EIO;
  }
  return writeJpegBuffer(output, settings, &encoded);
}

int CameraDevice::captureStillJpeg(camera3_stream_buffer_t *output,
                                   const CameraMetadata &settings,
                                   std::vector<uint8_t> *encoded,
                                   int64_t *timestampNs, bool *flashFired) {
  if (!output || !output->stream || !encoded)
    return -EINVAL;
  const auto &profile = sensor_->profile();
  const int quality = jpegQualityFromSettings(settings);
  int status = 0;

  if (profile.kind == SensorKind::M5MO) {
    // Rear M5MO: capture directly using M5MO's built-in hardware ISP JPEG
    // encoder and hardware flash control.
    const float zoom = requestedZoomRatio(settings, profile);
    if (zoom > 1.01f)
      (void)sensor_->setZoomRatio(zoom);

    status = pipeline_.captureM5moJpeg(output->stream->width,
                                      output->stream->height, quality, encoded,
                                      timestampNs);
    if (flashFired)
      *flashFired = !status && sensor_->flashWillFire(settings);

    const auto flashEntry = settings.find(ANDROID_FLASH_MODE);
    const bool keepTorch =
        flashEntry.count && flashEntry.data.u8[0] == ANDROID_FLASH_MODE_TORCH;
    if (profile.flash && !keepTorch) {
      // Immediately extinguish flash/AF-assist LED after still capture and
      // force the next preview frame to re-sync M5MO's flash control state.
      (void)sensor_->setTorch(false);
      sensor_->resetFlashCache();
    }

    if (zoom > 1.01f)
      (void)sensor_->setZoomRatio(1.0f);
  } else {
    // Front S5K5BAFX: capture full 2MP (1600x1200) YUV frame from FIMC0, then
    // crop+scale+CSC via FIMC1 DMA into /dev/s5p-jpeg hardware JPEG encoder.
    status = pipeline_.configure(profile.maxWidth, profile.maxHeight,
                                 profile.captureFormat, configuredFps_,
                                 V4L2_PIX_FMT_MODE_CAPTURE, 1);
    if (!status)
      status = pipeline_.start();
    if (!status) {
      Frame stillFrame{};
      status = pipeline_.dequeue(&stillFrame);
      if (!status) {
        if (timestampNs)
          *timestampNs = stillFrame.timestampNs;
        const CropRegion crop = cropForFrame(settings, profile, stillFrame);
        const auto converter = [this](const Frame &src,
                                      const CropRegion &srcCrop, uint32_t w,
                                      uint32_t h, uint32_t stride, int fmt,
                                      uint32_t physY) {
          return processor_.convertToPhysical(src, srcCrop, w, h, stride, fmt,
                                              physY);
        };
        if (!encodeJpegHardware(converter, stillFrame, crop,
                                output->stream->width, output->stream->height,
                                quality, encoded)) {
          status = -EIO;
        }
        (void)pipeline_.requeue(stillFrame);
      }
    }
    (void)pipeline_.stop();
  }

  // Resume live preview immediately without closing /dev/video0.
  const int resumeStatus = pipeline_.configure(
      sourceWidth_, sourceHeight_, profile.captureFormat, configuredFps_,
      V4L2_PIX_FMT_MODE_PREVIEW, 6);
  if (!resumeStatus) {
    const int startStatus = pipeline_.start();
    if (startStatus) {
      ALOGE("failed to restart preview after still capture: %d", startStatus);
    }
  } else {
    ALOGE("failed to reconfigure preview after still capture: %d",
          resumeStatus);
  }
  return status;
}

void CameraDevice::notifyShutter(uint32_t frameNumber, int64_t timestampNs) {
  camera3_notify_msg_t message{};
  message.type = CAMERA3_MSG_SHUTTER;
  message.message.shutter.frame_number = frameNumber;
  message.message.shutter.timestamp = timestampNs;
  callbacks_->notify(callbacks_, &message);
}

void CameraDevice::notifyError(uint32_t frameNumber,
                               camera3_error_msg_code_t code,
                               camera3_stream_t *stream) {
  camera3_notify_msg_t message{};
  message.type = CAMERA3_MSG_ERROR;
  message.message.error.frame_number = frameNumber;
  message.message.error.error_code = code;
  message.message.error.error_stream = stream;
  callbacks_->notify(callbacks_, &message);
}

void CameraDevice::deliverResult(CompletedResult *completed) {
  if (!completed || !callbacks_)
    return;
  if (completed->status)
    notifyError(completed->frameNumber, CAMERA3_MSG_ERROR_REQUEST);

  const camera_metadata_t *locked =
      completed->hasMetadata ? completed->metadata.getAndLock() : nullptr;

  camera3_capture_result_t captureResult{};
  captureResult.frame_number = completed->frameNumber;
  captureResult.result = locked;
  captureResult.num_output_buffers = completed->outputBuffers.size();
  captureResult.output_buffers = completed->outputBuffers.data();
  captureResult.partial_result = locked ? 1 : 0;
  callbacks_->process_capture_result(callbacks_, &captureResult);
  if (locked)
    completed->metadata.unlock(locked);
}

void CameraDevice::resultLoop() {
  for (;;) {
    CompletedResult item;
    {
      std::unique_lock<std::mutex> guard(resultLock_);
      resultChanged_.wait(
          guard, [&] { return resultExit_ || !resultQueue_.empty(); });
      if (resultExit_ && resultQueue_.empty())
        break;
      item = std::move(resultQueue_.front());
      resultQueue_.pop_front();
      resultActive_ = true;
    }

    deliverResult(&item);

    {
      std::lock_guard<std::mutex> guard(resultLock_);
      resultActive_ = false;
      if (resultQueue_.empty())
        resultDrained_.notify_all();
    }
  }
}

void CameraDevice::returnResult(CaptureRequest *request, int status,
                                int64_t timestampNs, bool shutterSent) {
  if (!request || !callbacks_)
    return;

  for (auto &buffer : request->outputBuffers) {
    if (buffer.acquire_fence >= 0) {
      ::close(buffer.acquire_fence);
      buffer.acquire_fence = -1;
    }
    if (status)
      buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
    buffer.release_fence = -1;
  }

  CompletedResult completed{};
  completed.frameNumber = request->frameNumber;
  completed.status = status;
  completed.outputBuffers = std::move(request->outputBuffers);
  if (!status && shutterSent) {
    completed.metadata = request->settings;
    completed.metadata.update(ANDROID_SENSOR_TIMESTAMP, &timestampNs, 1);
    const uint8_t depth = 1;
    completed.metadata.update(ANDROID_REQUEST_PIPELINE_DEPTH, &depth, 1);
    const float focusDistance = 0.0f;
    completed.metadata.update(ANDROID_LENS_FOCUS_DISTANCE, &focusDistance, 1);
    const uint8_t flashState =
        !sensor_->profile().flash
            ? ANDROID_FLASH_STATE_UNAVAILABLE
            : (request->flashFired ? ANDROID_FLASH_STATE_FIRED
                                   : ANDROID_FLASH_STATE_READY);
    completed.metadata.update(ANDROID_FLASH_STATE, &flashState, 1);
    threeA_.updateResult(completed.metadata, *sensor_);
    const uint8_t lensState = threeA_.lensState();
    completed.metadata.update(ANDROID_LENS_STATE, &lensState, 1);
    completed.hasMetadata = true;
  }

  if (resultWorker_.joinable()) {
    {
      std::lock_guard<std::mutex> guard(resultLock_);
      resultQueue_.push_back(std::move(completed));
    }
    resultChanged_.notify_one();
  } else {
    deliverResult(&completed);
  }
}

int CameraDevice::processOne(CaptureRequest *request) {
  if (!request)
    return -EINVAL;
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (request->generation != generation_ || flushing_)
      return -ECANCELED;
  }

  int status = sensor_->apply(request->settings);
  if (status)
    return status;
  threeA_.applyRequest(request->settings, *sensor_);

  camera3_stream_buffer_t *blobBuffer = nullptr;
  size_t blobIndex = 0;
  std::vector<camera3_stream_buffer_t *> processedOutputs;
  std::vector<size_t> processedIndices;
  for (size_t i = 0; i < request->outputBuffers.size(); ++i) {
    auto &buffer = request->outputBuffers[i];
    if (buffer.stream->format == HAL_PIXEL_FORMAT_BLOB) {
      blobBuffer = &buffer;
      blobIndex = i;
    } else {
      processedOutputs.push_back(&buffer);
      processedIndices.push_back(i);
    }
  }

  const auto &profile = sensor_->profile();
  bool useDedicatedStillCapture = false;
  if (blobBuffer && !videoSession_) {
    const uint32_t bw = blobBuffer->stream->width;
    const uint32_t bh = blobBuffer->stream->height;
    const bool largerThanPreview = (bw > sourceWidth_ || bh > sourceHeight_);
    if (profile.kind == SensorKind::M5MO) {
      // Use M5MO hardware ISP JPEG whenever the requested size is a native
      // M5MO capture size and either exceeds live preview resolution or needs
      // hardware flash strobe.
      useDedicatedStillCapture =
          isNativeStillSize(profile, bw, bh) &&
          (largerThanPreview || sensor_->flashWillFire(request->settings));
    } else if (profile.kind == SensorKind::S5K5BAFX) {
      // Use S5K5BAFX 2MP capture mode when requested JPEG exceeds 640x480.
      useDedicatedStillCapture = largerThanPreview;
    }
  }

  std::vector<int> bufferStatuses(request->outputBuffers.size(), 0);
  int64_t shutterTimestampNs = 0;

  if (useDedicatedStillCapture) {
    for (size_t i = 0; i < request->outputBuffers.size(); ++i)
      bufferStatuses[i] = waitAcquireFence(&request->outputBuffers[i]);

    // Fulfill any concurrent preview buffer from the active stream before
    // briefly switching the sensor into still-capture mode.
    if (!processedOutputs.empty()) {
      Frame previewFrame{};
      status = pipeline_.dequeue(&previewFrame);
      if (status)
        return status;
      shutterTimestampNs = previewFrame.timestampNs;

      std::vector<camera3_stream_buffer_t *> readyOutputs;
      std::vector<size_t> readyIndices;
      for (size_t i = 0; i < processedOutputs.size(); ++i) {
        if (!bufferStatuses[processedIndices[i]]) {
          readyOutputs.push_back(processedOutputs[i]);
          readyIndices.push_back(processedIndices[i]);
        }
      }
      const CropRegion previewCrop =
          cropForFrame(request->settings, profile, previewFrame);
      const auto results =
          processor_.writeMany(previewFrame, readyOutputs, previewCrop);
      for (size_t i = 0; i < results.size(); ++i)
        bufferStatuses[readyIndices[i]] = results[i];
      (void)pipeline_.requeue(previewFrame);
    }

    if (!bufferStatuses[blobIndex]) {
      std::vector<uint8_t> encoded;
      int64_t stillTimestampNs = 0;
      int stillStatus =
          captureStillJpeg(blobBuffer, request->settings, &encoded,
                           &stillTimestampNs, &request->flashFired);
      if (!stillStatus)
        stillStatus = writeJpegBuffer(blobBuffer, request->settings, &encoded);
      bufferStatuses[blobIndex] = stillStatus;
      if (!shutterTimestampNs)
        shutterTimestampNs = stillTimestampNs;
    }

    if (!shutterTimestampNs) {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      shutterTimestampNs =
          static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
    }
    notifyShutter(request->frameNumber, shutterTimestampNs);
  } else {
    // Wait for GPU/MFC acquire fences before dequeuing from FIMC0 so we never
    // hold a capture buffer out of the hardware ring while blocked on fences.
    std::vector<camera3_stream_buffer_t *> readyOutputs;
    std::vector<size_t> readyIndices;
    camera3_stream_buffer_t *readyBlob = nullptr;
    size_t readyBlobIndex = 0;
    for (size_t i = 0; i < request->outputBuffers.size(); ++i) {
      auto &buffer = request->outputBuffers[i];
      bufferStatuses[i] = waitAcquireFence(&buffer);
      if (bufferStatuses[i])
        continue;
      if (buffer.stream->format == HAL_PIXEL_FORMAT_BLOB) {
        readyBlob = &buffer;
        readyBlobIndex = i;
      } else {
        readyOutputs.push_back(&buffer);
        readyIndices.push_back(i);
      }
    }

    Frame frame{};
    status = pipeline_.dequeue(&frame);
    if (status)
      return status;

    {
      std::lock_guard<std::mutex> guard(lock_);
      if (request->generation != generation_ || flushing_) {
        pipeline_.requeue(frame);
        return -ECANCELED;
      }
    }

    shutterTimestampNs = frame.timestampNs;
    notifyShutter(request->frameNumber, shutterTimestampNs);

    const CropRegion crop = cropForFrame(request->settings, profile, frame);
    if (readyBlob) {
      bufferStatuses[readyBlobIndex] =
          writeJpegFromFrame(frame, readyBlob, request->settings, crop);
    }

    const auto processedStatuses =
        processor_.writeMany(frame, readyOutputs, crop);
    for (size_t i = 0; i < processedStatuses.size(); ++i)
      bufferStatuses[readyIndices[i]] = processedStatuses[i];

    pipeline_.requeue(frame);
  }

  for (size_t index = 0; index < request->outputBuffers.size(); ++index) {
    auto &buffer = request->outputBuffers[index];
    const int bufferStatus = bufferStatuses[index];
    buffer.release_fence = -1;
    if (bufferStatus) {
      buffer.status = CAMERA3_BUFFER_STATUS_ERROR;
      notifyError(request->frameNumber, CAMERA3_MSG_ERROR_BUFFER,
                  buffer.stream);
    } else {
      buffer.status = CAMERA3_BUFFER_STATUS_OK;
    }
  }
  returnResult(request, 0, shutterTimestampNs, true);
  return 0;
}

void CameraDevice::workerLoop() {
  for (;;) {
    CaptureRequest request;
    {
      std::unique_lock<std::mutex> guard(lock_);
      queueChanged_.wait(guard, [&] { return exit_ || !queue_.empty(); });
      if (exit_ && queue_.empty())
        break;
      request = std::move(queue_.front());
      queue_.pop_front();
      ++activeRequests_;
    }

    const int status = processOne(&request);
    if (status)
      returnResult(&request, status, 0, false);

    {
      std::lock_guard<std::mutex> guard(lock_);
      --activeRequests_;
      if (!activeRequests_ && queue_.empty())
        drained_.notify_all();
    }
  }
}

int CameraDevice::flush() {
  std::deque<CaptureRequest> pending;
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (state_ == State::Closed)
      return -ENODEV;
    flushing_ = true;
    ++generation_;
    pending.swap(queue_);
  }
  pipeline_.requestAbort();

  bool drained;
  {
    std::unique_lock<std::mutex> guard(lock_);
    drained = drained_.wait_for(guard, kFlushTimeout,
                                [&] { return activeRequests_ == 0; });
  }
  for (auto &request : pending)
    returnResult(&request, -ECANCELED, 0, false);

  bool resultsDrained = true;
  if (resultWorker_.joinable()) {
    std::unique_lock<std::mutex> guard(resultLock_);
    resultsDrained = resultDrained_.wait_for(
        guard, kFlushTimeout,
        [&] { return resultQueue_.empty() && !resultActive_; });
  }
  const bool allDrained = drained && resultsDrained;
  if (allDrained) {
    {
      std::lock_guard<std::mutex> guard(lock_);
      flushing_ = false;
    }
    pipeline_.clearAbort();
  }
  return allDrained ? 0 : -ETIMEDOUT;
}

void CameraDevice::dump(int fd) const {
  if (fd < 0)
    return;
  std::lock_guard<std::mutex> guard(lock_);
  dprintf(fd,
          "camera.exynos4 id=%d sensor=%s state=%d configured=%ux%u@%d "
          "video=%s queued=%zu active=%zu generation=%" PRIu64 "\n",
          id_, sensor_->profile().name, static_cast<int>(state_), sourceWidth_,
          sourceHeight_, configuredFps_, videoSession_ ? "yes" : "no",
          queue_.size(), activeRequests_, generation_);
}

void CameraDevice::close() {
  std::function<void()> onClosed;
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (state_ == State::Closed)
      return;
  }
  (void)flush();
  {
    std::lock_guard<std::mutex> guard(lock_);
    exit_ = true;
  }
  pipeline_.requestAbort();
  queueChanged_.notify_all();
  if (worker_.joinable())
    worker_.join();
  {
    std::lock_guard<std::mutex> guard(resultLock_);
    resultExit_ = true;
  }
  resultChanged_.notify_all();
  if (resultWorker_.joinable())
    resultWorker_.join();
  if (sensor_->profile().flash)
    (void)sensor_->setTorch(false);
  processor_.reset();
  pipeline_.close();
  {
    std::lock_guard<std::mutex> guard(lock_);
    streams_.clear();
    callbacks_ = nullptr;
    state_ = State::Closed;
    onClosed = std::move(onClosed_);
  }
  if (onClosed)
    onClosed();
}

} // namespace smdk4x12
