// Peek for Windows — ultra-fast native Win32/D3D11/WGC/Media Foundation screen recorder.
//
// Win+Shift+R -> instant translucent overlay, drag a box (or Enter / click for
// whole screen) -> captures Frame #0 immediately (<5ms) via pre-started Windows
// Graphics Capture + zero-copy GPU ring buffer -> encodes asynchronously on the
// GPU's H.264 hardware encoder (Media Foundation) with gapless WASAPI system
// audio loopback -> Win+Shift+R stops, finalizes fragmented MP4 (~35ms), and
// copies the file straight to the clipboard for Ctrl+V.
//
// Single standalone native x64 executable (~200 KB), zero runtime dependencies.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define UNICODE
#define _UNICODE
#define COBJMACROS

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dwmapi.h>
#include <timeapi.h>
#include <avrt.h>

#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>

#include <roapi.h>
#include <winstring.h>
#include <inspectable.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "runtimeobject.lib")

using Microsoft::WRL::ComPtr;
namespace WGC = ABI::Windows::Graphics::Capture;
namespace WGDX = ABI::Windows::Graphics::DirectX;
namespace WGD3D = ABI::Windows::Graphics::DirectX::Direct3D11;
namespace WF = ABI::Windows::Foundation;

// ── Constants & Messages ─────────────────────────────────────────────────────

static const wchar_t* kDefaultFolder = L"D:\\Screen Recordings";
static const wchar_t* kMutexName     = L"Peek.WinShiftR";
static constexpr UINT IDI_PEEK       = 101;

static constexpr UINT WM_APP_TRAY          = WM_APP + 1;
static constexpr UINT WM_APP_RECORD_DONE   = WM_APP + 2;
static constexpr UINT WM_APP_TEST_START    = WM_APP + 3;
static constexpr UINT WM_APP_TEST_STOP     = WM_APP + 4;

static constexpr UINT IDM_RECORD    = 1001;
static constexpr UINT IDM_OPEN      = 1002;
static constexpr UINT IDM_EXIT      = 1003;
static constexpr UINT IDM_SYS_AUDIO = 1004;
static constexpr UINT IDM_MIC_AUDIO = 1005;
static constexpr int  HOTKEY_ID     = 1;

static bool LoadPrefBool(const wchar_t* name, bool defaultVal) {
    DWORD val = 0, sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Peek", name, RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val != 0;
    }
    return defaultVal;
}

static void SavePrefBool(const wchar_t* name, bool v) {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Peek", 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
        DWORD dw = v ? 1 : 0;
        RegSetValueExW(hk, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dw), sizeof(dw));
        RegCloseKey(hk);
    }
}

// ── High-resolution clock & logging ──────────────────────────────────────────

static LARGE_INTEGER g_qpcFreq = {};
static std::wstring  g_logPath;
static std::wstring  g_outFolder;
static std::mutex    g_logMtx;

static void InitClockAndPaths() {
    QueryPerformanceFrequency(&g_qpcFreq);
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    wchar_t* slash = wcsrchr(exePath, L'\\');
    if (slash) *(slash + 1) = L'\0';
    g_logPath = std::wstring(exePath) + L"Peek.log";

    // Prefer D:\Screen Recordings (matching original); fall back to Videos if D:\ does not exist.
    DWORD attr = GetFileAttributesW(L"D:\\");
    if (attr != INVALID_FILE_ATTRIBUTES) {
        g_outFolder = kDefaultFolder;
    } else {
        PWSTR videos = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Videos, 0, nullptr, &videos)) && videos) {
            g_outFolder = std::wstring(videos) + L"\\Screen Recordings";
            CoTaskMemFree(videos);
        } else {
            g_outFolder = std::wstring(exePath) + L"Recordings";
        }
    }
    SHCreateDirectoryExW(nullptr, g_outFolder.c_str(), nullptr);
}

static inline int64_t QpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

static inline int64_t QpcToHns(int64_t deltaTicks) {
    // Convert QPC ticks to 100-nanosecond units without overflow.
    int64_t sec = deltaTicks / g_qpcFreq.QuadPart;
    int64_t rem = deltaTicks % g_qpcFreq.QuadPart;
    return sec * 10000000LL + (rem * 10000000LL) / g_qpcFreq.QuadPart;
}

static inline double QpcToMs(int64_t deltaTicks) {
    return (double)deltaTicks * 1000.0 / (double)g_qpcFreq.QuadPart;
}

static void Logf(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1152];
    int n = snprintf(line, sizeof(line), "%04u-%02u-%02uT%02u:%02u:%02u.%03u %s\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
    if (n <= 0) return;

    std::lock_guard<std::mutex> lk(g_logMtx);
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, line, (DWORD)n, &written, nullptr);
        CloseHandle(h);
    }
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], len, nullptr, nullptr);
    return out;
}

static int GetMonitorRefreshRate(const wchar_t* deviceName) {
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(deviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
        return (int)dm.dmDisplayFrequency;
    }
    return 60;
}

// ── Shared GPU & Media Foundation Context (initialized & warmed once at startup) ──

struct SharedEngine {
    std::mutex initMtx;
    bool initialized = false;
    bool encoderWarmed = false;

    ComPtr<ID3D11Device>        d3dDev;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    UINT                        resetToken = 0;

    ComPtr<WGD3D::IDirect3DDevice>                winrtD3dDev;
    ComPtr<IGraphicsCaptureItemInterop>           wgcItemInterop;
    ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> wgcPoolStatics;
    ComPtr<IMMDeviceEnumerator>                   mmEnum;

    bool EnsureInitialized() {
        std::lock_guard<std::mutex> lk(initMtx);
        if (initialized) return true;

        int64_t t0 = QpcNow();
        RoInitialize(RO_INIT_MULTITHREADED);
        MFStartup(MF_VERSION);

        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            flags, nullptr, 0, D3D11_SDK_VERSION, &d3dDev, &fl, &d3dCtx);
        if (FAILED(hr)) {
            Logf("D3D11CreateDevice failed 0x%08X", hr);
            return false;
        }
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(d3dDev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        hr = MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr);
        if (SUCCEEDED(hr)) dxgiMgr->ResetDevice(d3dDev.Get(), resetToken);

        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(d3dDev.As(&dxgiDev))) {
            ComPtr<IInspectable> insp;
            if (SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDev.Get(), &insp))) {
                insp.As(&winrtD3dDev);
            }
        }

        HSTRING hsItem = nullptr;
        WindowsCreateString(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem,
            (UINT32)wcslen(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem), &hsItem);
        RoGetActivationFactory(hsItem, IID_PPV_ARGS(&wgcItemInterop));
        WindowsDeleteString(hsItem);

        HSTRING hsPool = nullptr;
        WindowsCreateString(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool,
            (UINT32)wcslen(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool), &hsPool);
        RoGetActivationFactory(hsPool, IID_PPV_ARGS(&wgcPoolStatics));
        WindowsDeleteString(hsPool);

        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&mmEnum));

        initialized = true;
        Logf("engine init %.1fms", QpcToMs(QpcNow() - t0));
        return true;
    }

    // One-time silent warm-up of the hardware H.264 MFT + AAC MFT in background at startup
    // so the very first real recording skips the cold DLL/driver load.
    void WarmUpEncoderOnce() {
        if (!EnsureInitialized()) return;
        {
            std::lock_guard<std::mutex> lk(initMtx);
            if (encoderWarmed) return;
            encoderWarmed = true;
        }
        int64_t t0 = QpcNow();
        wchar_t tmpPath[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmpPath);
        wcscat_s(tmpPath, L"Peek_warmup.mp4");
        DeleteFileW(tmpPath);

        ComPtr<IMFAttributes> attr;
        if (SUCCEEDED(MFCreateAttributes(&attr, 6))) {
            attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr.Get());
            attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
            attr->SetUINT32(MF_LOW_LATENCY, TRUE);
            attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
            attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_FMPEG4);

            ComPtr<IMFSinkWriter> writer;
            if (SUCCEEDED(MFCreateSinkWriterFromURL(tmpPath, nullptr, attr.Get(), &writer))) {
                ComPtr<IMFMediaType> outT, inT;
                MFCreateMediaType(&outT);
                outT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                outT->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                outT->SetUINT32(MF_MT_AVG_BITRATE, 2000000);
                outT->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                MFSetAttributeSize(outT.Get(), MF_MT_FRAME_SIZE, 128, 128);
                MFSetAttributeRatio(outT.Get(), MF_MT_FRAME_RATE, 60, 1);
                MFSetAttributeRatio(outT.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                outT->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
                DWORD vs = 0;
                if (SUCCEEDED(writer->AddStream(outT.Get(), &vs))) {
                    MFCreateMediaType(&inT);
                    inT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    inT->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                    inT->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                    MFSetAttributeSize(inT.Get(), MF_MT_FRAME_SIZE, 128, 128);
                    MFSetAttributeRatio(inT.Get(), MF_MT_FRAME_RATE, 60, 1);
                    MFSetAttributeRatio(inT.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                    writer->SetInputMediaType(vs, inT.Get(), nullptr);
                }
                // Warm AAC encoder MFT too
                ComPtr<IMFMediaType> aOut, aIn;
                MFCreateMediaType(&aOut);
                aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
                aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);
                DWORD as = 0;
                if (SUCCEEDED(writer->AddStream(aOut.Get(), &as))) {
                    MFCreateMediaType(&aIn);
                    aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                    aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                    aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                    aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                    aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                    aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                    aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
                    writer->SetInputMediaType(as, aIn.Get(), nullptr);
                }
                writer.Reset();
            }
        }
        DeleteFileW(tmpPath);
        Logf("encoder warmup %.1fms", QpcToMs(QpcNow() - t0));
    }
};

static SharedEngine g_engine;

// ── Agile WGC FrameArrived Callback ──────────────────────────────────────────

struct WgcFrameHandler : WF::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*, IInspectable*>, IAgileObject {
    std::atomic<ULONG> refs{1};
    std::function<void(WGC::IDirect3D11CaptureFramePool*)> onFrame;

    explicit WgcFrameHandler(std::function<void(WGC::IDirect3D11CaptureFramePool*)> cb) : onFrame(std::move(cb)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(WF::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*, IInspectable*>)) {
            *ppv = static_cast<WF::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*, IInspectable*>*>(this);
        } else if (riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<IAgileObject*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --refs; if (!r) delete this; return r; }

    HRESULT STDMETHODCALLTYPE Invoke(WGC::IDirect3D11CaptureFramePool* pool, IInspectable*) override {
        if (onFrame) onFrame(pool);
        return S_OK;
    }
};

// Creates the GPU crop + BGRA->NV12 processor (~20-60ms). The output size only describes the content;
// the real crop and target size are set per recording, so a monitor-sized one fits any selection.
static bool CreateConverter(int srcW, int srcH, int dstW, int dstH,
                            ComPtr<ID3D11VideoProcessorEnumerator>& vpenum, ComPtr<ID3D11VideoProcessor>& vp) {
    ComPtr<ID3D11VideoDevice> vdev;
    if (FAILED(g_engine.d3dDev.As(&vdev))) return false;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc = {};
    cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cdesc.InputWidth = (UINT)srcW;
    cdesc.InputHeight = (UINT)srcH;
    cdesc.OutputWidth = (UINT)dstW;
    cdesc.OutputHeight = (UINT)dstH;
    cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    return SUCCEEDED(vdev->CreateVideoProcessorEnumerator(&cdesc, &vpenum)) &&
           SUCCEEDED(vdev->CreateVideoProcessor(vpenum.Get(), 0, &vp));
}

// ── Pre-warmed WGC Capture Session (speculatively started on Win+Shift+R!) ───

struct WgcSession {
    HMONITOR hmon = nullptr;
    int monW = 0, monH = 0;

    ComPtr<WGC::IGraphicsCaptureItem>         item;
    ComPtr<WGC::IDirect3D11CaptureFramePool>  pool;
    ComPtr<WGC::IGraphicsCaptureSession>      session;
    EventRegistrationToken                    token = {};
    bool                                      tokenValid = false;

