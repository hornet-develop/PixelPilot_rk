// Linux DRM/KMS access for pixelpilot: the output (connector + CRTC + mode) and the two planes it
// draws to (NV12 video, ARGB8888 OSD), plus the optional writeback connector used to capture the
// composited output for the DVR.
//
// Drm owns every kernel-side DRM resource: the device fd, the property caches, the mode blob,
// the saved CRTC, the atomic requests and all dumb buffers (OSD and writeback). Destroying it
// releases them all, the fd last.

#ifndef DRM_HPP
#define DRM_HPP

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

// ---- RAII handles for libdrm objects --------------------------------------------------------

template <auto FreeFn>
struct DrmDeleter {
    template <typename T>
    void operator()(T *ptr) const { FreeFn(ptr); }
};

using DrmResourcesPtr        = std::unique_ptr<drmModeRes, DrmDeleter<drmModeFreeResources>>;
using DrmConnectorPtr        = std::unique_ptr<drmModeConnector, DrmDeleter<drmModeFreeConnector>>;
using DrmEncoderPtr          = std::unique_ptr<drmModeEncoder, DrmDeleter<drmModeFreeEncoder>>;
using DrmCrtcPtr             = std::unique_ptr<drmModeCrtc, DrmDeleter<drmModeFreeCrtc>>;
using DrmPlanePtr            = std::unique_ptr<drmModePlane, DrmDeleter<drmModeFreePlane>>;
using DrmPlaneResourcesPtr   = std::unique_ptr<drmModePlaneRes, DrmDeleter<drmModeFreePlaneResources>>;
using DrmPropertyPtr         = std::unique_ptr<drmModePropertyRes, DrmDeleter<drmModeFreeProperty>>;
using DrmObjectPropertiesPtr = std::unique_ptr<drmModeObjectProperties,
                                               DrmDeleter<drmModeFreeObjectProperties>>;
using DrmPropertyBlobPtr     = std::unique_ptr<drmModePropertyBlobRes,
                                               DrmDeleter<drmModeFreePropertyBlob>>;
using DrmAtomicReqPtr        = std::unique_ptr<drmModeAtomicReq, DrmDeleter<drmModeAtomicFree>>;

// ---- KMS object with its property list ------------------------------------------------------

class DrmObject {
public:
    // Read and cache the properties of object `id_`. False (and logged) on failure.
    bool load(int fd, uint32_t type);
    bool loaded() const { return props_ != nullptr; }
    void reset();

    uint32_t id() const { return id_; }
    void set_id(uint32_t id) { id_ = id; }

    // Add `name` = `value` to an atomic request. Returns drmModeAtomicAddProperty()'s result
    // (> 0 on success) or -EINVAL if the object has no such property.
    int set(drmModeAtomicReq *req, std::string_view name, uint64_t value) const;

    // Value of `name` as read at load() time, or -1 if the object has no such property.
    int64_t value(std::string_view name) const;

private:
    uint32_t id_ = 0;
    DrmObjectPropertiesPtr props_;
    std::vector<DrmPropertyPtr> props_info_;
};

// ---- Dumb buffer + framebuffer --------------------------------------------------------------

// Vertical stride of a writeback NV12 buffer: the display height padded to 16, so the MPP encoder
// (which aligns ver_stride) reads the CbCr plane from the offset the buffer is laid out at.
constexpr uint32_t drm_writeback_ver_stride(uint32_t height) { return (height + 15) & ~15u; }

// A dumb buffer with a framebuffer and an exported prime fd. Move-only; frees everything on
// destruction. The DRM fd is not owned and must outlive the buffer.
class DrmBuffer {
public:
    // ARGB8888, mapped into memory and cleared (OSD).
    static std::optional<DrmBuffer> create_argb8888(int fd, uint32_t width, uint32_t height);
    // NV12 with drm_writeback_ver_stride() rows, not mapped (writeback target).
    static std::optional<DrmBuffer> create_nv12_writeback(int fd, uint32_t width, uint32_t height);

    DrmBuffer() = default;
    ~DrmBuffer() { release(); }
    DrmBuffer(DrmBuffer &&other) noexcept;
    DrmBuffer &operator=(DrmBuffer &&other) noexcept;
    DrmBuffer(const DrmBuffer &) = delete;
    DrmBuffer &operator=(const DrmBuffer &) = delete;

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t stride() const { return stride_; }
    uint32_t size() const { return size_; }
    uint32_t fb() const { return fb_; }
    int prime_fd() const { return prime_fd_; }
    uint8_t *map() const { return map_; }

    void release();

private:
    DrmBuffer(int drm_fd, uint32_t width, uint32_t height)
        : drm_fd_(drm_fd), width_(width), height_(height) {}

    int drm_fd_ = -1;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t stride_ = 0;
    uint32_t size_ = 0;
    uint32_t handle_ = 0;
    uint32_t fb_ = 0;
    int prime_fd_ = -1;
    uint8_t *map_ = nullptr;
};

