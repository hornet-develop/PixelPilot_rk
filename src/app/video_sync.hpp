#ifndef VIDEO_SYNC_HPP
#define VIDEO_SYNC_HPP

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

struct AppState;

// Work handed to the display thread.
struct DisplayWork {
    int      fb_id = 0;          // decoded frame to show; 0 = OSD-only refresh
    uint64_t decoding_pts = 0;   // feed timestamp of that frame, used for latency
    bool     osd_update = false; // the OSD service painted a new buffer
};

// Hand-off between the producers (frame thread, OSD service) and the display thread.
class VideoSync {
public:
    explicit VideoSync(const AppState &state) : state_(state) {}
    VideoSync(const VideoSync &) = delete;
    VideoSync &operator=(const VideoSync &) = delete;

    // Frame thread: a newly decoded frame is ready to be shown.
    void post_frame(int fb_id, uint64_t decoding_pts);
    // OSD service: a new OSD buffer is ready to be shown.
    void post_osd_update();
    // Wake the display thread without posting work (shutdown, codec restart).
    void wake();

    // Display thread: block until there is work. Returns nothing when the thread should exit
    // (end of stream or shutdown requested and no frame pending).
    std::optional<DisplayWork> wait_for_work();

private:
    const AppState &state_;

    std::mutex mutex_;
    std::condition_variable cond_;
    int      pending_fb_id_ = 0;
    uint64_t pending_pts_ = 0;
    bool     osd_update_ready_ = false;
};

#endif  // VIDEO_SYNC_HPP
