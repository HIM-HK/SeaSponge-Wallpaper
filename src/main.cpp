#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dshow.h>
#include <strmif.h>
#include <control.h>
#include <evcode.h>
#include <d3d9.h>
#include <vmr9.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfapi.h>
#include <mfplay.h>
#include <propvarutil.h>

#include <algorithm>
#include <codecvt>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <locale>
#include <string>
#include <vector>
#include <mutex>

#pragma comment(lib, "strmiids.lib")

namespace fs = std::filesystem;

static constexpr UINT WM_APP_TRAY = WM_APP + 1;
static constexpr UINT WM_APP_DESKTOP = WM_APP + 2;
static constexpr UINT WM_APP_FRAME = WM_APP + 3;
static constexpr UINT WM_APP_RESTART_FFMPEG = WM_APP + 4;
static constexpr UINT WM_APP_REBIND_DESKTOP = WM_APP + 5;
static constexpr UINT_PTR TIMER_REBIND_DESKTOP = 2;
static constexpr UINT_PTR TIMER_KEEP_DESKTOP = 1;

enum class FitMode { Fill = 0, Stretch = 1, Center = 2 };

struct Settings {
    std::wstring videoPath;
    int volume = 80;
    bool muted = false;
    bool loop = true;
    bool startup = false;
    bool paused = false;
    FitMode fit = FitMode::Fill;
};

Settings g_settings;
HWND g_wallWindow = nullptr;
HWND g_settingsWindow = nullptr;
NOTIFYICONDATAW g_tray{};
IGraphBuilder* g_graph = nullptr;
IMediaControl* g_control = nullptr;
IMediaSeeking* g_seeking = nullptr;
IVideoWindow* g_videoWindow = nullptr;
IBasicAudio* g_audio = nullptr;
IMediaEventEx* g_mediaEvents = nullptr;
IVMRWindowlessControl9* g_vmrWindowless = nullptr;
IBaseFilter* g_vmrFilter = nullptr;
HANDLE g_ffmpegProcess = nullptr;
HANDLE g_ffmpegThread = nullptr;
HANDLE g_ffmpegReadPipe = nullptr;
HWND g_mainWindow = nullptr;
HHOOK g_keyboardHook = nullptr;
std::vector<unsigned char> g_frameBuffer;
std::mutex g_frameMutex;
int g_frameWidth = 0;
int g_frameHeight = 0;
int g_frameStride = 0;
IMFPMediaPlayer* g_mfPlayer = nullptr;
HWND g_mfVideoWindow = nullptr;
HWND g_desktopHost = nullptr;
bool g_mfStarted = false;
HMODULE g_mfPlayModule = nullptr;
HMODULE g_mfPlatModule = nullptr;
HANDLE g_singleInstanceMutex = nullptr;
RECT g_virtualScreenRect{};
int g_desktopHostArea = 0;
bool g_desktopMode = false;
CRITICAL_SECTION g_frameLock{};
bool g_frameLockReady = false;
std::vector<unsigned char> g_videoFrame;
bool g_haveVideoFrame = false;
IMFSourceReader* g_sourceReader = nullptr;
HANDLE g_decodeThread = nullptr;
HANDLE g_stopDecodeEvent = nullptr;
LONG g_stopDecodeRequest = 0;

using MfpCreateMediaPlayerFn = HRESULT(WINAPI*)(LPCWSTR, BOOL, MFP_CREATION_OPTIONS,
    IMFPMediaPlayerCallback*, HWND, IMFPMediaPlayer**);
using MfStartupFn = HRESULT(WINAPI*)(ULONG, DWORD);
using MfShutdownFn = HRESULT(WINAPI*)(void);

class MediaPlayerCallback final : public IMFPMediaPlayerCallback {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (riid == IID_IUnknown || riid == IID_IMFPMediaPlayerCallback) {
            *object = this;
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&m_refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG refs = InterlockedDecrement(&m_refs);
        return refs;
    }
    void STDMETHODCALLTYPE OnMediaPlayerEvent(MFP_EVENT_HEADER* event) override {
        if (!event) return;
        switch (event->eEventType) {
        case MFP_EVENT_TYPE_MEDIAITEM_CREATED: {
            auto* created = MFP_GET_MEDIAITEM_CREATED_EVENT(event);
            if (created && created->pMediaItem && g_mfPlayer) {
                g_mfPlayer->SetMediaItem(created->pMediaItem);
                g_mfPlayer->SetBorderColor(RGB(0, 0, 0));
                if (g_settings.fit == FitMode::Stretch)
                    g_mfPlayer->SetAspectRatioMode(MFVideoARMode_None);
                else
                    g_mfPlayer->SetAspectRatioMode(MFVideoARMode_PreservePicture);
                g_mfPlayer->SetVolume(g_settings.muted ? 0.0f : g_settings.volume / 100.0f);
                g_mfPlayer->SetMute(g_settings.muted ? TRUE : FALSE);
                g_mfPlayer->GetVideoWindow(&g_mfVideoWindow);
                if (g_mfVideoWindow) {
                    RECT rc{};
                    GetClientRect(g_wallWindow, &rc);
                    ShowWindow(g_mfVideoWindow, SW_SHOW);
                    SetWindowPos(g_mfVideoWindow, HWND_TOP, rc.left, rc.top,
                        rc.right - rc.left, rc.bottom - rc.top,
                        SWP_NOACTIVATE);
                }
                g_mfPlayer->GetVideoWindow(&g_mfVideoWindow);
                if (g_mfVideoWindow) {
                    ShowWindow(g_mfVideoWindow, SW_SHOW);
                    SetWindowPos(g_mfVideoWindow, HWND_TOP, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
            }
            break;
        }
        case MFP_EVENT_TYPE_MEDIAITEM_SET:
            if (g_mfPlayer) g_mfPlayer->Play();
            break;
        case MFP_EVENT_TYPE_PLAYBACK_ENDED:
            if (g_settings.loop && g_mfPlayer) {
                PROPVARIANT position{};
                PropVariantInit(&position);
                position.vt = VT_I8;
                position.hVal.QuadPart = 0;
                g_mfPlayer->SetPosition(MFP_POSITIONTYPE_100NS, &position);
                PropVariantClear(&position);
                g_mfPlayer->Play();
            }
            break;
        case MFP_EVENT_TYPE_ERROR:
            MessageBoxW(g_wallWindow, L"无法播放该视频。\n请确认 MP4 使用 H.264 编码，并安装相应解码器。",
                L"海绵动态壁纸", MB_OK | MB_ICONERROR);
            break;
        default:
            break;
        }
    }
private:
    LONG m_refs = 1;
};

MediaPlayerCallback g_mfCallback;

extern "C" {
const IID IID_IMFPMediaPlayerCallback = {
    0x766c8ffb, 0x5fdb, 0x4fea,
    {0xa2, 0x8d, 0xb9, 0x12, 0x99, 0x6f, 0x51, 0xbd}
};
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring out(n ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n - 1);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n - 1, nullptr, nullptr);
    return out;
}

std::wstring ConfigDir() {
    wchar_t* raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &raw))) return L"";
    std::wstring dir = raw;
    CoTaskMemFree(raw);
    dir += L"\\SeaSpongeWallpaper";
    return dir;
}

