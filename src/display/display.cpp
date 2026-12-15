#include "display.hpp"

#include <cstdio>

#include <cassert>
#include <csignal>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <unistd.h>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../app/app_state.hpp"
#include "../config/config.hpp"
#include "../dvr/dvr.h"
#include "../encoder/encoding_pipeline.hpp"
#include "../encoder/video_encoder.h"
#include "../osd/osd_publish.h"
#include "../time_util.h"
#include "writeback_capture.hpp"

Display::Display(AppState &state, WritebackCapture &writeback, EncodingPipeline &encoding,
                 bool enable_osd)
    : state_(state),
      writeback_(writeback),
      encoding_(encoding),
      enable_osd_(enable_osd)
{
}

int Display::setup(const SystemConfig &system, bool print_modelist)
{
    stretch_video_ = system.stretch_video;

    int ret = modeset_open(&fd_, "/dev/dri/card0");
    if (ret < 0) {
        spdlog::warn("modeset_open() =  {}", ret);
    }
    assert(fd_ >= 0);
    if (print_modelist) {
        modeset_print_modes(fd_);
        close(fd_);
        return kModeListPrinted;
    }

    output_ = modeset_prepare(fd_, system.screen_width, system.screen_height,
                              system.screen_refresh_rate, system.target_frame_rate);
    if (!output_) {
        fprintf(stderr,
                "cannot initialize display. Is display connected? Is --screen-mode correct?\n");
        return kNoDisplay;
    }
    return kSetupOk;
}

void Display::cleanup()
{
    restore_planes_zpos(fd_, output_);
    drmModeSetCrtc(fd_,
                   output_->saved_crtc->crtc_id,
                   output_->saved_crtc->buffer_id,
                   output_->saved_crtc->x,
                   output_->saved_crtc->y,
                   &output_->connector.id,
                   1,
                   &output_->saved_crtc->mode);
    drmModeFreeCrtc(output_->saved_crtc);
    drmModeAtomicFree(output_->video_request);
    drmModeAtomicFree(output_->osd_request);
    modeset_cleanup(fd_, output_);
    close(fd_);

    spdlog::info("DRM cleanup done");
}

int Display::perform_video_modeset(uint32_t fb_id)
{
    return modeset_perform_modeset(fd_, output_, output_->video_request, &output_->video_plane,
                                   fb_id, output_->video_frm_width, output_->video_frm_height,
                                   kVideoZpos, stretch_video_);
}

void Display::start()
{
    thread_ = std::thread(&Display::run, this);
}

void Display::join()
{
    if (thread_.joinable()) {
        thread_.join();
    }
}

void Display::post_frame(int fb_id, uint64_t decoding_pts)
{
    std::lock_guard<std::mutex> lock(mutex_);
    pending_fb_id_ = fb_id;
    pending_pts_ = decoding_pts;
    cond_.notify_one();
}

void Display::post_osd_update()
{
    std::lock_guard<std::mutex> lock(mutex_);
    osd_update_ready_ = true;
    cond_.notify_one();
}

void Display::wake()
{
    std::lock_guard<std::mutex> lock(mutex_);
    cond_.notify_one();
}

std::optional<Display::DisplayWork> Display::wait_for_work()
{
    std::unique_lock<std::mutex> lock(mutex_);
    while (pending_fb_id_ == 0 && !osd_update_ready_) {
        cond_.wait(lock);
        if (pending_fb_id_ == 0 && state_.should_stop()) {
            return std::nullopt;
        }
    }

    DisplayWork work;
    work.fb_id = pending_fb_id_;
    work.osd_update = osd_update_ready_;
    work.decoding_pts = work.fb_id != 0 ? pending_pts_ : get_time_ms();
    pending_fb_id_ = 0;
    osd_update_ready_ = false;
    return work;
}

void Display::run()
{
    pthread_setname_np(pthread_self(), "__DISPLAY");

    while (!state_.should_stop()) {
        std::optional<DisplayWork> work = wait_for_work();
        if (!work) {
            break;
        }

        handle_signal_requests();

        uint32_t flags = prepare_commit(*work);

        WritebackJob job;
        int commit_ret;
        {
            std::lock_guard<std::mutex> lock(state_.osd_plane_mutex);
            modeset_output *output = output_;
            int ret = set_drm_object_property(output->video_request, &output->osd_plane, "FB_ID",
                                              output->osd_bufs[output->osd_buf_switch].fb);
            assert(ret > 0);

            arm_writeback(*work, flags, job);

            commit_ret = drmModeAtomicCommit(fd_, output->video_request, flags, NULL);
        }

        hand_off_writeback(job, commit_ret, work->decoding_pts);
        publish_display_facts(*work);
    }
    spdlog::info("Display thread done");
}

