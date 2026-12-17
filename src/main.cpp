// AudioToggle - lightweight Windows tray audio output switcher
// Left-click tray icon / Ctrl+Alt+F11: toggle between two chosen devices.
// Right-click tray icon: modern panel (Apple-style) to pick devices & options.
// Ctrl+Alt+F10: system-wide microphone mute toggle (all capture endpoints).
// Single exe, no installer, no runtime, no network, no telemetry.

#define WIN32_LEAN_AND_MEAN
#define INITGUID
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cwctype>
#include <cstdarg>
#include <cstdio>
#include <cmath>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "advapi32.lib")

using namespace Gdiplus;

// ---------- undocumented IPolicyConfig (same interface SoundSwitch/NirSoft use) ----------
struct IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, BOOL, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, BOOL, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR pszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, BOOL) = 0;
};
static const CLSID CLSID_PolicyConfig = {0x870af99c,0x171d,0x4f9e,{0xaf,0x0d,0xe6,0x3d,0xf4,0x0c,0x2b,0xc9}};
static const IID IID_IPolicyConfig    = {0xf8679f50,0x850a,0x41cf,{0x9c,0x72,0x43,0x0f,0x29,0x02,0x90,0xc8}};

// ---------- globals ----------
static const UINT WM_TRAY = WM_APP + 1;
static const UINT WM_SHOW_PANEL = WM_APP + 2;
static const UINT WM_DEVICE_CHANGED = WM_APP + 20;
static const UINT WM_VOLUME_CHANGED = WM_APP + 21;
static const int HOTKEY_ID = 1;
static const int HOTKEY_PANEL_ID = 2;
static const int HOTKEY_MIC_ID = 3;
static const int TRAY_ID = 1;

struct Device { std::wstring id, name; };

static HINSTANCE g_inst = nullptr;
static HWND g_main = nullptr, g_panel = nullptr, g_toast = nullptr;
static NOTIFYICONDATAW g_nid = {};
// Fixed tray-icon identity: Windows remembers show/hide preference by GUID.
// Bound to exe path, so keep the exe in one folder and overwrite on upgrade.
static const GUID TRAY_GUID = {0x410a41e0, 0xe30f, 0x4c37,
    {0x9d, 0x11, 0x8e, 0x86, 0x0c, 0xae, 0x3f, 0xd3}};
static bool g_trayGuidOk = true; // false if GUID add failed (exe moved): fall back to uID
static UINT TrayFlags(UINT base) { return base | (g_trayGuidOk ? NIF_GUID : 0); }

// Event-driven device/volume notifications (like SoundSwitch/EarTrumpet):
// callbacks run on system threads and only post to the main window.
class DeviceNotifyClient : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = this; return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Post(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eRender) Post();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        Post(); return S_OK;
    }
private:
    void Post() { if (g_main) PostMessageW(g_main, WM_DEVICE_CHANGED, 0, 0); }
};
class VolumeNotifyClient : public IAudioEndpointVolumeCallback {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *ppv = this; return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA data) override {
        if (g_main && data)
            PostMessageW(g_main, WM_VOLUME_CHANGED,
                         (WPARAM)(data->fMasterVolume * 1000.0f), 0);
        return S_OK;
    }
};
static DeviceNotifyClient g_deviceNotify;
static VolumeNotifyClient g_volumeNotify;
static IMMDeviceEnumerator* g_enum = nullptr;
static IAudioEndpointVolume* g_volNotifyObj = nullptr;
static std::wstring g_volNotifyId;
static std::vector<Device> g_devices;
static std::wstring g_currentId;
static std::wstring g_cfgPath;
static std::wstring g_idA, g_nameA, g_idB, g_nameB;
static bool g_notify = true;
static bool g_sound = true;   // 提示音
static float g_soundVol = 0.5f;   // 提示音量 0..1
static float g_volumeFwd = 0.5f;   // master volume cache for cue compensation
static int g_soundRowY = -1000;
static bool g_soundDragging = false;
#include <mmsystem.h>
// Prompt cues run on one dedicated worker thread. The worker owns the sample
// buffer and WAVEHDR until waveOut reports completion; rapid requests replace
// the pending cue instead of overwriting a buffer that is still playing.
enum CueKind { CUE_DOWN = 0, CUE_UP = 1, CUE_VOLUME = 2 };
struct CueRequest {
    int kind = CUE_UP;
    float soundVol = 0.5f;
    float fallbackSysVol = 0.5f;
    bool valid = false;
};
static SRWLOCK g_cueLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_cueReady = CONDITION_VARIABLE_INIT;
static CueRequest g_cuePending;
static bool g_cueWorkerStarted = false;

static float CueRealtimeSysVolume(float fallback) {
    float sys = fallback;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&en)) && en) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
            IAudioEndpointVolume* vol = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                        (void**)&vol)) && vol) {
                float f = 0;
                if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&f))) sys = f;
                vol->Release();
            }
            dev->Release();
        }
        en->Release();
    }
    return sys;
}
static bool CueHasPending() {
    AcquireSRWLockShared(&g_cueLock);
    bool valid = g_cuePending.valid;
    ReleaseSRWLockShared(&g_cueLock);
    return valid;
}
static void CuePlayOne(const CueRequest& req) {
    const int SR = 44100, N = SR * 45 / 100;
    static short buf[44100 * 45 / 100]; // worker-thread only
    float sys = CueRealtimeSysVolume(req.fallbackSysVol);
    if (sys < 0.05f) sys = 0.05f;
    float comp = 1.0f / sqrtf(sys / 0.5f);
    if (comp > 2.0f) comp = 2.0f;
    if (comp < 0.5f) comp = 0.5f;

    const bool single = req.kind == CUE_VOLUME;
    const float f1 = req.kind == CUE_DOWN ? 880.0f : (single ? 659.25f : 587.0f);
    const float f2 = req.kind == CUE_DOWN ? 587.0f : 880.0f;
    const float amp = single ? 0.42f : 0.6f;
    for (int i = 0; i < N; i++) {
        float v = 0;
        const float fs[2] = {f1, f2};
        const int notes = single ? 1 : 2;
        for (int k = 0; k < notes; k++) {
            float tt = (i - (k ? SR * 9 / 100 : 0)) / (float)SR;
            if (tt < 0) continue;
            float env = expf(-tt * 18.0f);
            v += env * (sinf(6.2831853f * fs[k] * tt)
                 + 0.4f * expf(-tt * 40.0f) * sinf(6.2831853f * fs[k] * 4 * tt)
                 + 0.15f * expf(-tt * 80.0f) * sinf(6.2831853f * fs[k] * 10 * tt));
        }
        float s = v * amp * req.soundVol * comp;
        if (s > 1) s = 1;
        if (s < -1) s = -1;
        buf[i] = (short)(s * 32767);
    }

    WAVEFORMATEX wf = {WAVE_FORMAT_PCM, 1, SR, SR * 2, 2, 16, 0};
    HANDLE doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!doneEvent) return;
    HWAVEOUT h = nullptr;
    if (waveOutOpen(&h, WAVE_MAPPER, &wf, (DWORD_PTR)doneEvent, 0,
                    CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(doneEvent);
        return;
    }
    WAVEHDR hdr = {};
    hdr.lpData = (LPSTR)buf;
    hdr.dwBufferLength = N * 2;
    if (waveOutPrepareHeader(h, &hdr, sizeof(hdr)) != MMSYSERR_NOERROR) {
        waveOutClose(h);
        CloseHandle(doneEvent);
        return;
    }
    ResetEvent(doneEvent);
    if (waveOutWrite(h, &hdr, sizeof(hdr)) == MMSYSERR_NOERROR) {
        DWORD started = GetTickCount();
        while (!(hdr.dwFlags & WHDR_DONE)) {
            if (CueHasPending()) {
                waveOutReset(h); // newest cue replaces the one still playing
                break;
            }
            if (GetTickCount() - started > 2000) {
                waveOutReset(h);
                break;
            }
            WaitForSingleObject(doneEvent, 10);
        }
        started = GetTickCount();
        while (!(hdr.dwFlags & WHDR_DONE) && GetTickCount() - started <= 2000)
            WaitForSingleObject(doneEvent, 10);
    }
    if (hdr.dwFlags & WHDR_DONE)
        waveOutUnprepareHeader(h, &hdr, sizeof(hdr));
    waveOutClose(h);
    CloseHandle(doneEvent);
}
static DWORD WINAPI CueWorker(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        CueRequest req;
        AcquireSRWLockExclusive(&g_cueLock);
        while (!g_cuePending.valid)
            SleepConditionVariableSRW(&g_cueReady, &g_cueLock, INFINITE, 0);
        req = g_cuePending;
        g_cuePending.valid = false;
        ReleaseSRWLockExclusive(&g_cueLock);
        CuePlayOne(req);
    }
    return 0;
}
static void QueueCue(int kind) {
    if (!g_sound || g_soundVol <= 0.001f) return;
    AcquireSRWLockExclusive(&g_cueLock);
    if (!g_cueWorkerStarted) {
        HANDLE th = CreateThread(nullptr, 0, CueWorker, nullptr, 0, nullptr);
        if (th) {
            CloseHandle(th);
            g_cueWorkerStarted = true;
        }
    }
    if (g_cueWorkerStarted) {
        g_cuePending.kind = kind;
        g_cuePending.soundVol = g_soundVol;
        g_cuePending.fallbackSysVol = g_volumeFwd;
        g_cuePending.valid = true;
        WakeConditionVariable(&g_cueReady);
    }
    ReleaseSRWLockExclusive(&g_cueLock);
}
static void PlayCue(bool unmute) { QueueCue(unmute ? CUE_UP : CUE_DOWN); }
static void PlayVolumeCue() { QueueCue(CUE_VOLUME); }
static std::vector<std::wstring> g_hiddenIds, g_hiddenNames;
static std::vector<std::wstring> g_aliasIds, g_aliasNames, g_aliasOrigs; // display-only rename
static bool g_renameOpen = false;
static std::wstring g_renameId, g_renameOrig;
static HWND g_renameWnd = nullptr, g_renameEdit = nullptr;
static HFONT g_renameFont = nullptr;
static bool g_editMode = false;
static bool g_settingsMode = false;
static bool g_dark = false;
static float g_scale = 1.0f;
static DWORD g_lastPanelHide = 0;
static DWORD g_panelShownAt = 0;
static DWORD g_lastAutoHideTick = 0;
static bool g_panelWasActive = false;
static bool g_hotkeyOk = false;
static const UINT HK_DEFAULT_SWITCH_MODS = MOD_CONTROL | MOD_ALT;
static const UINT HK_DEFAULT_SWITCH_VK = VK_F11;
static const UINT HK_DEFAULT_MIC_MODS = MOD_CONTROL | MOD_ALT;
static const UINT HK_DEFAULT_MIC_VK = VK_F10;
static UINT g_hkSwitchMods = HK_DEFAULT_SWITCH_MODS, g_hkSwitchVk = HK_DEFAULT_SWITCH_VK;
static UINT g_hkMicMods = HK_DEFAULT_MIC_MODS, g_hkMicVk = HK_DEFAULT_MIC_VK;
static int g_captureKind = 0; // 0=none 9=recording switch hotkey 10=recording mic hotkey
static std::wstring HotkeyName(UINT mods, UINT vk) {
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT) s += L"Alt+";
    if (mods & MOD_SHIFT) s += L"Shift+";
    if (mods & MOD_WIN) s += L"Win+";
    wchar_t buf[64] = {};
    LONG l = (LONG)(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16);
    if (vk >= VK_PRIOR && vk <= VK_DELETE) l |= (1 << 24);
    if (GetKeyNameTextW(l, buf, 64) > 0) s += buf;
    else s += L"?";
    return s;
}
struct HotkeyRegResult {
    bool switchOk = false, panelOk = false, micOk = false;
    DWORD switchErr = 0, panelErr = 0, micErr = 0;
    bool AllOk() const { return switchOk && panelOk && micOk; }
};
static HotkeyRegResult RegisterHotkeySet(UINT switchMods, UINT switchVk, UINT micMods, UINT micVk) {
    UnregisterHotKey(g_main, HOTKEY_ID);
    UnregisterHotKey(g_main, HOTKEY_PANEL_ID);
    UnregisterHotKey(g_main, HOTKEY_MIC_ID);
    HotkeyRegResult r;
    r.switchOk = RegisterHotKey(g_main, HOTKEY_ID, switchMods | MOD_NOREPEAT, switchVk) != FALSE;
    if (!r.switchOk) r.switchErr = GetLastError();
    r.panelOk = RegisterHotKey(g_main, HOTKEY_PANEL_ID,
                               switchMods | MOD_SHIFT | MOD_NOREPEAT, switchVk) != FALSE;
    if (!r.panelOk) r.panelErr = GetLastError();
    r.micOk = RegisterHotKey(g_main, HOTKEY_MIC_ID, micMods | MOD_NOREPEAT, micVk) != FALSE;
    if (!r.micOk) r.micErr = GetLastError();
    return r;
}
static bool RegisterAllHotkeys() {
    HotkeyRegResult r = RegisterHotkeySet(g_hkSwitchMods, g_hkSwitchVk, g_hkMicMods, g_hkMicVk);
    g_hotkeyOk = r.switchOk;
    return r.switchOk;
}
static bool HotkeysAreDefault() {
    return g_hkSwitchMods == HK_DEFAULT_SWITCH_MODS && g_hkSwitchVk == HK_DEFAULT_SWITCH_VK &&
           g_hkMicMods == HK_DEFAULT_MIC_MODS && g_hkMicVk == HK_DEFAULT_MIC_VK;
}
static HHOOK g_mouseHook = nullptr;
static float g_volume = 0.5f;      // current device master volume 0..1
static bool g_volDragging = false;
static int g_ssaa = 1; // 1x: corner AA comes from alpha-shaped fills
static int g_volRowY = 0;          // slider row top (unscaled)

