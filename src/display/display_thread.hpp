#ifndef DISPLAY_THREAD_HPP
#define DISPLAY_THREAD_HPP

#include <cstdint>
#include <thread>

#include "../app/video_sync.hpp"

struct AppState;
class DrmDisplay;
class EncodingPipeline;
class WritebackCapture;

// Commits decoded frames and OSD buffers to the screen, and queues writeback capture for the DVR.
class DisplayThread {
public:
    DisplayThread(AppState &state, VideoSync &sync, DrmDisplay &display,
                  WritebackCapture &writeback, EncodingPipeline &encoding, bool enable_osd);
    DisplayThread(const DisplayThread &) = delete;
    DisplayThread &operator=(const DisplayThread &) = delete;

    void start();
    void join();

private:
    // A writeback capture armed in the current commit.
    struct WritebackJob {
        int     index = -1;     // capture buffer, -1 = no capture this frame
        int32_t out_fence = -1;
    };

    void run();

    // SIGUSR1 (DVR toggle) and SIGUSR2 (vsync toggle) requests left by the signal handlers.
    void handle_signal_requests();
    // Build the atomic request: video plane (if there is a new frame) and OSD plane.
    uint32_t prepare_commit(const DisplayWork &work);
    void arm_writeback(const DisplayWork &work, uint32_t &flags, WritebackJob &job);
    void hand_off_writeback(const WritebackJob &job, int commit_ret, uint64_t decoding_pts);
    void publish_display_facts(const DisplayWork &work);

    AppState &state_;
    VideoSync &sync_;
    DrmDisplay &display_;
    WritebackCapture &writeback_;
    EncodingPipeline &encoding_;
    const bool enable_osd_;

    std::thread thread_;
    int wb_commit_fails_ = 0;
    int wb_arm_fails_ = 0;
};

#endif  // DISPLAY_THREAD_HPP