    std::mutex                                frameMtx;
    ComPtr<ID3D11Texture2D>                   latestFullTex; // full monitor BGRA texture
    uint64_t                                  frameSeq = 0;
    ComPtr<ID3D11VideoProcessorEnumerator>    vpenum;        // converter prepared for this monitor
    ComPtr<ID3D11VideoProcessor>              vp;
    std::condition_variable                   frameCv;

    // Optional VFR callback invoked when a new frame arrives during recording
    std::function<void(ID3D11Texture2D*, int64_t)> vfrCallback;
    std::atomic<bool>                         active{false};

    bool Start(HMONITOR targetMon) {
        if (!g_engine.EnsureInitialized() || !g_engine.wgcItemInterop || !g_engine.wgcPoolStatics) return false;
        int64_t t0 = QpcNow();
        hmon = targetMon;

        HRESULT hr = g_engine.wgcItemInterop->CreateForMonitor(targetMon, __uuidof(WGC::IGraphicsCaptureItem), (void**)&item);
        if (FAILED(hr) || !item) { Logf("WGC CreateForMonitor failed 0x%08X", hr); return false; }

        ABI::Windows::Graphics::SizeInt32 sz = {};
        item->get_Size(&sz);
        monW = sz.Width;
        monH = sz.Height;

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = monW; td.Height = monH; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        hr = g_engine.d3dDev->CreateTexture2D(&td, nullptr, &latestFullTex);
        if (FAILED(hr)) return false;

        hr = g_engine.wgcPoolStatics->CreateFreeThreaded(
            g_engine.winrtD3dDev.Get(),
            WGDX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
            2, sz, &pool);
        if (FAILED(hr) || !pool) { Logf("WGC CreateFreeThreaded failed 0x%08X", hr); return false; }

        hr = pool->CreateCaptureSession(item.Get(), &session);
        if (FAILED(hr) || !session) { Logf("WGC CreateCaptureSession failed 0x%08X", hr); return false; }

        ComPtr<WGC::IGraphicsCaptureSession2> s2;
        if (SUCCEEDED(session.As(&s2))) s2->put_IsCursorCaptureEnabled(TRUE);
        ComPtr<WGC::IGraphicsCaptureSession3> s3;
        if (SUCCEEDED(session.As(&s3))) s3->put_IsBorderRequired(FALSE);

        active = true;
        ComPtr<WgcFrameHandler> handler;
        handler.Attach(new WgcFrameHandler([this](WGC::IDirect3D11CaptureFramePool* p) {
            OnFrameArrived(p);
        }));
        hr = pool->add_FrameArrived(handler.Get(), &token);
        if (FAILED(hr)) { Logf("WGC add_FrameArrived failed 0x%08X", hr); return false; }
        tokenValid = true;

        hr = session->StartCapture();
        if (FAILED(hr)) { Logf("WGC StartCapture failed 0x%08X", hr); return false; }

        Logf("wgc start %dx%d %.1fms", monW, monH, QpcToMs(QpcNow() - t0));
        return true;
    }

    void OnFrameArrived(WGC::IDirect3D11CaptureFramePool* p) {
        if (!active.load(std::memory_order_relaxed)) return;
        ComPtr<WGC::IDirect3D11CaptureFrame> frame;
        // Drain to the most recent frame in the pool
        while (true) {
            ComPtr<WGC::IDirect3D11CaptureFrame> next;
            if (FAILED(p->TryGetNextFrame(&next)) || !next) break;
            frame = std::move(next);
        }
        if (!frame) return;

        ComPtr<WGD3D::IDirect3DSurface> surface;
        if (FAILED(frame->get_Surface(&surface)) || !surface) return;

        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        if (FAILED(surface.As(&access))) return;

        ComPtr<ID3D11Texture2D> srcTex;
        if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D), (void**)&srcTex)) || !srcTex) return;

        int64_t now = QpcNow();
        std::function<void(ID3D11Texture2D*, int64_t)> cb;
        {
            std::lock_guard<std::mutex> lk(frameMtx);
            if (!active) return;
            D3D11_TEXTURE2D_DESC sd = {};
            srcTex->GetDesc(&sd);
            if ((int)sd.Width == monW && (int)sd.Height == monH) {
                g_engine.d3dCtx->CopyResource(latestFullTex.Get(), srcTex.Get());
            } else {
                D3D11_BOX box = { 0, 0, 0, std::min((UINT)monW, sd.Width), std::min((UINT)monH, sd.Height), 1 };
                g_engine.d3dCtx->CopySubresourceRegion(latestFullTex.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);
            }
            frameSeq++;
            cb = vfrCallback;
        }
        frameCv.notify_all();
        if (cb) cb(latestFullTex.Get(), now);
    }

    bool WaitFirstFrame(int timeoutMs) {
        std::unique_lock<std::mutex> lk(frameMtx);
        return frameCv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [this] { return frameSeq > 0 || !active; }) && frameSeq > 0;
    }

    void CopyRegionTo(ID3D11Texture2D* dst, const RECT& rel) {
        std::lock_guard<std::mutex> lk(frameMtx);
        if (!latestFullTex) return;
        int w = rel.right - rel.left;
        int h = rel.bottom - rel.top;
        if (rel.left == 0 && rel.top == 0 && w == monW && h == monH) {
            g_engine.d3dCtx->CopyResource(dst, latestFullTex.Get());
        } else {
            UINT l = (UINT)std::max(0L, std::min(rel.left, (LONG)monW));
            UINT t = (UINT)std::max(0L, std::min(rel.top, (LONG)monH));
            UINT r = (UINT)std::max((LONG)l, std::min(rel.right, (LONG)monW));
            UINT b = (UINT)std::max((LONG)t, std::min(rel.bottom, (LONG)monH));
            D3D11_BOX box = { l, t, 0, r, b, 1 };
            g_engine.d3dCtx->CopySubresourceRegion(dst, 0, 0, 0, 0, latestFullTex.Get(), 0, &box);
        }
        g_engine.d3dCtx->Flush();
    }

    void Stop() {
        active = false;
        {
            std::lock_guard<std::mutex> lk(frameMtx);
            vfrCallback = nullptr;
        }
        frameCv.notify_all();
        if (pool && tokenValid) {
            pool->remove_FrameArrived(token);
            tokenValid = false;
        }
        ComPtr<WF::IClosable> c1, c2;
        if (session && SUCCEEDED(session.As(&c1))) c1->Close();
        if (pool && SUCCEEDED(pool.As(&c2))) c2->Close();
        session.Reset();
        pool.Reset();
        item.Reset();
        latestFullTex.Reset();
        vp.Reset();
        vpenum.Reset();
    }

    ~WgcSession() { Stop(); }
};

// ── Pre-warmed WASAPI Capture (System Audio Loopback OR Default Microphone) ──

static constexpr UINT32 kMixSampleRate = 48000;

struct WasapiCapture {
    ComPtr<IAudioClient>        client;
    ComPtr<IAudioCaptureClient> capture;
    UINT32                      srcRate = 48000;
    UINT32                      srcChannels = 2;
    UINT32                      srcBits = 32;
    bool                        isFloat = true;
    bool                        isLoopback = true;
    bool                        started = false;

    bool Start(bool loopback) {
        isLoopback = loopback;
        if (!g_engine.EnsureInitialized() || !g_engine.mmEnum) return false;
        int64_t t0 = QpcNow();

        EDataFlow flow = loopback ? eRender : eCapture;
        ComPtr<IMMDevice> dev;
        HRESULT hr = g_engine.mmEnum->GetDefaultAudioEndpoint(flow, eConsole, &dev);
        if (FAILED(hr) || !dev) {
            hr = g_engine.mmEnum->GetDefaultAudioEndpoint(flow, eMultimedia, &dev);
        }
        if (FAILED(hr) || !dev) {
            Logf("no default %s device (0x%08X)", loopback ? "speakers" : "mic", hr);
            return false;
        }
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
        if (FAILED(hr) || !client) return false;

        WAVEFORMATEX* pwfx = nullptr;
        hr = client->GetMixFormat(&pwfx);
        if (FAILED(hr) || !pwfx) return false;

        srcRate = pwfx->nSamplesPerSec;
        srcChannels = pwfx->nChannels;
        srcBits = pwfx->wBitsPerSample;
        isFloat = (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pwfx->cbSize >= 22) {
            auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx);
            isFloat = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
        }

        DWORD streamFlags = loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 1000000, 0, pwfx, nullptr);
        CoTaskMemFree(pwfx);
        if (FAILED(hr)) {
            Logf("WASAPI %s Initialize failed 0x%08X", loopback ? "loopback" : "mic", hr);
            client.Reset();
            return false;
        }
        hr = client->GetService(IID_PPV_ARGS(&capture));
        if (FAILED(hr)) { client.Reset(); return false; }

        hr = client->Start();
        if (FAILED(hr)) { capture.Reset(); client.Reset(); return false; }

        started = true;
        Logf("wasapi %s start %uHz %uch %ub %s %.1fms",
            loopback ? "sys" : "mic", srcRate, srcChannels, srcBits, isFloat ? "f32" : "pcm", QpcToMs(QpcNow() - t0));
        return true;
    }

    // Drain and discard any pre-recording buffered packets right before t0.
    void Flush() {
        if (!capture) return;
        UINT32 pkt = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&pkt)) && pkt > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            capture->ReleaseBuffer(frames);
        }
    }

    // Drain available WASAPI packets into interleaved 48kHz stereo float32 frames.
    void DrainToStereoFloat48k(std::deque<float>& out) const {
        if (!capture) return;
        UINT32 pkt = 0;
        while (SUCCEEDED(capture->GetNextPacketSize(&pkt)) && pkt > 0) {
            BYTE* src = nullptr;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            if (FAILED(capture->GetBuffer(&src, &numFrames, &flags, nullptr, nullptr))) break;

            UINT32 outFrames = (srcRate == kMixSampleRate)
                ? numFrames
                : (UINT32)(((uint64_t)numFrames * kMixSampleRate + srcRate / 2) / srcRate);

            if (outFrames > 0) {
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !src) {
                    out.insert(out.end(), (size_t)outFrames * 2, 0.0f);
                } else {
                    auto readSample = [&](UINT32 f, UINT32 ch) -> float {
                        size_t idx = (size_t)f * srcChannels + ch;
                        if (isFloat && srcBits == 32) {
                            return reinterpret_cast<const float*>(src)[idx];
                        } else if (!isFloat && srcBits == 16) {
                            return reinterpret_cast<const int16_t*>(src)[idx] / 32768.0f;
                        } else if (!isFloat && srcBits == 32) {
                            return (float)((double)reinterpret_cast<const int32_t*>(src)[idx] / 2147483648.0);
                        } else if (!isFloat && srcBits == 24) {
                            const BYTE* p = src + idx * 3;
                            int32_t v = (p[0] | (p[1] << 8) | (p[2] << 16));
                            if (v & 0x800000) v |= ~0xFFFFFF;
                            return (float)(v / 8388608.0);
                        }
                        return 0.0f;
                    };

                    if (srcRate == kMixSampleRate) {
                        for (UINT32 i = 0; i < numFrames; i++) {
                            float L = readSample(i, 0);
                            float R = (srcChannels == 1) ? L : readSample(i, 1);
                            out.push_back(L);
                            out.push_back(R);
                        }
                    } else {
                        // Linear interpolation resample to 48kHz stereo
                        double ratio = (double)srcRate / (double)kMixSampleRate;
                        for (UINT32 i = 0; i < outFrames; i++) {
                            double pos = i * ratio;
                            UINT32 i0 = (UINT32)pos;
                            UINT32 i1 = std::min(i0 + 1, numFrames - 1);
                            float frac = (float)(pos - i0);
                            if (i0 >= numFrames) { i0 = i1 = numFrames - 1; frac = 0.0f; }
                            float L = readSample(i0, 0) * (1.0f - frac) + readSample(i1, 0) * frac;
                            float R = (srcChannels == 1)
                                ? L
                                : (readSample(i0, 1) * (1.0f - frac) + readSample(i1, 1) * frac);
                            out.push_back(L);
                            out.push_back(R);
                        }
                    }
                }
            }
            capture->ReleaseBuffer(numFrames);
        }
    }

    void Stop() {
        if (client && started) client->Stop();
        started = false;
        capture.Reset();
        client.Reset();
    }

    ~WasapiCapture() { Stop(); }
};

