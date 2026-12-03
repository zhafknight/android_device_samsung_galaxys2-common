#pragma once

#include "ExynosPipeline.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace smdk4x12 {

using HardwareConvertFn =
    std::function<int(const Frame &frame, const CropRegion &crop,
                      uint32_t dstWidth, uint32_t dstHeight, uint32_t dstStride,
                      int dstFormat, uint32_t dstPhysY)>;

// Pure hardware JPEG encoder using Exynos 4210 FIMC DMA -> /dev/s5p-jpeg.
// Zero CPU pixel conversion and zero libjpeg usage.
bool encodeJpegHardware(const HardwareConvertFn &convertToPhysical,
                        const Frame &frame, const CropRegion &crop,
                        uint32_t targetWidth, uint32_t targetHeight,
                        int quality, std::vector<uint8_t> *output);

bool addExifOrientation(int degrees, std::vector<uint8_t> *jpeg);

} // namespace smdk4x12