// panel layout (unscaled units)
struct HitRect { RECT r; int kind; int index; }; // kind: 0 device row, 1 pin pill, 2 autostart, 3 notify, 4 exit
static std::vector<HitRect> g_hits;
static int g_hoverKind = -1, g_hoverIndex = -1;
static int g_pressKind = -1, g_pressIndex = -1;   // press feedback (visual, while pointer is inside)
static int g_pressOriginKind = -1, g_pressOriginIndex = -1; // click must start and end on same button
static float g_animT = 1.0f;                      // panel enter/exit progress 0..1
static bool g_closing = false;
static DWORD g_animStart = 0;
static float g_switchPos[3] = {-1, -1, -1};           // animated switch knob 0..1
static int g_panelW = 360, g_panelH = 300;
static BYTE g_panelAlpha = 0;
static int g_panelBaseY = 0, g_panelX = 0;
static const int TOAST_W = 360, TOAST_H = 56; // same width as panel, one line
static std::wstring g_toastText;
static int g_toastGlyph = 0; // 0=headphone 1=speaker 2=mic-on 3=mic-muted 4=keyboard
static BYTE g_toastAlpha = 0;
static int g_toastPhase = 0; // 0 in, 1 hold, 2 out
static DWORD g_toastStart = 0;
static int g_toastX = 0, g_toastY = 0, g_toastTargetY = 0;
static bool g_toastVisible = false;
static DWORD g_modeAnimStart = 0;   // settings/edit transition
static DWORD g_checkAnimStart = 0;  // check pop
static float g_knobScale = 1.0f;    // slider knob grow
static DWORD g_captureStart = 0;    // recording breathe
static DWORD g_lastActivity = 0;    // idle trim tracking
static bool g_trimmed = false;

// ---------- small utils ----------
static std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}
static bool ContainsI(const std::wstring& hay, const wchar_t* needle) {
    return ToLower(hay).find(ToLower(needle)) != std::wstring::npos;
}
static std::wstring StripNumPrefix(std::wstring s) {
    // Windows sometimes renames "Speakers" -> "3- Speakers" after port change
    size_t i = 0;
    while (i < s.size() && iswdigit(s[i])) i++;
    if (i > 0 && i + 1 < s.size() && s[i] == L'-' && s[i + 1] == L' ')
        return s.substr(i + 2);
    return s;
}
static std::wstring NormalizeName(std::wstring s) {
    s = StripNumPrefix(s);
    // "扬声器 (2- ZhuAudio)" -> "扬声器 (zhuaudio)" so renumbering still matches
    std::wstring out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'(') {
            size_t j = i + 1;
            while (j < s.size() && iswdigit(s[j])) j++;
            if (j > i + 1 && j + 1 < s.size() && s[j] == L'-' && s[j + 1] == L' ') {
                out += L'(';
                i = j + 1;
                continue;
            }
        }
        out += (wchar_t)towlower(s[i]);
    }
    return out;
}
static std::wstring AliasFor(const std::wstring& id, const std::wstring& orig) {
    for (size_t i = 0; i < g_aliasIds.size(); i++) {
        bool match = (!g_aliasIds[i].empty() && g_aliasIds[i] == id) ||
            (i < g_aliasOrigs.size() && !g_aliasOrigs[i].empty() &&
             NormalizeName(g_aliasOrigs[i]) == NormalizeName(orig));
        if (match && i < g_aliasNames.size()) return g_aliasNames[i];
    }
    return L"";
}
static std::wstring DisplayName(const std::wstring& id, const std::wstring& orig) {
    std::wstring a = AliasFor(id, orig);
    return a.empty() ? StripNumPrefix(orig) : a;
}
static bool IsHeadphoneName(const std::wstring& n) {
    return ContainsI(n, L"headphone") || ContainsI(n, L"headset") ||
           ContainsI(n, L"earphone") || ContainsI(n, L"earbud") ||
           ContainsI(n, L"airpods") || ContainsI(n, L"\x8033\x673a") || // 耳机
           ContainsI(n, L"ZG4") || ContainsI(n, L"\x70db\x9f99");      // 烛龙
}
static std::wstring ExeDir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p = buf;
    size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}
static std::wstring ExePath() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}
static bool FileWritable(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}
static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}
static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    return w;
}

static void Log(const char*, ...) {} // formal release: no log file
// ---------- config (plain key=value, next to exe if writable) ----------
static void InitConfigPath() {
    // Always %APPDATA%\AudioToggle so settings survive exe moves/upgrades/reboots.
    wchar_t appdata[MAX_PATH] = {};
    SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata);
    std::wstring dir = std::wstring(appdata) + L"\\AudioToggle";
    CreateDirectoryW(dir.c_str(), nullptr);
    g_cfgPath = dir + L"\\AudioToggle.ini";
    // migrate legacy ini next to exe (first run of new version)
    std::wstring legacy = ExeDir() + L"\\AudioToggle.ini";
    if (GetFileAttributesW(g_cfgPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(legacy.c_str()) != INVALID_FILE_ATTRIBUTES) {
        CopyFileW(legacy.c_str(), g_cfgPath.c_str(), FALSE);
    }
}
static void LoadConfig() {
    FILE* f = _wfopen(g_cfgPath.c_str(), L"rb");
    if (!f) return;
    std::string all;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
    fclose(f);
    size_t pos = 0;
    while (pos < all.size()) {
        size_t eol = all.find('\n', pos);
        std::string line = all.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? all.size() : eol + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "idA") g_idA = Utf8ToWide(v);
        else if (k == "nameA") g_nameA = Utf8ToWide(v);
        else if (k == "idB") g_idB = Utf8ToWide(v);
        else if (k == "nameB") g_nameB = Utf8ToWide(v);
        else if (k == "notify") g_notify = (v != "0");
        else if (k == "sound") g_sound = (v != "0");
        else if (k == "soundVol") g_soundVol = (float)atof(v.c_str());
        else if (k == "hkSwitch" || k == "hkMic") {
            unsigned m = 0, vk = 0;
            if (sscanf(v.c_str(), "%u,%u", &m, &vk) == 2 && vk) {
                if (k == "hkSwitch") { g_hkSwitchMods = m; g_hkSwitchVk = vk; }
                else { g_hkMicMods = m; g_hkMicVk = vk; }
            }
        }
        else if (k == "hiddenId") g_hiddenIds.push_back(Utf8ToWide(v));
        else if (k == "hiddenName") g_hiddenNames.push_back(Utf8ToWide(v));
        else if (k == "aliasId") g_aliasIds.push_back(Utf8ToWide(v));
        else if (k == "aliasName") g_aliasNames.push_back(Utf8ToWide(v));
        else if (k == "aliasOrig") g_aliasOrigs.push_back(Utf8ToWide(v));
    }
}
static void SaveConfig() {
    FILE* f = _wfopen(g_cfgPath.c_str(), L"wb");
    if (!f) return;
    auto put = [&](const char* k, const std::wstring& v) {
        std::string line = std::string(k) + "=" + WideToUtf8(v) + "\n";
        fwrite(line.data(), 1, line.size(), f);
    };
    put("idA", g_idA); put("nameA", g_nameA);
    put("idB", g_idB); put("nameB", g_nameB);
    put("notify", g_notify ? L"1" : L"0");
    put("sound", g_sound ? L"1" : L"0");
    { wchar_t b[32]; swprintf(b, 32, L"%.3f", g_soundVol); put("soundVol", b); }
    { wchar_t b[32]; swprintf(b, 32, L"%u,%u", g_hkSwitchMods, g_hkSwitchVk); put("hkSwitch", b); }
    { wchar_t b[32]; swprintf(b, 32, L"%u,%u", g_hkMicMods, g_hkMicVk); put("hkMic", b); }
    for (size_t i = 0; i < g_hiddenIds.size(); i++) {
        put("hiddenId", g_hiddenIds[i]);
        put("hiddenName", i < g_hiddenNames.size() ? g_hiddenNames[i] : L"");
    }
    for (size_t i = 0; i < g_aliasIds.size(); i++) {
        put("aliasId", g_aliasIds[i]);
        put("aliasName", i < g_aliasNames.size() ? g_aliasNames[i] : L"");
        put("aliasOrig", i < g_aliasOrigs.size() ? g_aliasOrigs[i] : L"");
    }
    fclose(f);
}

// ---------- autostart ----------
static bool GetAutoStart() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    DWORD type = 0, size = 0;
    LONG r = RegQueryValueExW(k, L"AudioToggle", nullptr, &type, nullptr, &size);
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}
static void SetAutoStart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_WRITE, &k) != ERROR_SUCCESS) return;
    if (on) {
        std::wstring v = L"\"" + ExePath() + L"\"";
        RegSetValueExW(k, L"AudioToggle", 0, REG_SZ, (const BYTE*)v.c_str(),
                       (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"AudioToggle");
    }
    RegCloseKey(k);
}
static bool IsDarkMode() {
    DWORD v = 1, size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS)
        return v == 0;
    return false;
}

// ---------- audio ----------
static void RefreshDevices() {
    g_devices.clear();
    g_currentId.clear();
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en) return;
    IMMDevice* def = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(def->GetId(&id)) && id) { g_currentId = id; CoTaskMemFree(id); }
        def->Release();
    }
    IMMDeviceCollection* col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count; i++) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || !dev) continue;
            Device d;
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) { d.id = id; CoTaskMemFree(id); }
            IPropertyStore* ps = nullptr;
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &ps)) && ps) {
                PROPVARIANT pv;
                PropVariantInit(&pv);
                if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR)
                    d.name = pv.pwszVal;
                PropVariantClear(&pv);
                ps->Release();
            }
            if (d.name.empty()) d.name = L"\x672a\x77e5\x8bbe\x5907"; // 未知设备
            if (!d.id.empty()) g_devices.push_back(d);
            dev->Release();
        }
        col->Release();
    }
    en->Release();
}
static const Device* FindDevice(const std::wstring& id, const std::wstring& name) {
    for (auto& d : g_devices) if (!id.empty() && d.id == id) return &d;
    std::wstring want = NormalizeName(name);
    for (auto& d : g_devices) if (NormalizeName(d.name) == want && !want.empty()) return &d;
    return nullptr;
}
static bool SwitchTo(const Device& d) {
    IPolicyConfig* pc = nullptr;
    if (FAILED(CoCreateInstance(CLSID_PolicyConfig, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IPolicyConfig, (void**)&pc)) || !pc) return false;
    bool ok = true;
    const ERole roles[3] = {eConsole, eMultimedia, eCommunications};
    for (ERole r : roles)
        if (FAILED(pc->SetDefaultEndpoint(d.id.c_str(), r))) ok = false;
    pc->Release();
    if (ok) g_currentId = d.id;
    return ok;
}

