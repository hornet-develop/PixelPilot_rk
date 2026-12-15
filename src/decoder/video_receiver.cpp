#define MODULE_TAG "pixelpilot"

#include "video_receiver.hpp"

#include <cassert>
#include <cstdlib>
#include <memory>
#include <pthread.h>
#include <unistd.h>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../app/app_state.hpp"
#include "../config/config.hpp"
#include "../display/display.hpp"
#include "../display/writeback_capture.hpp"
#include "../dvr/dvr.h"
#include "../encoder/encoding_pipeline.hpp"
#include "../encoder/video_encoder.h"
#include "../osd/osd_publish.h"
#include "../rtp_receiver.hpp"
#include "../scheduling_helper.hpp"
#include "../time_util.h"
#include "../wfbcli.hpp"

VideoReceiver::VideoReceiver(AppState &state, Display &display, WritebackCapture &writeback,
                             EncodingPipeline &encoding)
    : state_(state), display_(display), writeback_(writeback), encoding_(encoding)
{
}

void VideoReceiver::stop()
{
    if (frame_thread_.joinable()) {
        frame_thread_.join();
    }
}

void VideoReceiver::start_frame_thread()
{
    frame_thread_ = std::thread(&VideoReceiver::run_frame_thread, this);
}

void VideoReceiver::run(const SystemConfig &system, const DvrConfig &dvr)
{
    std::unique_ptr<RtpReceiver> rtp_receiver;
    if (!system.socket_path.empty()) {
        rtp_receiver = std::make_unique<RtpReceiver>(system.socket_path.c_str(), state_.stop_requested);
    } else {
        rtp_receiver = std::make_unique<RtpReceiver>(system.listen_address, system.listen_port,
                                                     state_.stop_requested);
    }

    rtp_receiver->init();
    VideoCodec codec = rtp_receiver->get_video_codec();

    if (state_.stop_requested.load()) {
        spdlog::info("Shutdown requested before video stream started; skipping decode setup");
        return;
    }

    setup(codec);
    start_frame_thread();

    last_demux_output_ms_.store(0);

    // TODO(cleanup): bytes_received and period_start are never read.
    long long bytes_received = 0;
    uint64_t period_start = 0;
    auto cb = [this, &bytes_received, &period_start](void *data, int size, bool is_codec_changed) {
        if (is_codec_changed) {
            codec_changed_.store(true);
            return;
        }

        uint64_t now = get_time_ms();
        last_demux_output_ms_.store(now);

        if (!state_.video_present.load()) {
            spdlog::info("Video stream detected");
            state_.video_present.store(true);
        }

        bytes_received += size;

        osd_publish_uint_fact("rtp.received_bytes", NULL, 0, size);
        feed_packet(data, size);
    };
    rtp_receiver->start_receiving(cb);

    if (dvr.start && encoding_.dvr() != NULL) {
        encoding_.dvr()->start_recording();
    }

    while (!state_.stop_requested.load()) {
        if (codec_changed_.load()) {
            rtp_receiver->stop_receiving();

            put_eos();

            restart(rtp_receiver->get_video_codec());

            last_demux_output_ms_.store(0);
            state_.video_present.store(false);
            state_.osd_video_size_changed.store(true);

            rtp_receiver->start_receiving(cb);
        } else {
            uint64_t now = get_time_ms();
            uint64_t last = last_demux_output_ms_.load();

            bool has_video = (last != 0) && ((now - last) <= kNoVideoTimeoutMs);

            if (!has_video) {
                if (state_.video_present.load()) {
                    spdlog::info("Video stream lost (no packets for {} sec)", kNoVideoTimeoutMs / 1000);
                    state_.video_present.store(false);
                    state_.osd_video_size_changed.store(true);

                    clear_video_runtime_facts();
                    clear_osd_wfbcli();
                }
            }
            sleep(1);
        }
    }
    rtp_receiver->stop_receiving();
    spdlog::info("Feeding eos");
    put_eos();
}

void VideoReceiver::restart(VideoCodec new_codec)
{
    codec_changed_.store(true);
    spdlog::info("Current codec: {} new codec: {}", codec_type_name(codec_), codec_type_name(new_codec));
    stop();

    display_.wake();

    if (encoding_.encoder() != NULL) {
        encoding_.encoder()->restart();
    }

    cleanup();
    setup(new_codec);
    codec_changed_.store(false);

    start_frame_thread();

    spdlog::info("MPI restart done");
}

void VideoReceiver::clear_video_runtime_facts()
{
    void *batch = osd_batch_init(6);

    osd_add_clear_fact(batch, "video.displayed_frame", nullptr, 0);
    osd_add_clear_fact(batch, "rtp.received_bytes", nullptr, 0);
    osd_add_clear_fact(batch, "video.width", nullptr, 0);
    osd_add_clear_fact(batch, "video.height", nullptr, 0);
    osd_add_clear_fact(batch, "video.decode_and_handover_ms", nullptr, 0);
    osd_add_clear_fact(batch, "video.decoder_feed_time_ms", nullptr, 0);

    osd_publish_batch(&batch);
}

