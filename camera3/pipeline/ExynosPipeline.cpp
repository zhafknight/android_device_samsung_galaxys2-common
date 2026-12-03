#define LOG_TAG "Exynos4Pipeline"

#include "ExynosPipeline.h"

#include "ExynosCameraControls.h"

#include <log/log.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace smdk4x12 {

extern int xioctl(int fd, unsigned long request, void *argument);

namespace {

constexpr int kDequeueTimeoutMs = 2000;
constexpr int kStillCaptureTimeoutMs = 5000;

int64_t monotonicNs() {
  timespec time{};
  clock_gettime(CLOCK_MONOTONIC, &time);
  return static_cast<int64_t>(time.tv_sec) * 1000000000LL + time.tv_nsec;
}

} // namespace

ExynosPipeline::ExynosPipeline() = default;

ExynosPipeline::~ExynosPipeline() { close(); }

int ExynosPipeline::open(int cameraId) {
  close();

  std::lock_guard<std::mutex> guard(lock_);
  fd_ = ::open("/dev/video0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd_ < 0) {
    ALOGE("failed to open /dev/video0: %s", strerror(errno));
    return -errno;
  }

  abortFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (abortFd_ < 0) {
    const int error = -errno;
    ::close(fd_);
    fd_ = -1;
    return error;
  }

  int input = cameraId;
  if (xioctl(fd_, VIDIOC_S_INPUT, &input) < 0) {
    const int error = -errno;
    ALOGE("VIDIOC_S_INPUT(%d) failed: %s", cameraId, strerror(errno));
    ::close(abortFd_);
    ::close(fd_);
    abortFd_ = -1;
    fd_ = -1;
    return error;
  }

  cameraId_ = cameraId;
  return 0;
}

bool ExynosPipeline::isOpen() const {
  std::lock_guard<std::mutex> guard(lock_);
  return fd_ >= 0;
}

int ExynosPipeline::setControl(uint32_t id, int value) {
  std::lock_guard<std::mutex> guard(lock_);
  if (fd_ < 0)
    return -ENODEV;
  v4l2_control control{};
  control.id = id;
  control.value = value;
  return xioctl(fd_, VIDIOC_S_CTRL, &control) < 0 ? -errno : 0;
}

int ExynosPipeline::getControl(uint32_t id, int *value) {
  std::lock_guard<std::mutex> guard(lock_);
  if (fd_ < 0)
    return -ENODEV;
  v4l2_control control{};
  control.id = id;
  if (xioctl(fd_, VIDIOC_G_CTRL, &control) < 0)
    return -errno;
  if (value)
    *value = control.value;
  return 0;
}

