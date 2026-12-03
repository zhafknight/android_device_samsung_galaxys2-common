#define LOG_TAG "Exynos4HwJpeg"

#include "JpegEncoder.h"

#include <linux/videodev2.h>
#include <log/log.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace smdk4x12 {
namespace {

// Exynos 4210 /dev/s5p-jpeg kernel driver ABI
// (drivers/media/video/samsung/jpeg/jpeg_{dev,core,mem}.h).
constexpr const char *kS5pJpegDevice = "/dev/s5p-jpeg";
constexpr uint32_t kS5pMaxWidth = 3264;
constexpr uint32_t kS5pMaxHeight = 2448;
constexpr size_t kPageSize = 4096;
constexpr size_t kS5pStreamBufSize =
    (((kS5pMaxWidth * kS5pMaxHeight) / kPageSize) + 1) * kPageSize; // 0x79F000

constexpr char kJpegIoctlMagic = 'J';
#define S5P_IOCTL_JPEG_ENC_EXE _IO(kJpegIoctlMagic, 2)
#define S5P_IOCTL_SET_ENC_PARAM _IO(kJpegIoctlMagic, 8)
#define S5P_IOCTL_GET_PHYADDR _IO(kJpegIoctlMagic, 9)
#define S5P_IOCTL_GET_PHYMEM_BASE _IOR(kJpegIoctlMagic, 10, unsigned int)
#define S5P_IOCTL_GET_PHYMEM_SIZE _IOR(kJpegIoctlMagic, 11, unsigned int)

enum S5pQualityLevel : int {
  S5P_QUALITY_LEVEL_1 = 0, // high
  S5P_QUALITY_LEVEL_2 = 1,
  S5P_QUALITY_LEVEL_3 = 2,
  S5P_QUALITY_LEVEL_4 = 3, // low
};

enum S5pFrameFormat : int {
  S5P_YUV_422 = 0, // packed YUYV (16 bpp)
  S5P_YUV_420 = 1,
  S5P_RGB_565 = 2,
};

enum S5pStreamFormat : int {
  S5P_JPEG_422 = 0,
  S5P_JPEG_420 = 1,
  S5P_JPEG_444 = 2,
  S5P_JPEG_GRAY = 3,
  S5P_JPEG_RESERVED = 4,
};

struct S5pJpegEncParam {
  unsigned int width;
  unsigned int height;
  unsigned int size;
  S5pFrameFormat in_fmt;
  S5pStreamFormat out_fmt;
  S5pQualityLevel quality;
};

S5pQualityLevel mapQuality(int quality) {
  if (quality >= 90)
    return S5P_QUALITY_LEVEL_1;
  if (quality >= 75)
    return S5P_QUALITY_LEVEL_2;
  if (quality >= 60)
    return S5P_QUALITY_LEVEL_3;
  return S5P_QUALITY_LEVEL_4;
}

// /dev/s5p-jpeg supports a single hardware instance (JPEG_MAX_INSTANCE = 1).
std::mutex gS5pJpegLock;

} // namespace

bool addExifOrientation(int degrees, std::vector<uint8_t> *jpeg) {
  if (!jpeg || jpeg->size() < 2 || (*jpeg)[0] != 0xff || (*jpeg)[1] != 0xd8) {
    return false;
  }

  uint16_t orientation;
  switch (((degrees % 360) + 360) % 360) {
  case 0:
    orientation = 1;
    break;
  case 90:
    orientation = 6;
    break;
  case 180:
    orientation = 3;
    break;
  case 270:
    orientation = 8;
    break;
  default:
    return false;
  }

  // Minimal EXIF orientation APP1 IFD.
  const std::vector<uint8_t> app1 = {
      0xff, 0xe1, 0x00, 0x22, 'E',  'x',
      'i',  'f',  0x00, 0x00, 'M',  'M',
      0x00, 0x2a, 0x00, 0x00, 0x00, 0x08,
      0x00, 0x01, 0x01, 0x12, 0x00, 0x03,
      0x00, 0x00, 0x00, 0x01, 0x00, static_cast<uint8_t>(orientation),
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  };
  jpeg->insert(jpeg->begin() + 2, app1.begin(), app1.end());
  return true;
}

