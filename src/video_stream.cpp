#include "video_stream.hpp"

#include <memory>
#include <unistd.h>

#include "spdlog/spdlog.h"

#include "app/app_state.hpp"
#include "display/display.hpp"
#include "decoder/frame_thread.hpp"
#include "decoder/mpp_decoder.hpp"
#include "dvr/dvr.h"
#include "encoder/encoding_pipeline.hpp"
#include "encoder/video_encoder.h"
#include "osd/osd_publish.h"
#include "rtp_receiver.hpp"
#include "time_util.h"
#include "wfbcli.hpp"

VideoStream::VideoStream(AppState &state, Display &display, MppDecoder &decoder,
                         FrameThread &frame_thread, EncodingPipeline &encoding)
    : state_(state), display_(display), decoder_(decoder), frame_thread_(frame_thread), encoding_(encoding)
{
}

void VideoStream::run(const std::string &bind_address, int port, const std::string &socket_path,
                      bool dvr_autostart)
{
    std::unique_ptr<RtpReceiver> rtp_receiver;
    if (!socket_path.empty()) {
        rtp_receiver = std::make_unique<RtpReceiver>(socket_path.c_str(), state_.stop_requested);
    } else {
        rtp_receiver = std::make_unique<RtpReceiver>(bind_address, port, state_.stop_requested);
    }

    rtp_receiver->init();
    VideoCodec codec = rtp_receiver->get_video_codec();

    if (state_.stop_requested.load()) {
        spdlog::info("Shutdown requested before video stream started; skipping decode setup");
        return;
    }

    decoder_.setup(codec);

    decoder_.set_codec_detected(true);
    last_demux_output_ms_.store(0);

    // TODO(cleanup): bytes_received and period_start are never read.
    long long bytes_received = 0;
    uint64_t period_start = 0;
    auto cb = [this, &bytes_received, &period_start](void *data, int size, bool is_codec_changed) {
        if (is_codec_changed) {
            decoder_.set_codec_changed(true);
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
        decoder_.feed_packet(data, size);
    };
    rtp_receiver->start_receiving(cb);

    if (dvr_autostart && encoding_.dvr() != NULL) {
        encoding_.dvr()->start_recording();
    }

    while (!state_.stop_requested.load()) {
        if (decoder_.codec_changed()) {
            rtp_receiver->stop_receiving();

            decoder_.put_eos();

            restart_decoder(rtp_receiver->get_video_codec());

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
    decoder_.put_eos();
}

void VideoStream::restart_decoder(VideoCodec new_codec)
{
    decoder_.set_codec_changed(true);
    spdlog::info("Current codec: {} new codec: {}", codec_type_name(decoder_.codec()), codec_type_name(new_codec));
    frame_thread_.join();

    display_.wake();

    if (encoding_.encoder() != NULL) {
        encoding_.encoder()->restart();
    }

    decoder_.cleanup();
    decoder_.setup(new_codec);
    decoder_.set_codec_changed(false);

    frame_thread_.start();

    spdlog::info("MPI restart done");
}

void VideoStream::clear_video_runtime_facts()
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
