#include "pinger.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <numeric>

#include <linux/icmp.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

namespace {

using WallClock = std::chrono::system_clock;

struct EchoPacket {
    icmphdr header;
    WallClock::time_point sent_at;
};

struct EchoReply {
    iphdr ip_header;
    EchoPacket packet;
    size_t size;
    WallClock::time_point received_at;
};

int openIcmpSocket() {
    const int fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_ICMP);
    if (fd == -1) {
        spdlog::error("Pinger: Failed to open ICMP socket: {}", std::strerror(errno));
        return -1;
    }

    const int enable_timestamps = 1;
    const icmp_filter only_replies{~(1U << ICMP_ECHOREPLY)};
    if (setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPNS, &enable_timestamps, sizeof(enable_timestamps)) == -1 ||
        setsockopt(fd, SOL_RAW, ICMP_FILTER, &only_replies, sizeof(only_replies)) == -1) {
        spdlog::error("Pinger: Failed to configure ICMP socket: {}", std::strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

uint16_t calculateChecksum(const EchoPacket &packet) {
    uint16_t words[sizeof(packet) / sizeof(uint16_t)];
    std::memcpy(words, &packet, sizeof(words));

    uint32_t sum = std::accumulate(std::begin(words), std::end(words), 0U);
    while (sum > UINT16_MAX) {
        sum = (sum >> 16) + (sum & UINT16_MAX);
    }
    return static_cast<uint16_t>(~sum);
}

WallClock::time_point readReceiveTime(msghdr &message) {
    const cmsghdr *control = CMSG_FIRSTHDR(&message);
    if (!control || control->cmsg_level != SOL_SOCKET || control->cmsg_type != SCM_TIMESTAMPNS) {
        return {};
    }
    timespec time{};
    std::memcpy(&time, CMSG_DATA(control), sizeof(time));
    return WallClock::time_point(std::chrono::seconds(time.tv_sec) + std::chrono::nanoseconds(time.tv_nsec));
}

std::optional<EchoReply> receiveReply(int socket_fd) {
    EchoReply reply{};
    iovec parts[] = {
        {&reply.ip_header, sizeof(reply.ip_header)},
        {&reply.packet, sizeof(reply.packet)},
    };
    alignas(cmsghdr) uint8_t control[CMSG_SPACE(sizeof(timespec))];

    msghdr message{};
    message.msg_iov = parts;
    message.msg_iovlen = std::size(parts);
    message.msg_control = control;
    message.msg_controllen = sizeof(control);

    const ssize_t size = recvmsg(socket_fd, &message, MSG_TRUNC);
    if (size == -1) {
        if (errno != EAGAIN) {
            spdlog::debug("Pinger: Failed to receive ICMP reply: {}", std::strerror(errno));
        }
        return std::nullopt;
    }
    reply.size = static_cast<size_t>(size);
    reply.received_at = readReceiveTime(message);
    return reply;
}

bool isReplyTo(const EchoReply &reply, in_addr address, uint16_t id) {
    return reply.size == sizeof(reply.ip_header) + sizeof(reply.packet) &&
           reply.ip_header.ihl * sizeof(uint32_t) == sizeof(reply.ip_header) &&
           reply.ip_header.saddr == address.s_addr && reply.packet.header.un.echo.id == htons(id) &&
           calculateChecksum(reply.packet) == 0;
}

} // namespace

Pinger::Pinger(in_addr address)
    : address_(address), id_(static_cast<uint16_t>(getpid())), socket_fd_(openIcmpSocket()) {}

Pinger::~Pinger() {
    if (socket_fd_ != -1) {
        close(socket_fd_);
    }
}

void Pinger::update() {
    if (socket_fd_ == -1) {
        return;
    }
    receiveReplies();

    const auto now = Clock::now();
    if (now - last_reply_at_ >= REPLY_TIMEOUT) {
        round_trip_time_.reset();
    }
    if (now >= next_request_at_) {
        sendRequest();
        next_request_at_ = now + REQUEST_INTERVAL;
    }
}

void Pinger::receiveReplies() {
    for (int i = 0; i < MAX_REPLIES_PER_UPDATE; ++i) {
        const auto reply = receiveReply(socket_fd_);
        if (!reply) {
            return;
        }
        if (!isReplyTo(*reply, address_, id_)) {
            continue;
        }

        const auto sent_at = reply->packet.sent_at;
        const auto received_at = reply->received_at;
        if (sent_at > received_at || sent_at < received_at - REPLY_TIMEOUT) {
            continue;
        }
        round_trip_time_ = std::chrono::round<std::chrono::milliseconds>(received_at - sent_at);
        last_reply_at_ = Clock::now();
    }
}

void Pinger::sendRequest() {
    EchoPacket packet{};
    packet.header.type = ICMP_ECHO;
    packet.header.un.echo.id = htons(id_);
    packet.header.un.echo.sequence = htons(sequence_++);
    packet.sent_at = WallClock::now();
    packet.header.checksum = calculateChecksum(packet);

    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_addr = address_;

    const auto *target_address = reinterpret_cast<const sockaddr *>(&target);
    if (sendto(socket_fd_, &packet, sizeof(packet), 0, target_address, sizeof(target)) == -1) {
        spdlog::debug("Pinger: Failed to send ICMP request: {}", std::strerror(errno));
    }
}