std::wstring ConfigPath() {
    return ConfigDir() + L"\\settings.json";
}

std::string ReadTextUtf8(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::wstring JsonStringValue(const std::string& text, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t p = text.find(needle);
    if (p == std::string::npos) return {};
    p = text.find(':', p);
    if (p == std::string::npos) return {};
    p = text.find('"', p);
    if (p == std::string::npos) return {};
    ++p;
    std::string value;
    for (; p < text.size(); ++p) {
        if (text[p] == '\\' && p + 1 < text.size()) {
            if (text[p + 1] == '"' || text[p + 1] == '\\') { value.push_back(text[p + 1]); ++p; }
            else if (text[p + 1] == 'n') { value.push_back('\n'); ++p; }
            else value.push_back(text[p]);
        } else if (text[p] == '"') break;
        else value.push_back(text[p]);
    }
    return Utf8ToWide(value);
}

bool JsonBoolValue(const std::string& text, const char* key, bool fallback) {
    std::string needle = std::string("\"") + key + "\"";
    size_t p = text.find(needle);
    if (p == std::string::npos) return fallback;
    p = text.find(':', p);
    if (p == std::string::npos) return fallback;
    p = text.find_first_not_of(" \t\r\n", p + 1);
    return p != std::string::npos && text.compare(p, 4, "true") == 0;
}

int JsonIntValue(const std::string& text, const char* key, int fallback) {
    std::string needle = std::string("\"") + key + "\"";
    size_t p = text.find(needle);
    if (p == std::string::npos) return fallback;
    p = text.find(':', p);
    if (p == std::string::npos) return fallback;
    char* end = nullptr;
    long v = strtol(text.c_str() + p + 1, &end, 10);
    return end == text.c_str() + p + 1 ? fallback : static_cast<int>(v);
}

void LoadSettings() {
    std::string text = ReadTextUtf8(ConfigPath());
    if (text.empty()) return;
    g_settings.videoPath = JsonStringValue(text, "video");
    g_settings.volume = std::clamp(JsonIntValue(text, "volume", 80), 0, 100);
    g_settings.muted = JsonBoolValue(text, "muted", false);
    g_settings.loop = JsonBoolValue(text, "loop", true);
    g_settings.startup = JsonBoolValue(text, "startup", false);
    g_settings.fit = static_cast<FitMode>(std::clamp(JsonIntValue(text, "fit", 0), 0, 2));
}

void SaveSettings() {
    std::wstring dir = ConfigDir();
    if (dir.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    std::ofstream out(ConfigPath(), std::ios::binary | std::ios::trunc);
    if (!out) return;
    std::string video = WideToUtf8(g_settings.videoPath);
    out << "{\n"
        << "  \"video\":\"";
    for (unsigned char c : video) {
        if (c == '"' || c == '\\') out << '\\';
        if (c == '\n') out << "\\n";
        else out << static_cast<char>(c);
    }
    out << "\",\n"
        << "  \"volume\":" << g_settings.volume << ",\n"
        << "  \"muted\":" << (g_settings.muted ? "true" : "false") << ",\n"
        << "  \"loop\":" << (g_settings.loop ? "true" : "false") << ",\n"
        << "  \"startup\":" << (g_settings.startup ? "true" : "false") << ",\n"
        << "  \"fit\":" << static_cast<int>(g_settings.fit) << "\n}\n";
}

void SetStartup(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) return;
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (enable) {
        std::wstring command = L"\"" + std::wstring(exe) + L"\"";
        RegSetValueExW(key, L"SeaSpongeWallpaper", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(command.c_str()),
            static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"SeaSpongeWallpaper");
    }
    RegCloseKey(key);
}

BOOL CALLBACK EnumDesktopWindowsProc(HWND hwnd, LPARAM) {
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    if (_wcsicmp(cls, L"WorkerW") == 0) {
        HWND child = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
        if (child) {
            return TRUE;
        }

        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            int width = rc.right - rc.left;
            int height = rc.bottom - rc.top;
            if (width >= GetSystemMetrics(SM_CXSCREEN) &&
                height >= GetSystemMetrics(SM_CYSCREEN)) {
                int area = width * height;
                if (area > g_desktopHostArea) {
                    g_desktopHostArea = area;
                    g_desktopHost = hwnd;
                }
            }
        }
    }
    return TRUE;
}

HWND FindDesktopWorker() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
    g_desktopHost = nullptr;
    g_desktopHostArea = 0;
    EnumWindows(EnumDesktopWindowsProc, 0);
    if (g_desktopHost) return g_desktopHost;
    return progman;
}

void ApplyFit();