// ── Encoder Creation & Hotkey-Time Preparation ───────────────────────────────

struct EncoderConfig {
    int  w = 0, h = 0, fps = 60;
    bool nv12 = true;
    bool fragmented = true;
    bool audio = false;
};

struct Encoder {
    ComPtr<IMFSinkWriter> writer;
    DWORD vStream = 0, aStream = 0;
    bool  hasAudio = false;
};

static bool CreateEncoder(const EncoderConfig& cfg, const std::wstring& path, Encoder& enc, std::string& errorMsg) {
    const int w = cfg.w, h = cfg.h;
    bool isHd = (w >= 1280 || h >= 720);

    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 8);
    attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, g_engine.dxgiMgr.Get());
    attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    attr->SetUINT32(MF_LOW_LATENCY, TRUE);
    attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE,
        cfg.fragmented ? MFTranscodeContainerType_FMPEG4 : MFTranscodeContainerType_MPEG4);

    HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr.Get(), &enc.writer);
    if (FAILED(hr)) {
        char buf[96]; snprintf(buf, sizeof(buf), "MFCreateSinkWriterFromURL failed (0x%08X)", hr);
        errorMsg = buf;
        return false;
    }

    // Video output: H.264 High profile, quality mode (80), exact fps
    uint64_t pixelsPerSec = (uint64_t)w * (uint64_t)h * (uint64_t)cfg.fps;
    UINT32 avgBitrate = (UINT32)std::min<uint64_t>(40000000ULL, std::max<uint64_t>(4000000ULL, pixelsPerSec / 12ULL));

    ComPtr<IMFMediaType> vOut;
    MFCreateMediaType(&vOut);
    vOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    vOut->SetUINT32(MF_MT_AVG_BITRATE, avgBitrate);
    vOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    vOut->SetUINT32(MF_MT_YUV_MATRIX, isHd ? MFVideoTransferMatrix_BT709 : MFVideoTransferMatrix_BT601);
    vOut->SetUINT32(MF_MT_VIDEO_PRIMARIES, isHd ? MFVideoPrimaries_BT709 : MFVideoPrimaries_SMPTE170M);
    vOut->SetUINT32(MF_MT_TRANSFER_FUNCTION, isHd ? MFVideoTransFunc_709 : MFVideoTransFunc_709);
    vOut->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    MFSetAttributeSize(vOut.Get(), MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(vOut.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
    MFSetAttributeRatio(vOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    vOut->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);

    hr = enc.writer->AddStream(vOut.Get(), &enc.vStream);
    if (FAILED(hr)) {
        char buf[96]; snprintf(buf, sizeof(buf), "AddStream(H264) failed (0x%08X)", hr);
        errorMsg = buf;
        return false;
    }

    ComPtr<IMFAttributes> encParams;
    MFCreateAttributes(&encParams, 4);
    encParams->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
    encParams->SetUINT32(CODECAPI_AVEncCommonQuality, 80);

    ComPtr<IMFMediaType> vIn;
    MFCreateMediaType(&vIn);
    vIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vIn->SetGUID(MF_MT_SUBTYPE, cfg.nv12 ? MFVideoFormat_NV12 : MFVideoFormat_RGB32);
    vIn->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (cfg.nv12) {
        vIn->SetUINT32(MF_MT_YUV_MATRIX, isHd ? MFVideoTransferMatrix_BT709 : MFVideoTransferMatrix_BT601);
        vIn->SetUINT32(MF_MT_VIDEO_PRIMARIES, isHd ? MFVideoPrimaries_BT709 : MFVideoPrimaries_SMPTE170M);
        vIn->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        vIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    }
    MFSetAttributeSize(vIn.Get(), MF_MT_FRAME_SIZE, w, h);
    MFSetAttributeRatio(vIn.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
    MFSetAttributeRatio(vIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    hr = enc.writer->SetInputMediaType(enc.vStream, vIn.Get(), encParams.Get());
    if (FAILED(hr)) hr = enc.writer->SetInputMediaType(enc.vStream, vIn.Get(), nullptr);
    if (FAILED(hr)) {
        char buf[96]; snprintf(buf, sizeof(buf), "SetInputMediaType failed (0x%08X)", hr);
        errorMsg = buf;
        return false;
    }

    // Audio stream: AAC 192kbps Stereo
    enc.hasAudio = false;
    if (cfg.audio) {
        const UINT32 rate = kMixSampleRate;
        ComPtr<IMFMediaType> aOut, aIn;
        MFCreateMediaType(&aOut);
        aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192 kbps
        if (SUCCEEDED(enc.writer->AddStream(aOut.Get(), &enc.aStream))) {
            MFCreateMediaType(&aIn);
            aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
            aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * 4);
            if (SUCCEEDED(enc.writer->SetInputMediaType(enc.aStream, aIn.Get(), nullptr))) {
                enc.hasAudio = true;
            }
        }
    }

    hr = enc.writer->BeginWriting();
    if (FAILED(hr)) {
        char buf[96]; snprintf(buf, sizeof(buf), "BeginWriting failed (0x%08X)", hr);
        errorMsg = buf;
        return false;
    }
    return true;
}

// Creating the hardware encoder costs ~0.3-0.5s (occasionally >1s) every time, and its size is
// fixed at creation. So the whole-screen encoder is built while the selector is open: recording
// the whole screen then uses it as is, and any other selection discards it.
struct PreparedEncoder {
    HMONITOR      mon = nullptr;
    EncoderConfig cfg;
    std::wstring  path;

    // Called by the recording's encoder thread. Waits for creation to finish; false means the caller
    // must create its own encoder (creation failed, or audio / pixel format turned out different).
    bool Take(bool nv12, bool audio, Encoder& out) {
        std::unique_lock<std::mutex> lk(mtx);
        cv.wait(lk, [this] { return created; });
        released = true;
        cv.notify_all();
        if (ok && cfg.nv12 == nv12 && cfg.audio == audio) {
            out = std::move(enc);
            return true;
        }
        enc = Encoder();
        DeleteFileW(path.c_str());
        return false;
    }

    // No-op once taken. Never blocks: the worker thread frees the encoder and deletes its file.
    void Abandon() {
        std::lock_guard<std::mutex> lk(mtx);
        if (released) return;
        released = abandoned = true;
        cv.notify_all();
    }

    void Work() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int64_t t0 = QpcNow();
        Encoder e;
        std::string err;
        bool good = false;
        bool skip;
        { std::lock_guard<std::mutex> lk(mtx); skip = abandoned; }
        if (!skip && g_engine.EnsureInitialized()) {
            good = CreateEncoder(cfg, path, e, err);
            Logf("encoder prepared %dx%d %.1fms%s%s", cfg.w, cfg.h, QpcToMs(QpcNow() - t0), good ? "" : " FAILED ", err.c_str());
        }
        bool cleanup;
        {
            std::unique_lock<std::mutex> lk(mtx);
            enc = std::move(e);
            ok = good;
            created = true;
            cv.notify_all();
            cv.wait(lk, [this] { return released; });
            cleanup = abandoned;
        }
        if (cleanup) {
            enc = Encoder();
            if (!skip) DeleteFileW(path.c_str());
        }
        CoUninitialize();
    }

private:
    std::mutex              mtx;
    std::condition_variable cv;
    Encoder                 enc;
    bool created = false, ok = false, released = false, abandoned = false;
};

// UI-thread owner of the current PreparedEncoder. Nothing here but Shutdown() waits for the encoder.
class EncoderPrewarm {
public:
    void Begin(HMONITOR mon, const EncoderConfig& cfg, const std::wstring& path) {
        Abandon();
        current = std::make_shared<PreparedEncoder>();
        current->mon = mon;
        current->cfg = cfg;
        current->path = path;
        // The new worker joins the previous one, so the UI thread never has to.
        auto prev = std::make_shared<std::thread>(std::move(worker));
        worker = std::thread([p = current, prev]() {
            if (prev->joinable()) prev->join();
            p->Work();
        });
    }

    // Hands over the prepared encoder if it fits this recording, otherwise discards it.
    std::shared_ptr<PreparedEncoder> Claim(HMONITOR mon, int w, int h, int fps, bool fragmented) {
        if (current && current->mon == mon && current->cfg.w == w && current->cfg.h == h &&
            current->cfg.fps == fps && current->cfg.fragmented == fragmented) {
            return std::move(current);
        }
        Abandon();
        return nullptr;
    }

    void Abandon() {
        if (current) current->Abandon();
        current.reset();
    }

    void Shutdown() {
        Abandon();
        if (worker.joinable()) worker.join();
    }

private:
    std::shared_ptr<PreparedEncoder> current;
    std::thread                      worker;
};

// ── Speculative Pre-Warm Bundle (started the instant Win+Shift+R is pressed) ─
// WGC, System Audio, and Mic start on 3 SEPARATE threads so clicking/Enter
// fast NEVER waits on audio initialization!

struct SpeculativeWarm {
    std::mutex mtx;
    std::thread wgcWorker;
    std::thread sysWorker;
    std::thread micWorker;
    std::unique_ptr<WgcSession> wgc;
    std::unique_ptr<WasapiCapture> sysAudio;
    std::unique_ptr<WasapiCapture> micAudio;
    HMONITOR mon = nullptr;
    std::atomic<bool> cancel{false};

    void Begin(HMONITOR targetMon, bool wantSys, bool wantMic) {
        Cancel();
        cancel = false;
        mon = targetMon;

        wgcWorker = std::thread([this, targetMon]() {
            RoInitialize(RO_INIT_MULTITHREADED);
            g_engine.EnsureInitialized();
            if (!cancel) {
                std::unique_ptr<WgcSession> w(new WgcSession());
                if (w->Start(targetMon)) {
                    CreateConverter(w->monW, w->monH, w->monW, w->monH, w->vpenum, w->vp);
                    std::lock_guard<std::mutex> lk(mtx);
                    if (cancel) w->Stop();
                    else wgc = std::move(w);
                }
            }
            RoUninitialize();
        });

        if (wantSys) {
            sysWorker = std::thread([this]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                g_engine.EnsureInitialized();
                if (!cancel) {
                    std::unique_ptr<WasapiCapture> a(new WasapiCapture());
                    if (a->Start(true)) {
                        std::lock_guard<std::mutex> lk(mtx);
                        if (cancel) a->Stop();
                        else sysAudio = std::move(a);
                    }
                }
                CoUninitialize();
            });
        }

        if (wantMic) {
            micWorker = std::thread([this]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                g_engine.EnsureInitialized();
                if (!cancel) {
                    std::unique_ptr<WasapiCapture> m(new WasapiCapture());
                    if (m->Start(false)) {
                        std::lock_guard<std::mutex> lk(mtx);
                        if (cancel) m->Stop();
                        else micAudio = std::move(m);
                    }
                }
                CoUninitialize();
            });
        }
    }

    std::unique_ptr<WgcSession> TakeWgc(HMONITOR targetMon) {
        if (wgcWorker.joinable()) wgcWorker.join();
        std::lock_guard<std::mutex> lk(mtx);
        if (wgc && wgc->hmon == targetMon) {
            return std::move(wgc);
        }
        if (wgc) { wgc->Stop(); wgc.reset(); }
        return nullptr;
    }

    std::unique_ptr<WasapiCapture> TakeSysAudio() {
        if (sysWorker.joinable()) sysWorker.join();
        std::lock_guard<std::mutex> lk(mtx);
        return std::move(sysAudio);
    }

    std::unique_ptr<WasapiCapture> TakeMicAudio() {
        if (micWorker.joinable()) micWorker.join();
        std::lock_guard<std::mutex> lk(mtx);
        return std::move(micAudio);
    }

    void Cancel() {
        cancel = true;
        if (wgcWorker.joinable()) wgcWorker.join();
        if (sysWorker.joinable()) sysWorker.join();
        if (micWorker.joinable()) micWorker.join();
        std::lock_guard<std::mutex> lk(mtx);
        if (wgc) { wgc->Stop(); wgc.reset(); }
        if (sysAudio) { sysAudio->Stop(); sysAudio.reset(); }
        if (micAudio) { micAudio->Stop(); micAudio.reset(); }
    }
};

