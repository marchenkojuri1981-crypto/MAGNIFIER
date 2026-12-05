#pragma once

#include <filesystem>
#include <string>

#include "tracking_manager.h"

enum class TrackingMode;

struct AppConfig {
    std::wstring source_monitor;
    std::wstring magnifier_monitor;
    float zoom{2.0f};
    TrackingMode mode;
    bool block_cursor{true};
    bool auto_launch{false};
    bool invert_colors{false};
    // Во сколько раз указатель мыши на экране лупы крупнее, чем при простом увеличении картинки.
    float pointer_scale{1.0f};
};

class Config {
public:
    Config();
    ~Config();

    bool Load();
    bool Save();

    AppConfig& Data() { return data_; }
    const AppConfig& Data() const { return data_; }

private:
    std::filesystem::path GetConfigPath() const;

    AppConfig data_;
};
