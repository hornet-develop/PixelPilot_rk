#include "application.hpp"

#include <cassert>
#include <cstdlib>
#include <utility>

#include "spdlog/spdlog.h"

extern "C" {
#include "../drm.h"
}

#include "../display/writeback_capture.hpp"
#include "../osd/osd_service.hpp"
#include "../video_stream.hpp"
#include "../wfbcli.hpp"
#include "pixelpilot_config.h"
#include "runtime_state.hpp"
#include "signals.hpp"

Application::Application(Config config, bool print_modelist)
    : config_(std::move(config)),
      print_modelist_(print_modelist),
      frame_thread_(decoder_, display_, encoding_),
      display_thread_(display_, encoding_, config_.osd.enabled)
{
}

int Application::run()
{
    const int exit_code = setup();
    if (exit_code != 0 || print_modelist_) {
        return exit_code;
    }

    VideoStream stream(decoder_, frame_thread_, encoding_);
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

    pid_file_.write();

    signals::set_vsync_disabled(!config_.system.vsync);
    display_.set_stretch_video(config_.system.stretch_video);

    setup_logging();

    // ---- Display ----
    int drm_ret = display_.setup(print_modelist_, config_.system.screen_width,
                                 config_.system.screen_height, config_.system.screen_refresh_rate,
                                 config_.system.target_frame_rate);
    if (print_modelist_) {
        pid_file_.remove();
        return (drm_ret < 0) ? drm_ret : 0;
    }
    if (drm_ret <= 0) {
        spdlog::error("Failed to initialize DRM (code {})", drm_ret);
        pid_file_.remove();
        return drm_ret;
    }
    decoder_.set_drm_fd(display_.fd());

    // ---- Signals ----
    signals::setup_handlers(!config_.dvr.file_template.empty());

    // ---- Threads ----
    runtime::VideoSync::instance().init();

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
        writeback = WritebackCapture::instance().setup(display_.fd(), display_.output(),
                                                       display_.stretch_video());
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
        encoding_.start(config_, display_.output(), dvr_requested, restream_requested, writeback);
    }
}

void Application::start_osd()
{
    OsdServiceParams params;
    params.out = display_.output();
    params.fd = display_.fd();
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
        wfb_thread_params *wfb_args = (wfb_thread_params *)malloc(sizeof *wfb_args);
        wfb_args->port = config_.system.wfb_port;
        int ret = pthread_create(&wfb_thread_, NULL, __WFB_CLI_THREAD__, wfb_args);
        assert(!ret);
        if (!ret) {
            wfb_thread_started_ = true;
        }
    }
}

void Application::shutdown()
{
    int ret;

    // ---- Threads ----
    if (config_.osd.enabled && wfb_thread_started_) {
        ret = pthread_join(wfb_thread_, NULL);
        assert(!ret);
    }

    frame_thread_.join();

    runtime::VideoSync::instance().wake();
    display_thread_.join();

    encoding_.stop();

    // All OSD fact producers are stopped by this point.
    // Stop OSD before destroying the video synchronization primitives used by its thread.
    OsdService::stop();

    runtime::VideoSync::instance().destroy();

    // ---- Decoder ----
    decoder_.cleanup();

    // ---- Display ----
    WritebackCapture::instance().cleanup();
    display_.cleanup();

    pid_file_.remove();

    // A DVR worker stuck in storage I/O is waited for only now, after the display is restored.
    encoding_.join_stuck_dvr();

    // Every thread that reads the DVR/encoder has been joined.
    encoding_.destroy();
}
