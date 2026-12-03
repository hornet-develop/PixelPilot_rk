#ifndef FRAME_THREAD_HPP
#define FRAME_THREAD_HPP

#include <ctime>
#include <pthread.h>

#include <rockchip/rk_mpi.h>

class DrmDisplay;
class EncodingPipeline;
class MppDecoder;

// Pulls decoded frames from the decoder and hands them to the display thread (and, in decode-tap
// mode, to the encoder). On a resolution change it rebuilds the output buffers and the video mode.
class FrameThread {
public:
    FrameThread(MppDecoder &decoder, DrmDisplay &display, EncodingPipeline &encoding);
    FrameThread(const FrameThread &) = delete;
    FrameThread &operator=(const FrameThread &) = delete;

    void start();
    void join();

private:
    static void *entry(void *self);
    void run();

    // New stream geometry: reallocate the decoder buffers, redo the modeset, resize the encoder.
    void on_info_change(MppFrame frame);
    // Regular decoded frame: show it and feed the decode-tap encoder.
    void on_frame(MppFrame frame);

    MppDecoder &decoder_;
    DrmDisplay &display_;
    EncodingPipeline &encoding_;

    pthread_t thread_{};
    // TODO(cleanup): set on the first frame but never read.
    struct timespec first_frame_ts_{};
};

#endif  // FRAME_THREAD_HPP
