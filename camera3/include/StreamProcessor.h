#pragma once

#include <hardware/camera3.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "ExynosPipeline.h"

class SecFimc;

namespace smdk4x12 {

// Pure hardware-accelerated FIMC1 (preview/JPEG CSC) and FIMC2 (video) output
// processor. No CPU conversion fallback.
class StreamProcessor {
public:
  StreamProcessor();
  ~StreamProcessor();

  int write(const Frame &frame, camera3_stream_buffer_t *output,
            const CropRegion &crop);
  std::vector<int>
  writeMany(const Frame &frame,
            const std::vector<camera3_stream_buffer_t *> &outputs,
            const CropRegion &crop);

  // Hardware FIMC DMA crop + scale + CSC directly into a contiguous physical
  // destination buffer (e.g., /dev/s5p-jpeg input buffer in V4L2_PIX_FMT_YUYV).
  int convertToPhysical(const Frame &frame, const CropRegion &crop,
                        uint32_t dstWidth, uint32_t dstHeight,
                        uint32_t dstStride, int dstFormat,
                        uint32_t dstPhysY);

  void reset();

private:
  struct Lane;

  int writeOnLane(const Frame &frame, camera3_stream_buffer_t *output,
                  const CropRegion &crop, Lane *lane);
  int convertOnLane(const Frame &frame, const CropRegion &crop,
                    uint32_t dstWidth, uint32_t dstHeight, uint32_t dstStride,
                    int dstFormat, uint32_t dstPhysY, Lane *lane);

  std::mutex lanesLock_;
  std::unique_ptr<Lane> previewLane_;
  std::unique_ptr<Lane> videoLane_;
};

} // namespace smdk4x12
