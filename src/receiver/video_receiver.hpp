#ifndef VIDEO_RECEIVER_HPP
#define VIDEO_RECEIVER_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <thread>
#include <vector>

#include <rockchip/rk_mpi.h>

#include "common/common.h"
#include "receiver/frame_buffers.hpp"

struct AppState;
struct DvrConfig;
struct SystemConfig;
class Display;
class EncodingPipeline;
class WritebackCapture;

// Receives the RTP video stream, decodes it with the Rockchip MPP hardware decoder (H.264 / H.265)
// into DRM-backed buffers and hands the frames to the display (and, in decode-tap mode, to the
// encoder). Handles codec changes (rebuilds the decoder), resolution changes (rebuilds the output
// buffers and the video mode) and stream loss (clears the video OSD facts).
class VideoReceiver {
public:
    // SZ_1M https://github.com/rockchip-linux/mpp/blob/ed377c99a733e2cdbcc457a6aa3f0fcd438a9dff/osal/inc/mpp_common.h#L179
    static constexpr std::size_t kReadBufSize = 1024 * 1024;
    static constexpr uint64_t kNoVideoTimeoutMs = 15000;

    VideoReceiver(AppState &state, Display &display, WritebackCapture &writeback,
                  EncodingPipeline &encoding);
    VideoReceiver(const VideoReceiver &) = delete;
    VideoReceiver &operator=(const VideoReceiver &) = delete;

    // Receive and decode until shutdown is requested. Runs on the calling (main) thread.
    // Listens on a UDP address/port, or on a Unix socket if `system.socket_path` is not empty.
    void run(const SystemConfig &system, const DvrConfig &dvr);

    // Join the frame thread.
    void stop();
    // Release the MPP decoder and its buffers. The display thread must be joined first.
    void cleanup();

private:
    // ---- Stream ----
    // Stop the frame thread, rebuild the decoder for `new_codec` and start the frame thread again.
    void restart(VideoCodec new_codec);
    // Drop the per-stream OSD facts when the stream is lost.
    static void clear_video_runtime_facts();

    // ---- MPP decoder ----
    void setup(VideoCodec codec);
    // Feed one access unit. Returns false if the decoder did not accept it within 100 ms.
    bool feed_packet(void *data, int len);
    // Feed end-of-stream, retrying until the decoder accepts it.
    void put_eos();
    // Blocks for at most the output timeout set in setup().
    int get_frame(MppFrame *frame);
    // Resolution change: rebuild the output buffers for the new stride and size and tell MPP to
    // continue decoding into them.
    void reallocate_frame_buffers(uint32_t hor_stride, uint32_t ver_stride,
                                  uint32_t width, uint32_t height);
    static void set_control_verbose(MppApi *mpi, MppCtx ctx, MpiCmd control, RK_U32 enable);
    static void set_decoding_parameters(MppApi *mpi, MppCtx ctx);

    // ---- Frame thread ----
    void start_frame_thread();
    // Pulls decoded frames until shutdown or a codec change.
    void run_frame_thread();
    // New stream geometry: reallocate the decoder buffers, redo the modeset, resize the encoder.
    void on_info_change(MppFrame frame);
    // Regular decoded frame: show it and feed the decode-tap encoder.
    void on_frame(MppFrame frame);

    AppState &state_;
    Display &display_;
    WritebackCapture &writeback_;
    EncodingPipeline &encoding_;

    MppCtx         ctx_ = nullptr;
    MppApi        *mpi_ = nullptr;
    MppPacket      packet_ = nullptr;
    MppBufferGroup frm_grp_ = nullptr;
    std::vector<uint8_t> nal_buffer_;
    FrameBuffers   frame_buffers_;

    VideoCodec codec_ = VideoCodec::H265;
    int decoder_stalled_count_ = 0;

    // The stream switched codec; the frame thread must exit so the decoder can be rebuilt.
    std::atomic<bool> codec_changed_{false};
    std::atomic<uint64_t> last_demux_output_ms_{0};

    std::thread frame_thread_;
    // TODO(cleanup): set on the first frame but never read.
    struct timespec first_frame_ts_{};
};

#endif  // VIDEO_RECEIVER_HPP
