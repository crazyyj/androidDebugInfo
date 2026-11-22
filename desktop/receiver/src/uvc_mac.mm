#include "source.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

PixelFormat to_format(OSType t) {
    switch (t) {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
            return PixelFormat::NV12;
        case kCVPixelFormatType_422YpCbCr8_yuvs:
            return PixelFormat::YUY2;
        case kCVPixelFormatType_32BGRA:
            return PixelFormat::BGRA;
        default:
            return PixelFormat::Unknown;
    }
}

OSType to_cv_format(PixelFormat f) {
    switch (f) {
        case PixelFormat::NV12: return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        case PixelFormat::YUY2: return kCVPixelFormatType_422YpCbCr8_yuvs;
        case PixelFormat::BGRA: return kCVPixelFormatType_32BGRA;
        default: return 0;
    }
}

}  // namespace

@interface UvcSink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
  @public
    FrameSink sink;
    std::atomic<int64_t>* stamp;
}
@end

@implementation UvcSink
- (void)captureOutput:(AVCaptureOutput*)output
    didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
           fromConnection:(AVCaptureConnection*)connection {
    if (!sink) return;
    CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pb) return;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return;

    Frame f;
    f.data = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(pb));
    f.size = CVPixelBufferGetDataSize(pb);
    f.width = static_cast<int>(CVPixelBufferGetWidth(pb));
    f.height = static_cast<int>(CVPixelBufferGetHeight(pb));
    f.format = to_format(CVPixelBufferGetPixelFormatType(pb));
    f.pts_us = static_cast<int64_t>(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sampleBuffer)) * 1e6);
    sink(f);
    if (stamp) stamp->store(now_ms());

    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
}
@end

namespace {

class UvcMacSource : public ScreenSource {
public:
    explicit UvcMacSource(AVCaptureDevice* dev) : device_(dev) {
        caps_.name = [[dev localizedName] UTF8String] ?: "";
        caps_.uid = [[dev uniqueID] UTF8String] ?: "";
        build_modes();
    }

    ~UvcMacSource() override { stop(); }

    bool probe() override { return device_ != nil; }

    const Caps& caps() const override { return caps_; }

    bool alive() const override {
        if (!alive_.load()) return false;
        int64_t last = last_ms_.load();
        return last != 0 && now_ms() - last < 2000;
    }

    bool start(const VideoMode& want, FrameSink sink) override {
        if (session_) return false;

        NSError* err = nil;
        AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice:device_ error:&err];
        if (!input) return false;

        AVCaptureDeviceFormat* chosen = pick_format(want);
        if (!chosen) return false;

        AVCaptureSession* session = [[AVCaptureSession alloc] init];
        [session beginConfiguration];

        if (![session canAddInput:input]) {
            [session commitConfiguration];
            return false;
        }
        [session addInput:input];

        int fps = want.fps_max > 0 ? want.fps_max : 30;
        if ([device_ lockForConfiguration:&err]) {
            [device_ setActiveFormat:chosen];
            for (AVFrameRateRange* r in chosen.videoSupportedFrameRateRanges) {
                int lo = static_cast<int>(std::lround(r.minFrameRate));
                int hi = static_cast<int>(std::lround(r.maxFrameRate));
                if (fps < lo) fps = lo;
                if (fps > hi) fps = hi;
            }
            CMTime dur = CMTimeMake(1, fps);
            [device_ setActiveVideoMinFrameDuration:dur];
            [device_ setActiveVideoMaxFrameDuration:dur];
            [device_ unlockForConfiguration];
        }

        AVCaptureVideoDataOutput* out = [[AVCaptureVideoDataOutput alloc] init];
        OSType pf = to_cv_format(want.format);
        if (pf == 0) pf = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        out.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(pf)};
        out.alwaysDiscardsLateVideoFrames = YES;

        delegate_ = [[UvcSink alloc] init];
        delegate_->sink = std::move(sink);
        delegate_->stamp = &last_ms_;
        dispatch_queue_t q = dispatch_queue_create("uvc.frames", DISPATCH_QUEUE_SERIAL);
        [out setSampleBufferDelegate:delegate_ queue:q];

        if (![session canAddOutput:out]) {
            [session commitConfiguration];
            return false;
        }
        [session addOutput:out];
        [session commitConfiguration];

        session_ = session;
        alive_.store(true);
        last_ms_.store(now_ms());
        [session startRunning];
        return true;
    }

    void stop() override {
        if (!session_) return;
        alive_.store(false);
        last_ms_.store(0);
        [session_ stopRunning];
        session_ = nil;
        delegate_ = nil;
    }

private:
    AVCaptureDeviceFormat* pick_format(const VideoMode& want) {
        AVCaptureDeviceFormat* fallback = nil;
        for (AVCaptureDeviceFormat* f in [device_ formats]) {
            CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            if (want.width > 0 && want.height > 0) {
                if (d.width != want.width || d.height != want.height) continue;
            }
            if (!fallback) fallback = f;
            for (AVFrameRateRange* r in f.videoSupportedFrameRateRanges) {
                if (want.fps_max <= 0) return f;
                if (want.fps_max >= std::lround(r.minFrameRate) && want.fps_max <= std::lround(r.maxFrameRate)) {
                    return f;
                }
            }
        }
        return fallback;
    }

    void build_modes() {
        for (AVCaptureDeviceFormat* f in [device_ formats]) {
            if (![f.mediaType isEqualToString:AVMediaTypeVideo]) continue;
            CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
            for (AVFrameRateRange* r in f.videoSupportedFrameRateRanges) {
                VideoMode m;
                m.width = d.width;
                m.height = d.height;
                m.fps_min = static_cast<int>(std::lround(r.minFrameRate));
                m.fps_max = static_cast<int>(std::lround(r.maxFrameRate));
                m.format = PixelFormat::NV12;
                caps_.modes.push_back(m);
            }
        }
    }

    __strong AVCaptureDevice* device_ = nil;
    __strong AVCaptureSession* session_ = nil;
    __strong UvcSink* delegate_ = nil;
    Caps caps_;
    std::atomic<bool> alive_{false};
    std::atomic<int64_t> last_ms_{0};
};

}  // namespace

std::vector<std::unique_ptr<ScreenSource>> enumerate_uvc() {
    std::vector<std::unique_ptr<ScreenSource>> out;
    AVCaptureDeviceDiscoverySession* session = nil;
    if (@available(macOS 14.0, *)) {
        session = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeExternal ]
                                                                         mediaType:AVMediaTypeVideo
                                                                          position:AVCaptureDevicePositionUnspecified];
    } else {
        session = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeExternalUnknown ]
                                                                         mediaType:AVMediaTypeVideo
                                                                          position:AVCaptureDevicePositionUnspecified];
    }
    for (AVCaptureDevice* d in session.devices) {
        out.push_back(std::make_unique<UvcMacSource>(d));
    }
    return out;
}
