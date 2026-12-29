#ifndef WRITEBACK_CAPTURE_HPP
#define WRITEBACK_CAPTURE_HPP

#include <array>
#include <atomic>
#include <cstdint>

#include "display/drm.hpp"

// DVR writeback (WYSIWYG) capture: the DRM writeback connector and its buffer pool.
//
// The NV12 buffers themselves are DRM resources owned by Drm; this class owns only the pool
// bookkeeping (which buffer is in flight) and the capture on/off state.
//
// The VOP writes the composited display output (video + OSD planes) into these NV12 buffers, which
// cycle between the display thread (producer) and the encoder thread (consumer, which hands a slot
// back through the release callback EncodingPipeline gives it).
class WritebackCapture {
public:
    static constexpr int kBufferCount = 6;
    // Throttle for the per-frame "could not arm writeback" warning (once every N failures).
    static constexpr int kArmFailWarnInterval = 300;

    WritebackCapture() = default;

    // Find the writeback connector, allocate the buffers and attach the connector to the CRTC.
    // On success capture is enabled.
    bool setup(Drm &drm, bool stretch_video);
    void cleanup();

    // Display thread: claim a free buffer, or -1 if all are in flight.
    int try_acquire();
    // Encoder thread (via its release callback) or display thread: return a buffer to the pool.
    void release(int index);

    const DrmBuffer &buffer(int index) const { return drm_->writeback_buffer(index); }

    // True while writeback capture is in use; latched off when the writeback path fails.
    bool capture_enabled() const { return capture_enabled_.load(); }
    void disable_capture() { capture_enabled_ = false; }

    WritebackCapture(const WritebackCapture &) = delete;
    WritebackCapture &operator=(const WritebackCapture &) = delete;

private:
    Drm *drm_ = nullptr;
    std::array<std::atomic<bool>, kBufferCount> busy_{};
    std::atomic<bool> capture_enabled_{false};
    bool ready_ = false;
};

#endif  // WRITEBACK_CAPTURE_HPP
