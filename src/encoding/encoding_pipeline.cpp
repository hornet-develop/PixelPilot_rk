#include "encoding/encoding_pipeline.hpp"

#include <chrono>
#include <string>
#include <system_error>

#include "spdlog/spdlog.h"

extern "C" {
#include "display/drm.h"
}

#include "display/writeback_capture.hpp"
#include "encoding/dvr/dvr.h"
#include "encoding/restream/video_restreamer.hpp"
#include "encoding/encoder/video_encoder.h"

EncodingPipeline::EncodingPipeline() = default;
EncodingPipeline::~EncodingPipeline() = default;

void EncodingPipeline::start(const Config &config, const modeset_output *output,
                             bool dvr_requested, bool restream_requested, WritebackCapture *writeback)
{
    if (writeback != nullptr) {
        // Writeback: encode the composited display output at the WB buffers' geometry.
        encoder_ = std::make_unique<VideoEncoder>(
            output->mode.vrefresh, config.dvr.bitrate,
            output->mode.hdisplay, output->mode.vdisplay,
            writeback->buffer(0).stride,                     // Y stride (NV12)
            (output->mode.vdisplay + 15) & ~15u,             // matches modeset_create_wb_fb
            [writeback](int index) { writeback->release(index); });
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

    try {
        encoder_thread_ = std::thread(&VideoEncoder::__THREAD__, encoder_.get());
    } catch (const std::system_error &e) {
        spdlog::error("[ EncodingPipeline ] Failed to start the encoder thread ({}), encoding disabled", e.what());
        dvr_.reset();
        restreamer_.reset();
        encoder_.reset();
    }

    if (dvr_) {
        std::promise<void> exited;
        dvr_exited_ = exited.get_future();
        try {
            dvr_thread_ = std::thread([dvr = dvr_.get(), exited = std::move(exited)]() mutable {
                Dvr::__THREAD__(dvr);
                exited.set_value();
            });
        } catch (const std::system_error &e) {
            dvr_->disable(std::string("failed to start the DVR thread (") + e.what() + ")");
        }
    }
}

void EncodingPipeline::stop()
{
    if (encoder_thread_.joinable()) {
        if (dvr_) {
            dvr_->shutdown();
        }
        encoder_->shutdown();
        encoder_thread_.join();
    }

    if (dvr_thread_.joinable()) {
        if (dvr_exited_.wait_for(std::chrono::seconds(kDvrExitTimeoutS)) == std::future_status::timeout) {
            spdlog::error("[ DVR ] worker stuck in storage I/O - restoring the display first, exit "
                          "waits for it at the end");
            dvr_join_pending_ = true;
        } else {
            dvr_thread_.join();
        }
    }
}

void EncodingPipeline::finish()
{
    if (dvr_join_pending_) {
        dvr_thread_.join();
        dvr_join_pending_ = false;
    }

    // ~TsWriter closes a file left open, which can still block on storage; doing it last means
    // that costs only this process's own exit - the display has already been restored and the
    // DRM state cleaned up.
    dvr_.reset();
    restreamer_.reset();
    encoder_.reset();
}

void EncodingPipeline::submit_decoded_frame(const enc_frame_info &info)
{
    if (encoder_ && encoder_->wants_frames() && !encoder_->captures_writeback()) {
        encoder_->frame(info);
    }
}

bool EncodingPipeline::wants_writeback_frame() const
{
    return encoder_ && encoder_->wants_frames();
}

void EncodingPipeline::submit_writeback_frame(const enc_frame_info &info)
{
    encoder_->writeback_frame(info);
}

void EncodingPipeline::video_size_changed(uint32_t width, uint32_t height)
{
    if (encoder_) {
        encoder_->set_video_params(width, height);
    }
}

void EncodingPipeline::codec_changed()
{
    if (encoder_) {
        encoder_->restart();
    }
}

void EncodingPipeline::start_recording()
{
    if (dvr_) {
        dvr_->start_recording();
    }
}

void EncodingPipeline::toggle_recording()
{
    if (dvr_) {
        dvr_->toggle_recording();
    }
}

void EncodingPipeline::disable_recording(const std::string &reason)
{
    if (dvr_) {
        dvr_->disable(reason);
    }
}
