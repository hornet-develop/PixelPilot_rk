#include "drm_display.hpp"

#include <cassert>
#include <cstdio>
#include <unistd.h>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

int DrmDisplay::setup(bool print_modelist, uint16_t mode_width, uint16_t mode_height,
                      uint32_t mode_vrefresh, uint32_t target_frame_rate)
{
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

    output_ = modeset_prepare(fd_, mode_width, mode_height, mode_vrefresh, target_frame_rate);
    if (!output_) {
        fprintf(stderr,
                "cannot initialize display. Is display connected? Is --screen-mode correct?\n");
        return kNoDisplay;
    }
    return kSetupOk;
}

void DrmDisplay::cleanup()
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

int DrmDisplay::perform_video_modeset(uint32_t fb_id)
{
    return modeset_perform_modeset(fd_, output_, output_->video_request, &output_->video_plane,
                                   fb_id, output_->video_frm_width, output_->video_frm_height,
                                   kVideoZpos, stretch_video_);
}
