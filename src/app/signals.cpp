#include "signals.hpp"

#include <csignal>

#include "spdlog/spdlog.h"

#include "runtime_state.hpp"
#include "../wfbcli.hpp"

namespace signals {
namespace {

volatile sig_atomic_t dvr_toggle_request = 0;
bool disable_vsync = false;

void sig_handler(int signum)
{
    spdlog::info("Received signal {}", signum);
    runtime::signal_flag++;
    wfb_thread_signal++;
}

void sigusr1_handler(int signum)
{
    spdlog::info("Received signal {}", signum);
    dvr_toggle_request = 1;
}

void sigusr2_handler(int signum)
{
    // Toggle the disable_vsync flag
    disable_vsync = disable_vsync ^ 1;

    // Log the new state of disable_vsync
    spdlog::info("disable_vsync: {}", disable_vsync);
}

}  // namespace

void setup_handlers(bool dvr_configured)
{
    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGPIPE, sig_handler);
    if (dvr_configured) {
        signal(SIGUSR1, sigusr1_handler);
    }
    signal(SIGUSR2, sigusr2_handler);
}

bool take_dvr_toggle_request()
{
    if (dvr_toggle_request) {
        dvr_toggle_request = 0;
        return true;
    }
    return false;
}

bool vsync_disabled()
{
    return disable_vsync;
}

void set_vsync_disabled(bool disabled)
{
    disable_vsync = disabled;
}

}  // namespace signals
