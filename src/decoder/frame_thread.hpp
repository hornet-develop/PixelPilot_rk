#ifndef FRAME_THREAD_HPP
#define FRAME_THREAD_HPP

#include <ctime>
#include <thread>

#include <rockchip/rk_mpi.h>

struct AppState;
class DrmDisplay;
class EncodingPipeline;
class MppDecoder;
class VideoSync;
class WritebackCapture;

// Pulls decoded frames from the decoder and hands them to the display thread (and, in decode-tap
// mode, to the encoder). On a resolution change it rebuilds the output buffers and the video mode.
class FrameThread {
public:
    FrameThread(AppState &state, VideoSync &sync, MppDecoder &decoder, DrmDisplay &display,
                WritebackCapture &writeback, EncodingPipeline &encoding);
    FrameThread(const FrameThread &) = delete;
    FrameThread &operator=(const FrameThread &) = delete;

    void start();
    void join();

private:
    void run();

    // New stream geometry: reallocate the decoder buffers, redo the modeset, resize the encoder.
    void on_info_change(MppFrame frame);
    // Regular decoded frame: show it and feed the decode-tap encoder.
    void on_frame(MppFrame frame);

    AppState &state_;
    VideoSync &sync_;
    MppDecoder &decoder_;
    DrmDisplay &display_;
    WritebackCapture &writeback_;
    EncodingPipeline &encoding_;

    std::thread thread_;
    // TODO(cleanup): set on the first frame but never read.
    struct timespec first_frame_ts_{};
};

#endif  // FRAME_THREAD_HPP