// ── Decoupled Recording Session ──────────────────────────────────────────────

struct RecordingOptions {
    HMONITOR     hmon = nullptr;
    RECT         relRect = {};     // monitor-relative even-sized rect
    int          fps = 60;
    bool         fixedFramerate = true;
    bool         fragmented = true;
    bool         useDesktopDuplication = false;
    bool         recordSystemAudio = true;
    bool         recordMic = true;
    std::wstring outputPath;
};

struct QueuedVideo {
    ComPtr<ID3D11Texture2D> tex;
    int64_t ptsHns = 0;
    int64_t durHns = 0;
};

struct QueuedAudio {
    std::vector<int16_t> pcm;
    int64_t ptsHns = 0;
    int64_t durHns = 0;
};

struct PoolSlot {
    ComPtr<ID3D11Texture2D>               tex;
    ComPtr<ID3D11VideoProcessorOutputView> pov;
};

struct RecordingSession {
    RecordingOptions opts;
    std::unique_ptr<WgcSession>    wgc;
    std::unique_ptr<WasapiCapture> sysAudio;
    std::unique_ptr<WasapiCapture> micAudio;
    std::shared_ptr<PreparedEncoder> prepared; // set when the whole-screen encoder fits

    // Optional DXGI Desktop Duplication (--dd)
    ComPtr<IDXGIOutputDuplication> ddDupl;
    ComPtr<ID3D11Texture2D>        ddLatestTex;

    // Single-pass GPU Crop + BGRA->NV12 Video Processor (zero per-frame allocs!)
    ComPtr<ID3D11VideoDevice>              vdev;
    ComPtr<ID3D11VideoContext>             vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpenum;
    ComPtr<ID3D11VideoProcessor>           vp;
    ComPtr<ID3D11VideoProcessorInputView>  cachedPiv;
    ID3D11Texture2D*                       cachedPivTex = nullptr;
    bool                                   useNv12Pool = false;

    // GPU Texture Pool (textures are reused only when COM refcount == 1,
    // meaning the async hardware encoder has finished reading them!)
    std::mutex            poolMtx;
    std::vector<PoolSlot> texPool;
    size_t                maxPoolSlots = 48;
    size_t                basePoolSlots = 24;
    bool                  poolTrimmed = false;
    std::atomic<bool>     startupDrained{false}; // encoder is up and has caught up with the backlog

    // Inter-thread queues (Capture/Audio -> Async Encoder)
    std::mutex              qMtx;
    std::condition_variable qCv;
    std::deque<QueuedVideo> vQueue;
    std::deque<QueuedAudio> aQueue;
    bool                    videoDone = false;
    bool                    audioDone = false;

    std::atomic<bool>       stopping{false};
    int64_t                 t0Qpc = 0;
    int64_t                 tStopQpc = 0;
    std::atomic<uint64_t>   capturedFrames{0};
    std::atomic<uint64_t>   encodedFrames{0};
    std::atomic<uint64_t>   droppedFrames{0};

    std::thread             pacerThread;
    std::thread             audioThread;
    std::thread             encoderThread;

    HWND                    notifyHwnd = nullptr;
    std::string             errorMsg;

