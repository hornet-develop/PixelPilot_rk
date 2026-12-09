#ifndef APPLICATION_HPP
#define APPLICATION_HPP

#include <thread>

#include "../config/config.hpp"
#include "../decoder/frame_thread.hpp"
#include "../decoder/mpp_decoder.hpp"
#include "../display/display_thread.hpp"
#include "../display/drm_display.hpp"
#include "../display/writeback_capture.hpp"
#include "../encoder/encoding_pipeline.hpp"
#include "../wfbcli.hpp"
#include "app_state.hpp"
#include "video_sync.hpp"

// Owns every component of pixelpilot and runs them:
//   setup()     display, signals, writeback capture, OSD, encoding, worker threads
//   run()       receive and decode the video stream until shutdown is requested
//   shutdown()  stop everything in the order the hardware and the threads require
//
// The components share state only through the objects owned here (AppState, VideoSync,
// WritebackCapture, ...), passed to them by reference. Members are declared so that everything a
// component refers to is constructed before it.
class Application {
public:
    Application(Config config, bool print_modelist);
    Application(const Application &) = delete;
    Application &operator=(const Application &) = delete;

    // Returns the process exit code.
    int run();

private:
    // Returns 0 to continue, otherwise the exit code to return.
    int setup();
    void setup_logging();
    void setup_encoding();
    void start_osd();
    void start_wfb_cli();
    void shutdown();

    Config config_;
    const bool print_modelist_;

    AppState state_;
    VideoSync video_sync_{state_};

    DrmDisplay display_;
    WritebackCapture writeback_;
    MppDecoder decoder_{state_.stop_requested};
    EncodingPipeline encoding_;
    FrameThread frame_thread_;
    DisplayThread display_thread_;

    wfb_thread_params wfb_params_{};
    std::thread wfb_thread_;
};

#endif  // APPLICATION_HPP
