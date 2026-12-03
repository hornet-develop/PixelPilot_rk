#include "writeback_capture.hpp"

#include "spdlog/spdlog.h"

#include "../encoder/encoder_common.h"

// Called by the encoder thread once it has finished encoding writeback buffer `index`.
void pp_wb_release(int index)
{
    WritebackCapture::instance().release(index);
}

WritebackCapture &WritebackCapture::instance()
{
    static WritebackCapture capture;
    return capture;
}

bool WritebackCapture::setup(int drm_fd, modeset_output *output, bool stretch_video)
{
    drm_fd_ = drm_fd;
    output_ = output;

    if (modeset_find_writeback(drm_fd_, output_) != 0) {
        spdlog::error("[ Encoder ] no DRM writeback connector available");
        return false;
    }
    for (int i = 0; i < kBufferCount; i++) {
        bufs_[i].width  = output_->mode.hdisplay;
        bufs_[i].height = output_->mode.vdisplay;
        if (modeset_create_wb_fb(drm_fd_, &bufs_[i]) != 0) {
            spdlog::error("[ Encoder ] failed to allocate writeback buffer {}", i);
            free_buffers(i);
            return false;
        }
        busy_[i].store(false);
    }

    if (modeset_attach_writeback(drm_fd_, output_, stretch_video) != 0) {
        spdlog::error("[ Encoder ] could not attach the writeback connector to CRTC {} - "
                      "WYSIWYG capture unavailable", output_->crtc.id);
        free_buffers(kBufferCount);
        return false;
    }
    if (modeset_check_writeback(drm_fd_, output_, bufs_[0].fb) != 0) {
        spdlog::error("[ Encoder ] this kernel rejects the persistent-writeback commit shape "
                      "(see the atomic check error above) - WYSIWYG capture unavailable");
        modeset_detach_writeback(drm_fd_, output_);
        free_buffers(kBufferCount);
        return false;
    }

    ready_ = true;
    capture_enabled_ = true;
    spdlog::info("[ Encoder ] writeback WYSIWYG capture enabled: {}x{}, {} buffers, format NV12, "
                 "connector persistently attached to CRTC {}",
                 output_->mode.hdisplay, output_->mode.vdisplay, kBufferCount,
                 output_->crtc.id);
    return true;
}

void WritebackCapture::cleanup()
{
    if (!ready_) {
        return;
    }
    ready_ = false;
    modeset_detach_writeback(drm_fd_, output_);
    free_buffers(kBufferCount);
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

void WritebackCapture::free_buffers(int count)
{
    for (int i = 0; i < count; i++) {
        modeset_destroy_wb_fb(drm_fd_, &bufs_[i]);
    }
}
