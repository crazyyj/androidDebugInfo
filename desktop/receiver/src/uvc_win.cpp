#include "source.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string wstr_to_utf8(const WCHAR* s, UINT32 len) {
    if (!s || len == 0) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

PixelFormat from_guid(const GUID& g) {
    if (g == MFVideoFormat_NV12) return PixelFormat::NV12;
    if (g == MFVideoFormat_YUY2) return PixelFormat::YUY2;
    if (g == MFVideoFormat_MJPG) return PixelFormat::MJPEG;
    if (g == MFVideoFormat_RGB32) return PixelFormat::BGRA;
    return PixelFormat::Unknown;
}

void ensure_mf() {
    static bool once = [] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_FULL);
        return true;
    }();
    (void)once;
}

class UvcWinSource : public ScreenSource {
public:
    explicit UvcWinSource(IMFActivate* act) : activate_(act) {
        activate_->AddRef();

        UINT32 len = 0;
        WCHAR* v = nullptr;
        if (SUCCEEDED(activate_->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &v, &len))) {
            caps_.name = wstr_to_utf8(v, len);
            CoTaskMemFree(v);
        }
        if (SUCCEEDED(activate_->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &v, &len))) {
            caps_.uid = wstr_to_utf8(v, len);
            CoTaskMemFree(v);
        }
        scan_modes();
    }

    ~UvcWinSource() override {
        stop();
        activate_->Release();
    }

    bool probe() override { return activate_ != nullptr; }

    const Caps& caps() const override { return caps_; }

    bool alive() const override {
        if (!alive_.load()) return false;
        int64_t last = last_ms_.load();
        return last != 0 && now_ms() - last < 2000;
    }

    bool start(const VideoMode& want, FrameSink sink) override {
        if (reader_) return false;
        ensure_mf();

        IMFMediaSource* src = nullptr;
        if (FAILED(activate_->ActivateObject(IID_PPV_ARGS(&src)))) return false;

        IMFAttributes* attr = nullptr;
        MFCreateAttributes(&attr, 1);
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);

        IMFSourceReader* rd = nullptr;
        HRESULT hr = MFCreateSourceReaderFromMediaSource(src, attr, &rd);
        attr->Release();
        if (FAILED(hr)) {
            src->Release();
            return false;
        }

        bool picked = false;
        for (DWORD i = 0;; ++i) {
            IMFMediaType* mt = nullptr;
            if (rd->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &mt) != S_OK) break;

            UINT32 w = 0, h = 0;
            MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
            GUID sub{};
            mt->GetGUID(MF_MT_SUBTYPE, &sub);

            bool ok = (want.width <= 0 || static_cast<int>(w) == want.width) &&
                      (want.height <= 0 || static_cast<int>(h) == want.height) &&
                      (want.format == PixelFormat::Unknown || from_guid(sub) == want.format);

            if (ok && SUCCEEDED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt))) {
                width_ = static_cast<int>(w);
                height_ = static_cast<int>(h);
                format_ = from_guid(sub);
                picked = true;
                mt->Release();
                break;
            }
            mt->Release();
        }

        if (!picked) {
            rd->Release();
            src->Release();
            return false;
        }

        reader_ = rd;
        source_ = src;
        sink_ = std::move(sink);
        alive_.store(true);
        last_ms_.store(now_ms());
        running_.store(true);
        worker_ = std::thread(&UvcWinSource::loop, this);
        return true;
    }

    void stop() override {
        running_.store(false);
        if (worker_.joinable()) worker_.join();
        if (reader_) {
            reader_->Release();
            reader_ = nullptr;
        }
        if (source_) {
            source_->Shutdown();
            source_->Release();
            source_ = nullptr;
        }
        alive_.store(false);
        last_ms_.store(0);
    }

private:
    void scan_modes() {
        IMFMediaSource* src = nullptr;
        if (FAILED(activate_->ActivateObject(IID_PPV_ARGS(&src)))) return;

        IMFSourceReader* rd = nullptr;
        if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(src, nullptr, &rd))) {
            for (DWORD i = 0;; ++i) {
                IMFMediaType* mt = nullptr;
                if (rd->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &mt) != S_OK) break;

                UINT32 w = 0, h = 0, num = 0, den = 1;
                MFGetAttributeSize(mt, MF_MT_FRAME_SIZE, &w, &h);
                MFGetAttributeRatio(mt, MF_MT_FRAME_RATE, &num, &den);

                GUID sub{};
                mt->GetGUID(MF_MT_SUBTYPE, &sub);

                VideoMode m;
                m.width = static_cast<int>(w);
                m.height = static_cast<int>(h);
                m.fps_max = den ? static_cast<int>((num + den / 2) / den) : 0;
                m.fps_min = 1;
                m.format = from_guid(sub);
                caps_.modes.push_back(m);

                mt->Release();
            }
            rd->Release();
        }
        src->Release();
    }

    void loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (running_.load()) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            IMFSample* sample = nullptr;

            HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM) || (flags & MF_SOURCE_READERF_STREAMTICK)) {
                alive_.store(false);
                if (sample) sample->Release();
                if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                continue;
            }
            if (!sample) continue;

            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf))) {
                BYTE* p = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                    Frame f;
                    f.data = p;
                    f.size = len;
                    f.format = format_;
                    f.width = width_;
                    f.height = height_;
                    f.pts_us = ts / 10;
                    if (sink_) sink_(f);
                    last_ms_.store(now_ms());
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();
        }
        alive_.store(false);
        CoUninitialize();
    }

    IMFActivate* activate_ = nullptr;
    IMFMediaSource* source_ = nullptr;
    IMFSourceReader* reader_ = nullptr;
    FrameSink sink_;
    Caps caps_;
    int width_ = 0;
    int height_ = 0;
    PixelFormat format_ = PixelFormat::Unknown;
    std::atomic<bool> running_{false};
    std::atomic<bool> alive_{false};
    std::atomic<int64_t> last_ms_{0};
    std::thread worker_;
};

}  // namespace

std::vector<std::unique_ptr<ScreenSource>> enumerate_uvc() {
    ensure_mf();

    std::vector<std::unique_ptr<ScreenSource>> out;

    IMFAttributes* attr = nullptr;
    if (FAILED(MFCreateAttributes(&attr, 1))) return out;
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devs = nullptr;
    UINT32 count = 0;
    if (SUCCEEDED(MFEnumDeviceSources(attr, &devs, &count))) {
        for (UINT32 i = 0; i < count; ++i) {
            out.push_back(std::make_unique<UvcWinSource>(devs[i]));
            devs[i]->Release();
        }
        CoTaskMemFree(devs);
    }
    attr->Release();
    return out;
}
