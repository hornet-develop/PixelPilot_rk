#include "display/drm.hpp"

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "spdlog/spdlog.h"

// Header-name compatibility for older libdrm uapi headers.
#ifndef DRM_CLIENT_CAP_WRITEBACK_CONNECTORS
#define DRM_CLIENT_CAP_WRITEBACK_CONNECTORS 5
#endif
#ifndef DRM_MODE_CONNECTOR_WRITEBACK
#define DRM_MODE_CONNECTOR_WRITEBACK 18
#endif

namespace {

const char *errno_str()
{
    return std::strerror(errno);
}

// Open `node` and enable the client caps pixelpilot needs. 0 and the fd in `out`, or -errno.
int open_device(const char *node, int &out)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        int ret = -errno;
        spdlog::error("[ DRM ] cannot open '{}': {}", node, errno_str());
        return ret;
    }

    int ret = drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    if (ret) {
        spdlog::error("[ DRM ] failed to set universal planes cap, {}", ret);
        close(fd);
        return ret;
    }

    ret = drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1);
    if (ret) {
        spdlog::error("[ DRM ] failed to set atomic cap, {}", ret);
        close(fd);
        return ret;
    }

    // Opt in to writeback connectors: they are hidden from enumeration otherwise. Non-fatal:
    // if the kernel lacks writeback support, OSD-in-DVR simply records clean video (no OSD).
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1) != 0) {
        spdlog::info("[ DRM ] writeback-connectors cap unavailable (DVR writeback capture disabled)");
    }

    uint64_t cap = 0;
    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &cap) < 0 || !cap) {
        spdlog::error("[ DRM ] drm device '{}' does not support dumb buffers", node);
        close(fd);
        return -EOPNOTSUPP;
    }

    if (drmGetCap(fd, DRM_CAP_CRTC_IN_VBLANK_EVENT, &cap) < 0 || !cap) {
        spdlog::error("[ DRM ] drm device '{}' does not support atomic KMS", node);
        close(fd);
        return -EOPNOTSUPP;
    }

    out = fd;
    return 0;
}

const char *object_type_str(uint32_t type)
{
    switch (type) {
    case DRM_MODE_OBJECT_CONNECTOR: return "connector";
    case DRM_MODE_OBJECT_PLANE:     return "plane";
    case DRM_MODE_OBJECT_CRTC:      return "CRTC";
    default:                        return "unknown type";
    }
}

// Best mode up to 1080p: exactly `desired_refresh` Hz, or any multiple of 60 Hz when 0.
// Largest area wins, then the highest refresh. -1 if none matches.
int select_best_mode(const drmModeConnector *conn, uint32_t desired_refresh)
{
    constexpr uint32_t kMaxWidth = 1920;
    constexpr uint32_t kMaxHeight = 1080;

    int best_index = -1;
    uint32_t best_width = 0;
    uint32_t best_height = 0;
    uint32_t best_refresh = 0;

    for (int i = 0; i < conn->count_modes; i++) {
        const drmModeModeInfo &mode = conn->modes[i];
        const uint32_t refresh = mode.vrefresh;

        if (mode.hdisplay > kMaxWidth || mode.vdisplay > kMaxHeight) {
            continue;
        }
        if (desired_refresh == 0 && refresh % 60 != 0) {
            continue;
        }
        if (desired_refresh != 0 && refresh != desired_refresh) {
            continue;
        }

        const uint32_t pixels = mode.hdisplay * mode.vdisplay;
        const uint32_t best_pixels = best_width * best_height;
        if (pixels > best_pixels || (pixels == best_pixels && refresh > best_refresh)) {
            best_index = i;
            best_width = mode.hdisplay;
            best_height = mode.vdisplay;
            best_refresh = refresh;
        }
    }
    return best_index;
}

void destroy_dumb(int fd, uint32_t handle)
{
    drm_mode_destroy_dumb dreq{};
    dreq.handle = handle;
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
}

}  // namespace

// ---- DrmObject -------------------------------------------------------------------------------

bool DrmObject::load(int fd, uint32_t type)
{
    props_.reset(drmModeObjectGetProperties(fd, id_, type));
    if (!props_) {
        spdlog::error("[ DRM ] cannot get {} {} properties: {}",
                      object_type_str(type), id_, errno_str());
        return false;
    }

    props_info_.clear();
    props_info_.reserve(props_->count_props);
    for (uint32_t i = 0; i < props_->count_props; i++) {
        props_info_.emplace_back(drmModeGetProperty(fd, props_->props[i]));
    }
    return true;
}