void RebindWallpaperToDesktop() {
    HWND host = FindDesktopWorker();
    if (!host) {
        HWND progman = FindWindowW(L"Progman", nullptr);
        if (progman) SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
        host = FindDesktopWorker();
    }
    if (!host) return;
    g_desktopHost = host;

    if (g_wallWindow) {
        SetParent(g_wallWindow, g_desktopHost);
        LONG_PTR style = GetWindowLongPtrW(g_wallWindow, GWL_STYLE);
        LONG_PTR wanted = (style & ~(LONG_PTR)WS_POPUP) | WS_CHILD | WS_VISIBLE |
            WS_CLIPSIBLINGS | WS_CLIPCHILDREN;
        if (wanted != style) {
            SetWindowLongPtrW(g_wallWindow, GWL_STYLE, wanted);
            SetWindowPos(g_wallWindow, HWND_TOP, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        RECT rc{};
        if (GetClientRect(g_desktopHost, &rc)) g_virtualScreenRect = rc;
        int width = g_virtualScreenRect.right - g_virtualScreenRect.left;
        int height = g_virtualScreenRect.bottom - g_virtualScreenRect.top;
        SetWindowPos(g_wallWindow, HWND_TOP,
            g_virtualScreenRect.left, g_virtualScreenRect.top, width, height,
            SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW);
        ShowWindow(g_wallWindow, SW_SHOWNOACTIVATE);
        ApplyFit();
        InvalidateRect(g_wallWindow, nullptr, TRUE);
        UpdateWindow(g_wallWindow);
    }
}

void ApplyFit();

void ApplyDesktopRect() {
    if (!g_wallWindow) return;
    if (g_desktopHost) {
        RECT rc{};
        if (GetClientRect(g_desktopHost, &rc)) {
            g_virtualScreenRect = rc;
        }
    }
    if (!g_desktopHost || g_virtualScreenRect.right <= g_virtualScreenRect.left ||
        g_virtualScreenRect.bottom <= g_virtualScreenRect.top) {
        g_virtualScreenRect.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        g_virtualScreenRect.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        g_virtualScreenRect.right = g_virtualScreenRect.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        g_virtualScreenRect.bottom = g_virtualScreenRect.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    int width = g_virtualScreenRect.right - g_virtualScreenRect.left;
    int height = g_virtualScreenRect.bottom - g_virtualScreenRect.top;
    SetWindowPos(g_wallWindow, HWND_TOP,
        g_virtualScreenRect.left, g_virtualScreenRect.top, width, height,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ApplyFit();
}

void StopSourceReader() {
    InterlockedExchange(&g_stopDecodeRequest, 1);
    if (g_stopDecodeEvent) SetEvent(g_stopDecodeEvent);
    if (g_decodeThread) {
        WaitForSingleObject(g_decodeThread, 3000);
        CloseHandle(g_decodeThread);
        g_decodeThread = nullptr;
    }
    if (g_stopDecodeEvent) {
        CloseHandle(g_stopDecodeEvent);
        g_stopDecodeEvent = nullptr;
    }
    if (g_sourceReader) {
        g_sourceReader->Release();
        g_sourceReader = nullptr;
    }
    if (g_frameLockReady) {
        EnterCriticalSection(&g_frameLock);
        g_haveVideoFrame = false;
        g_videoFrame.clear();
        LeaveCriticalSection(&g_frameLock);
    }
}

DWORD WINAPI SourceReaderThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool loop = g_settings.loop;
    LARGE_INTEGER freq{}, start{}, now{};
    QueryPerformanceFrequency(&freq);
    bool baseSet = false;
    LONGLONG baseTimestamp = 0;

    for (;;) {
        if (InterlockedCompareExchange(&g_stopDecodeRequest, 1, 1) == 1)
            break;
        if (g_settings.paused) {
            Sleep(50);
            baseSet = false;
            continue;
        }

        DWORD streamIndex = 0, flags = 0;
        LONGLONG timestamp = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = g_sourceReader->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0,
            &streamIndex, &flags, &timestamp, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (sample) sample->Release();
            if (loop) {
                PROPVARIANT position{};
                PropVariantInit(&position);
                position.vt = VT_I8;
                position.hVal.QuadPart = 0;
                g_sourceReader->SetCurrentPosition(GUID_NULL, position);
                PropVariantClear(&position);
                baseSet = false;
                continue;
            }
            break;
        }
        if (!sample) continue;

        if (!baseSet) {
            QueryPerformanceCounter(&start);
            baseTimestamp = timestamp;
            baseSet = true;
        } else {
            QueryPerformanceCounter(&now);
            LONGLONG elapsed = (now.QuadPart - start.QuadPart) * 10000000LL / freq.QuadPart;
            LONGLONG due = timestamp - baseTimestamp;
            if (due > elapsed) Sleep(static_cast<DWORD>((due - elapsed) / 10000));
        }

        IMFMediaBuffer* buffer = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buffer)) && buffer) {
            BYTE* data = nullptr;
            DWORD length = 0;
            if (SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
                EnterCriticalSection(&g_frameLock);
                if (g_frameWidth > 0 && g_frameHeight > 0) {
                    size_t needed = static_cast<size_t>(g_frameWidth) * g_frameHeight * 4;
                    if (length >= needed) {
                        g_videoFrame.resize(needed);
                        int rowBytes = g_frameWidth * 4;
                        int step = g_frameStride != 0
                            ? (g_frameStride < 0 ? -g_frameStride : g_frameStride)
                            : rowBytes;
                        const BYTE* source = data;
                        if (g_frameStride < 0)
                            source += static_cast<size_t>(g_frameHeight - 1) * step;
                        BYTE* destination = g_videoFrame.data();
                        for (int y = 0; y < g_frameHeight; ++y) {
                            memcpy(destination + static_cast<size_t>(y) * rowBytes,
                                source, rowBytes);
                            source += g_frameStride < 0 ? -step : step;
                        }
                        g_haveVideoFrame = true;
                    }
                }
                LeaveCriticalSection(&g_frameLock);
                buffer->Unlock();
                if (g_wallWindow) InvalidateRect(g_wallWindow, nullptr, FALSE);
            }
            buffer->Release();
        }
        sample->Release();
    }
    CoUninitialize();
    return 0;
}

