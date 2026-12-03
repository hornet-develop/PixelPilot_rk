#ifndef DRM_DISPLAY_HPP
#define DRM_DISPLAY_HPP

#include <cstdint>

struct modeset_output;

// The DRM device and the output (connector + CRTC + video/OSD planes) pixelpilot draws to.
class DrmDisplay {
public:
    // Result of setup(): positive on success, 0 when only the mode list was printed, negative on error.
    static constexpr int kSetupOk = 1;
    static constexpr int kModeListPrinted = 0;
    static constexpr int kNoDisplay = -2;

    DrmDisplay() = default;
    DrmDisplay(const DrmDisplay &) = delete;
    DrmDisplay &operator=(const DrmDisplay &) = delete;

    int setup(bool print_modelist, uint16_t mode_width, uint16_t mode_height,
              uint32_t mode_vrefresh, uint32_t target_frame_rate);

    // Restore the saved CRTC and release all DRM objects. The writeback pool must be torn down first.
    void cleanup();

    // Show `fb_id` on the video plane at the current video frame size.
    int perform_video_modeset(uint32_t fb_id);

    int fd() const { return fd_; }
    modeset_output *output() const { return output_; }

    bool stretch_video() const { return stretch_video_; }
    void set_stretch_video(bool stretch) { stretch_video_ = stretch; }

private:
    static constexpr int kVideoZpos = 1;

    int fd_ = 0;
    modeset_output *output_ = nullptr;
    bool stretch_video_ = false;
};

#endif  // DRM_DISPLAY_HPP
