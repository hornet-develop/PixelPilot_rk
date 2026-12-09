#include "application.hpp"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <unistd.h>
#include <utility>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../osd/osd_service.hpp"
#include "../video_stream.hpp"
#include "pixelpilot_config.h"

namespace {

constexpr const char *kPidFilePath = "/run/pixelpilot.pid";

void write_pid_file()
{
    std::ofstream file(kPidFilePath);
    file << getpid();
}

void remove_pid_file()
{
    std::remove(kPidFilePath);
}

// Signal handlers take no context argument, so they reach the state through this pointer. It is
// set once, before the handlers are installed.
AppState *g_state = nullptr;

// Async-signal-safe: only lock-free atomic stores, no logging, no locks.
void stop_handler(int signum)
{
    g_state->stop_signal.store(signum);
    g_state->stop_requested.store(true);
}

void dvr_toggle_handler(int)
{
    g_state->dvr_toggle_requested.store(true);
}

void vsync_toggle_handler(int)
{
    g_state->vsync_disabled.store(!g_state->vsync_disabled.load());
    g_state->vsync_toggled.store(true);
}

// SIGINT / SIGTERM / SIGPIPE request shutdown, SIGUSR1 toggles DVR (only when configured),
// SIGUSR2 toggles vsync. `state` must stay alive until exit.
void setup_signal_handlers(AppState &state, bool dvr_configured)
{
    g_state = &state;

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);
    signal(SIGPIPE, stop_handler);
    if (dvr_configured) {
        signal(SIGUSR1, dvr_toggle_handler);
    }
    signal(SIGUSR2, vsync_toggle_handler);
}

}  // namespace

Application::Application(Config config, bool print_modelist)
    : config_(std::move(config)),
      print_modelist_(print_modelist),
      frame_thread_(state_, video_sync_, decoder_, display_, writeback_, encoding_),
      display_thread_(state_, video_sync_, display_, writeback_, encoding_, config_.osd.enabled)
{
}

int Application::run()
{
    const int exit_code = setup();
    if (exit_code != 0 || print_modelist_) {
        return exit_code;
    }

    VideoStream stream(state_, video_sync_, decoder_, frame_thread_, encoding_);
    stream.run(config_.system.listen_address, config_.system.listen_port,
               config_.system.socket_path, config_.dvr.start);

    shutdown();
    return 0;
}

int Application::setup()
{
    if (!config_.restream.address.empty() && !config_.restream.socket_path.empty()) {
        spdlog::error("--restream-address and --restream-socket are mutually exclusive");
        return -1;
    }

    write_pid_file();

    state_.vsync_disabled.store(!config_.system.vsync);
    display_.set_stretch_video(config_.system.stretch_video);

    setup_logging();

    // ---- Display ----
    int drm_ret = display_.setup(print_modelist_, config_.system.screen_width,
                                 config_.system.screen_height, config_.system.screen_refresh_rate,
                                 config_.system.target_frame_rate);
    if (print_modelist_) {
        remove_pid_file();
        return (drm_ret < 0) ? drm_ret : 0;
    }
    if (drm_ret <= 0) {
        spdlog::error("Failed to initialize DRM (code {})", drm_ret);
        remove_pid_file();
        return drm_ret;
    }
    decoder_.set_drm_fd(display_.fd());

    // ---- Signals ----
    setup_signal_handlers(state_, !config_.dvr.file_template.empty());

    // ---- Threads ----
    setup_encoding();

    frame_thread_.start();
    display_thread_.start();

    start_wfb_cli();
    return 0;
}

void Application::setup_logging()
{
    spdlog::set_level(config_.system.log_level);
    if (config_.system.log_level == spdlog::level::debug) {
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%s:%#] [%^%l%$] %v");
    }

    spdlog::info("PixelPilot Rockchip {}.{}", APP_VERSION_MAJOR, APP_VERSION_MINOR);
    spdlog::info("vsync: {}", config_.system.vsync);
}

void Application::setup_encoding()
{
    bool dvr_requested = !config_.dvr.file_template.empty();
    bool restream_requested = !config_.restream.address.empty() || !config_.restream.socket_path.empty();

    bool writeback = false;
    if ((dvr_requested || restream_requested) && config_.dvr.osd) {
        writeback = writeback_.setup(display_.fd(), display_.output(), display_.stretch_video());
        if (!writeback) {
            spdlog::error("--dvr-osd requires DRM writeback capture, which is unavailable - "
                          "encoding disabled (drop --dvr-osd for clean video)");
            dvr_requested = false;
            restream_requested = false;
        }
    }

    // OSD service lifetime must cover all threads that publish OSD facts.
    start_osd();

    // The encoder runs whenever some consumer wants frames. Build it if any is configured.
    if (dvr_requested || restream_requested) {
        encoding_.start(config_, display_.output(), dvr_requested, restream_requested,
                        writeback ? &writeback_ : nullptr);
    }
}

void Application::start_osd()
{
    OsdServiceParams params;
    params.out = display_.output();
    params.fd = display_.fd();
    params.state = &state_;
    params.video_sync = &video_sync_;
    params.config_path = config_.osd.config_path;
    params.screensaver_enabled = config_.system.screensaver_enabled;
    params.screensaver_image = config_.system.screensaver_image;
    params.refresh_frequency_ms = config_.osd.refresh_ms;
    params.enabled = config_.osd.enabled;
    params.widget_enabled = config_.osd.widget_enabled;

    bool osd_started = OsdService::start(std::move(params));
    assert(osd_started);
}

void Application::start_wfb_cli()
{
    if (config_.osd.enabled && config_.system.wfb_port) {
        wfb_params_.port = config_.system.wfb_port;
        wfb_params_.stop_requested = &state_.stop_requested;
        wfb_thread_ = std::thread(__WFB_CLI_THREAD__, &wfb_params_);
    }
}

void Application::shutdown()
{
    // Logged here rather than in the signal handler, where logging is not allowed.
    if (int signum = state_.stop_signal.load()) {
        spdlog::info("Received signal {}", signum);
    }

    // ---- Threads ----
    if (wfb_thread_.joinable()) {
        wfb_thread_.join();
    }

    frame_thread_.join();

    video_sync_.wake();
    display_thread_.join();

    encoding_.stop();

    // All OSD fact producers are stopped by this point.
    OsdService::stop();

    // ---- Decoder ----
    decoder_.cleanup();

    // ---- Display ----
    writeback_.cleanup();
    display_.cleanup();

    remove_pid_file();

    // A DVR worker stuck in storage I/O is waited for only now, after the display is restored.
    encoding_.join_stuck_dvr();

    // Every thread that reads the DVR/encoder has been joined.
    encoding_.destroy();
}