// ---------- drawing helpers (GDI+, Apple-style panel) ----------
struct Theme {
    Color bg, card, cardHover, text, secondary, separator, border, accent, green, red, pillOff;
};
static Theme GetTheme() {
    Theme t;
    if (g_dark) {
        t.bg = Color(188, 30, 30, 34);
        t.card = Color(205, 62, 62, 66);
        t.cardHover = Color(228, 76, 76, 80);
        t.text = Color(255, 245, 245, 247);
        t.secondary = Color(255, 160, 160, 165);
        t.separator = Color(120, 120, 120, 125);
        t.border = Color(110, 255, 255, 255);
        t.accent = Color(255, 10, 132, 255);
        t.green = Color(255, 48, 209, 88);
        t.red = Color(255, 255, 69, 58);
        t.pillOff = Color(165, 90, 90, 94);
    } else {
        t.bg = Color(194, 246, 246, 248);
        t.card = Color(215, 255, 255, 255);
        t.cardHover = Color(238, 255, 255, 255);
        t.text = Color(255, 28, 28, 30);
        t.secondary = Color(255, 88, 88, 94);
        t.separator = Color(130, 180, 180, 188);
        t.border = Color(170, 255, 255, 255);
        t.accent = Color(255, 0, 122, 255);
        t.green = Color(255, 52, 199, 89);
        t.red = Color(255, 255, 59, 48);
        t.pillOff = Color(170, 225, 225, 232);
    }
    return t;
}
static void RoundRectPath(GraphicsPath& p, float x, float y, float w, float h, float r) {
    p.Reset();
    p.AddArc(x, y, r * 2, r * 2, 180, 90);
    p.AddArc(x + w - r * 2, y, r * 2, r * 2, 270, 90);
    p.AddArc(x + w - r * 2, y + h - r * 2, r * 2, r * 2, 0, 90);
    p.AddArc(x, y + h - r * 2, r * 2, r * 2, 90, 90);
    p.CloseFigure();
}
static void FillRound(Graphics& g, float x, float y, float w, float h, float r, const Color& c) {
    GraphicsPath p; RoundRectPath(p, x, y, w, h, r);
    SolidBrush b(c); g.FillPath(&b, &p);
}
static void StrokeRound(Graphics& g, float x, float y, float w, float h, float r, const Color& c, float width = 1.0f) {
    GraphicsPath p; RoundRectPath(p, x, y, w, h, r);
    Pen pen(c, width); g.DrawPath(&pen, &p);
}
static void DrawText(Graphics& g, const std::wstring& s, float x, float y, float w, float h,
                     float size, const Color& c, bool semibold = false,
                     StringAlignment align = StringAlignmentNear) {
    // Segoe UI on Windows; YaHei UI for CJK; generic sans as last resort
    FontFamily segoeSemi(L"Segoe UI Semibold"), segoe(L"Segoe UI"), yahei(L"Microsoft YaHei UI");
    const FontFamily* famPtr = nullptr;
    int style = FontStyleRegular;
    if (semibold && segoeSemi.IsAvailable()) famPtr = &segoeSemi;
    else if (!semibold && segoe.IsAvailable()) famPtr = &segoe;
    else if (yahei.IsAvailable()) { famPtr = &yahei; if (semibold) style = FontStyleBold; }
    if (!famPtr) {
        famPtr = FontFamily::GenericSansSerif();
        if (semibold) style = FontStyleBold;
    }
    Font font(famPtr, size, style, UnitPixel);
    SolidBrush brush(c);
    StringFormat fmt;
    fmt.SetAlignment(align);
    fmt.SetLineAlignment(StringAlignmentCenter);
    fmt.SetTrimming(StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(StringFormatFlagsNoWrap);
    RectF rect(x, y, w, h);
    g.DrawString(s.c_str(), -1, &font, rect, &fmt, &brush);
}
static void DrawGlyph(Graphics& g, float cx, float cy, float s, bool headphone, const Color& c) {
    // Geometry is bbox-centered on (cx,cy) for both glyphs: optical alignment
    // in the circle, verified against a rendered preview.
    SolidBrush brush(c);
    Pen pen(c, s * 0.11f);
    pen.SetStartCap(LineCapRound); pen.SetEndCap(LineCapRound);
    if (headphone) {
        // bbox: x +-0.50s, y +-0.46s
        g.DrawArc(&pen, cx - s * 0.38f, cy - s * 0.46f, s * 0.76f, s * 0.76f, 180, 180);
        FillRound(g, cx - s * 0.50f, cy - s * 0.06f, s * 0.22f, s * 0.52f, s * 0.11f, c);
        FillRound(g, cx + s * 0.28f, cy - s * 0.06f, s * 0.22f, s * 0.52f, s * 0.11f, c);
    } else {
        // bbox: x -0.50s..+0.48s, y +-0.44s (cone + two waves)
        PointF pts[6] = {
            {cx - s * 0.44f, cy - s * 0.15f}, {cx - s * 0.26f, cy - s * 0.15f},
            {cx - s * 0.02f, cy - s * 0.40f}, {cx - s * 0.02f, cy + s * 0.40f},
            {cx - s * 0.26f, cy + s * 0.15f}, {cx - s * 0.44f, cy + s * 0.15f}};
        g.FillPolygon(&brush, pts, 6);
        g.DrawArc(&pen, cx - s * 0.36f, cy - s * 0.30f, s * 0.60f, s * 0.60f, -55, 110);
        g.DrawArc(&pen, cx - s * 0.56f, cy - s * 0.50f, s * 1.00f, s * 1.00f, -55, 110);
    }
}
static void DrawSwitch(Graphics& g, float x, float y, bool on, const Theme& t, float pos = -1) {
    // Apple UISwitch: 51x31 track, white knob with soft shadow, animated knob
    if (pos < 0) pos = on ? 1.0f : 0.0f;
    Color track = on ? t.green : t.pillOff;
    FillRound(g, x, y, 51, 31, 15.5f, track);
    float kx = x + 2 + pos * (51 - 27 - 4);
    SolidBrush shadow(Color(50, 0, 0, 0));
    g.FillEllipse(&shadow, kx, y + 3.0f, 27.0f, 27.0f);
    SolidBrush white(Color(255, 255, 255, 255));
    g.FillEllipse(&white, kx, y + 2.0f, 27.0f, 27.0f);
}
static void DrawCheck(Graphics& g, float cx, float cy, const Color& c) {
    float pop = 1.0f;
    DWORD el = GetTickCount() - g_checkAnimStart;
    if (g_checkAnimStart && el < 220) { float k = el / 220.0f; pop = 0.4f + 0.6f * (1.0f - (1.0f - k) * (1.0f - k)) + 0.15f * sinf(k * 3.14159f); }
    Pen pen(c, 2.4f * pop);
    pen.SetStartCap(LineCapRound); pen.SetEndCap(LineCapRound); pen.SetLineJoin(LineJoinRound);
    PointF pts[3] = {{cx - 7 * pop, cy}, {cx - 2 * pop, cy + 5 * pop}, {cx + 8 * pop, cy - 6 * pop}};
    g.DrawLines(&pen, pts, 3);
}

// Present a GDI+-drawn frame to a layered window (premultiplied alpha).
template <typename DrawFn>
static void PresentLayered(HWND hwnd, int w, int h, BYTE alpha, DrawFn draw) {
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
    {
        // 2x supersampling: GDI+ clips are aliased, so render big and
        // downscale for smooth rounded corners / edges everywhere.
        Bitmap big(w * g_ssaa, h * g_ssaa, PixelFormat32bppARGB);
        {
            Graphics g(&big);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintAntiAlias);
            g.ScaleTransform(g_scale * g_ssaa, g_scale * g_ssaa);
            draw(g);
        }
        Graphics g(mem);
        g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        g.SetCompositingMode(CompositingModeSourceCopy);
        g.DrawImage(&big, Rect(0, 0, w, h));
    }
    // premultiply
    BYTE* px = (BYTE*)bits;
    for (int i = 0; i < w * h; i++) {
        BYTE a = px[3];
        if (a != 255) {
            px[0] = (BYTE)(px[0] * a / 255);
            px[1] = (BYTE)(px[1] * a / 255);
            px[2] = (BYTE)(px[2] * a / 255);
        }
        px += 4;
    }
    POINT src = {0, 0};
    SIZE size = {w, h};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screen, nullptr, &size, mem, &src, 0, &blend, ULW_ALPHA);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
}

// ---------- forward ----------
static void UpdateTray();
static void ShowToast(const std::wstring& text, int glyph, bool force = false);
static void ToggleDevices();
static void ShowPanel();
static bool PanelVisible();
static void HidePanel();
static void HidePanelNow();
static void ApplyRoundedRegion(HWND hwnd, int w, int h, float radius);


// Liquid Glass: acrylic blur behind the window (Win10), tinted per theme.
static void EnableAcrylic(HWND hwnd, bool dark) {
    struct ACCENT_POLICY { int state; int flags; DWORD gradientColor; int animId; };
    struct WINCOMPATTRDATA { int attr; void* data; SIZE_T size; };
    auto setAttr = (BOOL(WINAPI*)(HWND, WINCOMPATTRDATA*))GetProcAddress(
        GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    if (!setAttr) return;
    ACCENT_POLICY accent = {};
    accent.state = 0; // disabled: we blur the backdrop ourselves (see CaptureBackdrop)
    accent.flags = 2;
    accent.gradientColor = dark ? 0x66222226 : 0x66F2F2F5; // AABBGGRR tint
    WINCOMPATTRDATA data = {19 /*WCA_ACCENT_POLICY*/, &accent, sizeof(accent)};
    setAttr(hwnd, &data);
}
// Specular sheen + rim light over a rounded-rect glass surface.
static void PaintGlassFinish(Graphics& g, float w, float h, float r, bool dark) {
    // rim light: bright at top, fading down
    LinearGradientBrush rimBrush(PointF(0, 0), PointF(0, h),
        Color(255, 255, 255, 255), Color(dark ? 90 : 120, 255, 255, 255));
    Pen rimPen(&rimBrush, 1.6f);
    GraphicsPath rimPath; RoundRectPath(rimPath, 0.8f, 0.8f, w - 1.6f, h - 1.6f, r);
    g.DrawPath(&rimPen, &rimPath);
    // inner top sheen: soft highlight just inside the top edge
    LinearGradientBrush sheen(PointF(0, 0), PointF(0, h * 0.45f),
        Color(dark ? 46 : 70, 255, 255, 255), Color(0, 255, 255, 255));
    GraphicsPath sheenClip; RoundRectPath(sheenClip, 1.0f, 1.0f, w - 2.0f, h - 2.0f, r - 1.0f);
    g.SetClip(&sheenClip);
    g.FillRectangle(&sheen, 0.0f, 0.0f, w, h * 0.45f);
    g.ResetClip();
}


// Capture what's behind the window and blur it ourselves: real frosted
// glass with clean rounded corners, no DWM composition blur involved.
static Bitmap* CaptureBackdrop(int x, int y, int w, int h) {
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, w, h);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY);
    SelectObject(mem, old);
    Bitmap* full = Bitmap::FromHBITMAP(bmp, nullptr);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    if (!full) return nullptr;
    // Acrylic recipe: Gaussian blur ~24px at FULL resolution (crisp material,
    // not downscaled pixels). Three box-blur passes approximate Gaussian.
    Bitmap* blurred = full->Clone(0, 0, w, h, PixelFormat32bppARGB);
    delete full;
    if (!blurred) return nullptr;
    BitmapData bd;
    Rect rect(0, 0, w, h);
    if (blurred->LockBits(&rect, ImageLockModeRead | ImageLockModeWrite,
                          PixelFormat32bppARGB, &bd) == Ok) {
        std::vector<BYTE> src((size_t)w * h * 4), dst((size_t)w * h * 4);
        for (int y = 0; y < h; y++)
            memcpy(&src[(size_t)y * w * 4], (BYTE*)bd.Scan0 + (size_t)y * bd.Stride, (size_t)w * 4);
        const int R = 28;
        for (int pass = 0; pass < 3; pass++) {
            // horizontal
            for (int y = 0; y < h; y++) {
                int acc[4] = {0, 0, 0, 0};
                for (int x = -R; x <= R; x++) {
                    const BYTE* p = &src[((size_t)y * w + std::min(w - 1, std::max(0, x))) * 4];
                    for (int c = 0; c < 4; c++) acc[c] += p[c];
                }
                for (int x = 0; x < w; x++) {
                    BYTE* q = &dst[((size_t)y * w + x) * 4];
                    for (int c = 0; c < 4; c++) q[c] = (BYTE)(acc[c] / (2 * R + 1));
                    const BYTE* po = &src[((size_t)y * w + std::max(0, x - R)) * 4];
                    const BYTE* pn = &src[((size_t)y * w + std::min(w - 1, x + R + 1)) * 4];
                    for (int c = 0; c < 4; c++) acc[c] += pn[c] - po[c];
                }
            }
            src.swap(dst);
            // vertical
            for (int x = 0; x < w; x++) {
                int acc[4] = {0, 0, 0, 0};
                for (int y = -R; y <= R; y++) {
                    const BYTE* p = &src[((size_t)std::min(h - 1, std::max(0, y)) * w + x) * 4];
                    for (int c = 0; c < 4; c++) acc[c] += p[c];
                }
                for (int y = 0; y < h; y++) {
                    BYTE* q = &dst[((size_t)y * w + x) * 4];
                    for (int c = 0; c < 4; c++) q[c] = (BYTE)(acc[c] / (2 * R + 1));
                    const BYTE* po = &src[((size_t)std::max(0, y - R) * w + x) * 4];
                    const BYTE* pn = &src[((size_t)std::min(h - 1, y + R + 1) * w + x) * 4];
                    for (int c = 0; c < 4; c++) acc[c] += pn[c] - po[c];
                }
            }
            src.swap(dst);
        }
        for (int y = 0; y < h; y++)
            memcpy((BYTE*)bd.Scan0 + (size_t)y * bd.Stride, &src[(size_t)y * w * 4], (size_t)w * 4);
        blurred->UnlockBits(&bd);
    }
    return blurred;
}
static Bitmap* g_panelBackdrop = nullptr;
static Bitmap* g_toastBackdrop = nullptr;
static int g_toastBackdropTop = 0; // screen Y where the backdrop strip starts
static void DrawBackdrop(Graphics& g, Bitmap* backdrop, float w, float h, float r,
                         int srcYPx = 0, int srcHPx = 0) {
    if (!backdrop) return;
    GraphicsPath clip; RoundRectPath(clip, 1.0f, 1.0f, w - 2.0f, h - 2.0f, r - 1.0f);
    g.SetClip(&clip);
    g.SetInterpolationMode(InterpolationModeBilinear);
    // slight saturation boost like real glass
    const float sat = 1.2f, lr = 0.3086f, lg = 0.6094f, lb = 0.0820f;
    ColorMatrix cm = {{{lr*(1-sat)+sat, lr*(1-sat),     lr*(1-sat),     0, 0},
                       {lg*(1-sat),     lg*(1-sat)+sat, lg*(1-sat),     0, 0},
                       {lb*(1-sat),     lb*(1-sat),     lb*(1-sat)+sat, 0, 0},
                       {0, 0, 0, 1, 0},
                       {0, 0, 0, 0, 1}}};
    ImageAttributes ia;
    ia.SetColorMatrix(&cm);
    int sh = srcHPx > 0 ? srcHPx : (int)backdrop->GetHeight();
    int sy = std::min(std::max(0, srcYPx), std::max(0, (int)backdrop->GetHeight() - sh));
    g.DrawImage(backdrop, RectF(0, 0, w, h), 0, (REAL)sy,
                (REAL)backdrop->GetWidth(), (REAL)sh, UnitPixel, &ia);
    g.ResetClip();
}

// Capture the whole strip the toast will travel through, so its glass
// background stays continuous while sliding (drawn with a Y offset).
static void CaptureToastStrip(int top, int bottom) {
    int tw = (int)(TOAST_W * g_scale);
    bool wasVisible = g_toast && IsWindowVisible(g_toast);
    if (wasVisible) ShowWindow(g_toast, SW_HIDE);
    if (g_toastBackdrop) { delete g_toastBackdrop; g_toastBackdrop = nullptr; }
    g_toastBackdrop = CaptureBackdrop(g_toastX, top, tw, bottom - top);
    g_toastBackdropTop = top;
    if (wasVisible) ShowWindow(g_toast, SW_SHOWNOACTIVATE);
}