bool StartSourceReader(const std::wstring& path) {
    StopSourceReader();
    if (path.empty() || !fs::exists(path)) return false;

    HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &g_sourceReader);
    if (FAILED(hr) || !g_sourceReader) return false;

    g_sourceReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = g_sourceReader->SetStreamSelection(MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) return false;

    IMFMediaType* native = nullptr;
    UINT32 width = 0, height = 0;
    hr = g_sourceReader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native);
    if (SUCCEEDED(hr) && native) {
        UINT64 size = 0;
        if (SUCCEEDED(native->GetUINT64(MF_MT_FRAME_SIZE, &size))) {
            width = static_cast<UINT32>(size >> 32);
            height = static_cast<UINT32>(size & 0xFFFFFFFF);
        }
        native->Release();
    }
    if (!width || !height) return false;

    int targetWidth = GetSystemMetrics(SM_CXSCREEN);
    int targetHeight = GetSystemMetrics(SM_CYSCREEN);
    if (targetWidth <= 0 || targetHeight <= 0) {
        targetWidth = 1280;
        targetHeight = 720;
    }
    if (targetWidth > 1920) targetWidth = 1920;
    if (targetHeight > 1080) targetHeight = 1080;

    IMFMediaType* output = nullptr;
    hr = MFCreateMediaType(&output);
    if (FAILED(hr) || !output) return false;
    output->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    output->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    output->SetUINT64(MF_MT_FRAME_SIZE,
        (static_cast<UINT64>(targetWidth) << 32) | targetHeight);
    output->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = g_sourceReader->SetCurrentMediaType(
        MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, output);
    output->Release();
    if (FAILED(hr)) return false;

    IMFMediaType* current = nullptr;
    hr = g_sourceReader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &current);
    if (FAILED(hr) || !current) return false;
    UINT64 size = 0;
    current->GetUINT64(MF_MT_FRAME_SIZE, &size);
    g_frameWidth = static_cast<int>(size >> 32);
    g_frameHeight = static_cast<int>(size & 0xFFFFFFFF);
    UINT32 stride = 0;
    if (FAILED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)))
        stride = static_cast<UINT32>(g_frameWidth * 4);
    g_frameStride = static_cast<int>(stride);
    current->Release();
    if (!g_frameWidth || !g_frameHeight) return false;

    InterlockedExchange(&g_stopDecodeRequest, 0);
    g_stopDecodeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_decodeThread = CreateThread(nullptr, 0, SourceReaderThread, nullptr, 0, nullptr);
    g_settings.paused = false;
    return g_decodeThread != nullptr;
}

DWORD WINAPI FFmpegReaderThread(LPVOID) {
    DWORD frameSize = static_cast<DWORD>(g_frameWidth * g_frameHeight * 4);
    std::vector<unsigned char> frame(frameSize);
    while (g_ffmpegReadPipe && g_ffmpegProcess) {
        DWORD offset = 0;
        bool ok = true;
        while (offset < frameSize) {
            DWORD read = 0;
            if (!ReadFile(g_ffmpegReadPipe, frame.data() + offset, frameSize - offset, &read, nullptr) ||
                read == 0) {
                ok = false;
                break;
            }
            offset += read;
        }
        if (!ok) {
            if (g_wallWindow) PostMessageW(g_wallWindow, WM_APP_RESTART_FFMPEG, 0, 0);
            break;
        }
        {
            std::lock_guard<std::mutex> lock(g_frameMutex);
            g_frameBuffer = frame;
        }
        if (g_wallWindow) PostMessageW(g_wallWindow, WM_APP_FRAME, 0, 0);
    }
    return 0;
}

std::wstring FindFFmpeg() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) dir.resize(slash);
    std::wstring local = dir + L"\\ffmpeg.exe";
    if (fs::exists(local)) return local;
    const wchar_t* candidates[] = {
        L"D:\\python\\Scripts\\ffmpeg.exe",
        L"C:\\ffmpeg\\bin\\ffmpeg.exe"
    };
    for (const wchar_t* candidate : candidates)
        if (fs::exists(candidate)) return candidate;
    return L"";
}

void StopFFmpeg() {
    if (g_ffmpegProcess) {
        TerminateProcess(g_ffmpegProcess, 0);
        WaitForSingleObject(g_ffmpegProcess, 1000);
        CloseHandle(g_ffmpegProcess);
        g_ffmpegProcess = nullptr;
    }
    if (g_ffmpegThread) {
        WaitForSingleObject(g_ffmpegThread, 100);
        CloseHandle(g_ffmpegThread);
        g_ffmpegThread = nullptr;
    }
    if (g_ffmpegReadPipe) {
        CloseHandle(g_ffmpegReadPipe);
        g_ffmpegReadPipe = nullptr;
    }
}

bool StartFFmpeg() {
    StopFFmpeg();
    std::wstring ffmpeg = FindFFmpeg();
    if (ffmpeg.empty() || g_settings.videoPath.empty() || !fs::exists(g_settings.videoPath))
        return false;

    RECT rc{};
    GetClientRect(g_wallWindow, &rc);
    int width = rc.right - rc.left;
    int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return false;
    if (width > 1280) width = 1280;
    if (height > 720) height = 720;
    g_frameWidth = width;
    g_frameHeight = height;

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&g_ffmpegReadPipe, &writePipe, &sa, 0))
        return false;
    SetHandleInformation(g_ffmpegReadPipe, HANDLE_FLAG_INHERIT, 0);

    std::wstring command = L"\"" + ffmpeg + L"\" -v error -re "
        L"-i \"" + g_settings.videoPath +
        L"\" -an -vf \"scale=" + std::to_wstring(width) + L":" + std::to_wstring(height) +
        L":force_original_aspect_ratio=decrease,pad=" + std::to_wstring(width) + L":" +
        std::to_wstring(height) + L":(ow-iw)/2:(oh-ih)/2\" -r 30 -pix_fmt bgra -f rawvideo pipe:1";

    std::vector<wchar_t> commandBuffer(command.begin(), command.end());
    commandBuffer.push_back(L'\0');

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = writePipe;
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, commandBuffer.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        CloseHandle(writePipe);
        CloseHandle(g_ffmpegReadPipe);
        g_ffmpegReadPipe = nullptr;
        return false;
    }
    CloseHandle(writePipe);
    g_ffmpegProcess = process.hProcess;
    CloseHandle(process.hThread);
    g_ffmpegThread = CreateThread(nullptr, 0, FFmpegReaderThread, nullptr, 0, nullptr);
    return g_ffmpegThread != nullptr;
}

