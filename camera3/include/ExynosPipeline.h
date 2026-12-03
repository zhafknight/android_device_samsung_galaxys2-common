#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace smdk4x12 {

struct CropRegion {
  uint32_t left = 0;
  uint32_t top = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct Frame {
  uint8_t *data = nullptr;
  size_t size = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t paddrY = 0;
  uint32_t paddrCbcr = 0;
  int index = -1;
  int64_t timestampNs = 0;
};

class ExynosPipeline {
public:
  ExynosPipeline();
  ~ExynosPipeline();

  int open(int cameraId);
  int configure(uint32_t width, uint32_t height, uint32_t format, int fps,
                uint32_t captureMode = 0, int bufferCount = 4);
  int start();
  int dequeue(Frame *frame);
  int requeue(const Frame &frame);
  int stop();
  void close();

  // Hardware ISP JPEG still capture on M5MO via FIMC0 V4L2_PIX_FMT_JPEG bypass.
  int captureM5moJpeg(uint32_t width, uint32_t height, int quality,
                      std::vector<uint8_t> *jpegOut, int64_t *timestampNs);

  void requestAbort();
  void clearAbort();

  int setControl(uint32_t id, int value);
  int getControl(uint32_t id, int *value);
  bool isOpen() const;

private:
  struct Buffer {
    void *ptr = nullptr;
    size_t length = 0;
    uint32_t paddrY = 0;
    uint32_t paddrCbcr = 0;
  };

  void releaseBuffersLocked();
  int stopLocked();
  int pollDequeueLocked(int timeoutMs);

  mutable std::mutex lock_;
  int fd_ = -1;
  int abortFd_ = -1;
  int cameraId_ = -1;
  bool streaming_ = false;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  uint32_t format_ = 0;
  std::vector<Buffer> buffers_;
};

} // namespace smdk4x12
