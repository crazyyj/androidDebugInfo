#pragma once
#include <memory>
#include <string>
#include <vector>

#include "frame.h"

struct VideoMode {
    int width = 0;
    int height = 0;
    int fps_min = 0;
    int fps_max = 0;
    PixelFormat format = PixelFormat::Unknown;
};

struct Caps {
    std::string name;
    std::string uid;
    std::vector<VideoMode> modes;
};

class ScreenSource {
public:
    virtual ~ScreenSource() = default;

    // Read-only check. Must not open the device or change device state.
    virtual bool probe() = 0;

    virtual const Caps& caps() const = 0;

    virtual bool start(const VideoMode& mode, FrameSink sink) = 0;
    virtual void stop() = 0;

    // True while frames are flowing. Cleared on unplug or stream end.
    virtual bool alive() const = 0;

    // True if activating this source reconfigures the USB device and drops
    // any other connection on the same port (QuickTime QT-config does this).
    virtual bool exclusive_usb() const { return false; }
};

std::vector<std::unique_ptr<ScreenSource>> enumerate_uvc();
