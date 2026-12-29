#ifndef ENCODING_PIPELINE_HPP
#define ENCODING_PIPELINE_HPP

#include <future>
#include <memory>
#include <string>
#include <thread>

#include "config/config.hpp"
#include "encoding/encoder/encoder_common.h"

class Dvr;
class VideoEncoder;
class VideoRestreamer;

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

    // Take the encoder (decode-tap or writeback, built by the caller) and build the requested
    // consumers (DVR, restreamer). No threads are started. `fps` is the display refresh rate.
    void setup(const Config &config, std::unique_ptr<VideoEncoder> encoder, int fps,
               bool dvr_requested, bool restream_requested);

    // Start the encoder thread and, if a DVR is configured, the DVR thread.
    void start();

    // Finalize the recording, stop and join the encoder thread, then wait up to kDvrExitTimeoutS
    // for the DVR thread. A DVR thread stuck in storage I/O is left for finish().
    void stop();

    // Join a DVR thread that did not exit within stop()'s timeout, then destroy the DVR,
    // restreamer and encoder. Called last, after the display has been restored, because it may
    // block on a frozen storage card. All other threads using the pipeline must have been joined.
    void finish();

    // ---- Frames ----
    // Frame thread: a decoded frame, encoded only in decode-tap mode while a consumer wants frames.
    void submit_decoded_frame(const enc_frame_info &info);
    // Display thread: whether the composited output should be captured for the encoder.
    bool wants_writeback_frame() const;
    // Display thread: a captured writeback frame (only after wants_writeback_frame()).
    void submit_writeback_frame(const enc_frame_info &info);

    // ---- Stream events ----
    // The decoded video size changed: rebuild the encoder (the DVR rolls to a new file).
    void video_size_changed(uint32_t width, uint32_t height);
    // The stream codec changed: rebuild the encoder at the current geometry.
    void codec_changed();

    // ---- Recording ----
    // Each is a no-op when no DVR is configured.
    void start_recording();
    void toggle_recording();
    void disable_recording(const std::string &reason);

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
