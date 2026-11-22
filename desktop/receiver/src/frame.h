#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>

enum class PixelFormat : uint8_t { NV12, YUY2, MJPEG, BGRA, Unknown };

struct Frame {
    const uint8_t* data = nullptr;
    size_t size = 0;
    PixelFormat format = PixelFormat::Unknown;
    int width = 0;
    int height = 0;
    int64_t pts_us = 0;
};

using FrameSink = std::function<void(const Frame&)>;

inline const char* format_name(PixelFormat f) {
    switch (f) {
        case PixelFormat::NV12: return "NV12";
        case PixelFormat::YUY2: return "YUY2";
        case PixelFormat::MJPEG: return "MJPEG";
        case PixelFormat::BGRA: return "BGRA";
        default: return "unknown";
    }
}