LRESULT CALLBACK WallWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_APP_FRAME:
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_MOUSEMOVE:
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        if (g_frameLockReady) {
            EnterCriticalSection(&g_frameLock);
            if (g_haveVideoFrame && g_frameWidth > 0 && g_frameHeight > 0) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
                bmi.bmiHeader.biWidth = g_frameWidth;
                bmi.bmiHeader.biHeight = -g_frameHeight;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                SetStretchBltMode(dc, COLORONCOLOR);
                if (rc.right == g_frameWidth && rc.bottom == g_frameHeight) {
                    SetDIBitsToDevice(dc, 0, 0, g_frameWidth, g_frameHeight,
                        0, 0, 0, g_frameHeight, g_videoFrame.data(), &bmi,
                        DIB_RGB_COLORS);
                } else {
                    StretchDIBits(dc, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                        0, 0, g_frameWidth, g_frameHeight, g_videoFrame.data(),
                        &bmi, DIB_RGB_COLORS, SRCCOPY);
                }
                LeaveCriticalSection(&g_frameLock);
                EndPaint(hwnd, &ps);
                return 0;
            }
            LeaveCriticalSection(&g_frameLock);
        }
        {
            std::lock_guard<std::mutex> lock(g_frameMutex);
            if (!g_frameBuffer.empty() && g_frameWidth > 0 && g_frameHeight > 0) {
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
                bmi.bmiHeader.biWidth = g_frameWidth;
                bmi.bmiHeader.biHeight = -g_frameHeight;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                RECT rc{};
                GetClientRect(hwnd, &rc);
                StretchDIBits(dc, rc.left, rc.top,
                    rc.right - rc.left, rc.bottom - rc.top,
                    0, 0, g_frameWidth, g_frameHeight,
                    g_frameBuffer.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
            } else {
                HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
                FillRect(dc, &ps.rcPaint, brush);
                DeleteObject(brush);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SIZE:
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ReleaseGraph() {
    if (g_control) { g_control->Stop(); g_control->Release(); g_control = nullptr; }
    if (g_mediaEvents) { g_mediaEvents->SetNotifyWindow(reinterpret_cast<OAHWND>((HWND)0), 0, 0); g_mediaEvents->Release(); g_mediaEvents = nullptr; }
    if (g_videoWindow) { g_videoWindow->put_Visible(OAFALSE); g_videoWindow->put_Owner(reinterpret_cast<OAHWND>((HWND)0)); g_videoWindow->Release(); g_videoWindow = nullptr; }
    if (g_seeking) { g_seeking->Release(); g_seeking = nullptr; }
    if (g_audio) { g_audio->Release(); g_audio = nullptr; }
    if (g_vmrWindowless) { g_vmrWindowless->Release(); g_vmrWindowless = nullptr; }
    if (g_vmrFilter) { g_vmrFilter->Release(); g_vmrFilter = nullptr; }
    if (g_graph) { g_graph->Release(); g_graph = nullptr; }
}

void ReleaseMediaFoundation() {
    if (g_mfPlayer) {
        g_mfPlayer->Shutdown();
        g_mfPlayer->Release();
        g_mfPlayer = nullptr;
    }
    g_mfVideoWindow = nullptr;
}

void ApplyFit() {
    if (g_vmrWindowless) {
        RECT rc{};
        GetClientRect(g_wallWindow, &rc);
        g_vmrWindowless->SetVideoClippingWindow(g_wallWindow);
        g_vmrWindowless->SetBorderColor(RGB(0, 0, 0));
        g_vmrWindowless->SetAspectRatioMode(
            g_settings.fit == FitMode::Stretch
                ? VMR9ARMode_None
                : VMR9ARMode_LetterBox);
        if (g_settings.fit == FitMode::Center) {
            LONG width = 0, height = 0, arWidth = 0, arHeight = 0;
            if (SUCCEEDED(g_vmrWindowless->GetNativeVideoSize(
                &width, &height, &arWidth, &arHeight)) && width > 0 && height > 0) {
                int boxWidth = rc.right - rc.left;
                int boxHeight = rc.bottom - rc.top;
                double scale = std::min(
                    static_cast<double>(boxWidth) / width,
                    static_cast<double>(boxHeight) / height);
                int dstWidth = static_cast<int>(width * scale);
                int dstHeight = static_cast<int>(height * scale);
                int left = rc.left + (boxWidth - dstWidth) / 2;
                int top = rc.top + (boxHeight - dstHeight) / 2;
                RECT dst{left, top, left + dstWidth, top + dstHeight};
                g_vmrWindowless->SetVideoPosition(nullptr, &dst);
            }
        } else {
            g_vmrWindowless->SetVideoPosition(nullptr, &rc);
        }
        HDC dc = GetDC(g_wallWindow);
        g_vmrWindowless->RepaintVideo(g_wallWindow, dc);
        ReleaseDC(g_wallWindow, dc);
    }
    if (g_mfPlayer) {
        g_mfPlayer->SetAspectRatioMode(
            g_settings.fit == FitMode::Stretch
                ? MFVideoARMode_None
                : MFVideoARMode_PreservePicture);
        g_mfPlayer->UpdateVideo();
        if (!g_mfVideoWindow) g_mfPlayer->GetVideoWindow(&g_mfVideoWindow);
        RECT rc{};
        GetClientRect(g_wallWindow, &rc);
        if (g_settings.fit == FitMode::Center && g_mfVideoWindow) {
            SIZE videoSize{}, pixelSize{};
            if (SUCCEEDED(g_mfPlayer->GetNativeVideoSize(&videoSize, &pixelSize)) &&
                videoSize.cx > 0 && videoSize.cy > 0) {
                int boxWidth = rc.right - rc.left;
                int boxHeight = rc.bottom - rc.top;
                int width = videoSize.cx;
                int height = videoSize.cy;
                if (width > boxWidth || height > boxHeight) {
                    double scale = std::min(
                        static_cast<double>(boxWidth) / width,
                        static_cast<double>(boxHeight) / height);
                    width = static_cast<int>(width * scale);
                    height = static_cast<int>(height * scale);
                }
                int left = rc.left + (boxWidth - width) / 2;
                int top = rc.top + (boxHeight - height) / 2;
                SetWindowPos(g_mfVideoWindow, HWND_TOP, left, top, width, height,
                    SWP_NOACTIVATE | SWP_NOZORDER);
            }
        } else if (g_mfVideoWindow) {
            SetWindowPos(g_mfVideoWindow, HWND_TOP, rc.left, rc.top,
                rc.right - rc.left, rc.bottom - rc.top,
                SWP_NOACTIVATE | SWP_NOZORDER);
        }
    }
    if (!g_videoWindow || !g_wallWindow) return;
    RECT rc{};
    GetClientRect(g_wallWindow, &rc);
    g_videoWindow->put_Owner(reinterpret_cast<OAHWND>(g_wallWindow));
    g_videoWindow->put_WindowStyle(WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
    g_videoWindow->put_WindowStyleEx(WS_EX_NOACTIVATE);
    g_videoWindow->put_Visible(OATRUE);
    if (g_settings.fit == FitMode::Center) {
        g_videoWindow->SetWindowPosition(rc.left, rc.top,
            rc.right - rc.left, rc.bottom - rc.top);
    } else {
        g_videoWindow->SetWindowPosition(rc.left, rc.top,
            rc.right - rc.left, rc.bottom - rc.top);
    }
}

bool StartMediaFoundation() {
    ReleaseMediaFoundation();
    if (g_settings.videoPath.empty() || !fs::exists(g_settings.videoPath) || !g_wallWindow)
        return false;

    if (!g_mfStarted) {
        g_mfPlatModule = LoadLibraryW(L"mfplat.dll");
        g_mfPlayModule = LoadLibraryW(L"mfplay.dll");
        if (!g_mfPlatModule || !g_mfPlayModule) return false;
        auto mfStartup = reinterpret_cast<MfStartupFn>(
            GetProcAddress(g_mfPlatModule, "MFStartup"));
        if (!mfStartup || FAILED(mfStartup(MF_VERSION, MFSTARTUP_FULL))) return false;
        g_mfStarted = true;
    }

    auto mfpCreate = reinterpret_cast<MfpCreateMediaPlayerFn>(
        GetProcAddress(g_mfPlayModule, "MFPCreateMediaPlayer"));
    if (!mfpCreate) return false;
    HRESULT hr = mfpCreate(
        g_settings.videoPath.c_str(),
        TRUE,
        MFP_OPTION_NONE,
        &g_mfCallback,
        g_wallWindow,
        &g_mfPlayer);
    if (FAILED(hr) || !g_mfPlayer) {
        g_mfPlayer = nullptr;
        return false;
    }

    g_mfPlayer->SetBorderColor(RGB(0, 0, 0));
    g_mfPlayer->SetAspectRatioMode(
        g_settings.fit == FitMode::Stretch
            ? MFVideoARMode_None
            : MFVideoARMode_PreservePicture);
    g_mfPlayer->SetVolume(g_settings.muted ? 0.0f : g_settings.volume / 100.0f);
    g_mfPlayer->SetMute(g_settings.muted ? TRUE : FALSE);
    g_settings.paused = false;
    return true;
}

bool StartVideo() {
    ReleaseMediaFoundation();
    ReleaseGraph();
    StopFFmpeg();
    if (g_settings.videoPath.empty() || !fs::exists(g_settings.videoPath)) return false;
    StopSourceReader();
    if (StartFFmpeg()) {
        g_settings.paused = false;
        return true;
    }

    if (SUCCEEDED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&g_graph)))) {
        if (SUCCEEDED(CoCreateInstance(CLSID_VideoMixingRenderer9, nullptr, CLSCTX_INPROC_SERVER,
            IID_IBaseFilter, reinterpret_cast<void**>(&g_vmrFilter)))) {
            IVMRFilterConfig9* vmrConfig = nullptr;
            if (SUCCEEDED(g_vmrFilter->QueryInterface(IID_IVMRFilterConfig9,
                reinterpret_cast<void**>(&vmrConfig)))) {
                vmrConfig->SetNumberOfStreams(1);
                vmrConfig->SetRenderingMode(VMR9Mode_Windowless);
                vmrConfig->Release();
            }
            if (SUCCEEDED(g_vmrFilter->QueryInterface(IID_IVMRWindowlessControl9,
                reinterpret_cast<void**>(&g_vmrWindowless)))) {
                g_vmrWindowless->SetVideoClippingWindow(g_wallWindow);
                g_vmrWindowless->SetBorderColor(RGB(0, 0, 0));
                if (SUCCEEDED(g_graph->AddFilter(g_vmrFilter, L"Video Mixing Renderer 9")) &&
                    SUCCEEDED(g_graph->RenderFile(g_settings.videoPath.c_str(), nullptr))) {
                    g_graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&g_control));
                    g_graph->QueryInterface(IID_IMediaSeeking, reinterpret_cast<void**>(&g_seeking));
                    g_graph->QueryInterface(IID_IBasicAudio, reinterpret_cast<void**>(&g_audio));
                    g_graph->QueryInterface(IID_IMediaEventEx, reinterpret_cast<void**>(&g_mediaEvents));
                    if (g_mediaEvents)
                        g_mediaEvents->SetNotifyWindow(reinterpret_cast<OAHWND>(g_wallWindow), WM_APP_DESKTOP, 0);
                    if (g_audio)
                        g_audio->put_Volume(g_settings.muted ? -10000 : -5000 + g_settings.volume * 50);
                    ApplyFit();
                    if (g_control) g_control->Run();
                    g_settings.paused = false;
                    return true;
                }
            }
        }
    }
    ReleaseGraph();

    if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&g_graph))))
        return StartMediaFoundation();
    if (FAILED(g_graph->RenderFile(g_settings.videoPath.c_str(), nullptr))) {
        ReleaseGraph();
        return StartMediaFoundation();
    }
    g_graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&g_control));
    g_graph->QueryInterface(IID_IMediaSeeking, reinterpret_cast<void**>(&g_seeking));
    g_graph->QueryInterface(IID_IVideoWindow, reinterpret_cast<void**>(&g_videoWindow));
    g_graph->QueryInterface(IID_IBasicAudio, reinterpret_cast<void**>(&g_audio));
    g_graph->QueryInterface(IID_IMediaEventEx, reinterpret_cast<void**>(&g_mediaEvents));

    if (!g_videoWindow) {
        ReleaseGraph();
        return StartMediaFoundation();
    }

    if (g_videoWindow) {
        g_videoWindow->put_WindowStyle(WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
        g_videoWindow->put_WindowStyleEx(WS_EX_NOACTIVATE);
        g_videoWindow->put_Owner(reinterpret_cast<OAHWND>(g_wallWindow));
        g_videoWindow->put_MessageDrain(reinterpret_cast<OAHWND>(g_wallWindow));
        g_videoWindow->put_AutoShow(OATRUE);
        g_videoWindow->put_Caption(OAFALSE);
        g_videoWindow->put_Visible(OATRUE);
    }
    if (g_audio) g_audio->put_Volume(g_settings.muted ? -10000 : -5000 + g_settings.volume * 50);
    if (g_mediaEvents) g_mediaEvents->SetNotifyWindow(reinterpret_cast<OAHWND>(g_wallWindow), WM_APP_DESKTOP, 0);
    ApplyFit();
    if (g_control) g_control->Run();
    g_settings.paused = false;
    return true;
}