// ---------- panel ----------
static bool PairReady() {
    return FindDevice(g_idA, g_nameA) && FindDevice(g_idB, g_nameB);
}
static int PairSlot(const Device& d) { // 0 = A, 1 = B, -1 = not in pair
    const Device* a = FindDevice(g_idA, g_nameA);
    const Device* b = FindDevice(g_idB, g_nameB);
    if (a && a->id == d.id) return 0;
    if (b && b->id == d.id) return 1;
    return -1;
}
static bool IsHidden(const Device& d) {
    for (size_t i = 0; i < g_hiddenIds.size(); i++) {
        if (!g_hiddenIds[i].empty() && g_hiddenIds[i] == d.id) return true;
        if (i < g_hiddenNames.size() && !g_hiddenNames[i].empty() &&
            NormalizeName(g_hiddenNames[i]) == NormalizeName(d.name)) return true;
    }
    return false;
}
static std::vector<int> DisplayIndices() {
    std::vector<int> idx;
    for (size_t i = 0; i < g_devices.size() && idx.size() < 8; i++)
        if (g_editMode || !IsHidden(g_devices[i])) idx.push_back((int)i);
    return idx;
}
static int PairCount() {
    int n = 0;
    if (FindDevice(g_idA, g_nameA)) n++;
    if (FindDevice(g_idB, g_nameB)) n++;
    return n;
}
static IAudioEndpointVolume* EndpointVolume() {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en)
        return nullptr;
    IMMDevice* dev = nullptr;
    en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    en->Release();
    if (!dev) return nullptr;
    IAudioEndpointVolume* vol = nullptr;
    dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&vol);
    dev->Release();
    return vol;
}
static IAudioEndpointVolume* g_volCache = nullptr;
static void RefreshVolume() {
    if (g_volCache) { g_volCache->Release(); g_volCache = nullptr; }
    if (IAudioEndpointVolume* v = EndpointVolume()) {
        float f = 0.5f;
        if (SUCCEEDED(v->GetMasterVolumeLevelScalar(&f))) { g_volume = f; g_volumeFwd = f; }
        v->Release();
    }
}
static void RebindVolumeNotify() { // follow the current default endpoint
    if (g_volNotifyObj) {
        g_volNotifyObj->UnregisterControlChangeNotify(&g_volumeNotify);
        g_volNotifyObj->Release();
        g_volNotifyObj = nullptr;
    }
    g_volNotifyObj = EndpointVolume();
    g_volNotifyId = g_currentId;
    if (g_volNotifyObj)
        g_volNotifyObj->RegisterControlChangeNotify(&g_volumeNotify);
}
static void RegisterNotifications() {
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&g_enum)) && g_enum)
        g_enum->RegisterEndpointNotificationCallback(&g_deviceNotify);
    RebindVolumeNotify();
    Log("notifications registered enum=%p vol=%p", (void*)g_enum, (void*)g_volNotifyObj);
}
static void UnregisterNotifications() {
    if (g_volNotifyObj) {
        g_volNotifyObj->UnregisterControlChangeNotify(&g_volumeNotify);
        g_volNotifyObj->Release();
        g_volNotifyObj = nullptr;
    }
    if (g_enum) {
        g_enum->UnregisterEndpointNotificationCallback(&g_deviceNotify);
        g_enum->Release();
        g_enum = nullptr;
    }
}
static void ApplyVolume(float f) {
    float nf = std::max(0.0f, std::min(1.0f, f));
    if (fabsf(nf - g_volume) < 0.002f) { g_volume = nf; g_volumeFwd = nf; return; }
    g_volume = nf; g_volumeFwd = nf;
    if (!g_volCache) g_volCache = EndpointVolume();
    if (g_volCache && FAILED(g_volCache->SetMasterVolumeLevelScalar(g_volume, nullptr))) {
        g_volCache->Release();
        g_volCache = EndpointVolume();
        if (g_volCache) g_volCache->SetMasterVolumeLevelScalar(g_volume, nullptr);
    }
}
static void LayoutPanel() {
    g_hits.clear();
    if (g_settingsMode) {
        RECT back = {16, 14, 88, 44};
        g_hits.push_back({back, 8, 0});
        int y = 80;
        RECT ra = {16, y, g_panelW - 16, y + 52};
        g_hits.push_back({ra, 2, 0}); y += 60;
        RECT rn = {16, y, g_panelW - 16, y + 52};
        g_hits.push_back({rn, 3, 0}); y += 60;
        RECT rs = {16, y, g_panelW - 16, y + 52};
        g_hits.push_back({rs, 11, 0}); y += 60;
        g_soundRowY = y; y += 56;
        RECT rh1 = {16, y, g_panelW - 16, y + 52};
        g_hits.push_back({rh1, 9, 0}); y += 60;
        RECT rh2 = {16, y, g_panelW - 16, y + 52};
        g_hits.push_back({rh2, 10, 0}); y += 60;
        RECT rd = {g_panelW / 2 - 90, y, g_panelW / 2 + 90, y + 36};
        g_hits.push_back({rd, 13, 0}); y += 44;
        RECT re = {16, y, g_panelW - 16, y + 44};
        g_hits.push_back({re, 4, 0}); y += 44;
        g_panelH = y + 14;
        g_volRowY = -1000;
        return;
    }
    RECT editBtn = {g_panelW - 124, 12, g_panelW - 64, 44};
    g_hits.push_back({editBtn, 5, 0});
    RECT gear = {g_panelW - 56, 10, g_panelW - 16, 46};
    g_hits.push_back({gear, 7, 0});
    int y = 80;
    std::vector<int> idx = DisplayIndices();
    int rows = idx.empty() ? 1 : (int)idx.size();
    for (int i = 0; i < rows; i++) {
        RECT r = {16, y, g_panelW - 16, y + 58};
        if (i < (int)idx.size()) {
            g_hits.push_back({r, 0, idx[i]});
            if (g_editMode) {
                RECT pen = {g_panelW - 16 - 116, y + 14, g_panelW - 16 - 72, y + 44};
                g_hits.push_back({pen, 14, idx[i]});
            }
            RECT pill = {g_panelW - 16 - 64, y + 15, g_panelW - 16 - 12, y + 43};
            g_hits.push_back({pill, 1, idx[i]});
        }
        y += 58 + 8;
    }
    y += 6; // divider zone
    g_volRowY = y;
    RECT rv = {16, y, g_panelW - 16, y + 56};
    g_hits.push_back({rv, 6, 0}); y += 56;
    g_panelH = y + 8;
}
static const HitRect* HitAt(int x, int y) {
    POINT pt = {x, y};
    const HitRect* hit = nullptr;
    for (auto& h : g_hits) if (PtInRect(&h.r, pt)) hit = &h; // last wins (pill over row)
    return hit;
}
static void DrawGear(Graphics& g, float cx, float cy, float r, const Color& c) {
    Pen pen(c, r * 0.34f);
    pen.SetStartCap(LineCapRound); pen.SetEndCap(LineCapRound);
    for (int i = 0; i < 8; i++) {
        float a = i * 3.14159265f / 4.0f;
        g.DrawLine(&pen, cx + cosf(a) * r * 0.62f, cy + sinf(a) * r * 0.62f,
                   cx + cosf(a) * r, cy + sinf(a) * r);
    }
    SolidBrush brush(c);
    g.FillEllipse(&brush, cx - r * 0.66f, cy - r * 0.66f, r * 1.32f, r * 1.32f);
    // center hole punched with panel-ish tone handled by caller bg; draw ring instead
    Pen ring(c, r * 0.30f);
    g.DrawEllipse(&ring, cx - r * 0.30f, cy - r * 0.30f, r * 0.60f, r * 0.60f);
}
static void PaintPanel() {
    if (!g_panel) return;
    LayoutPanel();
    Theme t = GetTheme();
    int w = (int)(g_panelW * g_scale), h = (int)(g_panelH * g_scale);
    PresentLayered(g_panel, w, h, g_panelAlpha, [&](Graphics& g) {
        // Fluent flyout: grow from bottom-right (tray side), ease-out
        float sc = 0.96f + 0.04f * g_animT;
        float dy = (1.0f - g_animT) * 14.0f;
        g.TranslateTransform((float)g_panelW, (float)g_panelH);
        g.ScaleTransform(sc, sc);
        g.TranslateTransform(-(float)g_panelW, -(float)g_panelH + dy);
        { DWORD el2 = GetTickCount() - g_modeAnimStart;
          if (g_modeAnimStart && el2 < 240) {
              float k = el2 / 240.0f; float e2 = 1.0f - (1.0f - k) * (1.0f - k);
              g.TranslateTransform((1.0f - e2) * (g_settingsMode || g_editMode ? 26.0f : -26.0f), 0);
          } }
        DrawBackdrop(g, g_panelBackdrop, (float)g_panelW, (float)g_panelH, 22);
        FillRound(g, 0.5f, 0.5f, g_panelW - 1.0f, g_panelH - 1.0f, 22, t.bg);
        PaintGlassFinish(g, (float)g_panelW, (float)g_panelH, 22, g_dark);
        if (g_settingsMode) {
            if (g_pressKind == 8) FillRound(g, 17, 15, 70, 28, 14, t.separator);
            else if (g_hoverKind == 8) FillRound(g, 16, 14, 72, 30, 15, t.pillOff);
            DrawText(g, L"\x2039 \x8fd4\x56de", 16, 14, 72, 30, 15, t.accent, true,
                     StringAlignmentCenter); // ‹ 返回
            DrawText(g, L"\x8bbe\x7f6e", 0, 14, (float)g_panelW, 28, 17, t.text, true,
                     StringAlignmentCenter); // 设置
            int y = 80;
            auto setRow = [&](const wchar_t* label, bool on, int kind) {
                bool pressed = g_pressKind == kind;
                FillRound(g, pressed ? 17.5f : 16, (float)y + (pressed ? 1.5f : 0),
                          g_panelW - 32.0f - (pressed ? 3 : 0), 52 - (pressed ? 3 : 0), 14,
                          pressed ? t.separator : (g_hoverKind == kind ? t.cardHover : t.card));
                DrawText(g, label, 32, (float)y, 220, 52, 15, t.text);
                DrawSwitch(g, g_panelW - 32 - 51.0f, y + 10.5f, on, t, g_switchPos[kind == 11 ? 2 : kind - 2]);
                y += 60;
            };
            setRow(L"\x5f00\x673a\x81ea\x542f", GetAutoStart(), 2);   // 开机自启
            setRow(L"\x5207\x6362\x63d0\x793a", g_notify, 3);          // 切换提示
            setRow(L"\x63d0\x793a\x97f3", g_sound, 11);               // 提示音
            { int vy = y;   // 提示音量滑杆
              DrawText(g, L"\x63d0\x793a\x97f3\x91cf", 32, (float)vy + 2, 160, 22, 14.5f, t.text);
              wchar_t pct[16]; swprintf(pct, 16, L"%d%%", (int)(g_soundVol * 100 + 0.5f));
              DrawText(g, pct, g_panelW - 92.0f, (float)vy + 2, 70, 22, 13.5f, t.secondary, false, StringAlignmentFar);
              float tx = 34.0f, tw = g_panelW - 68.0f, ty = vy + 36.0f;
              FillRound(g, tx, ty, tw, 6, 3, t.pillOff);
              FillRound(g, tx, ty, tw * g_soundVol, 6, 3, t.accent);
              float kx = tx + tw * g_soundVol;
              float kr = g_soundDragging ? 13.75f : 11.0f;
              SolidBrush knob(Color(255, 255, 255, 255));
              g.FillEllipse(&knob, kx - kr, ty + 3.0f - kr, kr * 2, kr * 2);
              Pen knobEdge(t.separator, 1.0f);
              g.DrawEllipse(&knobEdge, kx - kr, ty + 3.0f - kr, kr * 2, kr * 2);
              y = vy + 56; }
            auto hkRow = [&](const wchar_t* label, UINT mods, UINT vk, int kind) {
                bool pressed = g_pressKind == kind;
                FillRound(g, pressed ? 17.5f : 16, (float)y + (pressed ? 1.5f : 0),
                          g_panelW - 32.0f - (pressed ? 3 : 0), 52 - (pressed ? 3 : 0), 14,
                          pressed ? t.separator : (g_hoverKind == kind ? t.cardHover : t.card));
                DrawText(g, label, 32, (float)y, 150, 52, 15, t.text);
                std::wstring val = (g_captureKind == kind)
                    ? L"\x8bf7\x6309\x7ec4\x5408\x952e\xff0c" L"Esc\x53d6\x6d88"   // 请按组合键，Esc取消
                    : HotkeyName(mods, vk);
                Color valCol = t.secondary;
                if (g_captureKind == kind) {
                    float br = 0.55f + 0.45f * sinf((GetTickCount() - g_captureStart) / 280.0f);
                    valCol = Color((BYTE)(255 * br), t.accent.GetR(), t.accent.GetG(), t.accent.GetB());
                }
                DrawText(g, val, g_panelW - 32 - 170.0f, (float)y, 170, 52, 14,
                         valCol,
                         g_captureKind == kind, StringAlignmentFar);
                y += 60;
            };
            hkRow(L"\x5207\x6362\x5feb\x6377\x952e", g_hkSwitchMods, g_hkSwitchVk, 9); // 切换快捷键
            hkRow(L"\x9759\x97f3\x5feb\x6377\x952e", g_hkMicMods, g_hkMicVk, 10);       // 静音快捷键
            { bool isDefault = HotkeysAreDefault();
              bool pressed = g_pressKind == 13 && !isDefault;
              float rx = g_panelW / 2.0f - 90.0f;
              if (pressed) FillRound(g, rx + 1, (float)y + 1, 178, 34, 17, t.separator);
              else if (!isDefault && g_hoverKind == 13)
                  FillRound(g, rx, (float)y, 180, 36, 18, t.pillOff);
              DrawText(g, L"\x6062\x590d\x9ed8\x8ba4\x5feb\x6377\x952e", rx, (float)y, 180, 36, 14,
                       isDefault ? t.secondary : t.accent, false, StringAlignmentCenter);
              // 恢复默认快捷键（次级操作，不与设置行同级）
              y += 44; }
            if (g_pressKind == 4)
                FillRound(g, 17.5f, (float)y + 1.5f, g_panelW - 35.0f, 41, 12, t.separator);
            else if (g_hoverKind == 4)
                FillRound(g, 16, (float)y, g_panelW - 32.0f, 44, 12, t.card);
            DrawText(g, L"\x9000\x51fa", 16, (float)y, g_panelW - 32.0f, 44, 14.5f, t.red,
                     false, StringAlignmentCenter); // 退出
            return;
        }
        DrawText(g, L"\x58f0\x97f3\x8f93\x51fa", 22, 16, 200, 28, 19, t.text, true); // 声音输出
        // edit button (top-right, iOS-style)
        {
            float ex = g_panelW - 124.0f;
            if (g_pressKind == 5) FillRound(g, ex + 1, 15, 58, 28, 14, t.separator);
            else if (g_hoverKind == 5) FillRound(g, ex, 14, 60, 30, 15, t.pillOff);
            DrawText(g, g_editMode ? L"\x5b8c\x6210" : L"\x7f16\x8f91", ex, 14, 60, 30, 14,
                     t.accent, true, StringAlignmentCenter); // 完成 / 编辑
        }
        {
            float gx = g_panelW - 36.0f, gy = 28.0f;
            if (g_pressKind == 7) {
                SolidBrush hb(t.separator);
                g.FillEllipse(&hb, gx - 16.0f, gy - 16.0f, 32.0f, 32.0f);
            } else if (g_hoverKind == 7) {
                SolidBrush hb(t.pillOff);
                g.FillEllipse(&hb, gx - 17.0f, gy - 17.0f, 34.0f, 34.0f);
            }
            DrawGear(g, gx, gy, 10.5f, t.secondary);
        }
        std::wstring sub;
        if (g_hoverKind == 7)
            sub = L"\x8bbe\x7f6e\xff1a\x5f00\x673a\x81ea\x542f\x3001\x63d0\x793a\x97f3\x548c\x5feb\x6377\x952e"; // 设置：开机自启、提示音和快捷键
        else if (g_hoverKind == 5 && !g_editMode)
            sub = L"\x9690\x85cf\x4e0d\x7528\x7684\x8bbe\x5907"; // 隐藏不用的设备
        else if (g_editMode)
            sub = L"\x70b9\x300c\x6539\x540d\x300d\x91cd\x547d\x540d\xff0c\x70b9\x300c\x9690\x85cf\x300d\x6536\x8d77\x4e0d\x7528\x7684\x8bbe\x5907"; // 点「改名」重命名，点「隐藏」收起不用的设备
        else if (g_devices.size() == 1)
            sub = L"\x53ea\x6709\x4e00\x4e2a\x64ad\x653e\x8bbe\x5907\xff0c\x65e0\x6cd5\x6765\x56de\x5207\x6362"; // 只有一个播放设备，无法来回切换
        else if (PairReady())
            sub = g_hotkeyOk
                ? HotkeyName(g_hkSwitchMods, g_hkSwitchVk) + L" \x5207\x6362 \xb7 " + HotkeyName(g_hkMicMods, g_hkMicVk) + L" \x9759\x97f3\x9ea6\x514b\x98ce"
                : L"Ctrl+Alt+F11 \x88ab\x5360\x7528\xff0c\x7528\x53f3\x952e\x56fe\x6807\x5207\x6362"; // Ctrl+Alt+F11 被占用，用左键点图标切换
        else if (PairCount() == 1)
            sub = L"\x5df2\x9009 1 \x4e2a\xff0c\x518d\x9009\x4e00\x4e2a\x5c31\x80fd\x6765\x56de\x5207\x6362"; // 已选 1 个，再选一个就能来回切换
        else
            sub = L"\x70b9\x300c\x9009\x5b83\x300d\xff0c\x6311\x4e24\x4e2a\x8981\x6765\x56de\x5207\x6362\x7684\x8bbe\x5907"; // 点「选它」，挑两个要来回切换的设备
        DrawText(g, sub, 22, 46, g_panelW - 44.0f, 20, 12.5f, t.secondary);

        int y = 80;
        std::vector<int> idx = DisplayIndices();
        if (idx.empty()) {
            FillRound(g, 16, (float)y, g_panelW - 32.0f, 58, 14, t.card);
            DrawText(g, g_devices.empty()
                         ? L"\x6ca1\x627e\x5230\x53ef\x7528\x7684\x64ad\x653e\x8bbe\x5907"      // 没找到可用的播放设备
                         : L"\x8bbe\x5907\x90fd\x9690\x85cf\x4e86\xff0c\x70b9\x53f3\x4e0a\x89d2\x300c\x7f16\x8f91\x300d\x6062\x590d", // 设备都隐藏了，点右上角「编辑」恢复
                     32, (float)y, 300, 58, 14, t.secondary);
            y += 66;
        }
        for (int di : idx) {
            size_t i = (size_t)di;
            const Device& d = g_devices[i];
            bool hidden = IsHidden(d);
            bool current = (d.id == g_currentId);
            bool hover = (g_hoverKind == 0 && g_hoverIndex == (int)i);
            bool pressed = !g_editMode && (g_pressKind == 0 && g_pressIndex == (int)i);
            FillRound(g, pressed ? 17.5f : 16, (float)y + (pressed ? 1.5f : 0),
                      g_panelW - 32.0f - (pressed ? 3 : 0), 58 - (pressed ? 3 : 0), 14,
                      pressed ? t.separator : (hover ? t.cardHover : t.card));
            StrokeRound(g, 16, (float)y, g_panelW - 32.0f, 58, 14,
                        current ? t.accent : t.separator, current ? 1.6f : 1.0f);
            // icon circle
            float cx = 16 + 31, cy = y + 29;
            SolidBrush circle(current ? t.accent : t.pillOff);
            g.FillEllipse(&circle, cx - 19.0f, cy - 19.0f, 38.0f, 38.0f);
            DrawGlyph(g, cx, cy, 21, IsHeadphoneName(d.name),
                      current ? Color(255, 255, 255, 255) : t.secondary);
            std::wstring alias = AliasFor(d.id, d.name);
            DrawText(g, alias.empty() ? StripNumPrefix(d.name) : alias, 78, y + 7.0f,
                     g_editMode ? 148.0f : 186.0f, 24, 15,
                     hidden ? t.secondary : t.text, current && !hidden);
            std::wstring status = !alias.empty() ? StripNumPrefix(d.name) // original name stays visible
                : hidden ? L"\x5df2\x9690\x85cf"                    // 已隐藏
                : current ? L"\x5f53\x524d\x8f93\x51fa"                              // 当前输出
                : g_editMode ? L"\x663e\x793a\x4e2d"                                  // 显示中
                : L"\x70b9\x51fb\x5207\x6362";                                        // 点击切换
            DrawText(g, status, 78, y + 31.0f, g_editMode ? 148.0f : 186.0f, 20, 12,
                     current && !hidden ? t.accent : t.secondary);
            if (current && !g_editMode) DrawCheck(g, g_panelW - 16 - 80.0f, cy, t.accent);
            if (g_editMode) { // rename button (text, not an icon)
                float bx = g_panelW - 16 - 116.0f, by = y + 14.0f;
                bool ph = (g_hoverKind == 14 && g_hoverIndex == (int)i);
                bool pp = (g_pressKind == 14 && g_pressIndex == (int)i);
                Color bg = pp ? t.separator : (ph ? Color(255, 64, 156, 255) : t.pillOff);
                FillRound(g, bx + (pp ? 1 : 0), by + (pp ? 1 : 0),
                          44 - (pp ? 2 : 0), 30 - (pp ? 2 : 0), 15, bg);
                DrawText(g, L"\x6539\x540d", bx, by, 44, 30, 13, // 改名
                         ph && !pp ? Color(255, 255, 255, 255) : t.accent, true,
                         StringAlignmentCenter);
            }
            // pill: pair selection normally, hide/show in edit mode
            int slot = PairSlot(d);
            float px = g_panelW - 16 - 64.0f, py = y + 15.0f;
            bool pillHover = (g_hoverKind == 1 && g_hoverIndex == (int)i);
            bool pillPressed = (g_pressKind == 1 && g_pressIndex == (int)i);
            bool pillOn = g_editMode ? hidden : (slot >= 0);
            Color pillBg = pillOn ? t.accent : t.pillOff;
            if (pillPressed) pillBg = pillOn ? Color(255, 0, 96, 200) : t.separator;
            else if (pillHover) pillBg = pillOn ? Color(255, 64, 156, 255) : t.separator;
            FillRound(g, px + (pillPressed ? 1 : 0), py + (pillPressed ? 1 : 0),
                      52 - (pillPressed ? 2 : 0), 28 - (pillPressed ? 2 : 0), 14, pillBg);
            std::wstring pillText = g_editMode
                ? (hidden ? L"\x663e\x793a" : L"\x9690\x85cf")   // 显示 / 隐藏
                : (slot >= 0 ? L"\x5df2\x9009" : L"\x9009\x5b83"); // 已选 / 选它
            DrawText(g, pillText, px, py, 52, 28, 13,
                     pillOn ? Color(255, 255, 255, 255) : t.text, pillOn,
                     StringAlignmentCenter);
            y += 66;
        }
        y += 6;
        Pen sep(t.separator, 1.0f);
        g.DrawLine(&sep, 22.0f, (float)y, g_panelW - 22.0f, (float)y);
        // volume slider (current device)
        {
            int vy = g_volRowY;
            DrawText(g, L"\x97f3\x91cf", 22, (float)vy + 2, 120, 22, 14.5f, t.text); // 音量
            wchar_t pct[16];
            swprintf(pct, 16, L"%d%%", (int)(g_volume * 100 + 0.5f));
            DrawText(g, pct, g_panelW - 92.0f, (float)vy + 2, 70, 22, 13.5f,
                     t.secondary, false, StringAlignmentFar);
            float tx = 34.0f, tw = g_panelW - 68.0f, ty = vy + 36.0f;
            FillRound(g, tx, ty, tw, 6, 3, t.pillOff);
            FillRound(g, tx, ty, tw * g_volume, 6, 3, t.accent);
            float kx = tx + tw * g_volume;
            float kr = 11.0f * g_knobScale;
            SolidBrush knob(Color(255, 255, 255, 255));
            g.FillEllipse(&knob, kx - kr, ty + 3.0f - kr, kr * 2, kr * 2);
            Pen knobEdge(t.separator, 1.0f);
            g.DrawEllipse(&knobEdge, kx - kr, ty + 3.0f - kr, kr * 2, kr * 2);
            y = vy + 56;
        }
    });
}

