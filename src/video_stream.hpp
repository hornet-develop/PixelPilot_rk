#ifndef VIDEO_STREAM_HPP
#define VIDEO_STREAM_HPP

#include <atomic>
#include <cstdint>
#include <string>

#include "common.h"

struct AppState;
class EncodingPipeline;
class FrameThread;
class MppDecoder;
class Display;

// Receives the RTP video stream and feeds it to the decoder. Runs on the main thread until shutdown.
// Handles codec changes (rebuilds the decoder) and stream loss (clears the video OSD facts).
class VideoStream {
public:
    static constexpr uint64_t kNoVideoTimeoutMs = 15000;

    VideoStream(AppState &state, Display &display, MppDecoder &decoder, FrameThread &frame_thread,
                EncodingPipeline &encoding);

    // Listen on a UDP address/port, or on a Unix socket if `socket_path` is not empty.
    void run(const std::string &bind_address, int port, const std::string &socket_path,
             bool dvr_autostart);

private:
    // Stop the frame thread, rebuild the decoder for `new_codec` and start the frame thread again.
    void restart_decoder(VideoCodec new_codec);
    // Drop the per-stream OSD facts when the stream is lost.
    static void clear_video_runtime_facts();

    AppState &state_;
    Display &display_;
    MppDecoder &decoder_;
    FrameThread &frame_thread_;
    EncodingPipeline &encoding_;

    std::atomic<uint64_t> last_demux_output_ms_{0};
};

#endif  // VIDEO_STREAM_HPP
