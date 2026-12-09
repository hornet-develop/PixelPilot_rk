#ifndef MPP_DECODER_HPP
#define MPP_DECODER_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <rockchip/rk_mpi.h>

#include "../common.h"
#include "frame_buffers.hpp"

// Rockchip MPP hardware video decoder (H.264 / H.265) with DRM-backed output buffers.
class MppDecoder {
public:
    // SZ_1M https://github.com/rockchip-linux/mpp/blob/ed377c99a733e2cdbcc457a6aa3f0fcd438a9dff/osal/inc/mpp_common.h#L179
    static constexpr std::size_t kReadBufSize = 1024 * 1024;

    // `stop_requested` aborts a packet feed that is waiting on a full decoder.
    explicit MppDecoder(const std::atomic<bool> &stop_requested) : stop_requested_(stop_requested) {}
    MppDecoder(const MppDecoder &) = delete;
    MppDecoder &operator=(const MppDecoder &) = delete;

    void set_drm_fd(int drm_fd) { frame_buffers_.set_drm_fd(drm_fd); }

    void setup(VideoCodec codec);
    void cleanup();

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

    const FrameBuffers &frame_buffers() const { return frame_buffers_; }

    VideoCodec codec() const { return codec_; }

    // A codec has been detected and the decoder is ready for the frame thread.
    bool codec_detected() const { return codec_detected_.load(); }
    void set_codec_detected(bool detected) { codec_detected_.store(detected); }

    // The stream switched codec; the frame thread must exit so the decoder can be rebuilt.
    bool codec_changed() const { return codec_changed_.load(); }
    void set_codec_changed(bool changed) { codec_changed_.store(changed); }

private:
    static void set_control_verbose(MppApi *mpi, MppCtx ctx, MpiCmd control, RK_U32 enable);
    static void set_decoding_parameters(MppApi *mpi, MppCtx ctx);

    const std::atomic<bool> &stop_requested_;

    MppCtx         ctx_ = nullptr;
    MppApi        *mpi_ = nullptr;
    MppPacket      packet_ = nullptr;
    MppBufferGroup frm_grp_ = nullptr;
    std::vector<uint8_t> nal_buffer_;
    FrameBuffers   frame_buffers_;

    VideoCodec codec_ = VideoCodec::H265;
    int decoder_stalled_count_ = 0;

    std::atomic<bool> codec_detected_{false};
    std::atomic<bool> codec_changed_{false};
};

#endif  // MPP_DECODER_HPP
