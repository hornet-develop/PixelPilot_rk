#define MODULE_TAG "pixelpilot"

#include "mpp_decoder.hpp"

#include <cassert>
#include <unistd.h>

#include "spdlog/spdlog.h"

#include "../app/runtime_state.hpp"
#include "../osd/osd_publish.h"
#include "../time_util.h"

void MppDecoder::setup(VideoCodec codec)
{
    codec_ = codec;

    MppCodingType mpp_type = MPP_VIDEO_CodingHEVC;
    if (codec_ == VideoCodec::H264) {
        mpp_type = MPP_VIDEO_CodingAVC;
    }
    int ret = mpp_check_support_format(MPP_CTX_DEC, mpp_type);
    assert(!ret);

    if (nal_buffer_.empty()) {
        nal_buffer_.resize(kReadBufSize);
    }
    ret = mpp_packet_init(&packet_, nal_buffer_.data(), kReadBufSize);
    assert(!ret);

    ret = mpp_create(&ctx_, &mpi_);
    assert(!ret);
    ret = mpp_init(ctx_, MPP_CTX_DEC, mpp_type);
    assert(!ret);
    set_decoding_parameters(mpi_, ctx_);

    RK_S64 block = 10;  // 10 ms timeout for input/output operations for catch signals
    ret = mpi_->control(ctx_, MPP_SET_OUTPUT_TIMEOUT, &block);
    assert(!ret);

    spdlog::info("MPI setup done");
}

void MppDecoder::cleanup()
{
    // setup may have been skipped (shutdown before the stream came up)
    if (mpi_ == nullptr) {
        return;
    }

    int ret = mpi_->reset(ctx_);
    assert(!ret);

    if (frm_grp_) {
        ret = mpp_buffer_group_put(frm_grp_);
        assert(!ret);
        frm_grp_ = nullptr;
        frame_buffers_.destroy();
    }

    mpp_packet_deinit(&packet_);
    mpp_destroy(ctx_);

    nal_buffer_.clear();
    nal_buffer_.shrink_to_fit();

    spdlog::info("MPI cleanup done");
}

bool MppDecoder::feed_packet(void *data, int len)
{
    mpp_packet_set_data(packet_, data);
    mpp_packet_set_size(packet_, len);
    mpp_packet_set_pos(packet_, data);
    mpp_packet_set_length(packet_, len);
    mpp_packet_set_pts(packet_, (RK_S64)get_time_ms());
    // Feed the data to mpp until either timeout (in which case the decoder might have stalled)
    // or success
    uint64_t data_feed_begin = get_time_ms();
    int ret = 0;
    while (!runtime::signal_flag && MPP_OK != (ret = mpi_->decode_put_packet(ctx_, packet_))) {
        uint64_t elapsed = get_time_ms() - data_feed_begin;
        osd_publish_uint_fact("video.decoder_feed_time_ms", NULL, 0, elapsed);
        if (elapsed > 100) {
            decoder_stalled_count_++;
            spdlog::warn("Cannot feed decoder, stalled {} ?", decoder_stalled_count_);
            return false;
        }
        usleep(2 * 1000);
    }
    return true;
}

void MppDecoder::put_eos()
{
    mpp_packet_set_eos(packet_);
    mpp_packet_set_length(packet_, 0);

    int ret = 0;
    while (MPP_OK != (ret = mpi_->decode_put_packet(ctx_, packet_))) {
        usleep(10000);
    }
}

int MppDecoder::get_frame(MppFrame *frame)
{
    return mpi_->decode_get_frame(ctx_, frame);
}

void MppDecoder::reallocate_frame_buffers(uint32_t hor_stride, uint32_t ver_stride,
                                          uint32_t width, uint32_t height)
{
    if (frm_grp_) {
        spdlog::debug("Freeing current mpp_buffer_group");

        // First clean up all DRM resources for existing frames
        frame_buffers_.release();

        mpp_buffer_group_clear(frm_grp_);
        mpp_buffer_group_put(frm_grp_);  // This is important to release the group
        frm_grp_ = nullptr;
    }

    // create new external frame group and allocate (commit flow) new DRM buffers and DRM FB
    int ret = mpp_buffer_group_get_external(&frm_grp_, MPP_BUFFER_TYPE_DRM);
    assert(!ret);

    frame_buffers_.allocate(frm_grp_, hor_stride, ver_stride, width, height);

    // register external frame group
    ret = mpi_->control(ctx_, MPP_DEC_SET_EXT_BUF_GROUP, frm_grp_);
    ret = mpi_->control(ctx_, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
}

void MppDecoder::set_control_verbose(MppApi *mpi, MppCtx ctx, MpiCmd control, RK_U32 enable)
{
    RK_U32 res = mpi->control(ctx, control, &enable);
    if (res) {
        spdlog::warn("Could not set control {} {}", control, enable);
        assert(false);
    }
}

void MppDecoder::set_decoding_parameters(MppApi *mpi, MppCtx ctx)
{
    // config for runtime mode
    MppDecCfg cfg = NULL;
    mpp_dec_cfg_init(&cfg);
    // get default config from decoder context
    int ret = mpi->control(ctx, MPP_DEC_GET_CFG, cfg);
    if (ret) {
        spdlog::warn("{} failed to get decoder cfg ret {}", ctx, ret);
        assert(false);
    }
    // split_parse is to enable mpp internal frame spliter when the input
    // packet is not aplited into frames.
    RK_U32 need_split = 1;
    ret = mpp_dec_cfg_set_u32(cfg, "base:split_parse", need_split);
    if (ret) {
        spdlog::warn("{} failed to set split_parse ret {}", ctx, ret);
        assert(false);
    }
    ret = mpi->control(ctx, MPP_DEC_SET_CFG, cfg);
    if (ret) {
        spdlog::warn("{} failed to set cfg {} ret {}", ctx, cfg, ret);
        assert(false);
    }
    int mpp_split_mode = 1;  // Enable split mode
    set_control_verbose(mpi, ctx, MPP_DEC_SET_PARSER_SPLIT_MODE, mpp_split_mode);
    int disable_error = 1;  // Disable error handling
    set_control_verbose(mpi, ctx, MPP_DEC_SET_DISABLE_ERROR, disable_error);
    int immediate_out = 1;  // Enable immediate output
    set_control_verbose(mpi, ctx, MPP_DEC_SET_IMMEDIATE_OUT, immediate_out);
    int fast_play = 1;  // Enable fast play mode
    set_control_verbose(mpi, ctx, MPP_DEC_SET_ENABLE_FAST_PLAY, fast_play);
    //set_control_verbose(mpi,ctx,MPP_DEC_SET_ENABLE_DEINTERLACE, 0xffff);
    // Docu fast mode:
    // and improve the
    // parallelism of decoder hardware and software
    // we probably don't want that, since we don't need pipelining to hit our bitrate(s)
    int fast_mode = 0;
    set_control_verbose(mpi, ctx, MPP_DEC_SET_PARSER_FAST_MODE, fast_mode);

    mpp_dec_cfg_deinit(cfg);
}
