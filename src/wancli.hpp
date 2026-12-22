#ifndef WANCLI_HPP
#define WANCLI_HPP

#include <atomic>
#include <cstdint>
#include <string>

extern std::atomic<bool> wan_thread_signal;

struct wan_thread_params {
    uint16_t port;
    std::string unit_address;
};

void *__WAN_CLI_THREAD__(void *param);

#endif