int ExynosPipeline::configure(uint32_t width, uint32_t height, uint32_t format,
                              int fps, uint32_t captureMode, int bufferCount) {
  std::lock_guard<std::mutex> guard(lock_);
  stopLocked();
  if (fd_ < 0 || !width || !height || fps <= 0 || bufferCount <= 0)
    return -EINVAL;

  // Exynos 4210 fimc_capture_u1.c passes captureFormat directly to the subdev
  // via subdev_call(s_mbus_fmt) using fmt.pix.priv (PREVIEW / CAPTURE).
  // V4L2_BUF_TYPE_PRIVATE returns -EINVAL on U1 and must not be called.
  v4l2_format captureFormat{};
  captureFormat.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  captureFormat.fmt.pix.width = width;
  captureFormat.fmt.pix.height = height;
  captureFormat.fmt.pix.pixelformat = format;
  captureFormat.fmt.pix.field = V4L2_FIELD_NONE;
  captureFormat.fmt.pix.priv = captureMode;
  if (xioctl(fd_, VIDIOC_S_FMT, &captureFormat) < 0) {
    ALOGE("capture S_FMT %ux%u fmt=%c%c%c%c mode=%u failed: %s", width, height,
          format & 0xff, (format >> 8) & 0xff, (format >> 16) & 0xff,
          (format >> 24) & 0xff, captureMode, strerror(errno));
    return -errno;
  }

  v4l2_control cacheable{.id = V4L2_CID_CACHEABLE, .value = 0};
  (void)xioctl(fd_, VIDIOC_S_CTRL, &cacheable);

  if (captureMode == V4L2_PIX_FMT_MODE_PREVIEW) {
    v4l2_streamparm parameters{};
    parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parameters.parm.capture.timeperframe.numerator = 1;
    parameters.parm.capture.timeperframe.denominator = fps;
    if (xioctl(fd_, VIDIOC_S_PARM, &parameters) < 0) {
      ALOGW("VIDIOC_S_PARM(fps=%d) failed: %s", fps, strerror(errno));
    }
  }

  v4l2_requestbuffers request{};
  int requestError = ENOMEM;
  bool buffersAllocated = false;
  for (int count = bufferCount; count > 0; --count) {
    request = {};
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    request.memory = V4L2_MEMORY_MMAP;
    request.count = count;
    if (xioctl(fd_, VIDIOC_REQBUFS, &request) == 0 && request.count > 0) {
      buffersAllocated = true;
      break;
    }
    requestError = errno;
    ALOGW("VIDIOC_REQBUFS count=%d failed (%s), trying fewer buffers", count,
          strerror(requestError));
  }
  if (!buffersAllocated) {
    ALOGE("VIDIOC_REQBUFS failed for %ux%u: %s", width, height,
          strerror(requestError));
    return -requestError;
  }

  buffers_.resize(request.count);
  const bool needPhysAddresses = (format != V4L2_PIX_FMT_JPEG);
  const bool semiPlanar =
      (format == V4L2_PIX_FMT_NV21 || format == V4L2_PIX_FMT_NV12);

  for (uint32_t index = 0; index < request.count; ++index) {
    v4l2_buffer buffer{};
    buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    if (xioctl(fd_, VIDIOC_QUERYBUF, &buffer) < 0) {
      const int error = -errno;
      releaseBuffersLocked();
      return error;
    }

    void *pointer = mmap(nullptr, buffer.length, PROT_READ | PROT_WRITE,
                         MAP_SHARED, fd_, buffer.m.offset);
    if (pointer == MAP_FAILED) {
      const int error = -errno;
      releaseBuffersLocked();
      return error;
    }

    buffers_[index].ptr = pointer;
    buffers_[index].length = buffer.length;

    // fimc_capture_u1.c exports exact per-buffer Y and CbCr DMA physical
    // addresses through VIDIOC_S_CTRL with control.value = buffer index.
    if (needPhysAddresses) {
      v4l2_control addrY{.id = V4L2_CID_PADDR_Y,
                         .value = static_cast<int>(index)};
      if (xioctl(fd_, VIDIOC_S_CTRL, &addrY) < 0 || addrY.value == 0 ||
          addrY.value == -1) {
        ALOGE("V4L2_CID_PADDR_Y failed for buffer %u", index);
        releaseBuffersLocked();
        return -EIO;
      }
      buffers_[index].paddrY = static_cast<uint32_t>(addrY.value);

      if (semiPlanar) {
        v4l2_control addrCbcr{.id = V4L2_CID_PADDR_CBCR,
                              .value = static_cast<int>(index)};
        if (xioctl(fd_, VIDIOC_S_CTRL, &addrCbcr) == 0 && addrCbcr.value != 0 &&
            addrCbcr.value != -1) {
          buffers_[index].paddrCbcr = static_cast<uint32_t>(addrCbcr.value);
        } else {
          buffers_[index].paddrCbcr = buffers_[index].paddrY + width * height;
        }
      }
    }

    if (xioctl(fd_, VIDIOC_QBUF, &buffer) < 0) {
      const int error = -errno;
      releaseBuffersLocked();
      return error;
    }
  }

  width_ = captureFormat.fmt.pix.width;
  height_ = captureFormat.fmt.pix.height;
  format_ = captureFormat.fmt.pix.pixelformat;
  uint64_t abortValue;
  while (::read(abortFd_, &abortValue, sizeof(abortValue)) ==
         sizeof(abortValue)) {
  }
  return 0;
}

