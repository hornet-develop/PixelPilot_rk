#ifndef CONFIG_HPP
#define CONFIG_HPP

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>

#include <spdlog/common.h>

static constexpr std::size_t MAX_OSD_WIDGET_ENTRIES = 256;
static constexpr std::size_t MAX_OSD_WIDGET_KEY_LENGTH = 64;

struct SystemConfig {
    std::string listen_address = "0.0.0.0";
    uint16_t listen_port = 5600;
    std::string socket_path;

    uint16_t screen_width = 0;
    uint16_t screen_height = 0;
    uint32_t screen_refresh_rate = 0;
    uint32_t target_frame_rate = 0;
    bool stretch_video = false;
    bool vsync = true;

    uint16_t wfb_port = 8003;
    uint16_t wan_port = 0;
    std::string wan_unit_address;
    spdlog::level::level_enum log_level = spdlog::level::info;

    bool screensaver_enabled = false;
    std::string screensaver_image;
};

struct DvrConfig {
    bool start = false;

    std::string file_template;

    bool osd = false;
    int bitrate = 8000000;
    int segment_time_min = 0;
    int min_free_mb = 200;
    bool require_mount = false;
};

struct OsdConfig {
    bool enabled = false;

    std::string config_path;
    uint32_t refresh_ms = 1000;

    std::unordered_map<std::string, bool> widget_enabled{};
};

struct RestreamConfig {
    std::string address = "0.0.0.0";
    uint16_t port = 5604;
    std::string socket_path;
};

struct Config {
    SystemConfig system;
    DvrConfig dvr;
    OsdConfig osd;
    RestreamConfig restream;
};

bool loadConfigFile(const std::filesystem::path &path, Config &config);

#endif