static RECT WorkAreaNearCursor() {
    POINT pt = {};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {sizeof(mi)};
    if (GetMonitorInfoW(mon, &mi)) return mi.rcWork;
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    return work;
}
static LRESULT CALLBACK MouseHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code >= 0 && (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN)) {
        const MSLLHOOKSTRUCT* ms = (const MSLLHOOKSTRUCT*)lp;
        RECT r = {};
        GetWindowRect(g_panel, &r);
        if (PanelVisible() && !PtInRect(&r, ms->pt) &&
            GetTickCount() - g_panelShownAt > 300) {
            g_lastAutoHideTick = GetTickCount();
            PostMessageW(g_main, WM_APP + 7, 0, 0); // hide on main thread
        }
    }
    return CallNextHookEx(g_mouseHook, code, wp, lp);
}
static void ShowPanel() {
    if (PanelVisible()) { RefreshDevices(); RefreshVolume(); PaintPanel(); return; }
    RefreshDevices();
    g_dark = IsDarkMode();
    LayoutPanel();
    // position: bottom-right of work area (above taskbar), like a menu-bar popover
    RECT work = WorkAreaNearCursor();
    HDC dc = GetDC(nullptr);
    g_scale = GetDeviceCaps(dc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, dc);
    int w = (int)(g_panelW * g_scale), h = (int)(g_panelH * g_scale);
    g_panelX = work.right - w - (int)(12 * g_scale);
    g_panelBaseY = work.bottom - h - (int)(12 * g_scale);
    SetWindowPos(g_panel, HWND_TOPMOST, g_panelX, g_panelBaseY + (int)(10 * g_scale),
                 w, h, SWP_NOACTIVATE);
    ApplyRoundedRegion(g_panel, w, h, 22);
    g_panelShownAt = GetTickCount();
    g_panelWasActive = false;
    EnableAcrylic(g_panel, g_dark);
    if (g_panelBackdrop) { delete g_panelBackdrop; g_panelBackdrop = nullptr; }
    g_panelBackdrop = CaptureBackdrop(g_panelX, g_panelBaseY, w, h);
    RefreshVolume();
    ShowWindow(g_panel, SW_SHOW);
    SetForegroundWindow(g_panel);
    if (!g_mouseHook)
        g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHookProc, g_inst, 0);
    g_panelAlpha = 0;
    if (g_toastVisible) { // toast slides above panel
        int th = (int)(TOAST_H * g_scale);
        g_toastTargetY = g_panelBaseY - th - (int)(8 * g_scale);
        g_toastX = g_panelX; // same width as panel: both edges aligned
        CaptureToastStrip(g_toastTargetY, g_toastY + th);
    }
    g_animT = 0; g_closing = false; g_animStart = GetTickCount();
    SetTimer(g_panel, 1, 8, nullptr); // Fluent flyout entrance
    PaintPanel();
    Log("ShowPanel done x=%d y=%d w=%d h=%d scale=%.2f visible=%d",
        g_panelX, g_panelBaseY, w, h, g_scale, IsWindowVisible(g_panel) ? 1 : 0);
}
static void HidePanelNow() {
    if (!IsWindowVisible(g_panel)) return;
    if (g_mouseHook) { UnhookWindowsHookEx(g_mouseHook); g_mouseHook = nullptr; }
    KillTimer(g_panel, 1);
    ShowWindow(g_panel, SW_HIDE);
    if (g_toastVisible) { // fallback: never leave the toast floating above a gone panel
        RECT work = WorkAreaNearCursor();
        int tw = (int)(TOAST_W * g_scale), th = (int)(TOAST_H * g_scale);
        g_toastX = work.right - tw - (int)(12 * g_scale);
        g_toastTargetY = work.bottom - th - (int)(12 * g_scale);
        if (g_toastY >= g_toastTargetY) CaptureToastStrip(g_toastTargetY, g_toastTargetY + th);
    }
    if (g_panelBackdrop) { delete g_panelBackdrop; g_panelBackdrop = nullptr; }
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    g_lastPanelHide = GetTickCount();
    g_hoverKind = -1; g_hoverIndex = -1;
    g_editMode = false;
    g_settingsMode = false;
    g_captureKind = 0;
}
static void HidePanel() {
    if (!PanelVisible() || g_closing) return;
    if (g_toastVisible) { // toast slides back to corner
        RECT work = WorkAreaNearCursor();
        int tw = (int)(TOAST_W * g_scale), th = (int)(TOAST_H * g_scale);
        g_toastX = work.right - tw - (int)(12 * g_scale);
        g_toastTargetY = work.bottom - th - (int)(12 * g_scale);
        CaptureToastStrip(g_toastY, g_toastTargetY + th);
    }
    g_closing = true;
    g_animStart = GetTickCount();
    g_lastAutoHideTick = GetTickCount();
    SetTimer(g_panel, 1, 8, nullptr);
}
static bool PanelVisible() { return g_panel && IsWindowVisible(g_panel); }
static void ApplyRoundedRegion(HWND hwnd, int w, int h, float radius) {
    int d = (int)(radius * 2 * g_scale);
    (void)d;
    SetWindowRgn(hwnd, nullptr, TRUE); // alpha channel shapes corners (AA)
}
static void FitPanel() { // re-anchor bottom edge after row count changes
    LayoutPanel();
    RECT work = WorkAreaNearCursor();
    int w = (int)(g_panelW * g_scale), h = (int)(g_panelH * g_scale);
    g_panelX = work.right - w - (int)(12 * g_scale);
    g_panelBaseY = work.bottom - h - (int)(12 * g_scale);
    SetWindowPos(g_panel, HWND_TOPMOST, g_panelX, g_panelBaseY, w, h, SWP_NOACTIVATE);
    ApplyRoundedRegion(g_panel, w, h, 22);
    if (g_toastVisible && PanelVisible() && !g_closing) { // toast follows panel height changes
        g_toastX = g_panelX;
        g_toastTargetY = g_panelBaseY - (int)(TOAST_H * g_scale) - (int)(8 * g_scale);
        g_toastY = g_toastTargetY; // snap with the panel resize, never overlap it
        SetWindowPos(g_toast, HWND_TOPMOST, g_toastX, g_toastY, 0, 0,
                     SWP_NOACTIVATE | SWP_NOSIZE);
        CaptureToastStrip(g_toastY, g_toastY + (int)(TOAST_H * g_scale));
    }
    PaintPanel();
}

