#ifndef DISPLAY_HPP
#define DISPLAY_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <xf86drmMode.h>

#include "display/writeback_capture.hpp"

struct AppState;
struct SystemConfig;
class EncodingPipeline;
class DrmBuffer;
class Drm;

// The DRM device and the output (connector + CRTC + video/OSD planes) pixelpilot draws to, and the
// thread that commits decoded frames and OSD buffers to it and queues writeback capture for the DVR.
// The frame thread and the OSD service post work to it.
class Display {
public:
    // Result of setup(): positive on success, 0 when only the mode list was printed, negative on error.
    static constexpr int kSetupOk = 1;
    static constexpr int kModeListPrinted = 0;
    static constexpr int kNoDisplay = -2;

    Display(AppState &state, EncodingPipeline &encoding, bool enable_osd);
    ~Display();
    Display(const Display &) = delete;
    Display &operator=(const Display &) = delete;

    int setup(const SystemConfig &system, bool print_modelist);

    // Tear down writeback capture, restore the saved CRTC and release all DRM objects.
    void cleanup();

    // DRM device fd, for allocating frame buffers on it.
    int get_drm_fd() const;
    // Display mode the output was set up with.
    const drmModeModeInfo &get_drm_mode_info() const;
    // Route the writeback connector off the CRTC (writeback failure fallback).
    void drm_detach_writeback();

    // ---- Writeback capture (DVR with OSD) ----
    // Find the writeback connector, allocate its buffers and attach it. True if capture is enabled.
    bool setup_writeback();
    // True while writeback capture is in use; latched off when the writeback path fails.
    bool writeback_capture_enabled() const;
    void disable_writeback_capture();
    // Geometry of the NV12 writeback buffers, for the encoder.
    uint32_t writeback_hor_stride() const;
    uint32_t writeback_ver_stride() const;
    // Encoder thread: hand a writeback buffer back to the pool.
    void release_writeback_buffer(int index);

    // Show `fb_id` on the video plane at the current video frame size.
    int perform_video_modeset(uint32_t fb_id);
    // Show the current OSD front buffer on the OSD plane at `zpos`.
    int perform_osd_modeset(int zpos);

    // Decoded video frame size. Frame thread writes it, the display and encoder read it.
    void set_video_size(uint32_t width, uint32_t height);
    uint32_t video_width() const { return video_width_.load(); }
    uint32_t video_height() const { return video_height_.load(); }

    // OSD thread: the buffer to paint next (the one not on screen).
    const DrmBuffer &osd_back_buffer() const;
    // OSD thread: make the back buffer the front one and ask the display thread to show it.
    void present_osd_buffer();

    bool stretch_video() const { return stretch_video_; }

    void start();
    void join();

    // Frame thread: a newly decoded frame is ready to be shown.
    void post_frame(int fb_id, uint64_t decoding_pts);
    // OSD service: a new OSD buffer is ready to be shown.
    void post_osd_update();
    // Wake the thread without posting work (shutdown, codec restart).
    void wake();

private:
    static constexpr int kVideoZpos = 1;

    // Work taken from the producers.
    struct DisplayWork {
        int      fb_id = 0;          // decoded frame to show; 0 = OSD-only refresh
        uint64_t decoding_pts = 0;   // feed timestamp of that frame, used for latency
        bool     osd_update = false; // the OSD service painted a new buffer
    };

    // A writeback capture armed in the current commit.
    struct WritebackJob {
        int     index = -1;     // capture buffer, -1 = no capture this frame
        int32_t out_fence = -1;
    };

    void run();

    // Block until there is work. Returns nothing when the thread should exit
    // (end of stream or shutdown requested and no frame pending).
    std::optional<DisplayWork> wait_for_work();
    // SIGUSR1 (DVR toggle) and SIGUSR2 (vsync toggle) requests left by the signal handlers.
    void handle_signal_requests();
    // Build the atomic request: video plane (if there is a new frame) and OSD plane.
    uint32_t prepare_commit(const DisplayWork &work);
    void arm_writeback(const DisplayWork &work, uint32_t &flags, WritebackJob &job);
    void hand_off_writeback(const WritebackJob &job, int commit_ret, uint64_t decoding_pts);
    void publish_display_facts(const DisplayWork &work);

    AppState &state_;
    EncodingPipeline &encoding_;
    const bool enable_osd_;

    std::unique_ptr<Drm> drm_;
    WritebackCapture writeback_;
    bool stretch_video_ = false;

    std::atomic<uint32_t> video_width_{0};
    std::atomic<uint32_t> video_height_{0};

    // OSD double buffer: index of the buffer on screen. Written by the OSD thread under
    // osd_plane_mutex_, read by the display thread under it while building its commit.
    std::mutex osd_plane_mutex_;
    int osd_front_ = 0;

    std::mutex mutex_;
    std::condition_variable cond_;
    int      pending_fb_id_ = 0;
    uint64_t pending_pts_ = 0;
    bool     osd_update_ready_ = false;

    std::thread thread_;
    int wb_commit_fails_ = 0;
    int wb_arm_fails_ = 0;
};

#endif  // DISPLAY_HPP
