#include "frame_thread.hpp"

#include <cassert>
#include <cstdlib>
#include <unistd.h>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../app/runtime_state.hpp"
#include "../display/drm_display.hpp"
#include "../display/writeback_capture.hpp"
#include "../dvr/dvr.h"
#include "../encoder/encoding_pipeline.hpp"
#include "../encoder/video_encoder.h"
#include "../osd/osd_publish.h"
#include "../scheduling_helper.hpp"
#include "mpp_decoder.hpp"

FrameThread::FrameThread(MppDecoder &decoder, DrmDisplay &display, EncodingPipeline &encoding)
    : decoder_(decoder), display_(display), encoding_(encoding)
{
}

void FrameThread::start()
{
    int ret = pthread_create(&thread_, NULL, &FrameThread::entry, this);
    assert(!ret);
}

void FrameThread::join()
{
    int ret = pthread_join(thread_, NULL);
    assert(!ret);
}

void *FrameThread::entry(void *self)
{
    static_cast<FrameThread *>(self)->run();
    return nullptr;
}

// - allocate DRM buffers and DRM FB based on frame size
// - pick frame in blocking mode and output to screen overlay
void FrameThread::run()
{
    SchedulingHelper::set_thread_params_max_realtime("FRAME_THREAD", SchedulingHelper::PRIORITY_REALTIME_MID);
    int ret;
    MppFrame frame = NULL;
    pthread_setname_np(pthread_self(), "__FRAME");

    while (!runtime::frm_eos && !runtime::signal_flag) {
        // Skip frame till codec will no be detected
        if (!decoder_.codec_detected()) {
            usleep(50000);
            continue;
        }
        if (decoder_.codec_changed()) {
            spdlog::info("Frame thread exiting due to changed codec.");
            return;
        }
        assert(!frame);
        ret = decoder_.get_frame(&frame);
        assert(!ret);
        if (frame) {
            if (mpp_frame_get_info_change(frame)) {
                on_info_change(frame);
            } else {
                on_frame(frame);
            }

            runtime::frm_eos = mpp_frame_get_eos(frame);
            mpp_frame_deinit(&frame);
            frame = NULL;
        } else {
            assert(0);
        }
    }
    spdlog::info("Frame thread done");
}

void FrameThread::on_info_change(MppFrame frame)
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

    decoder_.reallocate_frame_buffers(hor_stride, ver_stride,
                                      output->video_frm_width, output->video_frm_height);

    const uint32_t first_fb = decoder_.frame_buffers()[0].fb_id;
    WritebackCapture &writeback = WritebackCapture::instance();
    int ret = display_.perform_video_modeset(first_fb);
    if (ret < 0 && writeback.capture_enabled()) {
        spdlog::error("[ Encoder ] modeset failed with writeback attached - detaching, DVR and restreaming disabled");
        modeset_detach_writeback(display_.fd(), output);
        writeback.disable_capture();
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

void FrameThread::on_frame(MppFrame frame)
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
    const FrameBuffers &buffers = decoder_.frame_buffers();
    int i = buffers.index_of(info.fd);
    assert(i != FrameBuffers::kCount);

    // send DRM FB to display thread
    runtime::VideoSync::instance().post_frame(buffers[i].fb_id, feed_data_ts);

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