    bool InitVideoProcessor(int srcW, int srcH, int dstW, int dstH) {
        if (FAILED(g_engine.d3dDev.As(&vdev)) || FAILED(g_engine.d3dCtx.As(&vctx))) return false;
        if (!opts.useDesktopDuplication && wgc && wgc->vp) {
            vpenum = std::move(wgc->vpenum);
            vp = std::move(wgc->vp);
        } else if (!CreateConverter(srcW, srcH, dstW, dstH, vpenum, vp)) {
            return false;
        }

        // Crop directly inside the single GPU Blt pass!
        RECT srcRc = { opts.relRect.left, opts.relRect.top, opts.relRect.right, opts.relRect.bottom };
        RECT dstRc = { 0, 0, dstW, dstH };
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srcRc);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dstRc);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dstRc);

        // Match H.264 spec color space: BT.709 for HD (>=720p), BT.601 for SD
        bool isHd = (dstW >= 1280 || dstH >= 720);
        ComPtr<ID3D11VideoContext1> vctx1;
        if (SUCCEEDED(vctx.As(&vctx1))) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(),
                isHd ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs = {}; inCs.RGB_Range = 0;
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs = {}; outCs.YCbCr_Matrix = isHd ? 1 : 0; outCs.Nominal_Range = 1;
            vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCs);
            vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &outCs);
        }
        return true;
    }

    PoolSlot* AcquirePoolSlot() {
        std::lock_guard<std::mutex> lk(poolMtx);
        // Once the encoder has caught up, hand the startup backlog's extra VRAM back (one slot per
        // frame, once per recording so steady-state growth never thrashes).
        if (!poolTrimmed && startupDrained) {
            if (texPool.size() <= basePoolSlots) {
                poolTrimmed = true;
            } else {
                ID3D11Texture2D* t = texPool.back().tex.Get();
                t->AddRef();
                if (t->Release() == 1) texPool.pop_back();
            }
        }
        for (auto& s : texPool) {
            s.tex->AddRef();
            ULONG rc = s.tex->Release();
            if (rc == 1) return &s;
        }
        if (texPool.size() >= maxPoolSlots) return nullptr;

        int w = opts.relRect.right - opts.relRect.left;
        int h = opts.relRect.bottom - opts.relRect.top;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = useNv12Pool ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = useNv12Pool
            ? D3D11_BIND_RENDER_TARGET
            : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);

        PoolSlot slot;
        if (FAILED(g_engine.d3dDev->CreateTexture2D(&td, nullptr, &slot.tex))) return nullptr;
        if (useNv12Pool && vdev && vpenum) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(vdev->CreateVideoProcessorOutputView(slot.tex.Get(), vpenum.Get(), &ovd, &slot.pov))) {
                return nullptr;
            }
        }
        texPool.push_back(std::move(slot));
        return &texPool.back();
    }

    void BltSourceToSlot(ID3D11Texture2D* srcFullTex, PoolSlot* slot) {
        if (!srcFullTex || !slot) return;
        if (useNv12Pool && vp && vdev && vctx && slot->pov) {
            if (cachedPivTex != srcFullTex) {
                cachedPiv.Reset();
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd = {};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                if (SUCCEEDED(vdev->CreateVideoProcessorInputView(srcFullTex, vpenum.Get(), &ivd, &cachedPiv))) {
                    cachedPivTex = srcFullTex;
                }
            }
            if (cachedPiv) {
                D3D11_VIDEO_PROCESSOR_STREAM st = {};
                st.Enable = TRUE;
                st.pInputSurface = cachedPiv.Get();
                vctx->VideoProcessorBlt(vp.Get(), slot->pov.Get(), 0, 1, &st);
            }
        } else {
            D3D11_BOX box = { (UINT)opts.relRect.left, (UINT)opts.relRect.top, 0,
                              (UINT)opts.relRect.right, (UINT)opts.relRect.bottom, 1 };
            g_engine.d3dCtx->CopySubresourceRegion(slot->tex.Get(), 0, 0, 0, 0, srcFullTex, 0, &box);
        }
    }

    bool InitDesktopDuplication() {
        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(g_engine.d3dDev.As(&dxgiDev))) return false;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgiDev->GetAdapter(&adapter))) return false;

        for (UINT i = 0; ; i++) {
            ComPtr<IDXGIOutput> out;
            if (adapter->EnumOutputs(i, &out) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC desc = {};
            out->GetDesc(&desc);
            if (desc.Monitor == opts.hmon) {
                ComPtr<IDXGIOutput1> out1;
                if (SUCCEEDED(out.As(&out1)) && SUCCEEDED(out1->DuplicateOutput(g_engine.d3dDev.Get(), &ddDupl))) {
                    int mw = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
                    int mh = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
                    D3D11_TEXTURE2D_DESC td = {};
                    td.Width = mw; td.Height = mh; td.MipLevels = 1; td.ArraySize = 1;
                    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
                    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    g_engine.d3dDev->CreateTexture2D(&td, nullptr, &ddLatestTex);
                    return true;
                }
            }
        }
        return false;
    }

    std::mutex              audioReadyMtx;
    std::condition_variable audioReadyCv;
    bool                    audioReady = false;
    bool                    audioEnabled = false;

    bool Start(const RecordingOptions& ro, SpeculativeWarm* warm, HWND cbHwnd) {
        opts = ro;
        notifyHwnd = cbHwnd;
        int64_t tStartBegin = QpcNow();

        // Ensure engine is initialized on an MTA thread if not already initialized
        if (!g_engine.initialized) {
            std::thread ti([]() { g_engine.EnsureInitialized(); });
            ti.join();
        }
        if (!g_engine.initialized) {
            errorMsg = "Direct3D / Media Foundation init failed";
            return false;
        }

        // Grab pre-started WGC immediately (never blocks on WASAPI!)
        if (warm) {
            if (!opts.useDesktopDuplication) {
                wgc = warm->TakeWgc(opts.hmon);
            } else {
                // Release speculative WGC session when Desktop Duplication is explicitly requested
                auto unused = warm->TakeWgc(nullptr);
            }
        }

        // Start capture if not already running from speculative warm-up
        if (opts.useDesktopDuplication) {
            if (!InitDesktopDuplication()) {
                Logf("DD init failed, falling back to WGC");
                opts.useDesktopDuplication = false;
            }
        }
        if (!opts.useDesktopDuplication && !wgc) {
            wgc.reset(new WgcSession());
            if (!wgc->Start(opts.hmon)) {
                errorMsg = "Windows Graphics Capture failed to start";
                return false;
            }
        }

        // Ensure we have Frame #0 ready (0ms wait if WGC was pre-started on Win+Shift+R!)
        if (!opts.useDesktopDuplication && wgc && wgc->frameSeq == 0) {
            wgc->WaitFirstFrame(250);
        }

        // Initialize single-pass GPU Crop + BGRA->NV12 Video Processor (2.67x less VRAM, skips MF XVP!)
        int dstW = opts.relRect.right - opts.relRect.left;
        int dstH = opts.relRect.bottom - opts.relRect.top;
        int srcW = dstW, srcH = dstH;
        if (!opts.useDesktopDuplication && wgc) {
            srcW = wgc->monW;
            srcH = wgc->monH;
        } else if (ddLatestTex) {
            D3D11_TEXTURE2D_DESC sd = {};
            ddLatestTex->GetDesc(&sd);
            srcW = (int)sd.Width;
            srcH = (int)sd.Height;
        }
        useNv12Pool = InitVideoProcessor(srcW, srcH, dstW, dstH);

        // The pool must hold every frame captured until the encoder is ready, so allow ~2s of frames
        // (max 512 MB, allocated only as needed and trimmed once the encoder catches up). Pre-allocate
        // the first slots BEFORE EncoderLoop so VideoLoop never contends on CreateTexture2D during MFT init!
        size_t bytesPerFrame = useNv12Pool
            ? ((size_t)dstW * (size_t)dstH * 3 / 2)
            : ((size_t)dstW * (size_t)dstH * 4);
        maxPoolSlots = std::min<size_t>((size_t)opts.fps * 2, std::max<size_t>(16, (512ULL * 1024 * 1024) / std::max<size_t>(1, bytesPerFrame)));
        const size_t preAlloc = basePoolSlots = std::min<size_t>(maxPoolSlots, 24);
        texPool.reserve(maxPoolSlots);
        for (size_t i = 0; i < preAlloc; i++) {
            int w = dstW, h = dstH;
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = useNv12Pool ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = useNv12Pool ? D3D11_BIND_RENDER_TARGET : (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
            PoolSlot slot;
            if (SUCCEEDED(g_engine.d3dDev->CreateTexture2D(&td, nullptr, &slot.tex))) {
                if (useNv12Pool && vdev && vpenum) {
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd = {};
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    if (FAILED(vdev->CreateVideoProcessorOutputView(slot.tex.Get(), vpenum.Get(), &ovd, &slot.pov)))
                        break;
                }
                texPool.push_back(std::move(slot));
            }
        }

        // Stamp exact recording t0 IMMEDIATELY!
        t0Qpc = QpcNow();

        Logf("live in %.1fms (%dx%d %dfps %s %s pool=%zu/%zu)",
            QpcToMs(t0Qpc - tStartBegin),
            dstW, dstH, opts.fps,
            opts.useDesktopDuplication ? "DD" : "WGC",
            useNv12Pool ? "NV12" : "BGRA",
            texPool.size(), maxPoolSlots);

        // Launch Video Pacer / Capture Thread FIRST (captures Frame #0 at t=0ms!)
        pacerThread = std::thread([this]() { VideoLoop(); });

        // Launch Audio Thread (takes pre-warmed WASAPI or starts it asynchronously — never stalls Frame #0!)
        audioThread = std::thread([this, warm]() { AudioLoop(warm); });

        // Launch Encoder Thread (waits for audioRate, initializes IMFSinkWriter asynchronously, drains queues!)
        encoderThread = std::thread([this]() { EncoderLoop(); });

        return true;
    }

    void RequestStop() {
        tStopQpc = QpcNow();
        stopping.store(true, std::memory_order_release);
        qCv.notify_all();
    }

    void JoinAll() {
        if (pacerThread.joinable()) pacerThread.join();
        if (audioThread.joinable()) audioThread.join();
        if (encoderThread.joinable()) encoderThread.join();
        if (wgc) { wgc->Stop(); wgc.reset(); }
        if (sysAudio) { sysAudio->Stop(); sysAudio.reset(); }
        if (micAudio) { micAudio->Stop(); micAudio.reset(); }
        if (prepared) { prepared->Abandon(); prepared.reset(); } // no-op if the encoder thread took it
        cachedPiv.Reset();
        cachedPivTex = nullptr;
        vp.Reset();
        vpenum.Reset();
        vctx.Reset();
        vdev.Reset();
        ddDupl.Reset();
        ddLatestTex.Reset();
        texPool.clear();
    }

    ~RecordingSession() {
        stopping = true;
        qCv.notify_all();
        JoinAll();
    }

private:
    void PushVideoFrame(const ComPtr<ID3D11Texture2D>& tex, int64_t ptsHns, int64_t durHns) {
        {
            std::lock_guard<std::mutex> lk(qMtx);
            vQueue.push_back({ tex, ptsHns, durHns });
        }
        capturedFrames++;
        qCv.notify_one();
    }

    void VideoLoop() {
        DWORD taskIdx = 0;
        HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Capture", &taskIdx);
        timeBeginPeriod(1);

        const int64_t frameDurHns = 10000000LL / opts.fps;

        if (!opts.fixedFramerate && !opts.useDesktopDuplication && wgc) {
            // VFR mode: push every WGC arrival timestamped to real time
            int64_t lastPts = -1;
            {
                std::lock_guard<std::mutex> lk(wgc->frameMtx);
                wgc->vfrCallback = [&](ID3D11Texture2D* fullTex, int64_t nowQpc) {
                    if (stopping.load(std::memory_order_acquire)) return;
                    int64_t pts = std::max<int64_t>(0, QpcToHns(nowQpc - t0Qpc));
                    if (pts <= lastPts) pts = lastPts + 1;
                    lastPts = pts;
                    auto* slot = AcquirePoolSlot();
                    if (!slot) { droppedFrames++; return; }
                    {
                        std::lock_guard<std::mutex> flk(wgc->frameMtx);
                        BltSourceToSlot(fullTex, slot);
                    }
                    PushVideoFrame(slot->tex, pts, frameDurHns);
                };
            }
            // Grab initial frame #0 immediately
            auto* firstSlot = AcquirePoolSlot();
            if (firstSlot) {
                {
                    std::lock_guard<std::mutex> flk(wgc->frameMtx);
                    BltSourceToSlot(wgc->latestFullTex.Get(), firstSlot);
                }
                lastPts = 0;
                PushVideoFrame(firstSlot->tex, 0, frameDurHns);
            }
            while (!stopping.load(std::memory_order_acquire)) {
                Sleep(5);
            }
            {
                std::lock_guard<std::mutex> lk(wgc->frameMtx);
                wgc->vfrCallback = nullptr;
            }
        } else {
            // CFR mode: exact screen refresh rate, timed to real time via high-res waitable timer!
            HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!hTimer) hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

            int64_t frameIdx = 0;
            bool ddHasFrame = false;

            while (!stopping.load(std::memory_order_acquire)) {
                int64_t targetHns = frameIdx * frameDurHns;
                int64_t nowHns = QpcToHns(QpcNow() - t0Qpc);
                int64_t waitHns = targetHns - nowHns;

                if (waitHns > 5000) { // > 0.5 ms ahead
                    if (hTimer) {
                        LARGE_INTEGER due;
                        due.QuadPart = -waitHns; // relative 100ns
                        SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE);
                        WaitForSingleObject(hTimer, 50);
                    } else {
                        Sleep((DWORD)(waitHns / 10000));
                    }
                    if (stopping.load(std::memory_order_acquire)) break;
                }

                if (opts.useDesktopDuplication && ddDupl) {
                    DXGI_OUTDUPL_FRAME_INFO fi = {};
                    ComPtr<IDXGIResource> res;
                    HRESULT hr = ddDupl->AcquireNextFrame(0, &fi, &res);
                    if (SUCCEEDED(hr) && res) {
                        ComPtr<ID3D11Texture2D> src;
                        if (SUCCEEDED(res.As(&src))) {
                            g_engine.d3dCtx->CopyResource(ddLatestTex.Get(), src.Get());
                            ddHasFrame = true;
                        }
                        ddDupl->ReleaseFrame();
                    }
                }

                auto* slot = AcquirePoolSlot();
                if (!slot) {
                    droppedFrames++;
                    frameIdx++;
                    continue;
                }

                if (opts.useDesktopDuplication) {
                    if (ddHasFrame && ddLatestTex) {
                        BltSourceToSlot(ddLatestTex.Get(), slot);
                    }
                } else if (wgc) {
                    std::lock_guard<std::mutex> flk(wgc->frameMtx);
                    BltSourceToSlot(wgc->latestFullTex.Get(), slot);
                }

                PushVideoFrame(slot->tex, targetHns, frameDurHns);
                frameIdx++;
            }

            if (hTimer) CloseHandle(hTimer);
        }

        timeEndPeriod(1);
        if (avrt) AvRevertMmThreadCharacteristics(avrt);

        {
            std::lock_guard<std::mutex> lk(qMtx);
            videoDone = true;
        }
        qCv.notify_all();
    }

    void AudioLoop(SpeculativeWarm* warm) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD taskIdx = 0;
        HANDLE avrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

        // Take pre-warmed audio streams (or discard if user toggled off)
        if (warm) {
            auto preSys = warm->TakeSysAudio();
            auto preMic = warm->TakeMicAudio();
            if (opts.recordSystemAudio) sysAudio = std::move(preSys);
            else if (preSys) preSys->Stop();
            if (opts.recordMic) micAudio = std::move(preMic);
            else if (preMic) preMic->Stop();
        }

        // Start any requested stream that wasn't already pre-warmed (in parallel if both!)
        bool needSys = opts.recordSystemAudio && !sysAudio && !stopping.load(std::memory_order_acquire);
        bool needMic = opts.recordMic && !micAudio && !stopping.load(std::memory_order_acquire);
        if (needSys && needMic) {
            std::thread tm([this]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                std::unique_ptr<WasapiCapture> m(new WasapiCapture());
                if (m->Start(false)) micAudio = std::move(m);
                CoUninitialize();
            });
            std::unique_ptr<WasapiCapture> s(new WasapiCapture());
            if (s->Start(true)) sysAudio = std::move(s);
            tm.join();
        } else if (needSys) {
            std::unique_ptr<WasapiCapture> s(new WasapiCapture());
            if (s->Start(true)) sysAudio = std::move(s);
        } else if (needMic) {
            std::unique_ptr<WasapiCapture> m(new WasapiCapture());
            if (m->Start(false)) micAudio = std::move(m);
        }

        if (sysAudio) sysAudio->Flush();
        if (micAudio) micAudio->Flush();

        bool anyAudio = (sysAudio != nullptr) || (micAudio != nullptr);
        {
            std::lock_guard<std::mutex> lk(audioReadyMtx);
            audioEnabled = anyAudio;
            audioReady = true;
        }
        audioReadyCv.notify_all();

        if (!anyAudio) {
            if (avrt) AvRevertMmThreadCharacteristics(avrt);
            CoUninitialize();
            {
                std::lock_guard<std::mutex> lk(qMtx);
                audioDone = true;
            }
            qCv.notify_all();
            return;
        }

        // Clock-locked 48 kHz stereo real-time mixer (emits clean 10ms chunks synced to t0Qpc)
        const UINT32 rate = kMixSampleRate;
        const size_t chunkFrames = rate / 100; // 480 frames = 10ms
        const size_t maxRingSamples = (size_t)(rate / 12) * 2; // ~83ms anti-drift cap
        int64_t samplesEmitted = 0;

        std::deque<float> sysRing;
        std::deque<float> micRing;

        auto softLimitTo16 = [](float v) -> int16_t {
            // Transparent below 0.92; smooth soft knee above to prevent harsh clipping when mixing loud sys+mic
            if (v > 0.92f) v = 0.92f + 0.08f * tanhf((v - 0.92f) / 0.08f);
            else if (v < -0.92f) v = -0.92f + 0.08f * tanhf((v + 0.92f) / 0.08f);
            int iv = (int)(v * 32767.0f);
            if (iv > 32767) iv = 32767;
            if (iv < -32768) iv = -32768;
            return (int16_t)iv;
        };

        while (!stopping.load(std::memory_order_acquire)) {
            if (sysAudio) sysAudio->DrainToStereoFloat48k(sysRing);
            if (micAudio) micAudio->DrainToStereoFloat48k(micRing);

            // Prevent unbounded latency drift if a device's hardware clock runs slightly fast
            while (sysRing.size() > maxRingSamples) { sysRing.pop_front(); sysRing.pop_front(); }
            while (micRing.size() > maxRingSamples) { micRing.pop_front(); micRing.pop_front(); }

            int64_t elapsedHns = QpcToHns(QpcNow() - t0Qpc);
            int64_t expectedSamples = (elapsedHns * rate) / 10000000LL;
            int64_t deficit = expectedSamples - samplesEmitted;

            if (deficit >= (int64_t)chunkFrames) {
                size_t emitFrames = (size_t)deficit;
                QueuedAudio qa;
                qa.pcm.resize(emitFrames * 2);

                for (size_t i = 0; i < emitFrames; i++) {
                    float sL = 0.0f, sR = 0.0f;
                    if (sysRing.size() >= 2) {
                        sL = sysRing.front(); sysRing.pop_front();
                        sR = sysRing.front(); sysRing.pop_front();
                    }
                    float mL = 0.0f, mR = 0.0f;
                    if (micRing.size() >= 2) {
                        mL = micRing.front(); micRing.pop_front();
                        mR = micRing.front(); micRing.pop_front();
                    }
                    qa.pcm[i * 2 + 0] = softLimitTo16(sL + mL);
                    qa.pcm[i * 2 + 1] = softLimitTo16(sR + mR);
                }

                qa.ptsHns = (samplesEmitted * 10000000LL) / rate;
                qa.durHns = ((int64_t)emitFrames * 10000000LL) / rate;
                samplesEmitted += (int64_t)emitFrames;

                {
                    std::lock_guard<std::mutex> lk(qMtx);
                    aQueue.push_back(std::move(qa));
                }
                qCv.notify_one();
            } else {
                Sleep(5);
            }
        }

        if (avrt) AvRevertMmThreadCharacteristics(avrt);
        CoUninitialize();

        {
            std::lock_guard<std::mutex> lk(qMtx);
            audioDone = true;
        }
        qCv.notify_all();
    }

    void EncoderLoop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int64_t tInit0 = QpcNow();

        // Wait briefly for AudioLoop to report whether speakers exist + sample rate
        {
            std::unique_lock<std::mutex> lk(audioReadyMtx);
            audioReadyCv.wait(lk, [this] { return audioReady; });
        }

        Encoder enc;
        const bool usedPrepared = prepared && prepared->Take(useNv12Pool, audioEnabled, enc);
        EncoderConfig cfg;
        cfg.w = opts.relRect.right - opts.relRect.left;
        cfg.h = opts.relRect.bottom - opts.relRect.top;
        cfg.fps = opts.fps;
        cfg.nv12 = useNv12Pool;
        cfg.fragmented = opts.fragmented;
        cfg.audio = audioEnabled;

        if (!usedPrepared && !CreateEncoder(cfg, opts.outputPath, enc, errorMsg)) {
            stopping = true;
            Logf("encoder setup failed: %s", errorMsg.c_str());
            CoUninitialize();
            if (notifyHwnd) PostMessageW(notifyHwnd, WM_APP_RECORD_DONE, 0, 0);
            return;
        }
        ComPtr<IMFSinkWriter>& writer = enc.writer;
        const DWORD vStream = enc.vStream, aStream = enc.aStream;
        const bool hasAudio = enc.hasAudio;
        size_t buffered;
        { std::lock_guard<std::mutex> lk(qMtx); buffered = vQueue.size(); }
        Logf("encoder ready %.1fms (buffered=%zu%s)", QpcToMs(QpcNow() - tInit0), buffered, usedPrepared ? " prepared" : "");

        while (true) {
            QueuedVideo qv;
            QueuedAudio qa;
            bool doVideo = false, doAudio = false;

            {
                std::unique_lock<std::mutex> lk(qMtx);
                qCv.wait(lk, [this] {
                    return !vQueue.empty() || !aQueue.empty() || (videoDone && audioDone);
                });

                if (vQueue.empty() && aQueue.empty() && videoDone && audioDone) break;

                // Interleave video & audio chronologically so fMP4 fragments stay aligned
                if (!vQueue.empty() && !aQueue.empty()) {
                    if (vQueue.front().ptsHns <= aQueue.front().ptsHns) {
                        qv = std::move(vQueue.front()); vQueue.pop_front(); doVideo = true;
                    } else {
                        qa = std::move(aQueue.front()); aQueue.pop_front(); doAudio = true;
                    }
                } else if (!vQueue.empty()) {
                    qv = std::move(vQueue.front()); vQueue.pop_front(); doVideo = true;
                } else if (!aQueue.empty()) {
                    qa = std::move(aQueue.front()); aQueue.pop_front(); doAudio = true;
                }
                if (vQueue.empty()) startupDrained = true;
            }

            if (doVideo && qv.tex) {
                ComPtr<IMFSample> sample;
                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(MFCreateSample(&sample)) &&
                    SUCCEEDED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), qv.tex.Get(), 0, FALSE, &buf))) {
                    ComPtr<IMF2DBuffer> buf2d;
                    DWORD len = 0;
                    if (SUCCEEDED(buf.As(&buf2d)) && SUCCEEDED(buf2d->GetContiguousLength(&len))) {
                        buf->SetCurrentLength(len);
                    }
                    sample->AddBuffer(buf.Get());
                    sample->SetSampleTime(qv.ptsHns);
                    sample->SetSampleDuration(qv.durHns);
                    HRESULT hr = writer->WriteSample(vStream, sample.Get());
                    if (SUCCEEDED(hr)) encodedFrames++;
                }
            } else if (doAudio && hasAudio && !qa.pcm.empty()) {
                DWORD bytes = (DWORD)(qa.pcm.size() * sizeof(int16_t));
                ComPtr<IMFSample> sample;
                ComPtr<IMFMediaBuffer> buf;
                if (SUCCEEDED(MFCreateSample(&sample)) && SUCCEEDED(MFCreateMemoryBuffer(bytes, &buf))) {
                    BYTE* dst = nullptr;
                    if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr))) {
                        memcpy(dst, qa.pcm.data(), bytes);
                        buf->Unlock();
                        buf->SetCurrentLength(bytes);
                        sample->AddBuffer(buf.Get());
                        sample->SetSampleTime(qa.ptsHns);
                        sample->SetSampleDuration(qa.durHns);
                        writer->WriteSample(aStream, sample.Get());
                    }
                }
            }
        }

        int64_t tFin0 = QpcNow();
        HRESULT hrFin = writer->Finalize();
        int64_t tFin1 = QpcNow();
        writer.Reset();
        int64_t tRel1 = QpcNow();

        if (FAILED(hrFin)) {
            char buf[96]; snprintf(buf, sizeof(buf), "Finalize failed (0x%08X)", hrFin);
            errorMsg = buf;
        }
        Logf("finalize=%.1fms release=%.1fms stop_to_disk=%.1fms frames=%llu/%llu dropped=%llu",
            QpcToMs(tFin1 - tFin0),
            QpcToMs(tRel1 - tFin1),
            tStopQpc ? QpcToMs(tRel1 - tStopQpc) : 0.0,
            (unsigned long long)encodedFrames.load(),
            (unsigned long long)capturedFrames.load(),
            (unsigned long long)droppedFrames.load());

        CoUninitialize();
        if (notifyHwnd) PostMessageW(notifyHwnd, WM_APP_RECORD_DONE, 0, 0);
    }
};