// ---------- toast ----------
static void PaintToast() {
    if (!g_toast) return;
    Theme t = GetTheme();
    const int W = TOAST_W, H = TOAST_H;
    int w = (int)(W * g_scale), h = (int)(H * g_scale);
    PresentLayered(g_toast, w, h, g_toastAlpha, [&](Graphics& g) {
        DrawBackdrop(g, g_toastBackdrop, (float)W, (float)H, 20,
                     g_toastY - g_toastBackdropTop, h);
        FillRound(g, 0.5f, 0.5f, W - 1.0f, H - 1.0f, 20, t.bg);
        PaintGlassFinish(g, (float)W, (float)H, 20, g_dark);
        SolidBrush circle(t.accent);
        g.FillEllipse(&circle, 14.0f, 9.0f, 38.0f, 38.0f);
        const float cx = 33.0f, cy = 28.0f;
        Color wc(255, 255, 255, 255);
        if (g_toastGlyph == 2 || g_toastGlyph == 3) {
            FillRound(g, cx - 4.5f, cy - 11.0f, 9, 15, 4.5f, wc);
            Pen pen(wc, 2.2f);
            pen.SetStartCap(LineCapRound); pen.SetEndCap(LineCapRound);
            g.DrawArc(&pen, cx - 8.0f, cy - 6.0f, 16.0f, 14.0f, 0.0f, 180.0f);
            g.DrawLine(&pen, cx, cy + 8.0f, cx, cy + 12.0f);
            if (g_toastGlyph == 3) {
                Pen slash(Color(255, 255, 69, 58), 2.6f);
                slash.SetStartCap(LineCapRound); slash.SetEndCap(LineCapRound);
                g.DrawLine(&slash, cx - 10.0f, cy + 10.0f, cx + 10.0f, cy - 10.0f);
            }
        } else if (g_toastGlyph == 4) { // keyboard
            Pen pen(wc, 2.0f);
            GraphicsPath kb; RoundRectPath(kb, cx - 12.0f, cy - 8.0f, 24.0f, 16.0f, 4.0f);
            g.DrawPath(&pen, &kb);
            SolidBrush key(wc);
            for (int r = 0; r < 2; r++)
                for (int c = 0; c < 4; c++)
                    g.FillEllipse(&key, cx - 8.5f + c * 5.0f, cy - 4.5f + r * 6.0f, 2.4f, 2.4f);
            FillRound(g, cx - 6.0f, cy + 4.0f, 12.0f, 2.2f, 1.1f, wc);
        } else {
            DrawGlyph(g, cx, cy, 21, g_toastGlyph == 0, wc);
        }
        DrawText(g, g_toastText, 64, 0, W - 80.0f, (float)H, 15, t.text, true);
    });
}
static void ShowToast(const std::wstring& text, int glyph, bool force) {
    if (!g_notify && !force) return;
    { // exclusive fullscreen: no window can draw over game -> system balloon
        QUERY_USER_NOTIFICATION_STATE st = QUNS_ACCEPTS_NOTIFICATIONS;
        if (SUCCEEDED(SHQueryUserNotificationState(&st)) &&
            (st == QUNS_BUSY || st == QUNS_RUNNING_D3D_FULL_SCREEN)) {
            NOTIFYICONDATAW nid = g_nid;
            nid.uFlags = TrayFlags(NIF_INFO);
            wcsncpy(nid.szInfoTitle, L"AudioToggle", 63);
            wcsncpy(nid.szInfo, text.c_str(), 255);
            nid.dwInfoFlags = NIIF_NONE;
            Shell_NotifyIconW(NIM_MODIFY, &nid);
            return;
        }
    }
    if (PanelVisible() && !g_closing && !force) return; // open panel already shows the result
    g_toastText = text;
    g_toastGlyph = glyph;
    g_dark = IsDarkMode();
    { // refresh scale in case system scaling changed since startup/panel open
        HDC dc = GetDC(nullptr);
        if (dc) {
            g_scale = GetDeviceCaps(dc, LOGPIXELSX) / 96.0f;
            ReleaseDC(nullptr, dc);
        }
    }
    RECT work = WorkAreaNearCursor(); // same anchor as the panel
    int w = (int)(TOAST_W * g_scale), h = (int)(TOAST_H * g_scale);
    int x = work.right - w - (int)(12 * g_scale);
    int y = work.bottom - h - (int)(12 * g_scale);
    if (PanelVisible() && !g_closing) { // avoid an open panel: sit above it
        RECT pr = {}; GetWindowRect(g_panel, &pr);
        y = pr.top - h - (int)(8 * g_scale);
        x = pr.left; // same width as panel: both edges aligned
    }
    g_toastX = x; g_toastTargetY = y; g_toastY = y + (int)(24 * g_scale); g_toastVisible = true;
    EnableAcrylic(g_toast, g_dark);
    if (g_toastBackdrop) { delete g_toastBackdrop; g_toastBackdrop = nullptr; }
    g_toastBackdrop = CaptureBackdrop(x, y, w, h);
    g_toastBackdropTop = y;
    SetWindowPos(g_toast, HWND_TOPMOST, g_toastX, g_toastY, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ApplyRoundedRegion(g_toast, w, h, 20);
    g_toastAlpha = 0;
    g_toastPhase = 0;
    g_toastStart = GetTickCount();
    SetTimer(g_toast, 2, 16, nullptr);
    PaintToast();
}

// ---------- actions ----------
static std::wstring CurrentName() {
    for (auto& d : g_devices) if (d.id == g_currentId) return DisplayName(d.id, d.name);
    return L"";
}
static void DoSwitch(const Device& d) {
    if (SwitchTo(d)) {
        RefreshDevices();
        RefreshVolume(); // volume cache must follow the new default device
        UpdateTray();
        ShowToast(L"\x5df2\x5207\x6362\x5230 " + DisplayName(d.id, d.name), IsHeadphoneName(d.name) ? 0 : 1);
    } else {
        ShowToast(L"\x5207\x6362\x5931\x8d25\xff1a" + DisplayName(d.id, d.name), IsHeadphoneName(d.name) ? 0 : 1);
    }
}
static void ToggleDevices() {
    RefreshDevices();
    const Device* a = FindDevice(g_idA, g_nameA);
    const Device* b = FindDevice(g_idB, g_nameB);
    if (!a || !b) {
        if (g_devices.size() <= 1) {
            // Single output device: nothing to switch, don't pop the panel.
            ShowToast(L"\x65e0\x6cd5\x5207\x6362\xff1a\x53ea\x6709\x4e00\x4e2a\x64ad\x653e\x8bbe\x5907", IsHeadphoneName(CurrentName()) ? 0 : 1, true);
            return;
        }
        ShowPanel();
        ShowToast(L"\x5148\x70b9\x300c\x9009\x5b83\x300d\x6311\x8033\x673a\x548c\x97f3\x54cd", 0);
        return;
    }
    Device target = (g_currentId == a->id) ? *b : *a;
    DoSwitch(target);
}
// Ctrl+Alt+F10: mute/unmute ALL active capture endpoints (system-wide mic mute).
// Any unmuted -> mute all; all muted -> unmute all. Guarantees WeChat etc. hear nothing.
static void ToggleMicMute() {
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en) {
        PlayCue(false);
        ShowToast(L"无法确认麦克风状态，未做更改", 3, true);
        return;
    }
    IMMDeviceCollection* col = nullptr;
    en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col);
    en->Release();
    if (!col) {
        PlayCue(false);
        ShowToast(L"无法确认麦克风状态，未做更改", 3, true);
        return;
    }
    UINT count = 0;
    col->GetCount(&count);
    struct Mic { IAudioEndpointVolume* vol; bool readOk; bool muted; };
    std::vector<Mic> mics;
    bool anyUnmuted = false, anyUnknown = false;
    for (UINT i = 0; i < count; i++) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev)) || !dev) { anyUnknown = true; continue; }
        IAudioEndpointVolume* vol = nullptr;
        dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&vol);
        dev->Release();
        if (!vol) { anyUnknown = true; continue; }
        BOOL muted = FALSE;
        bool ok = SUCCEEDED(vol->GetMute(&muted));
        if (!ok) anyUnknown = true;
        else if (!muted) anyUnmuted = true;
        mics.push_back({vol, ok, muted != FALSE});
    }
    col->Release();
    if (mics.empty()) {
        PlayCue(false);
        ShowToast(L"未找到麦克风设备", 3, true);
        return;
    }
    if (!anyUnmuted && anyUnknown) { // state unknown: never auto-unmute
        for (auto& m : mics) m.vol->Release();
        PlayCue(false);
        ShowToast(L"无法确认麦克风状态，未做更改", 3, true);
        return;
    }
    bool targetMute = anyUnmuted;
    int verified = 0;
    for (auto& m : mics) {
        BOOL after = FALSE;
        if (SUCCEEDED(m.vol->SetMute(targetMute ? TRUE : FALSE, nullptr)) &&
            SUCCEEDED(m.vol->GetMute(&after)) && (after != FALSE) == targetMute)
            verified++;
        m.vol->Release();
    }
    Log("mic toggle mute=%d devices=%d verified=%d", targetMute ? 1 : 0,
        (int)mics.size(), verified);
    if (verified == (int)mics.size() && !anyUnknown) {
        PlayCue(!targetMute);
        wchar_t buf[96];
        if (targetMute)
            swprintf(buf, 96, L"已静音当前检测到的 %d 个输入设备", verified);
        else
            swprintf(buf, 96, L"已开麦（%d 个输入设备）", verified);
        ShowToast(buf, targetMute ? 3 : 2, true);
    } else {
        PlayCue(false);
        wchar_t buf[96];
        swprintf(buf, 96, L"部分失败：%d/%d 个输入设备已%s", verified,
                 (int)mics.size(), targetMute ? L"静音" : L"开麦");
        ShowToast(buf, 3, true);
    }
}
static void ToggleHidden(const Device& d) {
    if (IsHidden(d)) {
        std::vector<std::wstring> ids, names;
        for (size_t i = 0; i < g_hiddenIds.size(); i++) {
            bool match = (!g_hiddenIds[i].empty() && g_hiddenIds[i] == d.id) ||
                (i < g_hiddenNames.size() && NormalizeName(g_hiddenNames[i]) == NormalizeName(d.name));
            if (!match) {
                ids.push_back(g_hiddenIds[i]);
                names.push_back(i < g_hiddenNames.size() ? g_hiddenNames[i] : L"");
            }
        }
        g_hiddenIds = ids; g_hiddenNames = names;
    } else {
        g_hiddenIds.push_back(d.id);
        g_hiddenNames.push_back(d.name);
    }
    SaveConfig();
    FitPanel();
}
static void TogglePair(const Device& d) {
    int slot = PairSlot(d);
    if (slot == 0) { g_idA.clear(); g_nameA.clear(); }
    else if (slot == 1) { g_idB.clear(); g_nameB.clear(); }
    else if (!FindDevice(g_idA, g_nameA)) { g_idA = d.id; g_nameA = d.name; }
    else if (!FindDevice(g_idB, g_nameB)) { g_idB = d.id; g_nameB = d.name; }
    else { g_idB = d.id; g_nameB = d.name; }
    SaveConfig();
    PaintPanel();
    if (PairReady())
        ShowToast(L"\x5207\x6362\x7ec4\x5408\x5df2\x9009\x597d\xff0c\x53f3\x952e\x56fe\x6807\x5373\x53ef\x5207\x6362", IsHeadphoneName(CurrentName()) ? 0 : 1);
}
static void AddTrayIcon() {
    g_nid.uFlags = TrayFlags(0); Shell_NotifyIconW(NIM_DELETE, &g_nid); // clear any stale registration first
    g_nid.uFlags = TrayFlags(NIF_ICON | NIF_MESSAGE | NIF_TIP); // restore full flags for ADD
    if (!Shell_NotifyIconW(NIM_ADD, &g_nid) && g_trayGuidOk) {
        // GUID is bound to the exe path; a moved exe cannot reuse it.
        Log("tray NIM_ADD with GUID failed, falling back to uID");
        g_trayGuidOk = false;
        g_nid.guidItem = GUID{};
        g_nid.uFlags = TrayFlags(NIF_ICON | NIF_MESSAGE | NIF_TIP);
        Shell_NotifyIconW(NIM_ADD, &g_nid);
    }
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    g_nid.uFlags = TrayFlags(0);
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
}
static HICON g_iconHeadphone = nullptr, g_iconSpeaker = nullptr;
static void UpdateTray() {
    if (!g_iconHeadphone) {
        int sz = GetSystemMetrics(SM_CXSMICON);
        g_iconHeadphone = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(101), IMAGE_ICON, sz, sz, LR_DEFAULTCOLOR);
        g_iconSpeaker = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(102), IMAGE_ICON, sz, sz, LR_DEFAULTCOLOR);
        Log("tray icons loaded head=%p spk=%p", (void*)g_iconHeadphone, (void*)g_iconSpeaker);
    }
    std::wstring name = CurrentName();
    std::wstring orig;
    for (auto& d : g_devices) if (d.id == g_currentId) orig = d.name;
    HICON newIcon = IsHeadphoneName(orig) ? g_iconHeadphone : g_iconSpeaker;
    if (g_nid.hIcon && g_nid.hIcon != newIcon) { // transition blink
        g_nid.hIcon = newIcon;
        g_nid.uFlags = TrayFlags(NIF_ICON);
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
    g_nid.hIcon = newIcon;
    std::wstring tip = L"\x5f53\x524d\xff1a" + StripNumPrefix(name) +   // 当前：
        L"\n\x5de6\x952e\x6253\x5f00\x9762\x677f \x00b7 \x53f3\x952e\x5207\x6362\x8bbe\x5907"; // 左键切换 · 右键选设备
    if (tip.size() > 127) tip.resize(127);
    wcsncpy(g_nid.szTip, tip.c_str(), 127);
    g_nid.uFlags = TrayFlags(NIF_ICON | NIF_MESSAGE | NIF_TIP);
    if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid)) {
        Log("tray NIM_MODIFY failed, re-adding");
        AddTrayIcon();
    }
}
static void AddTray() {
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_main;
    g_nid.uID = TRAY_ID;
    g_nid.guidItem = TRAY_GUID;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.uFlags = TrayFlags(NIF_ICON | NIF_MESSAGE | NIF_TIP);
    RefreshDevices();
    UpdateTray(); // NIM_MODIFY fails on first run -> AddTrayIcon()
}

