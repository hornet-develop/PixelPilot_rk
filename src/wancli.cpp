#include "wancli.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <linux/icmp.h>
#include <map>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

#include "spdlog/spdlog.h"
#include <msgpack.hpp>

extern "C" {
#include "osd/osd_publish.h"
}

std::atomic<bool> wan_thread_signal{false};

namespace {

using Clock = std::chrono::steady_clock;

constexpr int POLL_TIMEOUT_MS = 250;
constexpr std::chrono::milliseconds DATA_TIMEOUT{3000};

class FileDescriptor {
  public:
    FileDescriptor() = default;
    ~FileDescriptor() {
        reset();
    }

    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;

    void reset(int fd = -1) {
        if (fd_ >= 0) {
            close(fd_);
        }
        fd_ = fd;
    }

    int get() const {
        return fd_;
    }

  private:
    int fd_ = -1;
};

class FecStats {
  public:
    explicit FecStats(uint16_t port) : port_(port) {
        publishDown();
    }

    int fd() const {
        return socket_.get();
    }

    short events() const {
        return connected_ ? POLLIN : POLLOUT;
    }

    void connectIfDue();
    void handleEvents();
    void clearIfStale();

  private:
    static constexpr std::chrono::milliseconds RECONNECT_INTERVAL{1000};
    static constexpr size_t LENGTH_SIZE = sizeof(uint32_t);
    static constexpr size_t MAX_MESSAGE_SIZE = 4096;
    static constexpr char MESSAGE_TYPE[] = "fec_rx_stats";

    enum LinkLevel : uint64_t { LINK_DOWN, LINK_LOSSY, LINK_POOR, LINK_FAIR, LINK_GOOD, LINK_EXCELLENT };

    static constexpr double EXCELLENT_MAX_RECOVERED_PERCENT = 5.0;
    static constexpr double GOOD_MAX_RECOVERED_PERCENT = 25.0;
    static constexpr double FAIR_MAX_RECOVERED_PERCENT = 50.0;

    static LinkLevel linkLevel(uint64_t total, uint64_t recovered, uint64_t skipped);

    void finishConnect();
    void disconnect();
    void receive();
    bool processBuffer();
    void processMessage(const char *data, size_t size);
    void publish(uint64_t total, uint64_t recovered, uint64_t skipped);
    void publishDown();

    const uint16_t port_;
    FileDescriptor socket_;
    std::array<char, LENGTH_SIZE + MAX_MESSAGE_SIZE> buffer_;
    size_t buffered_ = 0;
    bool connected_ = false;
    bool link_up_ = false;
    Clock::time_point next_connect_at_;
    Clock::time_point last_stats_at_;
};

void FecStats::connectIfDue() {
    const auto now = Clock::now();
    if (connected_ || now < next_connect_at_) {
        return;
    }
    next_connect_at_ = now + RECONNECT_INTERVAL;

    socket_.reset(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (socket_.get() < 0) {
        spdlog::error("Failed to open FEC stats socket: {}", strerror(errno));
        return;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port_);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(socket_.get(), (struct sockaddr *)&address, sizeof(address)) < 0 && errno != EINPROGRESS) {
        spdlog::debug("Failed to connect to FEC stats: {}", strerror(errno));
        disconnect();
    }
}

void FecStats::finishConnect() {
    int error = 0;
    socklen_t error_size = sizeof(error);
    if (getsockopt(socket_.get(), SOL_SOCKET, SO_ERROR, &error, &error_size) < 0) {
        error = errno;
    }
    if (error != 0) {
        spdlog::debug("Failed to connect to FEC stats: {}", strerror(error));
        disconnect();
        return;
    }
    connected_ = true;
    spdlog::info("Connected to FEC stats on port {}", port_);
}

void FecStats::disconnect() {
    socket_.reset();
    connected_ = false;
    buffered_ = 0;
}

void FecStats::handleEvents() {
    if (connected_) {
        receive();
    } else {
        finishConnect();
    }
}

void FecStats::receive() {
    const ssize_t size = recv(socket_.get(), buffer_.data() + buffered_, buffer_.size() - buffered_, 0);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;
    }
    if (size <= 0) {
        spdlog::warn("FEC stats disconnected: {}", size == 0 ? "closed by server" : strerror(errno));
        disconnect();
        return;
    }

    buffered_ += static_cast<size_t>(size);
    if (!processBuffer()) {
        disconnect();
    }
}