// Deferred signal handling: safe to log and to take the DVR queue mutex from here.
void Display::handle_signal_requests()
{
    if (state_.dvr_toggle_requested.exchange(false)) {
        spdlog::info("Received signal {}", SIGUSR1);
        if (encoding_.dvr()) {
            encoding_.dvr()->toggle_recording();
        }
    }
    if (state_.vsync_toggled.exchange(false)) {
        spdlog::info("disable_vsync: {}", state_.vsync_disabled.load());
    }
}

uint32_t Display::prepare_commit(const DisplayWork &work)
{
    modeset_output *output = output_;

    // create new video_request
    drmModeAtomicFree(output->video_request);
    output->video_request = drmModeAtomicAlloc();

    // show DRM FB in plane
    uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK;
    if (work.fb_id != 0) {
        flags = state_.vsync_disabled.load() ? DRM_MODE_ATOMIC_NONBLOCK : DRM_MODE_ATOMIC_ALLOW_MODESET;
        int ret = set_drm_object_property(output->video_request, &output->video_plane, "FB_ID", work.fb_id);
        assert(ret > 0);
    }
    return flags;
}

// DVR writeback (WYSIWYG) capture. The writeback connector is routed to the CRTC once, at
// startup (modeset_attach_writeback), and stays routed for the whole run. Per captured
// frame we only queue a writeback job (FB + out fence); routing is never touched, so the
// kernel never sets connectors_changed and never turns this into a modeset. Frames we do
// not capture simply carry no writeback properties at all: the connector state is then
// unchanged, no job exists, and nothing is written. We never block the display on the DVR:
// if no pool buffer is free we skip capture for this frame. Repeated commit failures
// disable the DVR centrally (DvrState::Disabled), so a broken writeback path can never
// freeze the live display.
void Display::arm_writeback(const DisplayWork &work, uint32_t &flags, WritebackJob &job)
{
    VideoEncoder *encoder = encoding_.encoder();
    bool want_capture = writeback_.capture_enabled() && encoder != NULL && encoder->wants_frames()
                        && work.fb_id != 0;
    if (!want_capture) {
        return;
    }

    job.index = writeback_.try_acquire();
    if (job.index < 0) {
        return;
    }

    modeset_output *output = output_;
    if (modeset_arm_writeback(output, output->video_request,
                              writeback_.buffer(job.index).fb, &job.out_fence) < 0) {
        writeback_.release(job.index);
        job.index = -1;
        if (wb_arm_fails_++ % WritebackCapture::kArmFailWarnInterval == 0) {
            spdlog::warn("[ Encoder ] modeset_arm_writeback failed, skipping capture ({} times)",
                         wb_arm_fails_);
        }
    } else {
        flags &= ~DRM_MODE_ATOMIC_NONBLOCK;
        wb_arm_fails_ = 0;
    }
}

// Hand the captured frame to the DVR once the commit populated the out fence (the DVR
// thread waits on it before encoding). On commit failure, reclaim the buffer/fence and,
// after repeated failures, latch writeback off to keep the display alive.
void Display::hand_off_writeback(const WritebackJob &job, int commit_ret, uint64_t decoding_pts)
{
    if (job.index < 0) {
        return;
    }

    if (commit_ret == 0) {
        wb_commit_fails_ = 0;
        enc_frame_info dfi{};
        dfi.prime_fd   = writeback_.buffer(job.index).prime_fd;
        dfi.buf_size   = writeback_.buffer(job.index).size;
        dfi.pts        = decoding_pts;
        dfi.fence_fd   = job.out_fence;
        dfi.wb_index   = job.index;
        encoding_.encoder()->writeback_frame(dfi);
    } else {
        if (job.out_fence >= 0) {
            close(job.out_fence);
        }
        writeback_.release(job.index);
        if (++wb_commit_fails_ >= 3) {
            spdlog::error("[ Encoder ] writeback commits keep failing - capture disabled, "
                          "DVR and restreaming unavailable (display preserved)");
            writeback_.disable_capture();
            if (encoding_.dvr() != NULL) {
                encoding_.dvr()->disable("writeback commits keep failing (display preserved)");
            }
        }
    }
}

void Display::publish_display_facts(const DisplayWork &work)
{
    if (!enable_osd_ || work.fb_id == 0) {
        return;
    }

    osd_publish_uint_fact("video.displayed_frame", NULL, 0, 1);
    uint64_t decode_and_handover_display_ms = get_time_ms() - work.decoding_pts;
    osd_publish_uint_fact("video.decode_and_handover_ms", NULL, 0, decode_and_handover_display_ms);
    if (state_.osd_video_size_changed.exchange(false)) {
        modeset_output *output = output_;
        osd_publish_uint_fact("video.width", NULL, 0, output->video_frm_width);
        osd_publish_uint_fact("video.height", NULL, 0, output->video_frm_height);
    }
}