int ExynosPipeline::start() {
  std::lock_guard<std::mutex> guard(lock_);
  if (fd_ < 0 || buffers_.empty())
    return -ENODEV;
  if (streaming_)
    return 0;
  v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (xioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
    ALOGE("VIDIOC_STREAMON failed: %s", strerror(errno));
    return -errno;
  }
  streaming_ = true;
  return 0;
}

int ExynosPipeline::pollDequeueLocked(int timeoutMs) {
  pollfd descriptors[2] = {
      {.fd = fd_, .events = POLLIN | POLLERR, .revents = 0},
      {.fd = abortFd_, .events = POLLIN, .revents = 0},
  };
  int result;
  do {
    result = poll(descriptors, 2, timeoutMs);
  } while (result < 0 && errno == EINTR);
  if (result == 0)
    return -ETIMEDOUT;
  if (result < 0)
    return -errno;
  if (descriptors[1].revents & POLLIN)
    return -ECANCELED;
  if (descriptors[0].revents & POLLERR)
    return -EIO;
  return 0;
}

int ExynosPipeline::dequeue(Frame *frame) {
  if (!frame)
    return -EINVAL;

  int videoFd;
  int abortFd;
  {
    std::lock_guard<std::mutex> guard(lock_);
    if (!streaming_)
      return -ENODEV;
    videoFd = fd_;
    abortFd = abortFd_;
  }

  pollfd descriptors[2] = {
      {.fd = videoFd, .events = POLLIN | POLLERR, .revents = 0},
      {.fd = abortFd, .events = POLLIN, .revents = 0},
  };
  int result;
  do {
    result = poll(descriptors, 2, kDequeueTimeoutMs);
  } while (result < 0 && errno == EINTR);
  if (result == 0)
    return -ETIMEDOUT;
  if (result < 0)
    return -errno;
  if (descriptors[1].revents & POLLIN)
    return -ECANCELED;
  if (descriptors[0].revents & POLLERR)
    return -EIO;

  std::lock_guard<std::mutex> guard(lock_);
  if (!streaming_ || fd_ != videoFd)
    return -ECANCELED;

  v4l2_buffer buffer{};
  buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  buffer.memory = V4L2_MEMORY_MMAP;
  if (xioctl(fd_, VIDIOC_DQBUF, &buffer) < 0)
    return -errno;
  if (buffer.index >= buffers_.size())
    return -EIO;

  // If FIMC0 already stacked newer completed frames behind this one, requeue
  // the stale frame(s) immediately so the ring stays fed (avoiding
  // available_bufnum == 1 stop/restart cycles) and callers get the latest frame.
  for (size_t skipped = 0; skipped + 1 < buffers_.size(); ++skipped) {
    pollfd ready{.fd = fd_, .events = POLLIN, .revents = 0};
    if (poll(&ready, 1, 0) <= 0 || !(ready.revents & POLLIN))
      break;
    v4l2_buffer next{};
    next.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    next.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd_, VIDIOC_DQBUF, &next) < 0)
      break;
    if (next.index >= buffers_.size()) {
      (void)xioctl(fd_, VIDIOC_QBUF, &next);
      break;
    }
    v4l2_buffer stale{};
    stale.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    stale.memory = V4L2_MEMORY_MMAP;
    stale.index = buffer.index;
    (void)xioctl(fd_, VIDIOC_QBUF, &stale);
    buffer = next;
  }

  auto &mapped = buffers_[buffer.index];
  frame->data = static_cast<uint8_t *>(mapped.ptr);
  frame->size = buffer.bytesused
                    ? std::min<size_t>(buffer.bytesused, mapped.length)
                    : mapped.length;
  frame->width = width_;
  frame->height = height_;
  frame->format = format_;
  frame->paddrY = mapped.paddrY;
  frame->paddrCbcr = mapped.paddrCbcr;
  frame->index = static_cast<int>(buffer.index);
  frame->timestampNs =
      buffer.timestamp.tv_sec || buffer.timestamp.tv_usec
          ? static_cast<int64_t>(buffer.timestamp.tv_sec) * 1000000000LL +
                static_cast<int64_t>(buffer.timestamp.tv_usec) * 1000LL
          : monotonicNs();
  return 0;
}