void TogglePause() {
    if (g_sourceReader) {
        g_settings.paused = !g_settings.paused;
        return;
    }
    if (g_ffmpegProcess) {
        if (g_settings.paused) StartFFmpeg();
        else StopFFmpeg();
        g_settings.paused = !g_settings.paused;
        return;
    }
    if (g_mfPlayer) {
        MFP_MEDIAPLAYER_STATE state = MFP_MEDIAPLAYER_STATE_EMPTY;
        g_mfPlayer->GetState(&state);
        if (g_settings.paused) g_mfPlayer->Play();
        else g_mfPlayer->Pause();
        g_settings.paused = !g_settings.paused;
        return;
    }
    if (!g_control) return;
    if (g_settings.paused) g_control->Run();
    else g_control->Pause();
    g_settings.paused = !g_settings.paused;
}

void ToggleMute() {
    g_settings.muted = !g_settings.muted;
    if (g_mfPlayer) {
        g_mfPlayer->SetMute(g_settings.muted ? TRUE : FALSE);
        g_mfPlayer->SetVolume(g_settings.muted ? 0.0f : g_settings.volume / 100.0f);
    }
    if (g_audio) g_audio->put_Volume(g_settings.muted ? -10000 : -5000 + g_settings.volume * 50);
    SaveSettings();
}