void DrmObject::reset()
{
    props_info_.clear();
    props_.reset();
}

int DrmObject::set(drmModeAtomicReq *req, std::string_view name, uint64_t value) const
{
    uint32_t prop_id = 0;
    for (const DrmPropertyPtr &prop : props_info_) {
        if (name == prop->name) {
            prop_id = prop->prop_id;
            break;
        }
    }

    if (prop_id == 0) {
        spdlog::error("[ DRM ] no object property: {}", name);
        return -EINVAL;
    }
    return drmModeAtomicAddProperty(req, id_, prop_id, value);
}

int64_t DrmObject::value(std::string_view name) const
{
    for (size_t i = 0; i < props_info_.size(); i++) {
        if (name == props_info_[i]->name) {
            return static_cast<int64_t>(props_->prop_values[i]);
        }
    }
    return -1;
}

// ---- DrmBuffer -------------------------------------------------------------------------------

DrmBuffer::DrmBuffer(DrmBuffer &&other) noexcept
    : drm_fd_(std::exchange(other.drm_fd_, -1)),
      width_(std::exchange(other.width_, 0)),
      height_(std::exchange(other.height_, 0)),
      stride_(std::exchange(other.stride_, 0)),
      size_(std::exchange(other.size_, 0)),
      handle_(std::exchange(other.handle_, 0)),
      fb_(std::exchange(other.fb_, 0)),
      prime_fd_(std::exchange(other.prime_fd_, -1)),
      map_(std::exchange(other.map_, nullptr))
{
}

DrmBuffer &DrmBuffer::operator=(DrmBuffer &&other) noexcept
{
    if (this != &other) {
        release();
        drm_fd_   = std::exchange(other.drm_fd_, -1);
        width_    = std::exchange(other.width_, 0);
        height_   = std::exchange(other.height_, 0);
        stride_   = std::exchange(other.stride_, 0);
        size_     = std::exchange(other.size_, 0);
        handle_   = std::exchange(other.handle_, 0);
        fb_       = std::exchange(other.fb_, 0);
        prime_fd_ = std::exchange(other.prime_fd_, -1);
        map_      = std::exchange(other.map_, nullptr);
    }
    return *this;
}

void DrmBuffer::release()
{
    if (prime_fd_ >= 0) {
        close(prime_fd_);
        prime_fd_ = -1;
    }
    if (map_) {
        munmap(map_, size_);
        map_ = nullptr;
    }
    if (fb_) {
        drmModeRmFB(drm_fd_, fb_);
        fb_ = 0;
    }
    if (handle_) {
        destroy_dumb(drm_fd_, handle_);
        handle_ = 0;
    }
}

