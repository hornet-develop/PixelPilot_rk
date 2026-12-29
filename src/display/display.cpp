#include "display/display.hpp"

#include <cassert>
#include <csignal>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <unistd.h>

#include "spdlog/spdlog.h"

#include "display/drm.hpp"

#include "app/app_state.hpp"
#include "config/config.hpp"
#include "encoding/encoding_pipeline.hpp"
#include "osd/osd_publish.h"
#include "common/time_util.h"

Display::Display(AppState &state, EncodingPipeline &encoding, bool enable_osd)
    : state_(state),
      encoding_(encoding),
      enable_osd_(enable_osd)
{
}

Display::~Display() = default;

int Display::get_drm_fd() const
{
    return drm_->fd();
}

const drmModeModeInfo &Display::get_drm_mode_info() const
{
    return drm_->mode();
}

void Display::drm_detach_writeback()
{
    drm_->detach_writeback();
}

bool Display::setup_writeback()
{
    return writeback_.setup(*drm_, stretch_video_);
}

bool Display::writeback_capture_enabled() const
{
    return writeback_.capture_enabled();
}

void Display::disable_writeback_capture()
{
    writeback_.disable_capture();
}

uint32_t Display::writeback_hor_stride() const
{
    return writeback_.buffer(0).stride();
}

uint32_t Display::writeback_ver_stride() const
{
    return drm_writeback_ver_stride(drm_->mode().vdisplay);
}

void Display::release_writeback_buffer(int index)
{
    writeback_.release(index);
}

int Display::setup(const SystemConfig &system, bool print_modelist)
{
    stretch_video_ = system.stretch_video;

    static constexpr const char *kDrmNode = "/dev/dri/card0";
    if (print_modelist) {
        drm_print_modes(kDrmNode);
        return kModeListPrinted;
    }

    DrmModeRequest request;
    request.width = system.screen_width;
    request.height = system.screen_height;
    request.vrefresh = system.screen_refresh_rate;
    request.target_frame_rate = system.target_frame_rate;
    drm_ = Drm::create(kDrmNode, request);
    if (!drm_) {
        spdlog::error("[ Display ] cannot initialize display. Is display connected? Is --screen-mode correct?");
        return kNoDisplay;
    }
    return kSetupOk;
}

void Display::cleanup()
{
    // Writeback first: detach the connector and free its buffers before the planes are restored.
    writeback_.cleanup();
    drm_->restore_planes_zpos();
    drm_->restore_saved_crtc();
    drm_.reset();  // frees every DRM object and buffer, then closes the device

    spdlog::info("[ Display ] DRM cleanup done");
}

int Display::perform_video_modeset(uint32_t fb_id)
{
    return drm_->perform_video_modeset(fb_id, video_width_.load(), video_height_.load(),
                                       kVideoZpos, stretch_video_);
}

int Display::perform_osd_modeset(int zpos)
{
    return drm_->perform_osd_modeset(osd_front_, zpos);
}

void Display::set_video_size(uint32_t width, uint32_t height)
{
    video_width_.store(width);
    video_height_.store(height);
}

const DrmBuffer &Display::osd_back_buffer() const
{
    // osd_front_ is written only by the OSD thread, the caller, so no lock is needed to read it.
    return drm_->osd_buffer(osd_front_ ^ 1);
}

void Display::present_osd_buffer()
{
    {
        std::lock_guard<std::mutex> lock(osd_plane_mutex_);
        osd_front_ ^= 1;
    }
    post_osd_update();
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
            std::lock_guard<std::mutex> lock(osd_plane_mutex_);
            int ret = drm_->set_osd_fb(osd_front_);
            assert(ret > 0);

            arm_writeback(*work, flags, job);

            commit_ret = drm_->commit_video_request(flags);
        }

        hand_off_writeback(job, commit_ret, work->decoding_pts);
        publish_display_facts(*work);
    }
    spdlog::info("[ Display ] Display thread done");
}

// Deferred signal handling: safe to log and to take the DVR queue mutex from here.
void Display::handle_signal_requests()
{
    if (state_.dvr_toggle_requested.exchange(false)) {
        spdlog::info("[ Display ] Received signal {}", SIGUSR1);
        encoding_.toggle_recording();
    }
    if (state_.vsync_toggled.exchange(false)) {
        spdlog::info("[ Display ] disable_vsync: {}", state_.vsync_disabled.load());
    }
}

uint32_t Display::prepare_commit(const DisplayWork &work)
{
    // create new video_request
    drm_->reset_video_request();

    // show DRM FB in plane
    uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK;
    if (work.fb_id != 0) {
        flags = state_.vsync_disabled.load() ? DRM_MODE_ATOMIC_NONBLOCK : DRM_MODE_ATOMIC_ALLOW_MODESET;
        int ret = drm_->set_video_fb(work.fb_id);
        assert(ret > 0);
    }
    return flags;
}

// DVR writeback (WYSIWYG) capture. The writeback connector is routed to the CRTC once, at
// startup (Drm::attach_writeback), and stays routed for the whole run. Per captured
// frame we only queue a writeback job (FB + out fence); routing is never touched, so the
// kernel never sets connectors_changed and never turns this into a modeset. Frames we do
// not capture simply carry no writeback properties at all: the connector state is then
// unchanged, no job exists, and nothing is written. We never block the display on the DVR:
// if no pool buffer is free we skip capture for this frame. Repeated commit failures
// disable the DVR centrally (DvrState::Disabled), so a broken writeback path can never
// freeze the live display.
void Display::arm_writeback(const DisplayWork &work, uint32_t &flags, WritebackJob &job)
{
    bool want_capture = writeback_.capture_enabled() && encoding_.wants_writeback_frame()
                        && work.fb_id != 0;
    if (!want_capture) {
        return;
    }

    job.index = writeback_.try_acquire();
    if (job.index < 0) {
        return;
    }

    if (drm_->arm_writeback(writeback_.buffer(job.index).fb(), &job.out_fence) < 0) {
        writeback_.release(job.index);
        job.index = -1;
        if (wb_arm_fails_++ % WritebackCapture::kArmFailWarnInterval == 0) {
            spdlog::warn("[ Encoder ] arm_writeback failed, skipping capture ({} times)",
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
        dfi.prime_fd   = writeback_.buffer(job.index).prime_fd();
        dfi.buf_size   = writeback_.buffer(job.index).size();
        dfi.pts        = decoding_pts;
        dfi.fence_fd   = job.out_fence;
        dfi.wb_index   = job.index;
        encoding_.submit_writeback_frame(dfi);
    } else {
        if (job.out_fence >= 0) {
            close(job.out_fence);
        }
        writeback_.release(job.index);
        if (++wb_commit_fails_ >= 3) {
            spdlog::error("[ Encoder ] writeback commits keep failing - capture disabled, "
                          "DVR and restreaming unavailable (display preserved)");
            writeback_.disable_capture();
            encoding_.disable_recording("writeback commits keep failing (display preserved)");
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
        osd_publish_uint_fact("video.width", NULL, 0, video_width_.load());
        osd_publish_uint_fact("video.height", NULL, 0, video_height_.load());
    }
}
