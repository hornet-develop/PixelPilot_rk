#ifndef DISPLAY_THREAD_HPP
#define DISPLAY_THREAD_HPP

#include <cstdint>
#include <pthread.h>

#include "../app/runtime_state.hpp"

class DrmDisplay;
class EncodingPipeline;

// Commits decoded frames and OSD buffers to the screen, and queues writeback capture for the DVR.
class DisplayThread {
public:
    DisplayThread(DrmDisplay &display, EncodingPipeline &encoding, bool enable_osd);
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

    static void *entry(void *self);
    void run();

    void handle_dvr_toggle();
    // Build the atomic request: video plane (if there is a new frame) and OSD plane.
    uint32_t prepare_commit(const runtime::DisplayWork &work);
    void arm_writeback(const runtime::DisplayWork &work, uint32_t &flags, WritebackJob &job);
    void hand_off_writeback(const WritebackJob &job, int commit_ret, uint64_t decoding_pts);
    void publish_display_facts(const runtime::DisplayWork &work);

    DrmDisplay &display_;
    EncodingPipeline &encoding_;
    const bool enable_osd_;

    pthread_t thread_{};
    int wb_commit_fails_ = 0;
    int wb_arm_fails_ = 0;
};

#endif  // DISPLAY_THREAD_HPP
