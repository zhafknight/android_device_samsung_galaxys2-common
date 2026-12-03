#define LOG_TAG "Exynos4StreamProcessor"

#include "StreamProcessor.h"

#include <log/log.h>

#include "SecFimc.h"
#include "gralloc_priv.h"

#include <hardware/gralloc.h>

#include <cerrno>
#include <condition_variable>
#include <deque>
#include <thread>
#include <utility>

namespace smdk4x12 {
namespace {

bool supportedDestinationFormat(int format) {
  return format == HAL_PIXEL_FORMAT_YCrCb_420_SP ||
         format == HAL_PIXEL_FORMAT_YCbCr_420_SP ||
         format == HAL_PIXEL_FORMAT_YCbCr_420_888 ||
         format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED ||
         format == HAL_PIXEL_FORMAT_YCbCr_422_I ||
         format == V4L2_PIX_FMT_NV12M ||
         format == V4L2_PIX_FMT_YUYV;
}

bool validateSourceFrame(const Frame &frame, const CropRegion &crop) {
  if (!frame.paddrY || !frame.width || !frame.height)
    return false;
  uint64_t requiredSourceSize = 0;
  if (frame.format == V4L2_PIX_FMT_NV21 || frame.format == V4L2_PIX_FMT_NV12) {
    requiredSourceSize =
        static_cast<uint64_t>(frame.width) * frame.height * 3 / 2;
  } else if (frame.format == V4L2_PIX_FMT_UYVY ||
             frame.format == V4L2_PIX_FMT_YUYV) {
    requiredSourceSize = static_cast<uint64_t>(frame.width) * frame.height * 2;
  } else {
    return false;
  }
  if (frame.size && requiredSourceSize > frame.size)
    return false;
  if (!crop.width || !crop.height || crop.left >= frame.width ||
      crop.top >= frame.height || crop.width > frame.width - crop.left ||
      crop.height > frame.height - crop.top) {
    return false;
  }
  return true;
}

} // namespace

struct StreamProcessor::Lane {
  struct Configuration {
    uint32_t sourceWidth;
    uint32_t sourceHeight;
    uint32_t sourceFormat;
    uint32_t cropLeft;
    uint32_t cropTop;
    uint32_t cropWidth;
    uint32_t cropHeight;
    uint32_t destinationStride;
    uint32_t destinationWidth;
    uint32_t destinationHeight;
    int destinationFormat;

    bool operator==(const Configuration &) const = default;
  };

  struct Completion {
    explicit Completion(size_t count) : results(count), remaining(count) {}

    void finish(size_t index, int status) {
      std::lock_guard<std::mutex> guard(lock);
      results[index] = status;
      if (--remaining == 0)
        changed.notify_one();
    }

    std::vector<int> wait() {
      std::unique_lock<std::mutex> guard(lock);
      changed.wait(guard, [this] { return remaining == 0; });
      return std::move(results);
    }

    std::mutex lock;
    std::condition_variable changed;
    std::vector<int> results;
    size_t remaining;
  };

  struct Work {
    bool physicalOnly = false;
    Frame frame;
    camera3_stream_buffer_t *output = nullptr;
    CropRegion crop;
    uint32_t dstWidth = 0;
    uint32_t dstHeight = 0;
    uint32_t dstStride = 0;
    int dstFormat = 0;
    uint32_t dstPhysY = 0;
    Completion *completion = nullptr;
    size_t index = 0;
  };

  Lane(StreamProcessor *owner, SecFimc::FIMC_DEV device)
      : owner(owner), device(device), worker([this] { run(); }) {}

  ~Lane() {
    {
      std::lock_guard<std::mutex> guard(lock);
      stopping = true;
    }
    changed.notify_one();
    if (worker.joinable())
      worker.join();
    if (fimc && fimc->flagCreate())
      fimc->destroy();
  }

  void submit(Work work) {
    {
      std::lock_guard<std::mutex> guard(lock);
      if (stopping) {
        work.completion->finish(work.index, -ECANCELED);
        return;
      }
      queue.push_back(std::move(work));
    }
    changed.notify_one();
  }

