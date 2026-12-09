#ifndef ENCODING_PIPELINE_HPP
#define ENCODING_PIPELINE_HPP

#include <future>
#include <memory>
#include <thread>

#include "../config/config.hpp"

class Dvr;
class VideoEncoder;
class VideoRestreamer;
class WritebackCapture;
struct modeset_output;

// The hardware encoder and its consumers (DVR recording, restreaming), with their threads.
class EncodingPipeline {
public:
    // Longest exit waits for the DVR worker before restoring the display. Same budget as the DVR's
    // own storage timeout: past it the card is frozen, and the worker is joined last instead.
    static constexpr int kDvrExitTimeoutS = 5;

    EncodingPipeline();
    ~EncodingPipeline();
    EncodingPipeline(const EncodingPipeline &) = delete;
    EncodingPipeline &operator=(const EncodingPipeline &) = delete;

    // Build the encoder with the requested consumers and start their threads. A non-null
    // `writeback` selects capture of the composited display output instead of the decoded frames;
    // it must outlive the encoder.
    void start(const Config &config, const modeset_output *output,
               bool dvr_requested, bool restream_requested, WritebackCapture *writeback);

    // Finalize the recording, stop and join the encoder thread, then wait up to kDvrExitTimeoutS
    // for the DVR thread. A DVR thread stuck in storage I/O is left for join_stuck_dvr().
    void stop();

    // Join a DVR thread that did not exit within stop()'s timeout. Called last, after the display
    // has been restored, because it may block on a frozen storage card.
    void join_stuck_dvr();

    // Destroy the DVR, restreamer and encoder. All threads using them must have been joined.
    void destroy();

    VideoEncoder *encoder() const { return encoder_.get(); }
    Dvr *dvr() const { return dvr_.get(); }

private:
    std::unique_ptr<VideoEncoder>    encoder_;
    std::unique_ptr<Dvr>             dvr_;
    std::unique_ptr<VideoRestreamer> restreamer_;

    std::thread encoder_thread_;
    std::thread dvr_thread_;
    // Ready once the DVR thread function has returned; lets stop() wait for it with a timeout.
    std::future<void> dvr_exited_;
    bool dvr_join_pending_ = false;
};

#endif  // ENCODING_PIPELINE_HPP