// ---------- rename dialog (display-only alias) ----------
static void SetAlias(const std::wstring& id, const std::wstring& orig, const std::wstring& alias) {
    std::vector<std::wstring> ids, names, origs;
    for (size_t i = 0; i < g_aliasIds.size(); i++) {
        bool match = (!g_aliasIds[i].empty() && g_aliasIds[i] == id) ||
            (i < g_aliasOrigs.size() && NormalizeName(g_aliasOrigs[i]) == NormalizeName(orig));
        if (!match) {
            ids.push_back(g_aliasIds[i]);
            names.push_back(i < g_aliasNames.size() ? g_aliasNames[i] : L"");
            origs.push_back(i < g_aliasOrigs.size() ? g_aliasOrigs[i] : L"");
        }
    }
    if (!alias.empty()) { ids.push_back(id); names.push_back(alias); origs.push_back(orig); }
    g_aliasIds = ids; g_aliasNames = names; g_aliasOrigs = origs;
    SaveConfig();
}
static void CloseRename() {
    if (g_renameWnd) { DestroyWindow(g_renameWnd); g_renameWnd = nullptr; g_renameEdit = nullptr; }
    if (g_renameFont) { DeleteObject(g_renameFont); g_renameFont = nullptr; }
    g_renameOpen = false;
    if (g_panel) { SetForegroundWindow(g_panel); SetFocus(g_panel); }
    PaintPanel();
}
static LRESULT CALLBACK RenameProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND) {
        int id = LOWORD(wp);
        if (id == 1 || id == 3) { // save / restore original
            std::wstring alias;
            if (id == 1 && g_renameEdit) {
                wchar_t buf[128] = {};
                GetWindowTextW(g_renameEdit, buf, 128);
                alias = buf;
                while (!alias.empty() && iswspace(alias.front())) alias.erase(alias.begin());
                while (!alias.empty() && iswspace(alias.back())) alias.pop_back();
            }
            SetAlias(g_renameId, g_renameOrig, alias);
            CloseRename();
            return 0;
        }
        if (id == 2) { CloseRename(); return 0; }
    }
    if (msg == WM_CTLCOLORSTATIC) {
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetStockObject(WHITE_BRUSH);
    }
    if (msg == WM_CLOSE) { CloseRename(); return 0; }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) { CloseRename(); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void OpenRename(const Device& d) {
    if (g_renameOpen) return;
    g_renameId = d.id; g_renameOrig = d.name; g_renameOpen = true;
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc = {};
        wc.hInstance = g_inst;
        wc.lpfnWndProc = RenameProc;
        wc.lpszClassName = L"AudioToggleRename";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
        RegisterClassW(&wc);
        registered = true;
    }
    RECT pr = {}; GetWindowRect(g_panel, &pr);
    int w = (int)(400 * g_scale), h = (int)(238 * g_scale);
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;
    g_renameWnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"AudioToggleRename",
        L"重命名设备", WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h, g_panel, nullptr, g_inst, nullptr);
    if (!g_renameWnd) { g_renameOpen = false; return; }
    HFONT font = g_renameFont = CreateFontW((int)(18 * g_scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH, L"Microsoft YaHei UI");
    auto mk = [&](const wchar_t* cls, const std::wstring& text, DWORD style,
                  int cx, int cy, int cw, int ch, int id) {
        HWND c = CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style,
            (int)(cx * g_scale), (int)(cy * g_scale), (int)(cw * g_scale), (int)(ch * g_scale),
            g_renameWnd, (HMENU)(INT_PTR)id, g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
        return c;
    };
    mk(L"STATIC", L"原名：" + StripNumPrefix(d.name), SS_LEFT | SS_ENDELLIPSIS, 20, 16, 360, 26, 0);
    mk(L"STATIC", L"只在 AudioToggle 里显示，系统里的名字不变。清空保存即恢复原名。",
       SS_LEFT, 20, 48, 360, 48, 0);
    g_renameEdit = mk(L"EDIT", AliasFor(d.id, d.name),
        WS_BORDER | ES_AUTOHSCROLL, 20, 104, 360, 38, 10);
    SendMessageW(g_renameEdit, EM_LIMITTEXT, 40, 0);
    mk(L"BUTTON", L"恢复原名", BS_PUSHBUTTON, 20, 158, 104, 38, 3);
    mk(L"BUTTON", L"取消", BS_PUSHBUTTON, 176, 158, 92, 38, 2);
    mk(L"BUTTON", L"保存", BS_DEFPUSHBUTTON, 276, 158, 104, 38, 1);
    ShowWindow(g_renameWnd, SW_SHOW);
    SetForegroundWindow(g_renameWnd);
    SetFocus(g_renameEdit);
    SendMessageW(g_renameEdit, EM_SETSEL, 0, -1);
}

