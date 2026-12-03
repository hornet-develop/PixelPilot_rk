#ifndef SIGNALS_HPP
#define SIGNALS_HPP

// POSIX signal handling:
//   SIGINT / SIGTERM / SIGPIPE  request shutdown (runtime::signal_flag, wfb_thread_signal)
//   SIGUSR1                     toggle DVR recording (only when DVR is configured)
//   SIGUSR2                     toggle vsync
namespace signals {

void setup_handlers(bool dvr_configured);

// Display thread: true once per received SIGUSR1. The DVR is toggled from there because the
// DVR queue mutex must not be taken inside a signal handler.
bool take_dvr_toggle_request();

bool vsync_disabled();
void set_vsync_disabled(bool disabled);

}  // namespace signals

#endif  // SIGNALS_HPP
