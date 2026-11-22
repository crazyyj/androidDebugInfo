#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "source.h"

namespace {

struct Stats {
    int frames = 0;
    int64_t bytes = 0;
    int64_t max_gap_us = 0;
    int64_t last_pts = -1;
    int gaps = 0;
    bool first = true;
    int w = 0, h = 0;
    PixelFormat fmt = PixelFormat::Unknown;
    int64_t t0 = 0, t1 = 0;
};

PixelFormat parse_fmt(const std::string& s) {
    if (s == "nv12") return PixelFormat::NV12;
    if (s == "yuy2") return PixelFormat::YUY2;
    if (s == "mjpeg") return PixelFormat::MJPEG;
    if (s == "bgra") return PixelFormat::BGRA;
    return PixelFormat::Unknown;
}

void print_caps(int idx, const Caps& c) {
    std::printf("[%d] %s\n    uid: %s\n", idx, c.name.c_str(), c.uid.c_str());
    std::vector<VideoMode> m = c.modes;
    std::sort(m.begin(), m.end(), [](const VideoMode& a, const VideoMode& b) {
        if (a.width != b.width) return a.width > b.width;
        if (a.height != b.height) return a.height > b.height;
        return a.fps_max > b.fps_max;
    });
    for (const auto& v : m) {
        std::printf("      %dx%d  %d-%dfps  %s\n", v.width, v.height, v.fps_min, v.fps_max,
                    format_name(v.format));
    }
}

}  // namespace

int main(int argc, char** argv) {
    bool list_only = false;
    int index = 0;
    int w = 0, h = 0, fps = 0, sec = 5;
    PixelFormat fmt = PixelFormat::Unknown;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : ""; };
        if (a == "--list") list_only = true;
        else if (a == "--index") index = std::atoi(next());
        else if (a == "--w") w = std::atoi(next());
        else if (a == "--h") h = std::atoi(next());
        else if (a == "--fps") fps = std::atoi(next());
        else if (a == "--fmt") fmt = parse_fmt(next());
        else if (a == "--sec") sec = std::atoi(next());
    }

    auto sources = enumerate_uvc();
    if (sources.empty()) {
        std::printf("no external video device found\n");
        return 1;
    }

    for (size_t i = 0; i < sources.size(); ++i) {
        print_caps(static_cast<int>(i), sources[i]->caps());
    }
    if (list_only) return 0;

    if (index < 0 || index >= static_cast<int>(sources.size())) {
        std::printf("bad index %d\n", index);
        return 2;
    }

    VideoMode want;
    want.width = w;
    want.height = h;
    want.fps_max = fps;
    want.fps_min = 1;
    want.format = fmt;

    Stats st;
    auto on_frame = [&st](const Frame& f) {
        if (st.first) {
            st.first = false;
            st.w = f.width;
            st.h = f.height;
            st.fmt = f.format;
            st.t0 = f.pts_us;
        }
        st.t1 = f.pts_us;
        st.frames++;
        st.bytes += static_cast<int64_t>(f.size);
        if (st.last_pts >= 0) {
            int64_t d = f.pts_us - st.last_pts;
            if (d > st.max_gap_us) st.max_gap_us = d;
            if (d > 500000) st.gaps++;
        }
        st.last_pts = f.pts_us;
    };

    if (!sources[index]->start(want, on_frame)) {
        std::printf("start failed on index %d\n", index);
        return 3;
    }

    int alive_checks = 0;
    for (int i = 0; i < sec * 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!sources[index]->alive()) {
            alive_checks++;
            if (alive_checks >= 3) {
                std::printf("stream lost\n");
                break;
            }
        } else {
            alive_checks = 0;
        }
    }
    sources[index]->stop();

    int64_t dur = st.t1 - st.t0;
    double measured = dur > 0 ? (st.frames - 1) * 1e6 / dur : 0.0;
    std::printf("\nframes=%d  dur=%.2fs  fps=%.1f  avg_frame=%lldB  max_gap=%.0fms  gaps=%d\n", st.frames,
                dur / 1e6, measured, st.frames ? st.bytes / st.frames : 0, st.max_gap_us / 1000.0, st.gaps);
    std::printf("frame=%dx%d %s\n", st.w, st.h, format_name(st.fmt));
    return 0;
}
