#ifndef DISPLAY_HPP
#define DISPLAY_HPP

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

struct AppState;
class EncodingPipeline;
class WritebackCapture;
struct modeset_output;

// The DRM device and the output (connector + CRTC + video/OSD planes) pixelpilot draws to, and the
// thread that commits decoded frames and OSD buffers to it and queues writeback capture for the DVR.
// The frame thread and the OSD service post work to it.
class Display {
public:
    // Result of setup(): positive on success, 0 when only the mode list was printed, negative on error.
    static constexpr int kSetupOk = 1;
    static constexpr int kModeListPrinted = 0;
    static constexpr int kNoDisplay = -2;

    Display(AppState &state, WritebackCapture &writeback, EncodingPipeline &encoding,
            bool enable_osd);
    Display(const Display &) = delete;
    Display &operator=(const Display &) = delete;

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
    WritebackCapture &writeback_;
    EncodingPipeline &encoding_;
    const bool enable_osd_;

    int fd_ = 0;
    modeset_output *output_ = nullptr;
    bool stretch_video_ = false;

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
