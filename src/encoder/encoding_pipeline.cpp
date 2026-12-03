#include "encoding_pipeline.hpp"

#include <cassert>
#include <cerrno>
#include <ctime>
#include <string>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../display/writeback_capture.hpp"
#include "../dvr/dvr.h"
#include "../video_restreamer.hpp"
#include "video_encoder.h"

EncodingPipeline::EncodingPipeline() = default;
EncodingPipeline::~EncodingPipeline() = default;

void EncodingPipeline::start(const Config &config, const modeset_output *output,
                             bool dvr_requested, bool restream_requested, bool writeback)
{
    if (writeback) {
        // Writeback: encode the composited display output at the WB buffers' geometry.
        encoder_ = std::make_unique<VideoEncoder>(
            output->mode.vrefresh, config.dvr.bitrate,
            output->mode.hdisplay, output->mode.vdisplay,
            WritebackCapture::instance().buffer(0).stride,   // Y stride (NV12)
            (output->mode.vdisplay + 15) & ~15u);            // matches modeset_create_wb_fb
    } else {
        // Decode tap: encode the decoded frame at its native size.
        encoder_ = std::make_unique<VideoEncoder>(
            output->mode.vrefresh, config.dvr.bitrate,
            output->video_frm_width, output->video_frm_height);
    }

    if (dvr_requested) {
        dvr_ = std::make_unique<Dvr>(encoder_.get(), config.dvr.file_template,
                                     config.dvr.segment_time_min,
                                     (uint64_t)config.dvr.min_free_mb * 1024 * 1024,
                                     config.dvr.require_mount, output->mode.vrefresh);
        encoder_->add_consumer(dvr_.get());
    }
    if (restream_requested) {
        restreamer_ = std::make_unique<VideoRestreamer>();
        const bool opened = !config.restream.socket_path.empty()
                                ? restreamer_->open_unix(config.restream.socket_path)
                                : restreamer_->open_udp(config.restream.address, config.restream.port);
        if (opened) {
            encoder_->add_consumer(restreamer_.get());
        } else {
            // A bad destination must not take down recording or live video.
            restreamer_.reset();
        }
    }

    int ret = pthread_create(&encoder_thread_, NULL, &VideoEncoder::__THREAD__, encoder_.get());
    if (ret) {
        spdlog::error("Failed to start the encoder thread ({}), encoding disabled", ret);
        dvr_.reset();
        restreamer_.reset();
        encoder_.reset();
    } else {
        encoder_thread_started_ = true;
    }

    if (dvr_) {
        ret = pthread_create(&dvr_thread_, NULL, &Dvr::__THREAD__, dvr_.get());
        if (ret) {
            dvr_->disable("failed to start the DVR thread (" + std::to_string(ret) + ")");
        } else {
            dvr_thread_started_ = true;
        }
    }
}

void EncodingPipeline::stop()
{
    int ret;
    if (encoder_thread_started_) {
        if (dvr_) {
            dvr_->shutdown();
        }
        encoder_->shutdown();
        ret = pthread_join(encoder_thread_, NULL);
        assert(!ret);
    }

    if (dvr_thread_started_) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += kDvrExitTimeoutS;
        ret = pthread_timedjoin_np(dvr_thread_, NULL, &deadline);
        if (ret == ETIMEDOUT) {
            spdlog::error("[ DVR ] worker stuck in storage I/O - restoring the display first, exit "
                          "waits for it at the end");
            dvr_join_pending_ = true;
        } else {
            assert(!ret);
        }
    }
}

void EncodingPipeline::join_stuck_dvr()
{
    if (dvr_join_pending_) {
        int ret = pthread_join(dvr_thread_, NULL);
        assert(!ret);
        dvr_join_pending_ = false;
    }
}

void EncodingPipeline::destroy()
{
    // ~TsWriter closes a file left open, which can still block on storage; doing it last means
    // that costs only this process's own exit - the display has already been restored and the
    // DRM state cleaned up.
    dvr_.reset();
    restreamer_.reset();
    encoder_.reset();
}
