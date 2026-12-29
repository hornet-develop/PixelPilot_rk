#include "display/writeback_capture.hpp"

#include "spdlog/spdlog.h"

bool WritebackCapture::setup(Drm &drm, bool stretch_video)
{
    drm_ = &drm;

    if (drm_->find_writeback() != 0) {
        spdlog::error("[ Encoder ] no DRM writeback connector available");
        return false;
    }
    for (int i = 0; i < kBufferCount; i++) {
        if (!drm_->add_writeback_buffer()) {
            spdlog::error("[ Encoder ] failed to allocate writeback buffer {}", i);
            drm_->destroy_writeback_buffers();
            return false;
        }
        busy_[i].store(false);
    }

    if (drm_->attach_writeback(stretch_video) != 0) {
        spdlog::error("[ Encoder ] could not attach the writeback connector to CRTC {} - "
                      "WYSIWYG capture unavailable", drm_->crtc_id());
        drm_->destroy_writeback_buffers();
        return false;
    }
    if (drm_->check_writeback(drm_->writeback_buffer(0).fb()) != 0) {
        spdlog::error("[ Encoder ] this kernel rejects the persistent-writeback commit shape "
                      "(see the atomic check error above) - WYSIWYG capture unavailable");
        drm_->detach_writeback();
        drm_->destroy_writeback_buffers();
        return false;
    }

    ready_ = true;
    capture_enabled_ = true;
    spdlog::info("[ Encoder ] writeback WYSIWYG capture enabled: {}x{}, {} buffers, format NV12, "
                 "connector persistently attached to CRTC {}",
                 drm_->mode().hdisplay, drm_->mode().vdisplay, kBufferCount,
                 drm_->crtc_id());
    return true;
}

void WritebackCapture::cleanup()
{
    if (!ready_) {
        return;
    }
    ready_ = false;
    drm_->detach_writeback();
    drm_->destroy_writeback_buffers();
}

int WritebackCapture::try_acquire()
{
    for (int i = 0; i < kBufferCount; i++) {
        bool expected = false;
        if (busy_[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return i;
        }
    }
    return -1;
}

void WritebackCapture::release(int index)
{
    if (index >= 0 && index < kBufferCount) {
        busy_[index].store(false, std::memory_order_release);
    }
}