  void run() {
    for (;;) {
      Work work;
      {
        std::unique_lock<std::mutex> guard(lock);
        changed.wait(guard, [this] { return stopping || !queue.empty(); });
        if (queue.empty()) {
          if (stopping)
            return;
          continue;
        }
        work = std::move(queue.front());
        queue.pop_front();
      }
      const int status =
          work.physicalOnly
              ? owner->convertOnLane(work.frame, work.crop, work.dstWidth,
                                     work.dstHeight, work.dstStride,
                                     work.dstFormat, work.dstPhysY, this)
              : owner->writeOnLane(work.frame, work.output, work.crop, this);
      work.completion->finish(work.index, status);
    }
  }

  StreamProcessor *owner;
  SecFimc::FIMC_DEV device;
  std::unique_ptr<SecFimc> fimc;
  bool configured = false;
  Configuration configuration{};
  std::mutex lock;
  std::condition_variable changed;
  std::deque<Work> queue;
  bool stopping = false;
  std::thread worker;
};

StreamProcessor::StreamProcessor() = default;

StreamProcessor::~StreamProcessor() { reset(); }

void StreamProcessor::reset() {
  std::unique_ptr<Lane> preview;
  std::unique_ptr<Lane> video;
  {
    std::lock_guard<std::mutex> guard(lanesLock_);
    preview = std::move(previewLane_);
    video = std::move(videoLane_);
  }
}

int StreamProcessor::write(const Frame &frame, camera3_stream_buffer_t *output,
                           const CropRegion &crop) {
  const auto results = writeMany(frame, {output}, crop);
  return results.empty() ? -EINVAL : results.front();
}

std::vector<int> StreamProcessor::writeMany(
    const Frame &frame, const std::vector<camera3_stream_buffer_t *> &outputs,
    const CropRegion &crop) {
  if (outputs.empty())
    return {};
  Lane::Completion completion(outputs.size());
  {
    std::lock_guard<std::mutex> guard(lanesLock_);
    for (size_t index = 0; index < outputs.size(); ++index) {
      auto *output = outputs[index];
      const bool video =
          output && output->stream &&
          (output->stream->usage & GRALLOC_USAGE_HW_VIDEO_ENCODER) != 0;
      auto &lane = video ? videoLane_ : previewLane_;
      if (!lane) {
        // composer3 HWC owns /dev/video2 (FIMC2) for display overlays; use
        // FIMC3 (/dev/video3) for camera video encoding so preview (FIMC1),
        // display (FIMC2), and video (FIMC3) never contend on the same engine.
        lane = std::make_unique<Lane>(this, video ? SecFimc::FIMC_DEV3
                                                  : SecFimc::FIMC_DEV1);
      }
      Lane::Work work{};
      work.physicalOnly = false;
      work.frame = frame;
      work.output = output;
      work.crop = crop;
      work.completion = &completion;
      work.index = index;
      lane->submit(std::move(work));
    }
  }
  return completion.wait();
}

int StreamProcessor::convertToPhysical(const Frame &frame,
                                       const CropRegion &crop,
                                       uint32_t dstWidth, uint32_t dstHeight,
                                       uint32_t dstStride, int dstFormat,
                                       uint32_t dstPhysY) {
  Lane::Completion completion(1);
  {
    std::lock_guard<std::mutex> guard(lanesLock_);
    if (!previewLane_) {
      previewLane_ = std::make_unique<Lane>(this, SecFimc::FIMC_DEV1);
    }
    Lane::Work work{};
    work.physicalOnly = true;
    work.frame = frame;
    work.crop = crop;
    work.dstWidth = dstWidth;
    work.dstHeight = dstHeight;
    work.dstStride = dstStride;
    work.dstFormat = dstFormat;
    work.dstPhysY = dstPhysY;
    work.completion = &completion;
    work.index = 0;
    previewLane_->submit(std::move(work));
  }
  const auto results = completion.wait();
  return results.empty() ? -EIO : results.front();
}

int StreamProcessor::writeOnLane(const Frame &frame,
                                 camera3_stream_buffer_t *output,
                                 const CropRegion &crop, Lane *lane) {
  if (!output || !output->stream || !output->buffer || !*output->buffer)
    return -EINVAL;
  const auto *handle = private_handle_t::dynamicCast(*output->buffer);
  if (!handle || !handle->paddr || !supportedDestinationFormat(handle->format)) {
    ALOGE("hardware FIMC requires contiguous physical destination buffer "
          "(handle=%p paddr=0x%x fmt=0x%x)",
          handle, handle ? handle->paddr : 0, handle ? handle->format : 0);
    return -EINVAL;
  }
  const uint32_t stride = handle->stride > 0
                              ? static_cast<uint32_t>(handle->stride)
                              : output->stream->width;
  const int dstFormat = handle->format == HAL_PIXEL_FORMAT_YCbCr_420_SP
                            ? V4L2_PIX_FMT_NV12M
                            : handle->format;
  return convertOnLane(frame, crop, output->stream->width,
                       output->stream->height, stride, dstFormat,
                       static_cast<uint32_t>(handle->paddr), lane);
}

int StreamProcessor::convertOnLane(const Frame &frame, const CropRegion &crop,
                                   uint32_t dstWidth, uint32_t dstHeight,
                                   uint32_t dstStride, int dstFormat,
                                   uint32_t dstPhysY, Lane *lane) {
  if (!lane || !dstPhysY || !dstWidth || !dstHeight || !dstStride ||
      !supportedDestinationFormat(dstFormat) ||
      !validateSourceFrame(frame, crop)) {
    return -EINVAL;
  }

  const Lane::Configuration configuration{
      frame.width, frame.height, frame.format, crop.left,   crop.top,
      crop.width,  crop.height,  dstStride,    dstWidth,    dstHeight,
      dstFormat};

  const auto resetFimc = [lane] {
    if (lane->fimc && lane->fimc->flagCreate())
      lane->fimc->destroy();
    lane->fimc.reset();
    lane->configured = false;
  };

  // Exynos 4210 fimc_output.c caches hardware registers per context ID
  // (ctrl->out->last_ctx) and skips fimc_outdev_set_ctx_param() across
  // STREAMOFF when CONFIG_PM_RUNTIME is enabled. Reopen the FIMC node whenever
  // geometry, crop, or pixel format changes so all registers are reprogrammed.
  if (lane->configured && lane->configuration != configuration) {
    resetFimc();
  }

  if (!lane->fimc) {
    lane->fimc = std::make_unique<SecFimc>();
    if (!lane->fimc->create(lane->device, FIMC_OVLY_NOT_FIXED, 1)) {
      ALOGE("failed to open hardware FIMC%d output lane",
            static_cast<int>(lane->device));
      lane->fimc.reset();
      return -ENODEV;
    }
    ALOGI("hardware FIMC%d output lane ready (hw_ver=0x%x)",
          static_cast<int>(lane->device), lane->fimc->getFimcVersion());
  }

  if (!lane->configured) {
    unsigned sourceWidth = crop.width;
    unsigned sourceHeight = crop.height;
    unsigned destinationWidth = dstWidth;
    unsigned destinationHeight = dstHeight;
    if (!lane->fimc->setSrcParams(frame.width, frame.height, crop.left, crop.top,
                                  &sourceWidth, &sourceHeight,
                                  static_cast<int>(frame.format), true) ||
        !lane->fimc->setDstParams(dstStride, dstHeight, 0, 0, &destinationWidth,
                                  &destinationHeight, dstFormat, false)) {
      ALOGE("FIMC%d parameter setup failed: src=%ux%u crop=(%u,%u,%u,%u) "
            "dst=%ux%u(stride=%u) fmt=0x%x",
            static_cast<int>(lane->device), frame.width, frame.height,
            crop.left, crop.top, crop.width, crop.height, dstWidth, dstHeight,
            dstStride, dstFormat);
      resetFimc();
      return -EINVAL;
    }
    lane->configuration = configuration;
    lane->configured = true;
  }

  if (!lane->fimc->setSrcPhyAddr(frame.paddrY, frame.paddrCbcr, 0,
                                  static_cast<int>(frame.format)) ||
      !lane->fimc->setDstPhyAddr(dstPhysY) || !lane->fimc->streamOn() ||
      !lane->fimc->queueBuffer(0)) {
    ALOGE("FIMC%d DMA enqueue failed", static_cast<int>(lane->device));
    resetFimc();
    return -EIO;
  }

  int completedIndex = -1;
  if (!lane->fimc->dequeueBuffer(&completedIndex) || completedIndex != 0) {
    ALOGE("FIMC%d DMA dequeue failed (idx=%d)", static_cast<int>(lane->device),
          completedIndex);
    resetFimc();
    return -EIO;
  }
  return 0;
}

} // namespace smdk4x12