std::optional<DrmBuffer> DrmBuffer::create_argb8888(int fd, uint32_t width, uint32_t height)
{
    // On any failure `buf` frees what was created so far.
    DrmBuffer buf(fd, width, height);

    drm_mode_create_dumb creq{};
    creq.width = width;
    creq.height = height;
    creq.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        spdlog::error("[ DRM ] cannot create buffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }
    buf.stride_ = creq.pitch;
    buf.size_ = creq.size;
    buf.handle_ = creq.handle;

    uint32_t handles[4] = {buf.handle_}, pitches[4] = {buf.stride_}, offsets[4] = {0};
    if (drmModeAddFB2(fd, width, height, DRM_FORMAT_ARGB8888, handles, pitches, offsets,
                      &buf.fb_, 0)) {
        spdlog::error("[ DRM ] cannot create framebuffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }

    drm_mode_map_dumb mreq{};
    mreq.handle = buf.handle_;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq)) {
        spdlog::error("[ DRM ] cannot map buffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }

    void *map = mmap(nullptr, buf.size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
    if (map == MAP_FAILED) {
        spdlog::error("[ DRM ] cannot mmap buffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }
    buf.map_ = static_cast<uint8_t *>(map);

    if (drmPrimeHandleToFD(fd, buf.handle_, DRM_CLOEXEC | DRM_RDWR, &buf.prime_fd_)) {
        spdlog::error("[ DRM ] cannot export prime fd ({}): {}", errno, errno_str());
        buf.prime_fd_ = -1;
        return std::nullopt;
    }

    std::memset(buf.map_, 0, buf.size_);
    return std::optional<DrmBuffer>(std::move(buf));
}

std::optional<DrmBuffer> DrmBuffer::create_nv12_writeback(int fd, uint32_t width, uint32_t height)
{
    DrmBuffer buf(fd, width, height);

    // Pad the vertical stride to 16 so the MPP encoder (which aligns ver_stride) reads the CbCr
    // plane / trailing rows from the same offset the buffer is laid out at. The FB is added at the
    // true display height; the VOP writes only those rows.
    const uint32_t ver = drm_writeback_ver_stride(height);

    drm_mode_create_dumb creq{};
    creq.width = width;
    creq.height = ver * 3 / 2;
    creq.bpp = 8;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        spdlog::error("[ DRM ] cannot create NV12 wb buffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }
    buf.stride_ = creq.pitch;
    buf.size_ = creq.size;
    buf.handle_ = creq.handle;

    uint32_t handles[4] = {buf.handle_, buf.handle_};
    uint32_t pitches[4] = {buf.stride_, buf.stride_};
    uint32_t offsets[4] = {0, buf.stride_ * ver};
    if (drmModeAddFB2(fd, width, height, DRM_FORMAT_NV12, handles, pitches, offsets,
                      &buf.fb_, 0)) {
        spdlog::error("[ DRM ] cannot create wb framebuffer ({}): {}", errno, errno_str());
        return std::nullopt;
    }

    if (drmPrimeHandleToFD(fd, buf.handle_, DRM_CLOEXEC | DRM_RDWR, &buf.prime_fd_)) {
        spdlog::error("[ DRM ] cannot export wb prime fd ({}): {}", errno, errno_str());
        buf.prime_fd_ = -1;
        return std::nullopt;
    }
    return std::optional<DrmBuffer>(std::move(buf));
}

// ---- Mode list -------------------------------------------------------------------------------

void drm_print_modes(const char *node)
{
    int fd = -1;
    int ret = open_device(node, fd);
    if (ret < 0) {
        spdlog::warn("[ DRM ] cannot open DRM device ({})", ret);
        return;
    }

    DrmResourcesPtr res(drmModeGetResources(fd));
    if (!res) {
        spdlog::error("[ DRM ] cannot retrieve DRM resources ({}): {}", errno, errno_str());
        close(fd);
        return;
    }

    unsigned int prev_h = 0, prev_v = 0, prev_refresh = 0;
    bool at_least_one = false;
    for (int i = 0; i < res->count_connectors; ++i) {
        DrmConnectorPtr conn(drmModeGetConnector(fd, res->connectors[i]));
        if (!conn) {
            spdlog::error("[ DRM ] cannot retrieve DRM connector {}:{} ({}): {}",
                          i, res->connectors[i], errno, errno_str());
            continue;
        }
        for (int m = 0; m < conn->count_modes; m++) {
            const drmModeModeInfo &info = conn->modes[m];
            // Assuming modes list is sorted
            if (info.hdisplay == prev_h && info.vdisplay == prev_v && info.vrefresh == prev_refresh) {
                continue;
            }
            // The mode list is the command's output, so it goes to stdout, not the log.
            std::printf("%dx%d@%d\n", info.hdisplay, info.vdisplay, info.vrefresh);
            prev_h = info.hdisplay;
            prev_v = info.vdisplay;
            prev_refresh = info.vrefresh;
            at_least_one = true;
        }
    }
    if (!at_least_one) {
        spdlog::error("[ DRM ] No displays found");
    }
    res.reset();
    close(fd);
}

// ---- Drm: setup ------------------------------------------------------------------------

std::unique_ptr<Drm> Drm::create(const char *node, const DrmModeRequest &request)
{
    int fd = -1;
    int ret = open_device(node, fd);
    if (ret < 0) {
        spdlog::warn("[ DRM ] cannot open DRM device ({})", ret);
        return nullptr;
    }

    DrmResourcesPtr res(drmModeGetResources(fd));
    if (!res) {
        spdlog::error("[ DRM ] cannot retrieve DRM resources ({}): {}", errno, errno_str());
        close(fd);
        return nullptr;
    }

    for (int i = 0; i < res->count_connectors; ++i) {
        DrmConnectorPtr conn(drmModeGetConnector(fd, res->connectors[i]));
        if (!conn) {
            spdlog::error("[ DRM ] cannot retrieve DRM connector {}:{} ({}): {}",
                          i, res->connectors[i], errno, errno_str());
            continue;
        }
        if (conn->connector_type == DRM_MODE_CONNECTOR_WRITEBACK) {
            continue;
        }

        std::unique_ptr<Drm> out(new Drm(fd));
        if (out->init(res.get(), conn.get(), request)) {
            return out;
        }
        // The fd is shared with the next candidate: free what this attempt created, keep the fd.
        // The buffers free themselves (they hold their own fd copy); only the blob needs fd_.
        if (out->mode_blob_id_) {
            drmModeDestroyPropertyBlob(fd, out->mode_blob_id_);
            out->mode_blob_id_ = 0;
        }
        out->fd_ = -1;
    }
    spdlog::error("[ DRM ] couldn't create any outputs");
    res.reset();
    close(fd);
    return nullptr;
}

Drm::~Drm()
{
    // Release everything created from the fd before closing it.
    wb_bufs_.clear();
    for (DrmBuffer &buf : osd_bufs_) {
        buf.release();
    }
    video_request_.reset();
    osd_request_.reset();
    connector_.reset();
    crtc_.reset();
    video_plane_.reset();
    osd_plane_.reset();
    wb_connector_.reset();
    saved_crtc_.reset();
    if (fd_ >= 0) {
        if (mode_blob_id_) {
            drmModeDestroyPropertyBlob(fd_, mode_blob_id_);
        }
        close(fd_);
    }
}

bool Drm::init(drmModeRes *res, drmModeConnector *conn, const DrmModeRequest &request)
{
    connector_.set_id(conn->connector_id);

    if (conn->connection != DRM_MODE_CONNECTED) {
        spdlog::warn("[ DRM ] ignoring unused connector {}", conn->connector_id);
        return false;
    }
    if (conn->count_modes == 0) {
        spdlog::error("[ DRM ] no valid mode for connector {}", conn->connector_id);
        return false;
    }

    int fc = 0;
    int preferred_fc = -1;
    if (request.width > 0 && request.height > 0 && request.vrefresh > 0) {
        fc = -1;
        // The mode list is user-facing output, so it goes to stdout, not the log.
        std::printf("Available modes:\n");
        for (int i = 0; i < conn->count_modes; i++) {
            const drmModeModeInfo &mode = conn->modes[i];
            std::printf("%d : %dx%d@%d\n", i, mode.hdisplay, mode.vdisplay, mode.vrefresh);
            if (mode.hdisplay == request.width && mode.vdisplay == request.height &&
                mode.vrefresh == request.vrefresh) {
                if (fc < 0) {
                    fc = i;
                }
                if (fc >= 0 && (mode.flags & DRM_MODE_FLAG_INTERLACE) == 0) {  // prefer progressive modes
                    fc = i;
                }
            } else if (mode.type & DRM_MODE_TYPE_PREFERRED) {
                preferred_fc = i;
            }
        }
        if (fc < 0 && preferred_fc < 0) {
            spdlog::error("[ DRM ] couldn't find a matching mode for {}x{}@{}",
                          request.width, request.height, request.vrefresh);
            return false;
        }
        if (fc < 0) {
            const drmModeModeInfo &mode = conn->modes[preferred_fc];
            spdlog::warn("[ DRM ] couldn't find a matching mode, using preferred mode {}x{}@{}",
                         mode.hdisplay, mode.vdisplay, mode.vrefresh);
            fc = preferred_fc;
        }
        spdlog::info("[ DRM ] Using screen mode {}x{}@{}",
                     conn->modes[fc].hdisplay, conn->modes[fc].vdisplay, conn->modes[fc].vrefresh);
    } else if (request.target_frame_rate > 0) {
        int idx = select_best_mode(conn, request.target_frame_rate);
        if (idx >= 0) {
            spdlog::info("[ DRM ] Desired target refresh rate {} Hz. Selected mode index {} : {}x{}@{}",
                         request.target_frame_rate, idx, conn->modes[idx].hdisplay,
                         conn->modes[idx].vdisplay, conn->modes[idx].vrefresh);
            fc = idx;
        }
    } else if (request.width == 0 && request.height == 0 && request.vrefresh == 0) {
        int idx = select_best_mode(conn, 0);
        if (idx >= 0) {
            spdlog::info("[ DRM ] Selected mode index {} : {}x{}@{}",
                         idx, conn->modes[idx].hdisplay, conn->modes[idx].vdisplay,
                         conn->modes[idx].vrefresh);
            fc = idx;
        }
    }

    mode_ = conn->modes[fc];
    if (drmModeCreatePropertyBlob(fd_, &mode_, sizeof(mode_), &mode_blob_id_) != 0) {
        spdlog::error("[ DRM ] couldn't create a blob property");
        return false;
    }

    if (find_crtc(res, conn)) {
        spdlog::error("[ DRM ] no valid crtc for connector {}", conn->connector_id);
        return false;
    }

    if (find_plane(DRM_FORMAT_NV12, video_plane_)) {
        spdlog::error("[ DRM ] no valid video plane with format NV12 for crtc {}", crtc_.id());
        return false;
    }
    spdlog::info("[ DRM ] Using plane {} (NV12) for Video", video_plane_.id());

    if (find_plane(DRM_FORMAT_ARGB8888, osd_plane_)) {
        spdlog::error("[ DRM ] no valid osd plane with format ARGB8888 for crtc {}", crtc_.id());
        return false;
    }
    spdlog::info("[ DRM ] Using plane {} (ARGB8888) for OSD", osd_plane_.id());

    if (setup_objects()) {
        spdlog::error("[ DRM ] cannot get plane properties");
        return false;
    }

    if (setup_framebuffers()) {
        spdlog::error("[ DRM ] cannot create framebuffers for connector {}", conn->connector_id);
        return false;
    }

    video_request_.reset(drmModeAtomicAlloc());
    assert(video_request_);
    osd_request_.reset(drmModeAtomicAlloc());
    assert(osd_request_);
    return true;
}

int Drm::find_crtc(drmModeRes *res, drmModeConnector *conn)
{
    DrmEncoderPtr enc;
    if (conn->encoder_id) {
        enc.reset(drmModeGetEncoder(fd_, conn->encoder_id));
    }

    if (enc && enc->crtc_id > 0) {
        const uint32_t crtc = enc->crtc_id;
        crtc_.set_id(crtc);
        saved_crtc_.reset(drmModeGetCrtc(fd_, crtc));
        for (int i = 0; i < res->count_crtcs; ++i) {
            if (res->crtcs[i] == crtc) {
                crtc_index_ = i;
                break;
            }
        }
        return 0;
    }

    for (int i = 0; i < conn->count_encoders; ++i) {
        enc.reset(drmModeGetEncoder(fd_, conn->encoders[i]));
        if (!enc) {
            spdlog::error("[ DRM ] cannot retrieve encoder {}:{} ({}): {}",
                          i, conn->encoders[i], errno, errno_str());
            continue;
        }

        for (int j = 0; j < res->count_crtcs; ++j) {
            if (!(enc->possible_crtcs & (1 << j))) {
                continue;
            }
            const uint32_t crtc = res->crtcs[j];
            if (crtc > 0) {
                saved_crtc_.reset(drmModeGetCrtc(fd_, crtc));
                spdlog::info("[ DRM ] crtc {} found for encoder {}, will need full modeset",
                             crtc, conn->encoders[i]);
                crtc_.set_id(crtc);
                crtc_index_ = j;
                return 0;
            }
        }
    }

    spdlog::error("[ DRM ] cannot find suitable crtc for connector {}", conn->connector_id);
    return -ENOENT;
}

int Drm::find_plane(uint32_t plane_format, DrmObject &plane_out) const
{
    DrmPlaneResourcesPtr plane_res(drmModeGetPlaneResources(fd_));
    if (!plane_res) {
        spdlog::error("[ DRM ] drmModeGetPlaneResources failed: {}", errno_str());
        return -ENOENT;
    }

    for (uint32_t i = 0; i < plane_res->count_planes; i++) {
        const uint32_t plane_id = plane_res->planes[i];

        DrmPlanePtr plane(drmModeGetPlane(fd_, plane_id));
        if (!plane) {
            spdlog::error("[ DRM ] drmModeGetPlane({}) failed: {}", plane_id, errno_str());
            continue;
        }
        if (!(plane->possible_crtcs & (1 << crtc_index_))) {
            continue;
        }
        for (uint32_t j = 0; j < plane->count_formats; j++) {
            if (plane->formats[j] == plane_format) {
                plane_out.set_id(plane_id);
                return 0;
            }
        }
    }
    return -EINVAL;
}

int Drm::setup_objects()
{
    if (!connector_.load(fd_, DRM_MODE_OBJECT_CONNECTOR) ||
        !crtc_.load(fd_, DRM_MODE_OBJECT_CRTC) ||
        !video_plane_.load(fd_, DRM_MODE_OBJECT_PLANE) ||
        !osd_plane_.load(fd_, DRM_MODE_OBJECT_PLANE)) {
        return -ENOMEM;
    }
    return 0;
}

int Drm::setup_framebuffers()
{
    for (DrmBuffer &buf : osd_bufs_) {
        std::optional<DrmBuffer> created =
            DrmBuffer::create_argb8888(fd_, mode_.hdisplay, mode_.vdisplay);
        if (!created) {
            return -ENOMEM;
        }
        buf = std::move(*created);
    }
    video_crtc_width_ = mode_.hdisplay;
    video_crtc_height_ = mode_.vdisplay;
    return 0;
}

// ---- Drm: commits ----------------------------------------------------------------------

int Drm::perform_video_modeset(uint32_t fb_id, uint32_t width, uint32_t height, int zpos,
                               bool stretch)
{
    return perform_modeset(video_request_.get(), video_plane_, fb_id, width, height, zpos,
                           stretch);
}

int Drm::perform_osd_modeset(int index, int zpos)
{
    const DrmBuffer &buf = osd_bufs_[index];
    return perform_modeset(osd_request_.get(), osd_plane_, buf.fb(), buf.width(), buf.height(),
                           zpos, false);
}

int Drm::set_video_fb(uint32_t fb_id)
{
    return video_plane_.set(video_request_.get(), "FB_ID", fb_id);
}

int Drm::set_osd_fb(int index)
{
    return osd_plane_.set(video_request_.get(), "FB_ID", osd_bufs_[index].fb());
}

int Drm::arm_writeback(uint32_t wb_fb, int32_t *out_fence_ptr)
{
    return add_writeback_job(video_request_.get(), wb_fb, out_fence_ptr);
}

int Drm::commit_video_request(uint32_t flags)
{
    return drmModeAtomicCommit(fd_, video_request_.get(), flags, nullptr);
}

int Drm::perform_modeset(drmModeAtomicReq *req, const DrmObject &plane, uint32_t fb_id,
                               uint32_t width, uint32_t height, int zpos, bool stretch)
{
    int ret = prepare_commit(req, plane, fb_id, width, height, zpos, stretch);
    if (ret < 0) {
        spdlog::error("[ DRM ] prepare atomic commit failed for plane {}: {}",
                      plane.id(), errno_str());
        return ret;
    }

    // perform test-only atomic commit
    ret = drmModeAtomicCommit(fd_, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET,
                              nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] test-only atomic commit failed for plane {}: {}",
                      plane.id(), errno_str());
        return ret;
    }

    // initial modeset on all outputs
    ret = drmModeAtomicCommit(fd_, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] modeset atomic commit failed for plane {}: {}",
                      plane.id(), errno_str());
    }
    return ret;
}

int Drm::prepare_commit(drmModeAtomicReq *req, const DrmObject &plane, uint32_t fb_id,
                              uint32_t width, uint32_t height, int zpos, bool stretch)
{
    if (connector_.set(req, "CRTC_ID", crtc_.id()) < 0) {
        return -1;
    }
    if (wb_enabled_ && wb_connector_.set(req, "CRTC_ID", crtc_.id()) < 0) {
        return -1;
    }
    if (crtc_.set(req, "MODE_ID", mode_blob_id_) < 0 ||
        crtc_.set(req, "ACTIVE", 1) < 0 ||
        plane.set(req, "FB_ID", fb_id) < 0 ||
        plane.set(req, "CRTC_ID", crtc_.id()) < 0 ||
        plane.set(req, "SRC_X", 0) < 0 ||
        plane.set(req, "SRC_Y", 0) < 0 ||
        plane.set(req, "SRC_W", width << 16) < 0 ||
        plane.set(req, "SRC_H", height << 16) < 0) {
        return -1;
    }

    int crtcx = 0;
    int crtcy = 0;
    uint32_t crtcw = video_crtc_width_;
    uint32_t crtch = video_crtc_height_;

    if (!stretch) {
        const float video_ratio = static_cast<float>(width) / height;
        if (crtcw / video_ratio > crtch) {
            crtcw = crtch * video_ratio;
        } else {
            crtch = crtcw / video_ratio;
        }
        crtcx = (video_crtc_width_ - crtcw) / 2;
        crtcy = (video_crtc_height_ - crtch) / 2;
    }

    if (plane.set(req, "CRTC_X", crtcx) < 0 ||
        plane.set(req, "CRTC_Y", crtcy) < 0 ||
        plane.set(req, "CRTC_W", crtcw) < 0 ||
        plane.set(req, "CRTC_H", crtch) < 0 ||
        plane.set(req, "zpos", zpos) < 0) {
        return -1;
    }
    return 0;
}

// ---- Drm: writeback --------------------------------------------------------------------

int Drm::find_writeback()
{
    wb_available_ = false;
    wb_enabled_ = false;
    wb_connector_.reset();

    DrmResourcesPtr res(drmModeGetResources(fd_));
    if (!res) {
        spdlog::error("[ DRM ] find_writeback: cannot get resources: {}", errno_str());
        return -ENOENT;
    }

    for (int i = 0; i < res->count_connectors && !wb_available_; i++) {
        DrmConnectorPtr conn(drmModeGetConnector(fd_, res->connectors[i]));
        if (!conn || conn->connector_type != DRM_MODE_CONNECTOR_WRITEBACK) {
            continue;
        }

        // The writeback connector's encoder must be able to drive our CRTC.
        bool crtc_ok = false;
        for (int e = 0; e < conn->count_encoders && !crtc_ok; e++) {
            DrmEncoderPtr enc(drmModeGetEncoder(fd_, conn->encoders[e]));
            if (enc && (enc->possible_crtcs & (1 << crtc_index_))) {
                crtc_ok = true;
            }
        }
        if (!crtc_ok) {
            continue;
        }

        wb_connector_.set_id(conn->connector_id);
        if (!wb_connector_.load(fd_, DRM_MODE_OBJECT_CONNECTOR)) {
            continue;
        }

        const int64_t fb_prop    = wb_connector_.value("WRITEBACK_FB_ID");
        const int64_t fence_prop = wb_connector_.value("WRITEBACK_OUT_FENCE_PTR");
        const int64_t fmts_blob  = wb_connector_.value("WRITEBACK_PIXEL_FORMATS");
        if (fb_prop < 0 || fence_prop < 0) {
            wb_connector_.reset();
            continue;
        }

        bool has_nv12 = false;
        if (fmts_blob > 0) {
            DrmPropertyBlobPtr blob(drmModeGetPropertyBlob(fd_, static_cast<uint32_t>(fmts_blob)));
            if (blob && blob->data) {
                const auto *fmts = static_cast<const uint32_t *>(blob->data);
                const size_t n = blob->length / sizeof(uint32_t);
                for (size_t k = 0; k < n; k++) {
                    if (fmts[k] == DRM_FORMAT_NV12) {
                        has_nv12 = true;
                        break;
                    }
                }
            }
        }
        if (!has_nv12) {
            // Do not guess a format the connector did not advertise: the commit would fail later
            // with an opaque EINVAL instead of here, where the cause is obvious.
            spdlog::info("[ DRM ] Writeback: connector {} does not advertise NV12",
                         conn->connector_id);
            wb_connector_.reset();
            continue;
        }
        wb_available_ = true;
        spdlog::info("[ DRM ] Writeback connector {} available for CRTC {}, output format NV12",
                     conn->connector_id, crtc_.id());
    }

    if (!wb_available_) {
        spdlog::info("[ DRM ] No usable DRM writeback connector for CRTC {}", crtc_.id());
    }
    return wb_available_ ? 0 : -ENOENT;
}

bool Drm::add_writeback_buffer()
{
    std::optional<DrmBuffer> buf =
        DrmBuffer::create_nv12_writeback(fd_, mode_.hdisplay, mode_.vdisplay);
    if (!buf) {
        return false;
    }
    wb_bufs_.push_back(std::move(*buf));
    return true;
}

int Drm::add_writeback_job(drmModeAtomicReq *req, uint32_t wb_fb, int32_t *out_fence_ptr)
{
    if (!wb_enabled_) {
        return -1;
    }
    if (wb_connector_.set(req, "WRITEBACK_FB_ID", wb_fb) < 0) {
        return -1;
    }
    if (wb_connector_.set(req, "WRITEBACK_OUT_FENCE_PTR",
                          static_cast<uint64_t>(reinterpret_cast<uintptr_t>(out_fence_ptr))) < 0) {
        return -1;
    }
    return 0;
}

int Drm::attach_writeback(bool stretch)
{
    if (!wb_available_) {
        return -ENODEV;
    }
    if (wb_enabled_) {
        return 0;
    }

    wb_enabled_ = true;

    DrmAtomicReqPtr req(drmModeAtomicAlloc());
    if (!req) {
        wb_enabled_ = false;
        return -ENOMEM;
    }

    const DrmBuffer &buf = osd_bufs_[0];
    const int64_t zpos = osd_plane_.value("zpos");
    int ret = perform_modeset(req.get(), osd_plane_, buf.fb(), buf.width(), buf.height(),
                              static_cast<int>(zpos), stretch);
    req.reset();

    if (ret < 0) {
        spdlog::error("[ DRM ] writeback attach modeset failed ({}): {}", ret, errno_str());
        wb_enabled_ = false;
        return ret;
    }
    spdlog::info("[ DRM ] Writeback connector {} attached to CRTC {} (persistent)",
                 wb_connector_.id(), crtc_.id());
    return 0;
}

void Drm::detach_writeback()
{
    if (!wb_available_) {
        return;
    }

    wb_enabled_ = false;

    DrmAtomicReqPtr req(drmModeAtomicAlloc());
    if (!req) {
        return;
    }
    if (wb_connector_.set(req.get(), "CRTC_ID", 0) > 0) {
        if (drmModeAtomicCommit(fd_, req.get(), DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr) < 0) {
            spdlog::error("[ DRM ] writeback detach commit failed: {}", errno_str());
        }
    }
}

int Drm::check_writeback(uint32_t wb_fb)
{
    int32_t dummy_fence = -1;

    DrmAtomicReqPtr req(drmModeAtomicAlloc());
    if (!req) {
        return -ENOMEM;
    }
    if (osd_plane_.set(req.get(), "FB_ID", osd_bufs_[0].fb()) < 0) {
        return -EINVAL;
    }
    int ret = drmModeAtomicCommit(fd_, req.get(), DRM_MODE_ATOMIC_TEST_ONLY, nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] writeback idle-commit check failed ({}): {} - this kernel appears "
                      "to require a writeback job on every commit", ret, errno_str());
        return ret;
    }

    req.reset(drmModeAtomicAlloc());
    if (!req) {
        return -ENOMEM;
    }
    if (osd_plane_.set(req.get(), "FB_ID", osd_bufs_[0].fb()) < 0 ||
        add_writeback_job(req.get(), wb_fb, &dummy_fence) < 0) {
        return -EINVAL;
    }
    ret = drmModeAtomicCommit(fd_, req.get(), DRM_MODE_ATOMIC_TEST_ONLY, nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] writeback capture-commit check failed ({}): {}", ret, errno_str());
        return ret;
    }
    return 0;
}