// ---------- window procs ----------
static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP + 7:
        HidePanel();
        return 0;
    case WM_TIMER:
        if (wp == 1) {
            // Fluent: enter 250ms cubic-bezier(0,0,0,1), exit 167ms + fade
            DWORD dur = g_closing ? 167 : 250;
            float t = std::min(1.0f, (GetTickCount() - g_animStart) / (float)dur);
            float e = 1.0f - powf(1.0f - t, 4.0f); // strong ease-out
            g_animT = g_closing ? 1.0f - e : e;
            g_panelAlpha = (BYTE)(255 * g_animT);
            PaintPanel();
            if (t >= 1.0f) {
                KillTimer(hwnd, 1);
                if (g_closing) { g_closing = false; HidePanelNow(); }
            }
        }
        if (wp == 5) { // mode/check/capture animations
            DWORD now2 = GetTickCount();
            bool animDone = (!g_modeAnimStart || now2 - g_modeAnimStart > 260) &&
                            (!g_checkAnimStart || now2 - g_checkAnimStart > 240) &&
                            !g_captureKind;
            if (animDone) { KillTimer(hwnd, 5); g_modeAnimStart = 0; g_checkAnimStart = 0; }
            PaintPanel();
            return 0;
        }
        if (wp == 4) { // switch knob slide
            bool done = true;
            const bool targets[3] = {GetAutoStart(), g_notify, g_sound};
            for (int i = 0; i < 3; i++) {
                float target = targets[i] ? 1.0f : 0.0f;
                if (g_switchPos[i] < 0) g_switchPos[i] = target;
                float d = target - g_switchPos[i];
                if (fabsf(d) > 0.02f) { g_switchPos[i] += d * 0.35f; done = false; }
                else g_switchPos[i] = target;
            }
            PaintPanel();
            if (done) KillTimer(hwnd, 4);
        }
        return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)lp == hwnd) return 0; // re-SetCapture to self, not a real loss
        [[fallthrough]];
    case WM_CANCELMODE:
        g_volDragging = false; g_soundDragging = false; g_knobScale = 1.0f;
        g_pressKind = -1; g_pressIndex = -1;
        PaintPanel();
        return 0;
    case WM_ACTIVATE:
        Log("panel activate=%d wasActive=%d sinceShown=%lu",
            (int)LOWORD(wp), g_panelWasActive ? 1 : 0, GetTickCount() - g_panelShownAt);
        if (LOWORD(wp) == WA_INACTIVE) {
            // Flyout logic: click desktop / other window -> dismiss.
            // Guard first 500ms so the opening click doesn't kill it.
            if (PanelVisible() && !g_renameOpen && GetTickCount() - g_panelShownAt > 500) {
                g_lastAutoHideTick = GetTickCount();
                HidePanel();
            }
        } else {
            g_panelWasActive = true;
        }
        return 0;
    case WM_SYSKEYDOWN:
    case WM_KEYDOWN: {
        if (g_captureKind) {
            if (wp == VK_ESCAPE) { g_captureKind = 0; PaintPanel(); return 0; }
            if (wp == VK_CONTROL || wp == VK_MENU || wp == VK_SHIFT ||
                wp == VK_LWIN || wp == VK_RWIN) return 0; // wait for main key
            UINT mods = 0;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
            if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) mods |= MOD_WIN;
            bool isF = wp >= VK_F1 && wp <= VK_F24;
            if (!mods && !isF) { PlayCue(false); return 0; } // plain keys would steal game input
            int kind = g_captureKind; g_captureKind = 0;
            UINT oldMods = kind == 9 ? g_hkSwitchMods : g_hkMicMods;
            UINT oldVk = kind == 9 ? g_hkSwitchVk : g_hkMicVk;
            UINT otherMods = kind == 9 ? g_hkMicMods : g_hkSwitchMods;
            UINT otherVk = kind == 9 ? g_hkMicVk : g_hkSwitchVk;
            if (mods == otherMods && wp == otherVk) { PlayCue(false); PaintPanel(); return 0; }
            if (kind == 9) { g_hkSwitchMods = mods; g_hkSwitchVk = (UINT)wp; }
            else { g_hkMicMods = mods; g_hkMicVk = (UINT)wp; }
            HotkeyRegResult reg = RegisterHotkeySet(g_hkSwitchMods, g_hkSwitchVk,
                                                    g_hkMicMods, g_hkMicVk);
            if (!reg.AllOk()) {
                if (kind == 9) { g_hkSwitchMods = oldMods; g_hkSwitchVk = oldVk; }
                else { g_hkMicMods = oldMods; g_hkMicVk = oldVk; }
                RegisterAllHotkeys();
                PlayCue(false);
            } else {
                g_hotkeyOk = reg.switchOk;
                SaveConfig();
                PlayCue(true);
            }
            PaintPanel();
            return 0;
        }
        if (wp == VK_ESCAPE) HidePanel();
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (g_settingsMode) return 0;
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        ApplyVolume(g_volume + (delta > 0 ? 0.02f : -0.02f));
        PaintPanel();
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = (int)((short)LOWORD(lp) / g_scale), y = (int)((short)HIWORD(lp) / g_scale);
        {
            const HitRect* hit = HitAt(x, y);
            g_pressKind = hit ? hit->kind : -1;
            g_pressIndex = hit ? hit->index : -1;
            g_pressOriginKind = g_pressKind;
            g_pressOriginIndex = g_pressIndex;
            if (g_pressKind >= 0) { SetCapture(hwnd); PaintPanel(); }
        }
        if (g_settingsMode && y >= g_soundRowY && y < g_soundRowY + 56) {
            g_soundDragging = true; if (GetCapture() != hwnd) SetCapture(hwnd);
            g_soundVol = (x - 34.0f) / (g_panelW - 68.0f);
            if (g_soundVol < 0) g_soundVol = 0; if (g_soundVol > 1) g_soundVol = 1;
            PaintPanel();
        }
        if (!g_settingsMode && y >= g_volRowY && y < g_volRowY + 56) {
            g_volDragging = true; g_knobScale = 1.25f;
            g_ssaa = 1;
            if (GetCapture() != hwnd) SetCapture(hwnd);
            ApplyVolume((x - 34.0f) / (g_panelW - 68.0f));
            PaintPanel();
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        int x = (int)((short)LOWORD(lp) / g_scale), y = (int)((short)HIWORD(lp) / g_scale);
        if (g_soundDragging) {
            g_soundVol = (x - 34.0f) / (g_panelW - 68.0f);
            if (g_soundVol < 0) g_soundVol = 0; if (g_soundVol > 1) g_soundVol = 1;
            PaintPanel(); return 0;
        }
        if (g_volDragging) {
            ApplyVolume((x - 34.0f) / (g_panelW - 68.0f));
            PaintPanel();
            return 0;
        }
        const HitRect* hit = HitAt(x, y);
        int kind = hit ? hit->kind : -1;
        int index = hit ? hit->index : -1;
        if (g_pressOriginKind >= 0) {
            int visualKind = (kind == g_pressOriginKind && index == g_pressOriginIndex)
                                 ? g_pressOriginKind : -1;
            if (visualKind != g_pressKind) {
                g_pressKind = visualKind;
                g_pressIndex = visualKind >= 0 ? g_pressOriginIndex : -1;
                PaintPanel();
            }
            return 0;
        }
        if (kind != g_hoverKind || index != g_hoverIndex) {
            g_hoverKind = kind; g_hoverIndex = index;
            PaintPanel();
        }
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hoverKind = -1; g_hoverIndex = -1;
        if (g_pressOriginKind < 0) g_pressKind = -1;
        PaintPanel();
        return 0;
    case WM_LBUTTONUP: {
        int originKind = g_pressOriginKind, originIndex = g_pressOriginIndex;
        g_pressKind = -1; g_pressIndex = -1;
        g_pressOriginKind = -1; g_pressOriginIndex = -1;
        if (GetCapture() == hwnd && !g_soundDragging && !g_volDragging) ReleaseCapture();
        if (g_soundDragging) { g_soundDragging = false; ReleaseCapture(); SaveConfig(); PlayCue(true); PaintPanel(); return 0; }
        if (g_volDragging) { g_volDragging = false; g_knobScale = 1.0f; ReleaseCapture(); PlayVolumeCue(); PaintPanel(); return 0; }
        int x = (int)((short)LOWORD(lp) / g_scale), y = (int)((short)HIWORD(lp) / g_scale);
        const HitRect* hit = HitAt(x, y);
        if (!hit || hit->kind != originKind || hit->index != originIndex) {
            PaintPanel();
            return 0;
        }
        int kind = hit->kind, index = hit->index;
        if (kind == 7) {
            g_settingsMode = true; g_modeAnimStart = GetTickCount(); SetTimer(hwnd, 5, 16, nullptr);
            FitPanel();
        } else if (kind == 8) {
            g_settingsMode = false; g_captureKind = 0; g_modeAnimStart = GetTickCount(); SetTimer(hwnd, 5, 16, nullptr);
            FitPanel();
        } else if (kind == 5) {
            g_editMode = !g_editMode; g_captureKind = 0; g_modeAnimStart = GetTickCount(); SetTimer(hwnd, 5, 16, nullptr);
            FitPanel();
        } else if (kind == 0 && index < (int)g_devices.size() && !g_editMode) {
            Device d = g_devices[index];
            g_checkAnimStart = GetTickCount(); SetTimer(hwnd, 5, 16, nullptr);
            DoSwitch(d); // stay open: user may adjust volume right after
            PaintPanel();
        } else if (kind == 14 && index < (int)g_devices.size() && g_editMode) {
            OpenRename(g_devices[index]);
        } else if (kind == 1 && index < (int)g_devices.size()) {
            if (g_editMode) ToggleHidden(g_devices[index]);
            else TogglePair(g_devices[index]);
        } else if (kind == 2) {
            SetAutoStart(!GetAutoStart());
            SetTimer(hwnd, 4, 8, nullptr);
            PaintPanel();
        } else if (kind == 3) {
            g_notify = !g_notify;
            SaveConfig();
            SetTimer(hwnd, 4, 8, nullptr);
            PaintPanel();
        } else if (kind == 11) {
            g_sound = !g_sound;
            SaveConfig();
            SetTimer(hwnd, 4, 8, nullptr);
            PaintPanel();
        } else if (kind == 9 || kind == 10) {
            g_captureKind = kind; g_captureStart = GetTickCount(); SetTimer(hwnd, 5, 50, nullptr);
            SetForegroundWindow(hwnd);
            SetFocus(hwnd);
            PaintPanel();
        } else if (kind == 13) {
            if (HotkeysAreDefault()) {
                ShowToast(L"\x5df2\x662f\x9ed8\x8ba4\x5feb\x6377\x952e", 4, true);
            } else {
                UINT oldSwitchMods = g_hkSwitchMods, oldSwitchVk = g_hkSwitchVk;
                UINT oldMicMods = g_hkMicMods, oldMicVk = g_hkMicVk;
                HotkeyRegResult reg = RegisterHotkeySet(HK_DEFAULT_SWITCH_MODS, HK_DEFAULT_SWITCH_VK,
                                                        HK_DEFAULT_MIC_MODS, HK_DEFAULT_MIC_VK);
                if (reg.AllOk()) {
                    g_hkSwitchMods = HK_DEFAULT_SWITCH_MODS; g_hkSwitchVk = HK_DEFAULT_SWITCH_VK;
                    g_hkMicMods = HK_DEFAULT_MIC_MODS; g_hkMicVk = HK_DEFAULT_MIC_VK;
                    g_hotkeyOk = true;
                    g_captureKind = 0;
                    SaveConfig();
                    PlayCue(true);
                    ShowToast(L"\x5df2\x6062\x590d\x9ed8\x8ba4\xff1a" L"Ctrl+Alt+F11 / F10", 4, true);
                } else {
                    std::wstring conflict = !reg.switchOk
                        ? HotkeyName(HK_DEFAULT_SWITCH_MODS, HK_DEFAULT_SWITCH_VK)
                        : (!reg.panelOk
                               ? HotkeyName(HK_DEFAULT_SWITCH_MODS | MOD_SHIFT, HK_DEFAULT_SWITCH_VK)
                               : HotkeyName(HK_DEFAULT_MIC_MODS, HK_DEFAULT_MIC_VK));
                    g_hkSwitchMods = oldSwitchMods; g_hkSwitchVk = oldSwitchVk;
                    g_hkMicMods = oldMicMods; g_hkMicVk = oldMicVk;
                    RegisterAllHotkeys();
                    PlayCue(false);
                    ShowToast(L"\x6062\x590d\x5931\x8d25\xff1a" + conflict + L" \x88ab\x5360\x7528", 4, true);
                }
            }
            PaintPanel();
        } else if (kind == 4) {
            PostQuitMessage(0);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == 2) {
        DWORD el = GetTickCount() - g_toastStart;
        if (el < 200) g_toastAlpha = (BYTE)(el * 255 / 200);
        else if (el < 1750) g_toastAlpha = 255;
        else if (el < 2050) g_toastAlpha = (BYTE)(255 - (el - 1750) * 255 / 300);
        else {
            KillTimer(hwnd, 2);
            g_toastVisible = false;
            ShowWindow(hwnd, SW_HIDE);
            if (g_toastBackdrop) { delete g_toastBackdrop; g_toastBackdrop = nullptr; }
            SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            return 0;
        }
        // slide toward target (enter from below, follow panel avoid)
        int dy = g_toastTargetY - g_toastY;
        RECT toastRect = {};
        GetWindowRect(hwnd, &toastRect);
        if (dy != 0 || toastRect.left != g_toastX) {
            if (dy != 0) {
                int step = dy / 4; if (step == 0) step = dy > 0 ? 1 : -1;
                g_toastY += step;
            }
            SetWindowPos(hwnd, HWND_TOPMOST, g_toastX, g_toastY, 0, 0,
                         SWP_NOACTIVATE | SWP_NOSIZE);
        }
        PaintToast();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static UINT g_taskbarCreated = 0;
static LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && g_taskbarCreated != 0) { AddTray(); return 0; }
    switch (msg) {
    case WM_APP + 7:
        if (!g_volDragging) HidePanel();
        return 0;
    case WM_TRAY: {
        g_lastActivity = GetTickCount(); g_trimmed = false;
        // Like the system volume icon: left-click opens the panel,
        // right-click opens a context menu.
        UINT ev = LOWORD(lp);
        DWORD now = GetTickCount();
        if (ev == WM_LBUTTONUP) {
            static DWORD lastLeft = 0;
            if (now - lastLeft < 350) return 0;
            lastLeft = now;
            if (PanelVisible() && now - g_panelShownAt > 600) HidePanel();
            else if (!PanelVisible() && now - g_lastAutoHideTick > 400) ShowPanel();
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            static DWORD lastRight = 0;
            if (now - lastRight < 600) return 0; // duplicate event for same click
            lastRight = now;
            ToggleDevices(); // right-click: quick switch; panel stays open
            if (PanelVisible()) PaintPanel();
        }
        return 0;
    }
    case WM_HOTKEY:
        g_lastActivity = GetTickCount(); g_trimmed = false;
        Log("hotkey id=%d", (int)wp);
        if (wp == HOTKEY_ID) ToggleDevices();
        else if (wp == HOTKEY_PANEL_ID) { if (PanelVisible()) HidePanel(); else ShowPanel(); }
        else if (wp == HOTKEY_MIC_ID) ToggleMicMute();
        return 0;
    case WM_SHOW_PANEL:
        ShowPanel();
        return 0;
    case WM_DEVICE_CHANGED:
        SetTimer(hwnd, 13, 200, nullptr); // debounce bursts like SoundSwitch
        return 0;
    case WM_VOLUME_CHANGED: {
        float v = (float)wp / 1000.0f;
        if (fabsf(v - g_volume) > 0.001f) {
            g_volume = v; g_volumeFwd = v;
            if (PanelVisible()) PaintPanel();
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == 13) { // debounced device change
            KillTimer(hwnd, 13);
            std::wstring before = g_currentId;
            RefreshDevices();
            if (g_currentId != before) UpdateTray();
            if (g_currentId != g_volNotifyId) { RebindVolumeNotify(); RefreshVolume(); }
            if (PanelVisible()) PaintPanel();
        } else if (wp == 10) { // idle memory trim only (30s)
            if (!g_trimmed && !PanelVisible() && !g_toastVisible &&
                GetTickCount() - g_lastActivity > 30000) {
                g_trimmed = true;
                SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            }
        } else if (wp == 12) { // hotkey retry after takeover
            static int tries = 0;
            RegisterAllHotkeys();
            Log("hotkey retry ok=%d", g_hotkeyOk ? 1 : 0);
            if (g_hotkeyOk || ++tries >= 5) KillTimer(hwnd, 12);
        } else if (wp == 11) { // first-run panel
            KillTimer(hwnd, 11);
            if (!PairReady()) ShowPanel();
        }
        return 0;
    case WM_DESTROY:
        UnregisterNotifications();
        g_nid.uFlags = TrayFlags(0); Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    g_inst = inst;
    // single instance: second launch opens the panel of the first
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"AudioToggle_SingleInstance");
    Log("startup v1.12.4 mutex-exists=%d", GetLastError() == ERROR_ALREADY_EXISTS ? 1 : 0);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"AudioToggleMain", nullptr);
        wchar_t title[64] = {};
        if (existing) GetWindowTextW(existing, title, 64);
        Log("existing hwnd=%p title=%ls", (void*)existing, title);
        if (existing && wcscmp(title, L"AudioToggle 1.12.4") != 0) {
            MessageBoxW(nullptr,
                L"旧版本 AudioToggle 还在托盘运行。\n请先右键托盘图标退出旧版，再启动新版。",
                L"AudioToggle", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        if (existing) PostMessageW(existing, WM_SHOW_PANEL, 0, 0);
        return 0;
    }
    // per-monitor DPI awareness (Win10 1607+), fall back silently
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    auto setDpi = (BOOL(WINAPI*)(HANDLE))GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    if (setDpi) setDpi((HANDLE)-4); // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    HDC dc = GetDC(nullptr);
    g_scale = GetDeviceCaps(dc, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, dc);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr);

    InitConfigPath();
    LoadConfig();
    g_dark = IsDarkMode();
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW wc = {};
    wc.hInstance = inst;
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = L"AudioToggleMain";
    RegisterClassW(&wc);
    wc.lpfnWndProc = PanelProc;
    wc.lpszClassName = L"AudioTogglePanel";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    wc.lpfnWndProc = ToastProc;
    wc.lpszClassName = L"AudioToggleToast";
    RegisterClassW(&wc);

    g_main = CreateWindowExW(0, L"AudioToggleMain", L"AudioToggle 1.12.4", 0,
                             0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_panel = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
                              L"AudioTogglePanel", L"", WS_POPUP,
                              0, 0, 360, 300, nullptr, nullptr, inst, nullptr);
    g_toast = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                              L"AudioToggleToast", L"", WS_POPUP,
                              0, 0, 300, 68, nullptr, nullptr, inst, nullptr);

    if (GetAutoStart()) SetAutoStart(true); // refresh path if exe moved
    AddTray();
    RegisterNotifications();
    RegisterAllHotkeys();
    Log("hotkey ok=%d tray added", g_hotkeyOk ? 1 : 0);
    if (!g_hotkeyOk) SetTimer(g_main, 12, 1000, nullptr);
    g_lastActivity = GetTickCount();
    SetTimer(g_main, 10, 30000, nullptr); // idle trim check
    RefreshDevices();
    if (!PairReady()) SetTimer(g_main, 11, 500, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g_renameWnd && IsDialogMessageW(g_renameWnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    UnregisterHotKey(g_main, HOTKEY_ID);
    UnregisterHotKey(g_main, HOTKEY_PANEL_ID);
    UnregisterHotKey(g_main, HOTKEY_MIC_ID);
    g_nid.uFlags = TrayFlags(0); Shell_NotifyIconW(NIM_DELETE, &g_nid);
    GdiplusShutdown(gdiplusToken);
    CoUninitialize();
    CloseHandle(mutex);
    return 0;
}
