#include "app/application.hpp"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <unistd.h>
#include <utility>

#include "spdlog/spdlog.h"

#include "encoding/encoder/video_encoder.h"
#include "osd/osd_service.hpp"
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
      display_(state_, encoding_, config_.osd.enabled),
      receiver_(state_, display_, encoding_)
{
}

int Application::run()
{
    const int exit_code = setup();
    if (exit_code != 0 || print_modelist_) {
        return exit_code;
    }

    receiver_.run(config_.system, config_.dvr);

    shutdown();
    return 0;
}

int Application::setup()
{
    if (!config_.restream.address.empty() && !config_.restream.socket_path.empty()) {
        spdlog::error("[ Application ] --restream-address and --restream-socket are mutually exclusive");
        return -1;
    }

    write_pid_file();

    state_.vsync_disabled.store(!config_.system.vsync);

    setup_logging();

    // ---- Display ----
    int drm_ret = display_.setup(config_.system, print_modelist_);
    if (print_modelist_) {
        remove_pid_file();
        return (drm_ret < 0) ? drm_ret : 0;
    }
    if (drm_ret <= 0) {
        spdlog::error("[ Application ] Failed to initialize DRM (code {})", drm_ret);
        remove_pid_file();
        return drm_ret;
    }

    // ---- Signals ----
    setup_signal_handlers(state_, !config_.dvr.file_template.empty());

    // ---- Encoding ----
    const bool encoding_ready = setup_encoding();

    // ---- Threads ----
    // OSD service lifetime must cover all threads that publish OSD facts.
    start_osd();

    if (encoding_ready) {
        encoding_.start();
    }

    display_.start();

    start_wfb_cli();
    return 0;
}

void Application::setup_logging()
{
    spdlog::set_level(config_.system.log_level);
    if (config_.system.log_level == spdlog::level::debug) {
        spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [thread %t] [%s:%#] [%^%l%$] %v");
    }

    spdlog::info("[ Application ] PixelPilot Rockchip {}.{}", APP_VERSION_MAJOR, APP_VERSION_MINOR);
    spdlog::info("[ Application ] vsync: {}", config_.system.vsync);
}

bool Application::setup_encoding()
{
    bool dvr_requested = !config_.dvr.file_template.empty();
    bool restream_requested = !config_.restream.address.empty() || !config_.restream.socket_path.empty();

    bool writeback = false;
    if ((dvr_requested || restream_requested) && config_.dvr.osd) {
        writeback = display_.setup_writeback();
        if (!writeback) {
            spdlog::error("[ Application ] --dvr-osd requires DRM writeback capture, which is unavailable - "
                          "encoding disabled (drop --dvr-osd for clean video)");
            dvr_requested = false;
            restream_requested = false;
        }
    }

    // The encoder runs whenever some consumer wants frames. Build it if any is configured.
    if (!dvr_requested && !restream_requested) {
        return false;
    }

    const drmModeModeInfo &mode = display_.get_drm_mode_info();
    std::unique_ptr<VideoEncoder> encoder;
    if (writeback) {
        // Writeback: encode the composited display output at the WB buffers' geometry.
        encoder = std::make_unique<VideoEncoder>(
            mode.vrefresh, config_.dvr.bitrate,
            mode.hdisplay, mode.vdisplay,
            display_.writeback_hor_stride(), display_.writeback_ver_stride(),
            [this](int index) { display_.release_writeback_buffer(index); });
    } else {
        // Decode tap: encode the decoded frame at its native size.
        encoder = std::make_unique<VideoEncoder>(
            mode.vrefresh, config_.dvr.bitrate,
            display_.video_width(), display_.video_height());
    }
    encoding_.setup(config_, std::move(encoder), mode.vrefresh, dvr_requested, restream_requested);
    return true;
}

void Application::start_osd()
{
    OsdServiceParams params;
    params.state = &state_;
    params.display = &display_;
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
        spdlog::info("[ Application ] Received signal {}", signum);
    }

    // ---- Threads ----
    if (wfb_thread_.joinable()) {
        wfb_thread_.join();
    }

    receiver_.stop();

    display_.wake();
    display_.join();

    encoding_.stop();

    // All OSD fact producers are stopped by this point.
    OsdService::stop();

    // ---- Decoder ----
    receiver_.cleanup();

    // ---- Display ----
    display_.cleanup();

    remove_pid_file();

    // A DVR worker stuck in storage I/O is waited for only now, after the display is restored.
    // Every thread that reads the DVR/encoder has been joined.
    encoding_.finish();
}
