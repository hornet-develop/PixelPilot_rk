#ifndef RUNTIME_STATE_HPP
#define RUNTIME_STATE_HPP

#include <atomic>
#include <cstdint>
#include <pthread.h>

// Process-wide state shared between pixelpilot's threads and translation units.
//
// This is the single place where cross-module globals live. Everything else is owned by a
// component (DrmDisplay, MppDecoder, EncodingPipeline, ...) and passed explicitly.
namespace runtime {

// Set by SIGINT/SIGTERM/SIGPIPE. Every long-running loop in the process polls it.
extern int signal_flag;

// Set by the frame thread once the decoder reports end of stream.
extern int frm_eos;

// True while RTP packets are arriving. The OSD shows the screensaver while it is false.
extern std::atomic<bool> video_present;

// Ask the display thread to republish video.width/height with the next displayed frame.
extern bool update_osd_video_size;

// Guards the OSD plane buffer switch (OSD service) against the display thread's atomic commit.
pthread_mutex_t &osd_plane_mutex();

// Work handed to the display thread.
struct DisplayWork {
    int      fb_id = 0;          // decoded frame to show; 0 = OSD-only refresh
    uint64_t decoding_pts = 0;   // feed timestamp of that frame, used for latency
    bool     osd_update = false; // the OSD service painted a new buffer
};

// Hand-off between the producers (frame thread, OSD service) and the display thread.
class VideoSync {
public:
    static VideoSync &instance();

    void init();
    void destroy();

    // Frame thread: a newly decoded frame is ready to be shown.
    void post_frame(int fb_id, uint64_t decoding_pts);
    // OSD service: a new OSD buffer is ready to be shown.
    void post_osd_update();
    // Wake the display thread without posting work (shutdown, codec restart).
    void wake();

    // Display thread: block until there is work. Returns false when the thread should exit
    // (end of stream or shutdown requested and no frame pending).
    bool wait_for_work(DisplayWork &work);

    VideoSync(const VideoSync &) = delete;
    VideoSync &operator=(const VideoSync &) = delete;

private:
    VideoSync() = default;

    pthread_mutex_t mutex_;
    pthread_cond_t  cond_;
    int      pending_fb_id_ = 0;
    uint64_t pending_pts_ = 0;
    bool     osd_update_ready_ = false;
};

}  // namespace runtime

#endif  // RUNTIME_STATE_HPP