void VideoReceiver::setup(VideoCodec codec)
{
    codec_ = codec;
    frame_buffers_.set_drm_fd(display_.fd());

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

void VideoReceiver::cleanup()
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

bool VideoReceiver::feed_packet(void *data, int len)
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
    while (!state_.stop_requested.load() && MPP_OK != (ret = mpi_->decode_put_packet(ctx_, packet_))) {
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

void VideoReceiver::put_eos()
{
    mpp_packet_set_eos(packet_);
    mpp_packet_set_length(packet_, 0);

    int ret = 0;
    while (MPP_OK != (ret = mpi_->decode_put_packet(ctx_, packet_))) {
        usleep(10000);
    }
}

int VideoReceiver::get_frame(MppFrame *frame)
{
    return mpi_->decode_get_frame(ctx_, frame);
}

void VideoReceiver::reallocate_frame_buffers(uint32_t hor_stride, uint32_t ver_stride,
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

void VideoReceiver::set_control_verbose(MppApi *mpi, MppCtx ctx, MpiCmd control, RK_U32 enable)
{
    RK_U32 res = mpi->control(ctx, control, &enable);
    if (res) {
        spdlog::warn("Could not set control {} {}", control, enable);
        assert(false);
    }
}

void VideoReceiver::set_decoding_parameters(MppApi *mpi, MppCtx ctx)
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

// - allocate DRM buffers and DRM FB based on frame size
// - pick frame in blocking mode and output to screen overlay
void VideoReceiver::run_frame_thread()
{
    SchedulingHelper::set_thread_params_max_realtime("FRAME_THREAD", SchedulingHelper::PRIORITY_REALTIME_MID);
    int ret;
    MppFrame frame = NULL;
    pthread_setname_np(pthread_self(), "__FRAME");

    while (!state_.should_stop()) {
        if (codec_changed_.load()) {
            spdlog::info("Frame thread exiting due to changed codec.");
            return;
        }
        assert(!frame);
        ret = get_frame(&frame);
        assert(!ret);
        if (frame) {
            if (mpp_frame_get_info_change(frame)) {
                on_info_change(frame);
            } else {
                on_frame(frame);
            }

            state_.end_of_stream.store(mpp_frame_get_eos(frame) != 0);
            mpp_frame_deinit(&frame);
            frame = NULL;
        } else {
            assert(0);
        }
    }
    spdlog::info("Frame thread done");
}

void VideoReceiver::on_info_change(MppFrame frame)
{
    modeset_output *output = display_.output();

    uint32_t prev_frm_width = output->video_frm_width;
    uint32_t prev_frm_height = output->video_frm_height;
    output->video_frm_width = mpp_frame_get_width(frame);
    output->video_frm_height = mpp_frame_get_height(frame);
    RK_U32 hor_stride = mpp_frame_get_hor_stride(frame);
    RK_U32 ver_stride = mpp_frame_get_ver_stride(frame);
    MppFrameFormat fmt = mpp_frame_get_fmt(frame);

    if (fmt != MPP_FMT_YUV420SP) {
        spdlog::critical("Unsupported decoder pixel format {} — only 8-bit NV12 is supported", (int)fmt);
        abort();
    }

    spdlog::info("Frame info changed {}({})x{}({})",
                 output->video_frm_width, hor_stride, output->video_frm_height, ver_stride);

    output->video_fb_x = 0;
    output->video_fb_y = 0;
    output->video_fb_width = output->mode.hdisplay;
    output->video_fb_height = output->mode.vdisplay;

    osd_publish_uint_fact("video.width", NULL, 0, output->video_frm_width);
    osd_publish_uint_fact("video.height", NULL, 0, output->video_frm_height);

    reallocate_frame_buffers(hor_stride, ver_stride,
                                      output->video_frm_width, output->video_frm_height);

    const uint32_t first_fb = frame_buffers_[0].fb_id;
    int ret = display_.perform_video_modeset(first_fb);
    if (ret < 0 && writeback_.capture_enabled()) {
        spdlog::error("[ Encoder ] modeset failed with writeback attached - detaching, DVR and restreaming disabled");
        modeset_detach_writeback(display_.fd(), output);
        writeback_.disable_capture();
        if (encoding_.dvr() != NULL) {
            encoding_.dvr()->disable("writeback capture unavailable (display preserved)");
        }
        ret = display_.perform_video_modeset(first_fb);
    }
    assert(ret >= 0);

    // encoder setup: a resolution change rebuilds the encoder (and rolls the DVR to a new file)
    if (encoding_.encoder() != NULL) {
        if (prev_frm_width != output->video_frm_width ||
            prev_frm_height != output->video_frm_height) {
            encoding_.encoder()->set_video_params(output->video_frm_width, output->video_frm_height);
        }
    }
}

void VideoReceiver::on_frame(MppFrame frame)
{
    struct timespec ats;
    clock_gettime(CLOCK_MONOTONIC, &ats);
    if (!first_frame_ts_.tv_sec) {
        first_frame_ts_ = ats;
    }

    MppBuffer buffer = mpp_frame_get_buffer(frame);
    if (!buffer) {
        return;
    }

    modeset_output *output = display_.output();
    output->video_poc = mpp_frame_get_poc(frame);
    uint64_t feed_data_ts = mpp_frame_get_pts(frame);

    MppBufferInfo info;
    int ret = mpp_buffer_info_get(buffer, &info);
    assert(!ret);
    const FrameBuffers &buffers = frame_buffers_;
    int i = buffers.index_of(info.fd);
    assert(i != FrameBuffers::kCount);

    // send DRM FB to display thread
    display_.post_frame(buffers[i].fb_id, feed_data_ts);

    // Decode-tap DVR (VideoOnly) is fed here. Writeback mode taps the composited
    // output on the display thread instead, so skip it here.
    VideoEncoder *encoder = encoding_.encoder();
    if (encoder != NULL && encoder->wants_frames() && !encoder->captures_writeback()) {
        enc_frame_info dfi{};
        dfi.prime_fd   = buffers[i].prime_fd;
        dfi.width      = output->video_frm_width;
        dfi.height     = output->video_frm_height;
        dfi.hor_stride = mpp_frame_get_hor_stride(frame);
        dfi.ver_stride = mpp_frame_get_ver_stride(frame);
        dfi.buf_size   = dfi.hor_stride * dfi.ver_stride * 2;
        dfi.pts        = feed_data_ts;
        encoder->frame(dfi);
    }
}