int ExynosPipeline::requeue(const Frame &frame) {
  std::lock_guard<std::mutex> guard(lock_);
  if (!streaming_ || frame.index < 0 ||
      static_cast<size_t>(frame.index) >= buffers_.size()) {
    return -EINVAL;
  }
  v4l2_buffer buffer{};
  buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  buffer.memory = V4L2_MEMORY_MMAP;
  buffer.index = static_cast<uint32_t>(frame.index);
  return xioctl(fd_, VIDIOC_QBUF, &buffer) < 0 ? -errno : 0;
}

int ExynosPipeline::captureM5moJpeg(uint32_t width, uint32_t height,
                                    int quality, std::vector<uint8_t> *jpegOut,
                                    int64_t *timestampNs) {
  if (!jpegOut || !width || !height)
    return -EINVAL;
  jpegOut->clear();

  std::lock_guard<std::mutex> guard(lock_);
  if (fd_ < 0)
    return -ENODEV;

  // Stop active preview without closing /dev/video0 so M5MO stays powered and
  // preserves AE/AWB/AF/flash state.
  stopLocked();

  v4l2_control qualityCtrl{.id = V4L2_CID_CAM_JPEG_QUALITY,
                           .value = std::clamp(quality, 1, 100)};
  (void)xioctl(fd_, VIDIOC_S_CTRL, &qualityCtrl);

  v4l2_format jpegFmt{};
  jpegFmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  jpegFmt.fmt.pix.width = width;
  jpegFmt.fmt.pix.height = height;
  jpegFmt.fmt.pix.pixelformat = V4L2_PIX_FMT_JPEG;
  jpegFmt.fmt.pix.field = V4L2_FIELD_NONE;
  jpegFmt.fmt.pix.priv = V4L2_PIX_FMT_MODE_CAPTURE;
  if (xioctl(fd_, VIDIOC_S_FMT, &jpegFmt) < 0) {
    ALOGE("M5MO JPEG S_FMT %ux%u failed: %s", width, height, strerror(errno));
    return -errno;
  }

  v4l2_requestbuffers req{};
  req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  req.memory = V4L2_MEMORY_MMAP;
  req.count = 1;
  if (xioctl(fd_, VIDIOC_REQBUFS, &req) < 0 || req.count == 0) {
    ALOGE("M5MO JPEG REQBUFS failed: %s", strerror(errno));
    return -errno;
  }

  v4l2_buffer buf{};
  buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  buf.memory = V4L2_MEMORY_MMAP;
  buf.index = 0;
  if (xioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
    const int err = -errno;
    stopLocked();
    return err;
  }

  void *mapped = mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                      fd_, buf.m.offset);
  if (mapped == MAP_FAILED) {
    const int err = -errno;
    stopLocked();
    return err;
  }
  buffers_.push_back(Buffer{.ptr = mapped, .length = buf.length});

  if (xioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
    const int err = -errno;
    stopLocked();
    return err;
  }

  // STREAMON enters M5MO_STILLCAP_MODE (firing flash if configured) and starts
  // CSI-0 + FIMC0 JPEG bypass DMA.
  v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (xioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
    const int err = -errno;
    ALOGE("M5MO JPEG STREAMON failed: %s", strerror(errno));
    stopLocked();
    return err;
  }
  streaming_ = true;

  // Trigger M5MO ISP hardware JPEG transfer over MIPI CSI-0.
  v4l2_control capCtrl{.id = V4L2_CID_CAMERA_CAPTURE, .value = 1};
  if (xioctl(fd_, VIDIOC_S_CTRL, &capCtrl) < 0) {
    const int err = -errno;
    ALOGE("M5MO V4L2_CID_CAMERA_CAPTURE failed: %s", strerror(errno));
    stopLocked();
    return err;
  }

  const int pollStatus = pollDequeueLocked(kStillCaptureTimeoutMs);
  if (pollStatus) {
    ALOGE("M5MO JPEG poll failed: %d", pollStatus);
    stopLocked();
    return pollStatus;
  }

  v4l2_buffer dqBuf{};
  dqBuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  dqBuf.memory = V4L2_MEMORY_MMAP;
  if (xioctl(fd_, VIDIOC_DQBUF, &dqBuf) < 0) {
    const int err = -errno;
    ALOGE("M5MO JPEG DQBUF failed: %s", strerror(errno));
    stopLocked();
    return err;
  }

  v4l2_control mainOffsetCtrl{.id = V4L2_CID_CAM_JPEG_MAIN_OFFSET};
  v4l2_control mainSizeCtrl{.id = V4L2_CID_CAM_JPEG_MAIN_SIZE};
  if (xioctl(fd_, VIDIOC_G_CTRL, &mainOffsetCtrl) < 0 ||
      xioctl(fd_, VIDIOC_G_CTRL, &mainSizeCtrl) < 0) {
    const int err = -errno;
    ALOGE("M5MO JPEG size/offset query failed: %s", strerror(errno));
    stopLocked();
    return err;
  }

  const size_t offset =
      mainOffsetCtrl.value >= 0 ? static_cast<size_t>(mainOffsetCtrl.value) : 0;
  const size_t size =
      mainSizeCtrl.value > 0 ? static_cast<size_t>(mainSizeCtrl.value) : 0;
  const uint8_t *bytes = static_cast<const uint8_t *>(mapped);
  int status = 0;
  if (!size || offset > buf.length || size > buf.length - offset ||
      size < 2 || bytes[offset] != 0xff || bytes[offset + 1] != 0xd8) {
    ALOGE("M5MO returned invalid JPEG payload (offset=%zu size=%zu buf=%u)",
          offset, size, buf.length);
    status = -EIO;
  } else {
    jpegOut->assign(bytes + offset, bytes + offset + size);
    if (timestampNs) {
      *timestampNs =
          dqBuf.timestamp.tv_sec || dqBuf.timestamp.tv_usec
              ? static_cast<int64_t>(dqBuf.timestamp.tv_sec) * 1000000000LL +
                    static_cast<int64_t>(dqBuf.timestamp.tv_usec) * 1000LL
              : monotonicNs();
    }
  }

  stopLocked();
  return status;
}

