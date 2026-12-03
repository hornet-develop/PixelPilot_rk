#ifndef FRAME_BUFFERS_HPP
#define FRAME_BUFFERS_HPP

#include <array>
#include <cstdint>

#include <rockchip/rk_mpi.h>

// One decoder output buffer: a DRM dumb buffer, exported as a prime fd for MPP and wrapped in a
// DRM framebuffer so it can be shown on the video plane without a copy.
struct DrmFrameBuffer {
    int      prime_fd = -1;
    uint32_t fb_id = 0;
    uint32_t handle = 0;
};

// The decoder's external (DRM-backed) output buffers. Rebuilt on every resolution change.
class FrameBuffers {
public:
    static constexpr int kCount = 24;  // min 16 and 20+ recommended (mpp/readme.txt)

    void set_drm_fd(int drm_fd) { drm_fd_ = drm_fd; }

    // Allocate kCount NV12 buffers, commit them to `group` and create a DRM FB for each.
    void allocate(MppBufferGroup group, uint32_t hor_stride, uint32_t ver_stride,
                  uint32_t width, uint32_t height);

    // Free the DRM resources before a reallocation (resolution change).
    void release();

    // Free the DRM resources at decoder shutdown (codec change or exit).
    void destroy();

    // Index of the buffer exported as `prime_fd`, or kCount if there is none.
    int index_of(int prime_fd) const;

    const DrmFrameBuffer &operator[](int index) const { return frames_[index]; }

private:
    int drm_fd_ = -1;
    std::array<DrmFrameBuffer, kCount> frames_{};
};

#endif  // FRAME_BUFFERS_HPP