// ---- Output ----------------------------------------------------------------------------------

// Screen mode selection. All zero: best mode up to 1080p at a multiple of 60 Hz.
struct DrmModeRequest {
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t vrefresh = 0;
    uint32_t target_frame_rate = 0;  // best mode with exactly this refresh rate
};

// Print every distinct mode of every connector of `node` (--screen-mode-list).
void drm_print_modes(const char *node);

class Drm {
public:
    static constexpr int kOsdBufCount = 2;

    // Open `node`, take the first connected connector that yields a working output, and set it up.
    // nullptr (and logged) on failure.
    static std::unique_ptr<Drm> create(const char *node, const DrmModeRequest &request);

    ~Drm();
    Drm(const Drm &) = delete;
    Drm &operator=(const Drm &) = delete;

    int fd() const { return fd_; }
    const drmModeModeInfo &mode() const { return mode_; }
    uint32_t crtc_id() const { return crtc_.id(); }
    const DrmBuffer &osd_buffer(int index) const { return osd_bufs_[index]; }

    // ---- Modesets ----
    // Show `fb_id` (width x height) on the video plane, letterboxed unless `stretch`.
    // Negative on failure.
    int perform_video_modeset(uint32_t fb_id, uint32_t width, uint32_t height, int zpos,
                              bool stretch);
    // Show OSD buffer `index` on the OSD plane at `zpos` (full screen). Negative on failure.
    int perform_osd_modeset(int index, int zpos);

    // ---- Per-frame commit (built in the video request) ----
    // Replace the video request with an empty one (start of every display commit).
    void reset_video_request() { video_request_.reset(drmModeAtomicAlloc()); }
    // Add the FB_ID of the video / OSD plane. Same return as DrmObject::set (> 0 on success).
    int set_video_fb(uint32_t fb_id);
    int set_osd_fb(int index);
    // Queue a writeback job (FB + out fence). Negative if writeback is not attached.
    int arm_writeback(uint32_t wb_fb, int32_t *out_fence_ptr);
    // Commit with `flags`. Returns drmModeAtomicCommit()'s result.
    int commit_video_request(uint32_t flags);

    // ---- Writeback (DVR capture of the composited output) ----
    // Find a writeback connector for this CRTC that can write NV12. 0 or -ENOENT.
    int find_writeback();
    // Route the writeback connector to the CRTC once, persistently (one modeset).
    int attach_writeback(bool stretch);
    void detach_writeback();
    // TEST_ONLY commits of an idle frame and a captured frame with the connector attached.
    int check_writeback(uint32_t wb_fb);

    // Allocate one more NV12 writeback buffer at the mode size. False (and logged) on failure.
    bool add_writeback_buffer();
    void destroy_writeback_buffers() { wb_bufs_.clear(); }
    const DrmBuffer &writeback_buffer(int index) const { return wb_bufs_[index]; }

    // ---- Shutdown ----
    // Commit both planes again with their initial zpos.
    void restore_planes_zpos();
    // Put back the CRTC configuration found at startup.
    void restore_saved_crtc();

private:
    explicit Drm(int fd) : fd_(fd) {}

    bool init(drmModeRes *res, drmModeConnector *conn, const DrmModeRequest &request);
    int find_crtc(drmModeRes *res, drmModeConnector *conn);
    int find_plane(uint32_t plane_format, DrmObject &plane_out) const;
    int setup_objects();
    int setup_framebuffers();

    // Fill `req` for showing `fb_id` (width x height) on `plane`, letterboxed unless `stretch`,
    // test it, then commit it with ALLOW_MODESET. Negative on failure.
    int perform_modeset(drmModeAtomicReq *req, const DrmObject &plane, uint32_t fb_id,
                        uint32_t width, uint32_t height, int zpos, bool stretch);
    int prepare_commit(drmModeAtomicReq *req, const DrmObject &plane, uint32_t fb_id,
                       uint32_t width, uint32_t height, int zpos, bool stretch);
    // Queue a writeback job (FB + out fence) into `req`. Negative if writeback is not attached.
    int add_writeback_job(drmModeAtomicReq *req, uint32_t wb_fb, int32_t *out_fence_ptr);

    int fd_ = -1;  // closed in the destructor, after everything below is released

    DrmObject connector_;
    DrmObject crtc_;
    DrmObject video_plane_;
    DrmObject osd_plane_;
    DrmObject wb_connector_;

    DrmCrtcPtr saved_crtc_;
    drmModeModeInfo mode_{};
    uint32_t mode_blob_id_ = 0;
    uint32_t crtc_index_ = 0;
    uint32_t video_crtc_width_ = 0;
    uint32_t video_crtc_height_ = 0;

    std::array<DrmBuffer, kOsdBufCount> osd_bufs_;
    std::vector<DrmBuffer> wb_bufs_;
    DrmAtomicReqPtr video_request_;
    DrmAtomicReqPtr osd_request_;

    bool wb_available_ = false;
    bool wb_enabled_ = false;
};

#endif  // DRM_HPP
