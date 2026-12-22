#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dshow.h>
#include <strmif.h>
#include <control.h>
#include <evcode.h>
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

#pragma comment(lib, "strmiids.lib")

namespace fs = std::filesystem;

static constexpr UINT WM_APP_TRAY = WM_APP + 1;
static constexpr UINT WM_APP_DESKTOP = WM_APP + 2;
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
IMFPMediaPlayer* g_mfPlayer = nullptr;
HWND g_mfVideoWindow = nullptr;
HWND g_desktopHost = nullptr;
bool g_mfStarted = false;
HMODULE g_mfPlayModule = nullptr;
HMODULE g_mfPlatModule = nullptr;
HANDLE g_singleInstanceMutex = nullptr;
RECT g_virtualScreenRect{};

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
            HWND previous = GetWindow(hwnd, GW_HWNDPREV);
            HWND next = GetWindow(hwnd, GW_HWNDNEXT);
            wchar_t neighborClass[64]{};
            if (previous) {
                GetClassNameW(previous, neighborClass, 64);
                if (_wcsicmp(neighborClass, L"WorkerW") == 0) g_desktopHost = previous;
            }
            if (!g_desktopHost && next) {
                GetClassNameW(next, neighborClass, 64);
                if (_wcsicmp(neighborClass, L"WorkerW") == 0) g_desktopHost = next;
            }
            return g_desktopHost ? FALSE : TRUE;
        }
        if (!g_desktopHost) g_desktopHost = hwnd;
    }
    return TRUE;
}

HWND FindDesktopWorker() {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, nullptr);
    g_desktopHost = nullptr;
    EnumWindows(EnumDesktopWindowsProc, 0);
    if (g_desktopHost) return g_desktopHost;
    return progman;
}

void ApplyFit();

void ApplyDesktopRect() {
    if (!g_wallWindow) return;
    if (g_desktopHost) {
        RECT rc{};
        GetClientRect(g_desktopHost, &rc);
        g_virtualScreenRect = rc;
    } else {
        g_virtualScreenRect.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        g_virtualScreenRect.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        g_virtualScreenRect.right = g_virtualScreenRect.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        g_virtualScreenRect.bottom = g_virtualScreenRect.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    int width = g_virtualScreenRect.right - g_virtualScreenRect.left;
    int height = g_virtualScreenRect.bottom - g_virtualScreenRect.top;
    SetWindowPos(g_wallWindow, HWND_BOTTOM,
        g_virtualScreenRect.left, g_virtualScreenRect.top, width, height,
        SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    ApplyFit();
}

LRESULT CALLBACK WallWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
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
        HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &ps.rcPaint, brush);
        DeleteObject(brush);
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
    if (g_settings.videoPath.empty() || !fs::exists(g_settings.videoPath)) return false;
    if (StartMediaFoundation()) return true;

    if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
        IID_IGraphBuilder, reinterpret_cast<void**>(&g_graph)))) return false;
    if (FAILED(g_graph->RenderFile(g_settings.videoPath.c_str(), nullptr))) {
        ReleaseGraph();
        return false;
    }
    g_graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&g_control));
    g_graph->QueryInterface(IID_IMediaSeeking, reinterpret_cast<void**>(&g_seeking));
    g_graph->QueryInterface(IID_IVideoWindow, reinterpret_cast<void**>(&g_videoWindow));
    g_graph->QueryInterface(IID_IBasicAudio, reinterpret_cast<void**>(&g_audio));
    g_graph->QueryInterface(IID_IMediaEventEx, reinterpret_cast<void**>(&g_mediaEvents));

    if (g_videoWindow) {
        g_videoWindow->put_Owner(reinterpret_cast<OAHWND>(g_wallWindow));
        g_videoWindow->put_WindowStyle(WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
        g_videoWindow->put_MessageDrain(reinterpret_cast<OAHWND>(g_wallWindow));
        g_videoWindow->put_AutoShow(OATRUE);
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

LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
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
            ApplyDesktopRect();
            if (g_videoWindow) ApplyFit();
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
        Shell_NotifyIconW(NIM_DELETE, &g_tray);
        ReleaseMediaFoundation();
        ReleaseGraph();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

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

    WNDCLASSW wallClass{};
    wallClass.lpfnWndProc = WallWindowProc;
    wallClass.hInstance = instance;
    wallClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wallClass.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wallClass.lpszClassName = L"SeaSpongeWallpaperCanvas";
    RegisterClassW(&wallClass);

    g_desktopHost = FindDesktopWorker();
    RECT rc{};
    if (g_desktopHost) GetClientRect(g_desktopHost, &rc);
    else {
        rc.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        rc.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        rc.right = rc.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        rc.bottom = rc.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    }
    g_virtualScreenRect = rc;
    int width = rc.right - rc.left;
    int height = rc.bottom - rc.top;
    g_wallWindow = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        L"SeaSpongeWallpaperCanvas",
        nullptr, (g_desktopHost ? WS_CHILD : WS_POPUP) | WS_VISIBLE | WS_CLIPSIBLINGS,
        rc.left, rc.top, width, height,
        g_desktopHost, nullptr, instance, nullptr);
    SetWindowPos(g_wallWindow, HWND_BOTTOM, rc.left, rc.top, width, height,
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
    CoUninitialize();
    return 0;
}