// ---- Drm: shutdown ---------------------------------------------------------------------

void Drm::restore_planes_zpos()
{
    const DrmBuffer &buf = osd_bufs_[0];

    // Start from empty requests. These objects are the ones the display/OSD threads were filling
    // per frame, and they still carry every property from the last frame those threads built - for
    // video_request that can include WRITEBACK_FB_ID naming a writeback buffer that has since been
    // removed by WritebackCapture::cleanup(), which makes the commit below fail with EINVAL.
    osd_request_.reset(drmModeAtomicAlloc());
    video_request_.reset(drmModeAtomicAlloc());
    if (!osd_request_ || !video_request_) {
        spdlog::error("[ DRM ] restore_planes_zpos: cannot allocate atomic requests");
        return;
    }

    // TODO(geehe) Find a more elegant way to do this.
    int64_t zpos = osd_plane_.value("zpos");
    int ret = prepare_commit(osd_request_.get(), osd_plane_, buf.fb(), buf.width(), buf.height(),
                             zpos, false);
    if (ret < 0) {
        spdlog::error("[ DRM ] prepare atomic commit failed for plane {}, {}",
                      osd_plane_.id(), errno_str());
        return;
    }
    ret = drmModeAtomicCommit(fd_, osd_request_.get(), DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] modeset atomic commit failed for plane {}, {}",
                      osd_plane_.id(), errno_str());
    }

    zpos = video_plane_.value("zpos");
    ret = prepare_commit(video_request_.get(), video_plane_, buf.fb(), buf.width(), buf.height(),
                         zpos, false);
    if (ret < 0) {
        spdlog::error("[ DRM ] prepare atomic commit failed for plane {}, {}",
                      video_plane_.id(), errno_str());
        return;
    }
    ret = drmModeAtomicCommit(fd_, video_request_.get(), DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    if (ret < 0) {
        spdlog::error("[ DRM ] modeset atomic commit failed for plane {}, {}",
                      video_plane_.id(), errno_str());
    }
}

void Drm::restore_saved_crtc()
{
    uint32_t connector_id = connector_.id();
    drmModeSetCrtc(fd_,
                   saved_crtc_->crtc_id,
                   saved_crtc_->buffer_id,
                   saved_crtc_->x,
                   saved_crtc_->y,
                   &connector_id,
                   1,
                   &saved_crtc_->mode);
    saved_crtc_.reset();
}
