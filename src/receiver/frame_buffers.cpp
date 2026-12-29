#include "receiver/frame_buffers.hpp"

#include <cassert>
#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

namespace {

// ioctl() that is retried while it is interrupted (EINTR) or asked to try again (EAGAIN).
int drm_ioctl_retry(int fd, unsigned long request, void *arg)
{
    int ret;
    do {
        ret = ioctl(fd, request, arg);
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
}

}  // namespace

void FrameBuffers::allocate(MppBufferGroup group, uint32_t hor_stride, uint32_t ver_stride,
                            uint32_t width, uint32_t height)
{
    int ret;
    for (int i = 0; i < kCount; i++) {
        DrmFrameBuffer &frame = frames_[i];

        // new DRM buffer
        struct drm_mode_create_dumb dmcd;
        memset(&dmcd, 0, sizeof(dmcd));
        dmcd.bpp = 8;   // NV12; enforced by the caller
        dmcd.width = hor_stride;
        dmcd.height = ver_stride * 2;  // documentation say not v*2/3 but v*2 (additional info included)
        ret = drm_ioctl_retry(drm_fd_, DRM_IOCTL_MODE_CREATE_DUMB, &dmcd);
        assert(!ret);
        // assert(dmcd.pitch==(fmt==MPP_FMT_YUV420SP?hor_stride:hor_stride*10/8));
        // assert(dmcd.size==(fmt == MPP_FMT_YUV420SP?hor_stride:hor_stride*10/8)*ver_stride*2);
        frame.handle = dmcd.handle;

        // commit DRM buffer to frame group
        struct drm_prime_handle dph;
        memset(&dph, 0, sizeof(struct drm_prime_handle));
        dph.handle = dmcd.handle;
        dph.fd = -1;
        ret = drm_ioctl_retry(drm_fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &dph);
        assert(!ret);
        MppBufferInfo info;
        memset(&info, 0, sizeof(info));
        info.type = MPP_BUFFER_TYPE_DRM;
        info.size = dmcd.width * dmcd.height;
        info.fd = dph.fd;
        ret = mpp_buffer_commit(group, &info);
        assert(!ret);
        frame.prime_fd = info.fd;  // dups fd
        if (dph.fd != info.fd) {
            ret = close(dph.fd);
            assert(!ret);
        }

        // allocate DRM FB from DRM buffer
        uint32_t handles[4], pitches[4], offsets[4];
        memset(handles, 0, sizeof(handles));
        memset(pitches, 0, sizeof(pitches));
        memset(offsets, 0, sizeof(offsets));
        handles[0] = frame.handle;
        offsets[0] = 0;
        pitches[0] = hor_stride;
        handles[1] = frame.handle;
        offsets[1] = pitches[0] * ver_stride;
        pitches[1] = pitches[0];
        ret = drmModeAddFB2(drm_fd_, width, height, DRM_FORMAT_NV12, handles, pitches, offsets,
                            &frame.fb_id, 0);
        assert(!ret);
    }
}

void FrameBuffers::release()
{
    for (DrmFrameBuffer &frame : frames_) {
        if (frame.fb_id) {
            drmModeRmFB(drm_fd_, frame.fb_id);
            frame.fb_id = 0;
        }
        if (frame.prime_fd >= 0) {
            close(frame.prime_fd);
            frame.prime_fd = -1;
        }
        if (frame.handle) {
            struct drm_mode_destroy_dumb dmd = {
                .handle = frame.handle,
            };
            ioctl(drm_fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &dmd);
            frame.handle = 0;
        }
    }
}

void FrameBuffers::destroy()
{
    int ret;
    for (DrmFrameBuffer &frame : frames_) {
        ret = drmModeRmFB(drm_fd_, frame.fb_id);
        assert(!ret);
        struct drm_mode_destroy_dumb dmdd;
        memset(&dmdd, 0, sizeof(dmdd));
        dmdd.handle = frame.handle;
        ret = drm_ioctl_retry(drm_fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &dmdd);
        assert(!ret);
    }
}

int FrameBuffers::index_of(int prime_fd) const
{
    int i;
    for (i = 0; i < kCount; i++) {
        if (frames_[i].prime_fd == prime_fd) break;
    }
    return i;
}