void SetVolume(int volume) {
    g_settings.volume = std::clamp(volume, 0, 100);
    if (g_mfPlayer)
        g_mfPlayer->SetVolume(g_settings.muted ? 0.0f : g_settings.volume / 100.0f);
    if (g_audio) g_audio->put_Volume(g_settings.muted ? -10000 : -5000 + g_settings.volume * 50);
}

void ChooseVideo(HWND owner) {
    OPENFILENAMEW ofn{};
    wchar_t file[MAX_PATH]{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = L"MP4 Video\0*.mp4\0All Files\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    ofn.lpstrDefExt = L"mp4";
    if (GetOpenFileNameW(&ofn)) {
        g_settings.videoPath = file;
        g_settings.paused = false;
        SaveSettings();
        if (!StartVideo()) {
            MessageBoxW(owner, L"无法播放所选 MP4。\n请确认文件未损坏，且视频使用 H.264 编码。",
                L"海绵动态壁纸", MB_OK | MB_ICONERROR);
        }
    }
}

HMENU CreateTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1001, L"导入 MP4...");
    AppendMenuW(menu, MF_STRING, 1002, g_settings.paused ? L"继续播放" : L"暂停播放");
    AppendMenuW(menu, MF_STRING, 1003, g_settings.muted ? L"取消静音" : L"静音");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 1004, L"设置...");
    AppendMenuW(menu, MF_STRING, 1005, L"退出");
    return menu;
}

void ShowTrayMenu(HWND hwnd) {
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    HMENU menu = CreateTrayMenu(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

void AddTray(HWND hwnd) {
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = hwnd;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_tray.uCallbackMessage = WM_APP_TRAY;
    g_tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_tray.szTip, L"海绵动态壁纸");
    Shell_NotifyIconW(NIM_ADD, &g_tray);
}

LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        CreateWindowExW(0, L"STATIC", L"音量", WS_CHILD | WS_VISIBLE, 20, 20, 80, 20, hwnd, nullptr, nullptr, nullptr);
        CreateWindowExW(0, L"msctls_trackbar32", nullptr, WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
            100, 16, 240, 30, hwnd, reinterpret_cast<HMENU>(2001), nullptr, nullptr);
        SendDlgItemMessageW(hwnd, 2001, TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        SendDlgItemMessageW(hwnd, 2001, TBM_SETPOS, TRUE, g_settings.volume);

        CreateWindowExW(0, L"BUTTON", L"静音", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            20, 58, 100, 24, hwnd, reinterpret_cast<HMENU>(2002), nullptr, nullptr);
        CheckDlgButton(hwnd, 2002, g_settings.muted ? BST_CHECKED : BST_UNCHECKED);

        CreateWindowExW(0, L"BUTTON", L"循环播放", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            130, 58, 100, 24, hwnd, reinterpret_cast<HMENU>(2003), nullptr, nullptr);
        CheckDlgButton(hwnd, 2003, g_settings.loop ? BST_CHECKED : BST_UNCHECKED);

        CreateWindowExW(0, L"BUTTON", L"开机启动", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            240, 58, 100, 24, hwnd, reinterpret_cast<HMENU>(2004), nullptr, nullptr);
        CheckDlgButton(hwnd, 2004, g_settings.startup ? BST_CHECKED : BST_UNCHECKED);

        CreateWindowExW(0, L"STATIC", L"画面", WS_CHILD | WS_VISIBLE, 20, 96, 80, 20, hwnd, nullptr, nullptr, nullptr);
        HWND combo = CreateWindowExW(0, L"COMBOBOX", nullptr, WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST,
            100, 92, 240, 100, hwnd, reinterpret_cast<HMENU>(2005), nullptr, nullptr);
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"填充（保持比例）"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"拉伸（铺满屏幕）"));
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"居中"));
        SendMessageW(combo, CB_SETCURSEL, static_cast<int>(g_settings.fit), 0);

        CreateWindowExW(0, L"BUTTON", L"导入 MP4", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            20, 136, 100, 30, hwnd, reinterpret_cast<HMENU>(2006), nullptr, nullptr);
        CreateWindowExW(0, L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
            130, 136, 100, 30, hwnd, reinterpret_cast<HMENU>(2007), nullptr, nullptr);
        CreateWindowExW(0, L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            240, 136, 100, 30, hwnd, reinterpret_cast<HMENU>(2008), nullptr, nullptr);
        return 0;
    }
    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(lParam) == GetDlgItem(hwnd, 2001)) {
            int volume = static_cast<int>(SendDlgItemMessageW(hwnd, 2001, TBM_GETPOS, 0, 0));
            SetVolume(volume);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 2006:
            ChooseVideo(hwnd);
            break;
        case 2007: {
            g_settings.muted = IsDlgButtonChecked(hwnd, 2002) == BST_CHECKED;
            g_settings.loop = IsDlgButtonChecked(hwnd, 2003) == BST_CHECKED;
            bool startup = IsDlgButtonChecked(hwnd, 2004) == BST_CHECKED;
            if (startup != g_settings.startup) {
                g_settings.startup = startup;
                SetStartup(startup);
            }
            g_settings.fit = static_cast<FitMode>(SendDlgItemMessageW(hwnd, 2005, CB_GETCURSEL, 0, 0));
            g_settings.volume = static_cast<int>(SendDlgItemMessageW(hwnd, 2001, TBM_GETPOS, 0, 0));
            SetVolume(g_settings.volume);
            SaveSettings();
            ApplyFit();
            DestroyWindow(hwnd);
            break;
        }
        case 2008:
            DestroyWindow(hwnd);
            break;
        }
        return 0;
    case WM_DESTROY:
        g_settingsWindow = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ShowSettings(HINSTANCE instance) {
    if (g_settingsWindow) { SetForegroundWindow(g_settingsWindow); return; }
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);
    WNDCLASSW wc{};
    wc.lpfnWndProc = SettingsProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"SeaSpongeSettings";
    RegisterClassW(&wc);
    g_settingsWindow = CreateWindowW(L"SeaSpongeSettings", L"海绵动态壁纸 - 设置",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, 370, 220,
        nullptr, nullptr, instance, nullptr);
    if (g_settingsWindow) ShowWindow(g_settingsWindow, SW_SHOW);
}

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        auto* data = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        if (data && data->vkCode == 'D') {
            bool winDown =
                (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
            if (winDown && g_mainWindow) {
                PostMessageW(g_mainWindow, WM_APP_REBIND_DESKTOP, 0, 0);
            }
        }
    }
    return CallNextHookEx(g_keyboardHook, code, wParam, lParam);
}

LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_APP_REBIND_DESKTOP:
        SetTimer(hwnd, TIMER_REBIND_DESKTOP, 300, nullptr);
        return 0;
    case WM_APP_RESTART_FFMPEG:
        if (!g_settings.paused && g_settings.loop)
            StartFFmpeg();
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lParam) == WM_RBUTTONUP) ShowTrayMenu(hwnd);
        else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) ShowSettings(GetModuleHandleW(nullptr));
        return 0;
    case WM_APP_DESKTOP: {
        if (g_mediaEvents) {
            long code = 0;
            LONG_PTR param1 = 0, param2 = 0;
            while (g_mediaEvents->GetEvent(&code, &param1, &param2, 0) == S_OK) {
                g_mediaEvents->FreeEventParams(code, param1, param2);
                if (code == EC_COMPLETE) {
                    if (g_settings.loop && g_seeking) {
                        REFERENCE_TIME pos = 0;
                        g_seeking->SetPositions(&pos, AM_SEEKING_AbsolutePositioning,
                            &pos, AM_SEEKING_AbsolutePositioning);
                        if (g_control) g_control->Run();
                    } else if (g_control) g_control->Stop();
                }
            }
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == TIMER_KEEP_DESKTOP) {
            RebindWallpaperToDesktop();
            if (g_videoWindow) ApplyFit();
        } else if (wParam == TIMER_REBIND_DESKTOP) {
            KillTimer(hwnd, TIMER_REBIND_DESKTOP);
            RebindWallpaperToDesktop();
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 1001: ChooseVideo(hwnd); break;
        case 1002: TogglePause(); break;
        case 1003: ToggleMute(); break;
        case 1004: ShowSettings(GetModuleHandleW(nullptr)); break;
        case 1005:
            SaveSettings();
            PostQuitMessage(0);
            break;
        }
        return 0;
    case WM_DISPLAYCHANGE:
        if (g_wallWindow) ApplyDesktopRect();
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, TIMER_KEEP_DESKTOP);
        KillTimer(hwnd, TIMER_REBIND_DESKTOP);
        if (g_keyboardHook) {
            UnhookWindowsHookEx(g_keyboardHook);
            g_keyboardHook = nullptr;
        }
        Shell_NotifyIconW(NIM_DELETE, &g_tray);
        StopSourceReader();
        StopFFmpeg();
        ReleaseMediaFoundation();
        ReleaseGraph();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (!g_frameLockReady) {
        InitializeCriticalSection(&g_frameLock);
        g_frameLockReady = true;
    }
    MFStartup(MF_VERSION);

    g_singleInstanceMutex = CreateMutexW(nullptr, TRUE,
        L"Local\\SeaSpongeWallpaper.SingleInstance");
    if (!g_singleInstanceMutex ||
        GetLastError() == ERROR_ALREADY_EXISTS) {
        if (g_singleInstanceMutex) CloseHandle(g_singleInstanceMutex);
        CoUninitialize();
        return 0;
    }

    LoadSettings();
    SetStartup(g_settings.startup);

    WNDCLASSW wc{};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"SeaSpongeWallpaperMain";
    RegisterClassW(&wc);

    HWND main = CreateWindowW(L"SeaSpongeWallpaperMain", L"海绵动态壁纸",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1, 1,
        nullptr, nullptr, instance, nullptr);
    if (!main) return 1;
    g_mainWindow = main;
    g_keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL,
        LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);

    WNDCLASSW wallClass{};
    wallClass.lpfnWndProc = WallWindowProc;
    wallClass.hInstance = instance;
    wallClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wallClass.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wallClass.lpszClassName = L"SeaSpongeWallpaperCanvas";
    RegisterClassW(&wallClass);

    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
    g_desktopHost = FindDesktopWorker();
    if (!g_desktopHost) g_desktopHost = progman;

    RECT rc{};
    if (!g_desktopHost || !GetClientRect(g_desktopHost, &rc)) {
        rc.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        rc.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        rc.right = rc.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        rc.bottom = rc.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    g_virtualScreenRect = rc;
    int width = rc.right - rc.left;
    int height = rc.bottom - rc.top;
    g_wallWindow = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"SeaSpongeWallpaperCanvas",
        nullptr, WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
        rc.left, rc.top, width, height,
        g_desktopHost, nullptr, instance, nullptr);
    SetWindowPos(g_wallWindow, HWND_TOP, rc.left, rc.top, width, height,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);

    AddTray(main);
    SetTimer(main, TIMER_KEEP_DESKTOP, 1000, nullptr);
    if (!g_settings.videoPath.empty()) StartVideo();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DestroyWindow(g_wallWindow);
    if (g_mfStarted) {
        if (g_mfPlatModule) {
            auto mfShutdown = reinterpret_cast<MfShutdownFn>(
                GetProcAddress(g_mfPlatModule, "MFShutdown"));
            if (mfShutdown) mfShutdown();
        }
        g_mfStarted = false;
    }
    if (g_mfPlayModule) { FreeLibrary(g_mfPlayModule); g_mfPlayModule = nullptr; }
    if (g_mfPlatModule) { FreeLibrary(g_mfPlatModule); g_mfPlatModule = nullptr; }
    if (g_singleInstanceMutex) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
    StopSourceReader();
    MFShutdown();
    if (g_frameLockReady) {
        DeleteCriticalSection(&g_frameLock);
        g_frameLockReady = false;
    }
    CoUninitialize();
    return 0;
}
