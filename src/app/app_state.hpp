#ifndef APP_STATE_HPP
#define APP_STATE_HPP

#include <atomic>
#include <mutex>

// State shared between pixelpilot's threads. Owned by Application and passed by reference to the
// components that need it.
//
// The signal handlers (application.cpp) write some of these flags, so every atomic here must be
// lock-free: only lock-free atomics are safe to touch from a signal handler.
struct AppState {
    // SIGINT / SIGTERM / SIGPIPE. Every long-running loop polls it.
    std::atomic<bool> stop_requested{false};
    // The signal that requested the stop. Logged once the main loop has exited, because logging
    // is not allowed inside a signal handler.
    std::atomic<int> stop_signal{0};

    // Set by the frame thread once the decoder reports end of stream.
    std::atomic<bool> end_of_stream{false};

    // True while RTP packets are arriving. The OSD shows the screensaver while it is false.
    std::atomic<bool> video_present{false};

    // Ask the display thread to republish video.width/height with the next displayed frame.
    std::atomic<bool> osd_video_size_changed{false};

    // SIGUSR1: toggle DVR recording. Handled on the display thread, because the DVR queue mutex
    // must not be taken inside a signal handler.
    std::atomic<bool> dvr_toggle_requested{false};

    // SIGUSR2 flips vsync_disabled and sets vsync_toggled, so the display thread logs the new state.
    std::atomic<bool> vsync_disabled{false};
    std::atomic<bool> vsync_toggled{false};

    // Guards the OSD plane buffer switch (OSD service) against the display thread's atomic commit.
    std::mutex osd_plane_mutex;

    bool should_stop() const { return stop_requested.load() || end_of_stream.load(); }
};

static_assert(std::atomic<bool>::is_always_lock_free && std::atomic<int>::is_always_lock_free,
              "AppState flags are written from signal handlers and must be lock-free");

#endif  // APP_STATE_HPP