// ── UI: Recording Border Frame (persistent HWND, WDA_EXCLUDEFROMCAPTURE set once) ──

class BorderWindow {
public:
    HWND hwnd = nullptr;
    COLORREF color = RGB(235, 52, 52);

    void Create(HINSTANCE hInst) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"Peek.Border";
        RegisterClassExW(&wc);

        hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
            wc.lpszClassName, L"", WS_POPUP,
            0, 0, 100, 100, nullptr, nullptr, hInst, this);
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    }

    void ShowRect(const RECT& area, COLORREF c) {
        if (!hwnd) return;
        color = c;
        // Pad 3px outside the recorded area, clamped inside the monitor edge
        HMONITOR hm = MonitorFromRect(&area, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(hm, &mi);

        RECT r;
        r.left   = std::max(mi.rcMonitor.left, area.left - 3);
        r.top    = std::max(mi.rcMonitor.top, area.top - 3);
        r.right  = std::min(mi.rcMonitor.right, area.right + 3);
        r.bottom = std::min(mi.rcMonitor.bottom, area.bottom + 3);
        int w = r.right - r.left;
        int h = r.bottom - r.top;
        if (w < 6 || h < 6) return;

        // Hollow 2px border region: DWM only composites 4 tiny 2px edges (0% CPU, zero colorkey scan!)
        HRGN outer = CreateRectRgn(0, 0, w, h);
        HRGN inner = CreateRectRgn(2, 2, w - 2, h - 2);
        CombineRgn(outer, outer, inner, RGN_DIFF);
        DeleteObject(inner);

        SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetWindowRgn(hwnd, outer, TRUE); // OS owns outer
        InvalidateRect(hwnd, nullptr, TRUE);
    }

    void Hide() {
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
    }

private:
    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<BorderWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            HBRUSH br = CreateSolidBrush(self->color);
            FillRect(dc, &ps.rcPaint, br);
            DeleteObject(br);
            EndPaint(h, &ps);
            return 0;
        }
        if (msg == WM_ERASEBKGND) return 1;
        return DefWindowProcW(h, msg, wp, lp);
    }
};

// ── UI: Instant Translucent Pill Label (hints / dimensions) ──────────────────

class PillWindow {
public:
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    std::wstring text;

    void Create(HINSTANCE hInst) {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"Peek.Pill";
        RegisterClassExW(&wc);

        font = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
            wc.lpszClassName, L"", WS_POPUP,
            0, 0, 10, 10, nullptr, nullptr, hInst, this);
        SetLayeredWindowAttributes(hwnd, 0, 225, LWA_ALPHA);
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    }

    void ShowAt(const std::wstring& t, int x, int y) {
        if (!hwnd) return;
        text = t;
        HDC dc = GetDC(hwnd);
        HGDIOBJ old = SelectObject(dc, font);
        SIZE sz = {};
        GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &sz);
        SelectObject(dc, old);
        ReleaseDC(hwnd, dc);

        int w = sz.cx + 20;
        int h = sz.cy + 10;
        SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(hwnd, nullptr, TRUE);
    }

    void Hide() {
        if (hwnd) ShowWindow(hwnd, SW_HIDE);
    }

    ~PillWindow() {
        if (font) DeleteObject(font);
    }

private:
    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<PillWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc; GetClientRect(h, &rc);
            HBRUSH bg = CreateSolidBrush(RGB(20, 20, 22));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            HGDIOBJ old = SelectObject(dc, self->font);
            DrawTextW(dc, self->text.c_str(), (int)self->text.size(), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dc, old);
            EndPaint(h, &ps);
            return 0;
        }
        if (msg == WM_ERASEBKGND) return 1;
        return DefWindowProcW(h, msg, wp, lp);
    }
};

// ── UI: Instant Live Translucent Area Selector (<2ms open, <0.5ms drag!) ─────

class SelectorOverlay {
public:
    HWND hwnd = nullptr;
    BorderWindow* border = nullptr;
    PillWindow* pill = nullptr;
    bool visible = false;
    bool dragging = false;
    POINT startPt = {};
    RECT virt = {};
    RECT box = {}; // screen coords

    std::function<void(bool accepted, RECT chosen)> onFinished;

    void Create(HINSTANCE hInst, BorderWindow* b, PillWindow* p) {
        border = b;
        pill = p;

        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        wc.lpszClassName = L"Peek.Selector";
        RegisterClassExW(&wc);

        hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            wc.lpszClassName, L"", WS_POPUP,
            0, 0, 100, 100, nullptr, nullptr, hInst, this);
        // Invisible to WGC/DXGI capture -> ZERO teardown wait when hiding!
        // Note: SetLayeredWindowAttributes MUST be called before SetWindowDisplayAffinity on WS_EX_LAYERED windows.
        SetLayeredWindowAttributes(hwnd, 0, 110, LWA_ALPHA);
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    }

    void Open() {
        virt.left   = GetSystemMetrics(SM_XVIRTUALSCREEN);
        virt.top    = GetSystemMetrics(SM_YVIRTUALSCREEN);
        virt.right  = virt.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        virt.bottom = virt.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        dragging = false;
        box = {};
        visible = true;

        SetWindowRgn(hwnd, nullptr, FALSE);
        SetWindowPos(hwnd, HWND_TOPMOST, virt.left, virt.top,
            virt.right - virt.left, virt.bottom - virt.top, SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);

        // Show hint pill on the primary monitor
        HMONITOR hm = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(hm, &mi);
        pill->ShowAt(L"Drag to record an area  \x00B7  Enter or click for the whole screen  \x00B7  Esc to cancel",
            mi.rcMonitor.left + 24, mi.rcMonitor.top + 24);
        border->Hide();
    }

    void Close(bool accepted, RECT chosen) {
        if (!visible) return;
        visible = false;
        dragging = false;
        ReleaseCapture();
        ShowWindow(hwnd, SW_HIDE);
        pill->Hide();
        if (!accepted) border->Hide();
        if (onFinished) onFinished(accepted, chosen);
    }