bool FecStats::processBuffer() {
    size_t offset = 0;
    while (buffered_ - offset >= LENGTH_SIZE) {
        uint32_t length_be;
        memcpy(&length_be, buffer_.data() + offset, LENGTH_SIZE);
        const size_t length = ntohl(length_be);
        if (length == 0 || length > MAX_MESSAGE_SIZE) {
            spdlog::error("Invalid FEC stats message length {}", length);
            return false;
        }
        if (buffered_ - offset - LENGTH_SIZE < length) {
            break;
        }
        processMessage(buffer_.data() + offset + LENGTH_SIZE, length);
        offset += LENGTH_SIZE + length;
    }

    buffered_ -= offset;
    memmove(buffer_.data(), buffer_.data() + offset, buffered_);
    return true;
}

void FecStats::processMessage(const char *data, size_t size) {
    try {
        const auto handle = msgpack::unpack(data, size);
        const auto fields = handle.get().as<std::map<std::string, msgpack::object>>();

        const auto type = fields.at("type").as<std::string>();
        if (type != MESSAGE_TYPE) {
            spdlog::error("Unknown FEC stats message type '{}'", type);
            return;
        }

        const auto total = fields.at("total").as<uint64_t>();
        const auto recovered = fields.at("fec_recovered").as<uint64_t>();
        const auto skipped = fields.at("skipped").as<uint64_t>();
        publish(total, recovered, skipped);
    } catch (const std::exception &e) {
        spdlog::error("Invalid FEC stats message: {}", e.what());
    }
}

FecStats::LinkLevel FecStats::linkLevel(uint64_t total, uint64_t recovered, uint64_t skipped) {
    if (skipped > 0) {
        return LINK_LOSSY;
    }

    const double recovered_percent = 100.0 * recovered / total;
    if (recovered_percent <= EXCELLENT_MAX_RECOVERED_PERCENT) {
        return LINK_EXCELLENT;
    }
    if (recovered_percent <= GOOD_MAX_RECOVERED_PERCENT) {
        return LINK_GOOD;
    }
    if (recovered_percent <= FAIR_MAX_RECOVERED_PERCENT) {
        return LINK_FAIR;
    }
    return LINK_POOR;
}

void FecStats::publish(uint64_t total, uint64_t recovered, uint64_t skipped) {
    if (total == 0) {
        return;
    }
    link_up_ = true;
    last_stats_at_ = Clock::now();

    void *batch = osd_batch_init(3);
    osd_add_bool_fact(batch, "wancli.connected", nullptr, 0, true);
    osd_add_double_fact(batch, "wancli.loss_percent", nullptr, 0, 100.0 * skipped / total);
    osd_add_uint_fact(batch, "wancli.link_level", nullptr, 0, linkLevel(total, recovered, skipped));
    osd_publish_batch(&batch);
}

void FecStats::publishDown() {
    link_up_ = false;

    void *batch = osd_batch_init(3);
    osd_add_bool_fact(batch, "wancli.connected", nullptr, 0, false);
    osd_add_uint_fact(batch, "wancli.link_level", nullptr, 0, LINK_DOWN);
    osd_add_clear_fact(batch, "wancli.loss_percent", nullptr, 0);
    osd_publish_batch(&batch);
}

void FecStats::clearIfStale() {
    if (link_up_ && Clock::now() - last_stats_at_ >= DATA_TIMEOUT) {
        publishDown();
    }
}

class RoundTripTime {
  public:
    explicit RoundTripTime(const std::string &address);

    int fd() const {
        return socket_.get();
    }

    void sendIfDue();
    void receive();
    void clearIfStale();

  private:
    static constexpr std::chrono::milliseconds SEND_INTERVAL{1000};
    static constexpr char RTT_FACT[] = "wancli.rtt_ms";

    struct EchoPacket {
        icmphdr header;
        int64_t sent_at_us;
    } __attribute__((packed));

    static int64_t toMicroseconds(Clock::time_point time) {
        return std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
    }
    static uint16_t checksum(const EchoPacket &packet);

    std::optional<EchoPacket> readReply();

    FileDescriptor socket_;
    sockaddr_in unit_{};
    const uint16_t id_ = static_cast<uint16_t>(getpid());
    uint16_t sequence_ = 0;
    bool has_rtt_ = false;
    Clock::time_point next_send_at_;
    Clock::time_point last_reply_at_;
};

RoundTripTime::RoundTripTime(const std::string &address) {
    if (address.empty()) {
        return;
    }
    unit_.sin_family = AF_INET;
    if (inet_pton(AF_INET, address.c_str(), &unit_.sin_addr) != 1) {
        spdlog::error("Invalid unit address '{}'", address);
        return;
    }

    socket_.reset(socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_ICMP));
    if (socket_.get() < 0) {
        spdlog::error("Failed to open ICMP socket: {}", strerror(errno));
        return;
    }

    icmp_filter filter{};
    filter.data = ~(1U << ICMP_ECHOREPLY);
    if (setsockopt(socket_.get(), SOL_RAW, ICMP_FILTER, &filter, sizeof(filter)) < 0) {
        spdlog::warn("Failed to filter ICMP replies: {}", strerror(errno));
    }
}