void ExynosPipeline::requestAbort() {
  std::lock_guard<std::mutex> guard(lock_);
  if (abortFd_ < 0)
    return;
  const uint64_t value = 1;
  if (::write(abortFd_, &value, sizeof(value)) < 0 && errno != EAGAIN) {
    ALOGW("eventfd abort failed: %s", strerror(errno));
  }
}

void ExynosPipeline::clearAbort() {
  std::lock_guard<std::mutex> guard(lock_);
  if (abortFd_ < 0)
    return;
  uint64_t value;
  while (::read(abortFd_, &value, sizeof(value)) == sizeof(value)) {
  }
}

void ExynosPipeline::releaseBuffersLocked() {
  for (auto &buffer : buffers_) {
    if (buffer.ptr && buffer.ptr != MAP_FAILED)
      munmap(buffer.ptr, buffer.length);
  }
  buffers_.clear();
}

int ExynosPipeline::stopLocked() {
  if (fd_ < 0)
    return 0;
  if (streaming_) {
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd_, VIDIOC_STREAMOFF, &type) < 0 && errno != EINVAL) {
      ALOGW("VIDIOC_STREAMOFF failed: %s", strerror(errno));
    }
    streaming_ = false;
  }
  releaseBuffersLocked();

  v4l2_requestbuffers request{};
  request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  request.memory = V4L2_MEMORY_MMAP;
  request.count = 0;
  (void)xioctl(fd_, VIDIOC_REQBUFS, &request);
  return 0;
}

int ExynosPipeline::stop() {
  std::lock_guard<std::mutex> guard(lock_);
  return stopLocked();
}

void ExynosPipeline::close() {
  requestAbort();
  std::lock_guard<std::mutex> guard(lock_);
  stopLocked();
  if (fd_ >= 0)
    ::close(fd_);
  if (abortFd_ >= 0)
    ::close(abortFd_);
  fd_ = -1;
  abortFd_ = -1;
  cameraId_ = -1;
  width_ = height_ = format_ = 0;
}

} // namespace smdk4x12