private:
    void UpdateDrag(POINT curScreen) {
        box.left   = std::min(startPt.x, curScreen.x);
        box.top    = std::min(startPt.y, curScreen.y);
        box.right  = std::max(startPt.x, curScreen.x);
        box.bottom = std::max(startPt.y, curScreen.y);

        int bw = box.right - box.left;
        int bh = box.bottom - box.top;
        if (bw > 2 && bh > 2) {
            // Punch a clean transparent cutout in the dark dim layer (hardware DWM composited!)
            int vw = virt.right - virt.left;
            int vh = virt.bottom - virt.top;
            HRGN full = CreateRectRgn(0, 0, vw, vh);
            HRGN hole = CreateRectRgn(box.left - virt.left, box.top - virt.top,
                                      box.right - virt.left, box.bottom - virt.top);
            CombineRgn(full, full, hole, RGN_DIFF);
            DeleteObject(hole);
            SetWindowRgn(hwnd, full, TRUE);

            border->ShowRect(box, RGB(255, 255, 255));
            wchar_t lbl[64];
            swprintf_s(lbl, L"%d \x00D7 %d", bw & ~1, bh & ~1);
            pill->ShowAt(lbl, box.left, std::max((int)virt.top, (int)box.top - 36));
        }
    }

    static RECT MonitorBoundsAtCursor() {
        POINT pt = {};
        GetCursorPos(&pt);
        HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(hm, &mi);
        return mi.rcMonitor;
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<SelectorOverlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);

        switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            HBRUSH br = CreateSolidBrush(RGB(0, 0, 0));
            FillRect(dc, &ps.rcPaint, br);
            DeleteObject(br);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
        case WM_LBUTTONDOWN: {
            GetCursorPos(&self->startPt);
            self->box = { self->startPt.x, self->startPt.y, self->startPt.x, self->startPt.y };
            self->dragging = true;
            SetCapture(h);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (self->dragging) {
                POINT pt = {};
                GetCursorPos(&pt);
                self->UpdateDrag(pt);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (!self->dragging) return 0;
            POINT pt = {};
            GetCursorPos(&pt);
            self->UpdateDrag(pt);
            int bw = self->box.right - self->box.left;
            int bh = self->box.bottom - self->box.top;
            if (bw < 8 || bh < 8) {
                self->Close(true, MonitorBoundsAtCursor());
            } else {
                self->Close(true, self->box);
            }
            return 0;
        }
        case WM_RBUTTONDOWN:
            self->Close(false, {});
            return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                self->Close(false, {});
                return 0;
            } else if (wp == VK_RETURN) {
                self->Close(true, MonitorBoundsAtCursor());
                return 0;
            }
            break;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

// ── Test-only 60fps Animation Window (--anim) ────────────────────────────────

static void RunAnimationThread(std::atomic<bool>* stopFlag) {
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_ERASEBKGND) return 1;
        return DefWindowProcW(h, msg, wp, lp);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Peek.Anim";
    RegisterClassExW(&wc);

    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP | WS_VISIBLE,
        200, 200, 900, 500, nullptr, nullptr, wc.hInstance, nullptr);

    HFONT font = CreateFontW(-52, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Consolas");

    HDC hdcWin = GetDC(hw);
    HDC hdcMem = CreateCompatibleDC(hdcWin);
    HBITMAP hbm = CreateCompatibleBitmap(hdcWin, 900, 500);
    HGDIOBJ oldBm = SelectObject(hdcMem, hbm);
    HGDIOBJ oldFont = SelectObject(hdcMem, font);
    SetBkMode(hdcMem, TRANSPARENT);
    SetTextColor(hdcMem, RGB(255, 40, 40));

    HBRUSH blackBr = CreateSolidBrush(RGB(0, 0, 0));
    HBRUSH whiteBr = CreateSolidBrush(RGB(255, 255, 255));

    timeBeginPeriod(1);
    int64_t t0 = QpcNow();
    int n = 0;

    while (!stopFlag->load(std::memory_order_relaxed)) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        DwmFlush();
        n++;
        double sec = QpcToMs(QpcNow() - t0) / 1000.0;
        int x = ((int)(sec * 600.0)) % (900 - 60);

        RECT full = { 0, 0, 900, 500 };
        FillRect(hdcMem, &full, blackBr);
        RECT bar = { x, 0, x + 60, 500 };
        FillRect(hdcMem, &bar, whiteBr);
        wchar_t txt[64];
        swprintf_s(txt, L"%d  %.3f", n, sec);
        TextOutW(hdcMem, 20, 20, txt, (int)wcslen(txt));
        BitBlt(hdcWin, 0, 0, 900, 500, hdcMem, 0, 0, SRCCOPY);
    }

    timeEndPeriod(1);
    DeleteObject(blackBr);
    DeleteObject(whiteBr);
    SelectObject(hdcMem, oldFont);
    SelectObject(hdcMem, oldBm);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    ReleaseDC(hw, hdcWin);
    DeleteObject(font);
    DestroyWindow(hw);
}

// ── Tray Icon Creation (anti-aliased, drawn at the exact tray size) ──────────

struct Rgba { float r, g, b, a; }; // 0-255 color, 0-1 alpha

static HICON CreateIconFromShader(int S, const std::function<Rgba(int x, int y)>& shade) {
    BITMAPV5HEADER bi = {};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = S;
    bi.bV5Height = -S; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    uint32_t* px = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, (BITMAPINFO*)&bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0);
    HBITMAP hMask = CreateBitmap(S, S, 1, 1, nullptr);
    ReleaseDC(nullptr, hdc);

    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            const Rgba c = shade(x, y);
            // Premultiplied BGRA
            px[y * S + x] = ((uint32_t)(c.a * 255.0f) << 24) |
                            ((uint32_t)(c.r * c.a) << 16) |
                            ((uint32_t)(c.g * c.a) << 8) |
                            ((uint32_t)(c.b * c.a));
        }
    }

    ICONINFO ii = {};
    ii.fIcon = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask = hMask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return icon;
}

static float Clamp01(float v) { return std::max(0.0f, std::min(1.0f, v)); }

// Recording / saving: solid dot with a white ring.
static HICON CreateDotIcon(BYTE r, BYTE g, BYTE b) {
    const int S = GetSystemMetrics(SM_CXSMICON);
    return CreateIconFromShader(S, [=](int x, int y) {
        const float half = S / 2.0f;
        const float dist = hypotf(x + 0.5f - half, y + 0.5f - half);
        const float t = Clamp01(half * 0.8f - dist + 0.5f);
        return Rgba{ 255.0f + (r - 255.0f) * t, 255.0f + (g - 255.0f) * t, 255.0f + (b - 255.0f) * t,
                     Clamp01(half - dist) };
    });
}

static bool TaskbarIsLight() {
    DWORD val = 0, sz = sizeof(val);
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS && val != 0;
}

// Idle: the app icon's brackets + red dot without its dark plate, filling the whole tray slot.
// (The plate and its margins left the glyph only half the slot, and vanished on a dark taskbar.)
static HICON CreateIdleIcon() {
    const int   S = GetSystemMetrics(SM_CXSMICON);
    const float ink = TaskbarIsLight() ? 30.0f : 255.0f;
    return CreateIconFromShader(S, [=](int x, int y) {
        // Unit coordinates: the slot spans -1..1; symmetric, so work in one quadrant.
        const float half = S / 2.0f;
        const float px = fabsf(x + 0.5f - half) / half, py = fabsf(y + 0.5f - half) / half;
        const float stroke = 0.105f, edge = 1.0f - stroke, radius = 0.42f, gap = 0.42f, dot = 0.42f;

        float d; // distance to the bracket's center line
        if (px < gap && py >= px)      d = hypotf(px - gap, py - edge);
        else if (py < gap && px >= py) d = hypotf(px - edge, py - gap);
        else {
            const float qx = px - (edge - radius), qy = py - (edge - radius);
            d = fabsf(hypotf(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - radius);
        }
        const float bracket = Clamp01((stroke - d) * half + 0.5f);
        const float center  = Clamp01((dot - hypotf(px, py)) * half + 0.5f);
        return center > 0.0f ? Rgba{ 255, 69, 58, center } : Rgba{ ink, ink, ink, bracket };
    });
}

// ── Clipboard Helper (CF_HDROP + Preferred DropEffect = COPY) ────────────────

static bool CopyFileToClipboard(HWND owner, const std::wstring& path) {
    static UINT cfDropEffect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    for (int attempt = 0; attempt < 5; attempt++) {
        if (OpenClipboard(owner)) {
            EmptyClipboard();

            size_t dropBytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
            HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, dropBytes);
            if (hDrop) {
                auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
                df->pFiles = sizeof(DROPFILES);
                df->fWide = TRUE;
                memcpy(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
                GlobalUnlock(hDrop);
                SetClipboardData(CF_HDROP, hDrop);
            }

            HGLOBAL hEff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (hEff) {
                auto* eff = static_cast<DWORD*>(GlobalLock(hEff));
                *eff = DROPEFFECT_COPY;
                GlobalUnlock(hEff);
                SetClipboardData(cfDropEffect, hEff);
            }

            CloseClipboard();
            return true;
        }
        Sleep(20);
    }
    return false;
}

// ── Main Application Controller ──────────────────────────────────────────────

struct TestConfig {
    bool enabled = false;
    int  seconds = 3;
    bool hasArea = false;
    RECT area = {};
    bool fixed = true;
    bool useDD = false;
    bool fragmented = true;
    bool showFrame = true;
    bool anim = false;
    bool warm = false;
    bool sysAudio = true;
    bool micAudio = true;
};

class App {
public:
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    NOTIFYICONDATAW nid = {};
    HICON idleIcon = nullptr, recIcon = nullptr, busyIcon = nullptr;
    bool hotkeyRegistered = false;
    UINT wmTaskbarCreated = 0;

    bool recordSystemAudio = true;
    bool recordMic = true;

    BorderWindow    border;
    PillWindow      pill;
    SelectorOverlay selector;
    SpeculativeWarm warm;
    EncoderPrewarm  encoderPrewarm;
    std::unique_ptr<RecordingSession> session;
    bool finishing = false;
    std::wstring lastFile;

    TestConfig test;
    std::atomic<bool> animStop{false};
    std::thread animThread;
    std::thread warmupThread;

    int Run(HINSTANCE inst, const TestConfig& tc) {
        hInst = inst;
        test = tc;
        recordSystemAudio = tc.enabled ? tc.sysAudio : LoadPrefBool(L"SystemAudio", true);
        recordMic         = tc.enabled ? tc.micAudio : LoadPrefBool(L"Microphone", true);

        WNDCLASSEXW wc = { sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hInst;
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_PEEK));
        wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_PEEK), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
        wc.lpszClassName = L"Peek.Main";
        RegisterClassExW(&wc);

        wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

        hwnd = CreateWindowExW(0, wc.lpszClassName, L"Peek", WS_OVERLAPPED,
            0, 0, 0, 0, nullptr, nullptr, hInst, this);

        idleIcon = CreateIdleIcon();
        recIcon  = CreateDotIcon(235, 52, 52);
        busyIcon = CreateDotIcon(240, 180, 40);

        // Pre-create persistent UI windows with WDA_EXCLUDEFROMCAPTURE before any capture starts!
        border.Create(hInst);
        pill.Create(hInst);
        selector.Create(hInst, &border, &pill);
        selector.onFinished = [this](bool accepted, RECT chosen) {
            if (accepted) {
                StartRecording(chosen);
            } else {
                warm.Cancel();
                encoderPrewarm.Abandon();
            }
        };

        // Tray icon
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = idleIcon;
        wcscpy_s(nid.szTip, L"Peek: Win+Shift+R");
        Shell_NotifyIconW(NIM_ADD, &nid);

        if (!test.enabled) {
            hotkeyRegistered = RegisterHotKey(hwnd, HOTKEY_ID, MOD_WIN | MOD_SHIFT | MOD_NOREPEAT, 'R') != 0;
            Logf("hotkey Win+Shift+R registered=%d err=%lu", hotkeyRegistered ? 1 : 0, hotkeyRegistered ? 0UL : GetLastError());
            if (!hotkeyRegistered) {
                ShowBalloon(L"Win+Shift+R is taken",
                    L"Another app has that shortcut. Use the tray icon's Record instead.", NIIF_WARNING);
            }
            // Background startup warmup (D3D11 + MF + Hardware H.264 MFT) -> zero cold start on first recording!
            warmupThread = std::thread([]() {
                Sleep(150);
                g_engine.WarmUpEncoderOnce();
            });
        } else {
            if (test.anim) {
                animThread = std::thread([this]() { RunAnimationThread(&animStop); });
            }
            // In test mode, pre-initialize engine immediately then start recording cleanly
            PostMessageW(hwnd, WM_APP_TEST_START, 0, 0);
        }

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Clean shutdown
        animStop = true;
        if (animThread.joinable()) animThread.join();
        if (warmupThread.joinable()) warmupThread.join();
        warm.Cancel();
        if (session) {
            session->RequestStop();
            session->JoinAll();
            session.reset();
        }
        encoderPrewarm.Shutdown();
        if (hotkeyRegistered) UnregisterHotKey(hwnd, HOTKEY_ID);
        Shell_NotifyIconW(NIM_DELETE, &nid);
        DestroyIcon(idleIcon);
        DestroyIcon(recIcon);
        DestroyIcon(busyIcon);
        return 0;
    }