bool encodeJpegHardware(const HardwareConvertFn &convertToPhysical,
                        const Frame &frame, const CropRegion &crop,
                        uint32_t targetWidth, uint32_t targetHeight,
                        int quality, std::vector<uint8_t> *output) {
  if (!convertToPhysical || !output || !frame.paddrY || !targetWidth ||
      !targetHeight)
    return false;
  if ((targetWidth % 16) != 0 || (targetHeight % 8) != 0 ||
      targetWidth > kS5pMaxWidth || targetHeight > kS5pMaxHeight) {
    ALOGE("s5p-jpeg unsupported target size %ux%u (must be 16x8 aligned)",
          targetWidth, targetHeight);
    return false;
  }

  std::lock_guard<std::mutex> guard(gS5pJpegLock);

  const int fd = ::open(kS5pJpegDevice, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    ALOGE("failed to open %s: %s", kS5pJpegDevice, strerror(errno));
    return false;
  }

  unsigned int phyMemBase = 0;
  unsigned int phyMemSize = 0;
  if (::ioctl(fd, S5P_IOCTL_GET_PHYMEM_BASE, &phyMemBase) < 0 ||
      ::ioctl(fd, S5P_IOCTL_GET_PHYMEM_SIZE, &phyMemSize) < 0 ||
      !phyMemBase || phyMemSize <= kS5pStreamBufSize) {
    ALOGE("s5p-jpeg failed to query reserved physical pool (base=0x%x size=%u)",
          phyMemBase, phyMemSize);
    ::close(fd);
    return false;
  }

  const size_t yuyvBytes =
      static_cast<size_t>(targetWidth) * static_cast<size_t>(targetHeight) * 2;
  const size_t framePoolCapacity =
      static_cast<size_t>(phyMemSize) - kS5pStreamBufSize;
  if (yuyvBytes > framePoolCapacity) {
    ALOGE("s5p-jpeg frame %ux%u YUYV (%zu bytes) exceeds reserved pool (%zu "
          "bytes)",
          targetWidth, targetHeight, yuyvBytes, framePoolCapacity);
    ::close(fd);
    return false;
  }

  void *mapped = ::mmap(nullptr, phyMemSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                        fd, 0);
  if (mapped == MAP_FAILED) {
    ALOGE("s5p-jpeg mmap(%u) failed: %s", phyMemSize, strerror(errno));
    ::close(fd);
    return false;
  }

  // Use JPEG_420 when height is 16-pixel MCU aligned, and JPEG_422 (8-pixel
  // MCU height) for resolutions like 1920x1080.
  S5pJpegEncParam param{};
  param.width = targetWidth;
  param.height = targetHeight;
  param.size = 0;
  param.in_fmt = S5P_YUV_422;
  param.out_fmt = (targetHeight % 16 == 0) ? S5P_JPEG_420 : S5P_JPEG_422;
  param.quality = mapQuality(std::clamp(quality, 1, 100));

  if (::ioctl(fd, S5P_IOCTL_SET_ENC_PARAM, &param) < 0) {
    ALOGE("s5p-jpeg S5P_IOCTL_SET_ENC_PARAM failed: %s", strerror(errno));
    ::munmap(mapped, phyMemSize);
    ::close(fd);
    return false;
  }

  const uint32_t framePhysAddr =
      static_cast<uint32_t>(phyMemBase + kS5pStreamBufSize);
  const long kernelFramePhys = ::ioctl(fd, S5P_IOCTL_GET_PHYADDR, 0);
  if (kernelFramePhys > 0 &&
      static_cast<uint32_t>(kernelFramePhys) != framePhysAddr) {
    ALOGW("s5p-jpeg frame phys mismatch: base+offset=0x%x ioctl=0x%lx",
          framePhysAddr, kernelFramePhys);
  }

  // Hardware FIMC DMA: crop + scale + NV21->YUYV directly into /dev/s5p-jpeg's
  // contiguous physical input buffer. Zero CPU pixel touches.
  const int fimcStatus =
      convertToPhysical(frame, crop, targetWidth, targetHeight, targetWidth,
                        V4L2_PIX_FMT_YUYV, framePhysAddr);
  if (fimcStatus != 0) {
    ALOGE("FIMC -> s5p-jpeg hardware conversion failed (%d) for %ux%u",
          fimcStatus, targetWidth, targetHeight);
    ::munmap(mapped, phyMemSize);
    ::close(fd);
    return false;
  }

  // Trigger hardware JPEG encode on /dev/s5p-jpeg.
  if (::ioctl(fd, S5P_IOCTL_JPEG_ENC_EXE, &param) < 0) {
    ALOGE("s5p-jpeg S5P_IOCTL_JPEG_ENC_EXE failed: %s", strerror(errno));
    ::munmap(mapped, phyMemSize);
    ::close(fd);
    return false;
  }

  const uint8_t *streamBytes = static_cast<const uint8_t *>(mapped);
  if (param.size < 2 || param.size > kS5pStreamBufSize ||
      streamBytes[0] != 0xff || streamBytes[1] != 0xd8) {
    ALOGE("s5p-jpeg hardware encode produced invalid stream (size=%u)",
          param.size);
    ::munmap(mapped, phyMemSize);
    ::close(fd);
    return false;
  }

  output->assign(streamBytes, streamBytes + param.size);
  ::munmap(mapped, phyMemSize);
  ::close(fd);
  return true;
}

} // namespace smdk4x12
