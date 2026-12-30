#ifndef OSD_HELPERS_PINGER_HPP
#define OSD_HELPERS_PINGER_HPP

#include <chrono>
#include <cstdint>
#include <optional>

#include <netinet/in.h>

class Pinger {
  public:
    explicit Pinger(in_addr address);
    ~Pinger();

    Pinger(const Pinger &) = delete;
    Pinger &operator=(const Pinger &) = delete;

    void update();

    std::optional<std::chrono::milliseconds> roundTripTime() const {
        return round_trip_time_;
    }

  private:
    using Clock = std::chrono::steady_clock;

    void receiveReplies();
    void sendRequest();

    static constexpr std::chrono::milliseconds REQUEST_INTERVAL{1000};
    static constexpr std::chrono::milliseconds REPLY_TIMEOUT{3500};
    static constexpr int MAX_REPLIES_PER_UPDATE = 16;

    const in_addr address_;
    const uint16_t id_;
    const int socket_fd_;

    uint16_t sequence_ = 0;
    Clock::time_point next_request_at_{};
    Clock::time_point last_reply_at_{};
    std::optional<std::chrono::milliseconds> round_trip_time_;
};

#endif