private:
    void SetTray(HICON icon, const wchar_t* tip) {
        nid.uFlags = NIF_ICON | NIF_TIP;
        nid.hIcon = icon;
        wcsncpy_s(nid.szTip, tip, _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void ShowBalloon(const wchar_t* title, const wchar_t* text, DWORD flags) {
        nid.uFlags = NIF_INFO;
        wcsncpy_s(nid.szInfoTitle, title, _TRUNCATE);
        wcsncpy_s(nid.szInfo, text, _TRUNCATE);
        nid.dwInfoFlags = flags;
        nid.uTimeout = 4000;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void Toggle() {
        if (finishing) return;
        if (selector.visible) {
            selector.Close(false, {});
            return;
        }
        if (session) {
            StopRecording();
            return;
        }
        int64_t t0 = QpcNow();
        // Speculatively pre-start WGC + enabled audio streams on cursor's monitor WHILE user drags/clicks!
        POINT pt = {};
        GetCursorPos(&pt);
        HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        warm.Begin(hm, recordSystemAudio, recordMic);
        PrepareEncoder(hm);

        selector.Open();
        Logf("selector open %.1fms", QpcToMs(QpcNow() - t0));
    }

    static std::wstring MakeOutputPath() {
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t stem[128];
        swprintf_s(stem, L"Peek %04u-%02u-%02u at %02u.%02u.%02u",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        std::wstring fullPath = g_outFolder + L"\\" + stem + L".mp4";
        for (int dup = 2; GetFileAttributesW(fullPath.c_str()) != INVALID_FILE_ATTRIBUTES && dup < 100; dup++) {
            fullPath = g_outFolder + L"\\" + stem + L" (" + std::to_wstring(dup) + L").mp4";
        }
        return fullPath;
    }

    // Start building the whole-screen encoder for this monitor in the background.
    void PrepareEncoder(HMONITOR hm) {
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hm, &mi)) return;
        EncoderConfig cfg;
        cfg.w = (mi.rcMonitor.right - mi.rcMonitor.left) & ~1;
        cfg.h = (mi.rcMonitor.bottom - mi.rcMonitor.top) & ~1;
        cfg.fps = GetMonitorRefreshRate(mi.szDevice);
        cfg.fragmented = test.enabled ? test.fragmented : true;
        cfg.audio = recordSystemAudio || recordMic;
        encoderPrewarm.Begin(hm, cfg, MakeOutputPath());
    }

    void StartRecording(RECT area) {
        int64_t t0 = QpcNow();
        HMONITOR hm = MonitorFromRect(&area, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi = {};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hm, &mi);

        RECT clipped = {};
        if (!IntersectRect(&clipped, &area, &mi.rcMonitor)) {
            warm.Cancel();
            encoderPrewarm.Abandon();
            border.Hide();
            return;
        }

        int w = (clipped.right - clipped.left) & ~1;
        int h = (clipped.bottom - clipped.top) & ~1;
        if (w < 16 || h < 16) {
            warm.Cancel();
            encoderPrewarm.Abandon();
            border.Hide();
            return;
        }
        clipped.right = clipped.left + w;
        clipped.bottom = clipped.top + h;

        int fps = GetMonitorRefreshRate(mi.szDevice);
        RecordingOptions ro;
        ro.hmon = hm;
        ro.relRect = {
            clipped.left - mi.rcMonitor.left,
            clipped.top - mi.rcMonitor.top,
            clipped.right - mi.rcMonitor.left,
            clipped.bottom - mi.rcMonitor.top
        };
        ro.fps = fps;
        ro.fixedFramerate = test.enabled ? test.fixed : true;
        ro.fragmented = test.enabled ? test.fragmented : true;
        ro.useDesktopDuplication = test.enabled ? test.useDD : false;
        ro.recordSystemAudio = recordSystemAudio;
        ro.recordMic = recordMic;
        auto prepared = encoderPrewarm.Claim(hm, w, h, fps, ro.fragmented);
        ro.outputPath = prepared ? prepared->path : MakeOutputPath();

        // Show RED recording border IMMEDIATELY (no amber wait!)
        if (!test.enabled || test.showFrame) {
            border.ShowRect(clipped, RGB(235, 52, 52));
        }

        wchar_t tip[128];
        swprintf_s(tip, L"Recording %d\x00D7%d at %d fps. Win+Shift+R to stop", w, h, fps);
        SetTray(recIcon, tip);

        session.reset(new RecordingSession());
        session->prepared = std::move(prepared);
        if (!session->Start(ro, &warm, hwnd)) {
            std::string err = session->errorMsg;
            session.reset();
            OnRecordingDone(L"", err);
            return;
        }

        Logf("start {%d,%d %dx%d} %dfps %s (ui=%.1fms)",
            clipped.left, clipped.top, w, h, fps, WideToUtf8(mi.szDevice).c_str(), QpcToMs(QpcNow() - t0));
    }

    void StopRecording() {
        if (!session || finishing) return;
        finishing = true;
        Logf("stop requested");
        border.Hide();
        SetTray(busyIcon, L"Saving\x2026");
        session->RequestStop();
    }

    void OnRecordingDone(const std::wstring& path, const std::string& err) {
        border.Hide();
        if (session) {
            session->JoinAll();
            session.reset();
        }
        finishing = false;
        SetTray(idleIcon, L"Peek: Win+Shift+R");

        if (!err.empty()) {
            Logf("failed: %s", err.c_str());
            if (test.enabled) { PostQuitMessage(1); return; }
            std::wstring werr(err.begin(), err.end());
            ShowBalloon(L"Recording failed", werr.c_str(), NIIF_ERROR);
            return;
        }

        lastFile = path;
        int64_t tc0 = QpcNow();
        bool copied = CopyFileToClipboard(hwnd, path);
        Logf("saved %s (clipboard=%.1fms ok=%d)", WideToUtf8(path).c_str(), QpcToMs(QpcNow() - tc0), copied ? 1 : 0);

        if (test.enabled) {
            PostQuitMessage(0);
            return;
        }

        const wchar_t* base = wcsrchr(path.c_str(), L'\\');
        std::wstring msg = std::wstring(base ? base + 1 : path.c_str()) + L"\nClick to show it in its folder.";
        ShowBalloon(copied ? L"Copied: paste it anywhere" : L"Saved", msg.c_str(), NIIF_NONE);
    }

    void ShowTrayMenu() {
        HMENU menu = CreatePopupMenu();
        UINT recFlags = MF_STRING | (finishing ? MF_GRAYED : 0);
        AppendMenuW(menu, recFlags, IDM_RECORD, session ? L"Stop recording   (Win+Shift+R)" : L"Record   (Win+Shift+R)");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        UINT audioDisable = (session || finishing) ? MF_GRAYED : 0;
        AppendMenuW(menu, MF_STRING | (recordSystemAudio ? MF_CHECKED : MF_UNCHECKED) | audioDisable,
            IDM_SYS_AUDIO, L"System audio");
        AppendMenuW(menu, MF_STRING | (recordMic ? MF_CHECKED : MF_UNCHECKED) | audioDisable,
            IDM_MIC_AUDIO, L"Microphone");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(menu, MF_STRING, IDM_OPEN, L"Open recordings folder");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit Peek");

        POINT pt = {};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);

        if (cmd == IDM_RECORD) {
            Toggle();
        } else if (cmd == IDM_SYS_AUDIO && !session && !finishing) {
            recordSystemAudio = !recordSystemAudio;
            SavePrefBool(L"SystemAudio", recordSystemAudio);
            Logf("pref SystemAudio=%d", recordSystemAudio ? 1 : 0);
        } else if (cmd == IDM_MIC_AUDIO && !session && !finishing) {
            recordMic = !recordMic;
            SavePrefBool(L"Microphone", recordMic);
            Logf("pref Microphone=%d", recordMic ? 1 : 0);
        } else if (cmd == IDM_OPEN) {
            ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + g_outFolder + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        } else if (cmd == IDM_EXIT) {
            PostQuitMessage(0);
        }
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        if (!self) return DefWindowProcW(h, msg, wp, lp);

        if (self->wmTaskbarCreated && msg == self->wmTaskbarCreated) {
            self->nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            Shell_NotifyIconW(NIM_ADD, &self->nid);
            return 0;
        }

        switch (msg) {
        case WM_SETTINGCHANGE: // light/dark taskbar switched: redraw the idle icon to match
            if (lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) {
                HICON old = self->idleIcon;
                self->idleIcon = CreateIdleIcon();
                if (self->nid.hIcon == old) self->SetTray(self->idleIcon, L"Peek: Win+Shift+R");
                DestroyIcon(old);
            }
            break;

        case WM_HOTKEY:
            if (wp == HOTKEY_ID) self->Toggle();
            return 0;

        case WM_APP_TRAY:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                self->ShowTrayMenu();
            } else if (lp == WM_LBUTTONDBLCLK) {
                ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"\"" + g_outFolder + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
            } else if (lp == NIN_BALLOONUSERCLICK) {
                if (!self->lastFile.empty() && GetFileAttributesW(self->lastFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + self->lastFile + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
                }
            }
            return 0;

        case WM_APP_RECORD_DONE:
            if (self->session) {
                std::wstring path = self->session->opts.outputPath;
                std::string err = self->session->errorMsg;
                self->OnRecordingDone(path, err);
            }
            return 0;

        case WM_APP_TEST_START: {
            RECT area;
            if (self->test.hasArea) {
                area = self->test.area;
            } else {
                HMONITOR hm = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
                MONITORINFO mi = { sizeof(mi) };
                GetMonitorInfoW(hm, &mi);
                area = mi.rcMonitor;
            }
            if (self->test.warm) {
                // Simulate real tray app: engine + encoder already warm + speculative Win+Shift+R pre-warm!
                std::thread tw([]() { g_engine.WarmUpEncoderOnce(); });
                tw.join();
                HMONITOR hm = MonitorFromRect(&area, MONITOR_DEFAULTTONEAREST);
                self->warm.Begin(hm, self->recordSystemAudio, self->recordMic);
                self->PrepareEncoder(hm);
                Sleep(300); // simulate quick 300ms drag/click
            }
            self->StartRecording(area);
            SetTimer(h, 42, (UINT)(self->test.seconds * 1000), nullptr);
            return 0;
        }

        case WM_TIMER:
            if (wp == 42) {
                KillTimer(h, 42);
                self->StopRecording();
            }
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }
};

// ── Entry Point ──────────────────────────────────────────────────────────────

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    InitClockAndPaths();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    TestConfig tc;
    if (argc >= 3 && wcscmp(argv[1], L"--test") == 0) {
        tc.enabled = true;
        tc.seconds = std::max(1, _wtoi(argv[2]));
        if (argc >= 7 && argv[3][0] != L'-') {
            int x = _wtoi(argv[3]), y = _wtoi(argv[4]), w = _wtoi(argv[5]), h = _wtoi(argv[6]);
            tc.hasArea = true;
            tc.area = { x, y, x + w, y + h };
        }
        for (int i = 3; i < argc; i++) {
            if (wcscmp(argv[i], L"--vfr") == 0)     tc.fixed = false;
            if (wcscmp(argv[i], L"--dd") == 0)      tc.useDD = true;
            if (wcscmp(argv[i], L"--nofrag") == 0)  tc.fragmented = false;
            if (wcscmp(argv[i], L"--noframe") == 0) tc.showFrame = false;
            if (wcscmp(argv[i], L"--anim") == 0)    tc.anim = true;
            if (wcscmp(argv[i], L"--warm") == 0)    tc.warm = true;
            if (wcscmp(argv[i], L"--nosys") == 0)   tc.sysAudio = false;
            if (wcscmp(argv[i], L"--nomic") == 0)   tc.micAudio = false;
        }
        LocalFree(argv);
        App app;
        int rc = app.Run(hInst, tc);
        CoUninitialize();
        return rc;
    }
    LocalFree(argv);

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        CoUninitialize();
        return 0;
    }

    App app;
    int rc = app.Run(hInst, tc);
    ReleaseMutex(hMutex);
    CloseHandle(hMutex);
    CoUninitialize();
    return rc;
}