uint16_t RoundTripTime::checksum(const EchoPacket &packet) {
    uint16_t words[sizeof(packet) / sizeof(uint16_t)];
    static_assert(sizeof(words) == sizeof(packet), "EchoPacket size must be even");
    memcpy(words, &packet, sizeof(packet));

    uint32_t sum = 0;
    for (const uint16_t word : words) {
        sum += word;
    }
    sum = (sum >> 16) + (sum & 0xffff);
    sum += sum >> 16;
    return static_cast<uint16_t>(~sum);
}

void RoundTripTime::sendIfDue() {
    const auto now = Clock::now();
    if (socket_.get() < 0 || now < next_send_at_) {
        return;
    }
    next_send_at_ = now + SEND_INTERVAL;

    EchoPacket packet{};
    packet.header.type = ICMP_ECHO;
    packet.header.un.echo.id = htons(id_);
    packet.header.un.echo.sequence = htons(sequence_++);
    packet.sent_at_us = toMicroseconds(now);
    packet.header.checksum = checksum(packet);

    if (sendto(socket_.get(), &packet, sizeof(packet), 0, (struct sockaddr *)&unit_, sizeof(unit_)) < 0) {
        spdlog::debug("Failed to send ICMP request: {}", strerror(errno));
    }
}

std::optional<RoundTripTime::EchoPacket> RoundTripTime::readReply() {
    uint8_t buffer[sizeof(iphdr) + MAX_IPOPTLEN + sizeof(EchoPacket)];
    sockaddr_in sender{};
    socklen_t sender_size = sizeof(sender);
    const ssize_t received =
        recvfrom(socket_.get(), buffer, sizeof(buffer), 0, (struct sockaddr *)&sender, &sender_size);
    if (received < static_cast<ssize_t>(sizeof(iphdr)) || sender.sin_addr.s_addr != unit_.sin_addr.s_addr) {
        return std::nullopt;
    }

    iphdr ip_header;
    memcpy(&ip_header, buffer, sizeof(ip_header));
    const size_t ip_header_size = ip_header.ihl * sizeof(uint32_t);
    if (static_cast<size_t>(received) < ip_header_size + sizeof(EchoPacket)) {
        return std::nullopt;
    }

    EchoPacket reply;
    memcpy(&reply, buffer + ip_header_size, sizeof(reply));
    if (reply.header.type != ICMP_ECHOREPLY || reply.header.un.echo.id != htons(id_)) {
        return std::nullopt;
    }
    return reply;
}

void RoundTripTime::receive() {
    const auto reply = readReply();
    if (!reply) {
        return;
    }

    const auto now = Clock::now();
    const std::chrono::microseconds rtt{toMicroseconds(now) - reply->sent_at_us};
    if (rtt.count() < 0 || rtt >= DATA_TIMEOUT) {
        return;
    }

    has_rtt_ = true;
    last_reply_at_ = now;
    osd_publish_uint_fact(RTT_FACT, nullptr, 0, std::chrono::round<std::chrono::milliseconds>(rtt).count());
}

void RoundTripTime::clearIfStale() {
    if (has_rtt_ && Clock::now() - last_reply_at_ >= DATA_TIMEOUT) {
        has_rtt_ = false;
        osd_clear_fact(RTT_FACT, nullptr, 0);
    }
}

} // namespace

void *__WAN_CLI_THREAD__(void *param) {
    const auto &params = *static_cast<const wan_thread_params *>(param);
    pthread_setname_np(pthread_self(), "__WAN_CLI");

    FecStats fec_stats(params.port);
    RoundTripTime round_trip_time(params.unit_address);

    while (!wan_thread_signal) {
        fec_stats.connectIfDue();
        round_trip_time.sendIfDue();

        pollfd sockets[] = {{fec_stats.fd(), fec_stats.events(), 0}, {round_trip_time.fd(), POLLIN, 0}};
        const auto &[fec_stats_socket, round_trip_time_socket] = sockets;
        if (poll(sockets, std::size(sockets), POLL_TIMEOUT_MS) < 0 && errno != EINTR) {
            spdlog::error("Failed to poll WAN sockets: {}", strerror(errno));
            break;
        }
        if (fec_stats_socket.revents) {
            fec_stats.handleEvents();
        }
        if (round_trip_time_socket.revents) {
            round_trip_time.receive();
        }

        fec_stats.clearIfStale();
        round_trip_time.clearIfStale();
    }

    spdlog::info("WAN_CLI thread done.");
    return nullptr;
}
