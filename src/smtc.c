// smtc.c — Windows System Media Transport Controls (the OS "now playing" session).
// Ported from Timp's smtc.c (video flavour, no artwork).
//
// Why this exists: without an SMTC session Windows has no idea tivi is a media
// app. Nothing shows in the volume/media flyout, and the keyboard's transport
// keys go to whichever app *did* register one — so tivi used to grab them with a
// global low-level hook, doubling up on keys that belonged to whatever else was
// playing. Registering here fixes both: the shell shows the video, and the OS
// routes the transport keys to us only while we're its current session.
//
// Everything WinRT lives on one dedicated MTA thread. The UI thread only ever
// touches the small "pending" struct below under a critical section, so no COM
// object is ever touched from two apartments.
#ifdef _WIN32

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.foundation.h>
#include <windows.media.h>
#include <systemmediatransportcontrolsinterop.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "smtc.h"
#include "mediakeys.h"

// ---------- short names for the widl C-ABI mouthfuls ----------
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControls                 Smtc;
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControls2                Smtc2;
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsDisplayUpdater   Updater;
typedef __x_ABI_CWindows_CMedia_CIVideoDisplayProperties                       VideoProps;
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsTimelineProperties TimelineProps;
typedef __x_ABI_CWindows_CMedia_CISystemMediaTransportControlsButtonPressedEventArgs BtnArgs;
typedef __x_ABI_CWindows_CMedia_CSystemMediaTransportControlsButton            BtnId;
typedef __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgs     BtnSink;
typedef __FITypedEventHandler_2_Windows__CMedia__CSystemMediaTransportControls_Windows__CMedia__CSystemMediaTransportControlsButtonPressedEventArgsVtbl BtnSinkVtbl;

// Spelled out locally so this file needs neither INITGUID nor -luuid.
static const GUID kIID_IUnknown      = { 0x00000000,0x0000,0x0000,{0xc0,0x00,0x00,0x00,0x00,0x00,0x00,0x46} };
static const GUID kIID_IAgileObject  = { 0x94ea2b94,0xe9cc,0x49e0,{0xc0,0xff,0xee,0x64,0xca,0x8f,0x5b,0x90} };
static const GUID kIID_Interop       = { 0xddb0472d,0xc911,0x4a1f,{0x86,0xd9,0xdc,0x3d,0x71,0xa9,0x5f,0x5a} };
static const GUID kIID_Smtc          = { 0x99fa3ff4,0x1742,0x42a6,{0x90,0x2e,0x08,0x7d,0x41,0xf9,0x65,0xec} };
static const GUID kIID_Smtc2         = { 0xea98d2f6,0x7f3c,0x4af2,{0xa5,0x86,0x72,0x88,0x98,0x08,0xef,0xb1} };
static const GUID kIID_TimelineProps = { 0x5125316a,0xc3a2,0x475b,{0x85,0x07,0x93,0x53,0x4d,0xc8,0x8f,0x15} };
static const GUID kIID_BtnSink       = { 0x0557e996,0x7b23,0x5bae,{0xaa,0x81,0xea,0x0d,0x67,0x11,0x43,0xa4} };

// ---------- combase, resolved at run time ----------
// Loading these by hand (rather than linking -lruntimeobject) keeps tivi.exe
// launchable on a Windows without WinRT: we just fall back to the key hook.
typedef HRESULT (WINAPI *PFnRoInitialize)(RO_INIT_TYPE);
typedef void    (WINAPI *PFnRoUninitialize)(void);
typedef HRESULT (WINAPI *PFnRoGetActivationFactory)(HSTRING, REFIID, void **);
typedef HRESULT (WINAPI *PFnRoActivateInstance)(HSTRING, IInspectable **);
typedef HRESULT (WINAPI *PFnWindowsCreateString)(const WCHAR *, UINT32, HSTRING *);
typedef HRESULT (WINAPI *PFnWindowsDeleteString)(HSTRING);

static PFnRoInitialize           p_RoInitialize;
static PFnRoUninitialize         p_RoUninitialize;
static PFnRoGetActivationFactory p_RoGetActivationFactory;
static PFnRoActivateInstance     p_RoActivateInstance;
static PFnWindowsCreateString    p_WindowsCreateString;
static PFnWindowsDeleteString    p_WindowsDeleteString;

#define GETFN(type, mod, name) ((type)(void (*)(void))GetProcAddress((mod), (name)))

static bool load_combase(void) {
    if (p_RoInitialize) return true;
    HMODULE m = LoadLibraryW(L"combase.dll");
    if (!m) return false;
    p_RoGetActivationFactory = GETFN(PFnRoGetActivationFactory, m, "RoGetActivationFactory");
    p_RoActivateInstance     = GETFN(PFnRoActivateInstance,     m, "RoActivateInstance");
    p_RoUninitialize         = GETFN(PFnRoUninitialize,         m, "RoUninitialize");
    p_WindowsCreateString    = GETFN(PFnWindowsCreateString,    m, "WindowsCreateString");
    p_WindowsDeleteString    = GETFN(PFnWindowsDeleteString,    m, "WindowsDeleteString");
    PFnRoInitialize init     = GETFN(PFnRoInitialize,           m, "RoInitialize");
    if (!init || !p_RoGetActivationFactory || !p_RoActivateInstance ||
        !p_WindowsCreateString || !p_WindowsDeleteString || !p_RoUninitialize) return false;
    p_RoInitialize = init;
    return true;
}

#define HS(lit, out) p_WindowsCreateString((lit), (UINT32)(sizeof(lit) / sizeof(WCHAR) - 1), (out))

// UTF-8 → HSTRING. Empty/NULL yields a NULL HSTRING, which WinRT reads as "".
static HRESULT hstring_utf8(const char *s, HSTRING *out) {
    *out = NULL;
    if (!s || !*s) return S_OK;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 1) return S_OK;
    WCHAR *w = (WCHAR *)malloc(sizeof(WCHAR) * (size_t)n);
    if (!w) return E_OUTOFMEMORY;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    HRESULT hr = p_WindowsCreateString(w, (UINT32)(n - 1), out);
    free(w);
    return hr;
}

// ---------- ButtonPressed sink ----------
// A hand-rolled COM delegate: SMTC calls Invoke on an RPC thread, so all we do
// there is drop the action in a slot the UI thread polls.
typedef struct { const BtnSinkVtbl *lpVtbl; LONG ref; } Sink;

static volatile LONG g_action = MK_NONE;

static HRESULT STDMETHODCALLTYPE sink_qi(BtnSink *self, REFIID riid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualGUID(riid, &kIID_IUnknown) || IsEqualGUID(riid, &kIID_BtnSink) ||
        IsEqualGUID(riid, &kIID_IAgileObject)) {          // agile → no marshalling stub needed
        *out = self;
        InterlockedIncrement(&((Sink *)self)->ref);
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE sink_addref(BtnSink *self) {
    return (ULONG)InterlockedIncrement(&((Sink *)self)->ref);
}
static ULONG STDMETHODCALLTYPE sink_release(BtnSink *self) {
    LONG n = InterlockedDecrement(&((Sink *)self)->ref);
    if (n == 0) free(self);
    return (ULONG)n;
}
static HRESULT STDMETHODCALLTYPE sink_invoke(BtnSink *self, Smtc *sender, BtnArgs *args) {
    (void)self; (void)sender;
    BtnId b;
    if (!args || FAILED(args->lpVtbl->get_Button(args, &b))) return S_OK;
    LONG act = MK_NONE;
    switch (b) {
        case SystemMediaTransportControlsButton_Play:     act = MK_PLAY;  break;
        case SystemMediaTransportControlsButton_Pause:    act = MK_PAUSE; break;
        case SystemMediaTransportControlsButton_Stop:     act = MK_STOP;  break;
        case SystemMediaTransportControlsButton_Next:     act = MK_NEXT;  break;
        case SystemMediaTransportControlsButton_Previous: act = MK_PREV;  break;
        default: break;
    }
    if (act != MK_NONE) InterlockedExchange(&g_action, act);
    return S_OK;
}
static const BtnSinkVtbl kSinkVtbl = { sink_qi, sink_addref, sink_release, sink_invoke };

// ---------- what the UI thread asks for ----------
static struct {
    CRITICAL_SECTION cs;
    HANDLE  wake, ready, thread;
    volatile LONG quit;
    bool    live;              // set by the worker before signalling `ready`

    bool    meta_dirty, state_dirty;
    char    title[512];
    int     state;
    double  pos, dur;
} g;

// ---------- WinRT objects (worker thread only) ----------
static Smtc          *s_ctrl;
static Smtc2         *s_ctrl2;
static Updater       *s_upd;
static TimelineProps *s_line;
static Sink          *s_sink;
static EventRegistrationToken s_token;

static bool   s_has_track;
static double s_pushed_pos = -1e9, s_pushed_dur = -1;

// ---------- worker-thread work ----------
static void apply_meta(const char *title) {
    if (!s_upd) return;
    s_upd->lpVtbl->ClearAll(s_upd);
    s_has_track = title && *title;
    if (!s_has_track) { s_upd->lpVtbl->Update(s_upd); return; }

    s_upd->lpVtbl->put_Type(s_upd, MediaPlaybackType_Video);

    // Fetched per update rather than cached: ClearAll swaps the property object
    // out from under a cached pointer, and writes to the stale one go nowhere.
    VideoProps *video = NULL;
    s_upd->lpVtbl->get_VideoProperties(s_upd, &video);
    if (video) {
        HSTRING h = NULL;
        if (SUCCEEDED(hstring_utf8(title, &h))) { video->lpVtbl->put_Title(video, h); p_WindowsDeleteString(h); }
        video->lpVtbl->Release(video);
    }
    s_upd->lpVtbl->Update(s_upd);
}

static void apply_state(int state) {
    if (!s_ctrl) return;
    // Stopped with nothing loaded is "Closed": that drops tivi out of the flyout
    // instead of parking an empty entry there.
    __x_ABI_CWindows_CMedia_CMediaPlaybackStatus st =
        (state == MK_PLAYING) ? MediaPlaybackStatus_Playing :
        (state == MK_PAUSED)  ? MediaPlaybackStatus_Paused  :
        s_has_track           ? MediaPlaybackStatus_Stopped : MediaPlaybackStatus_Closed;
    s_ctrl->lpVtbl->put_PlaybackStatus(s_ctrl, st);
    if (s_ctrl2) s_ctrl2->lpVtbl->put_PlaybackRate(s_ctrl2, state == MK_PLAYING ? 1.0 : 0.0);
}

static void apply_timeline(double pos, double dur) {
    if (!s_ctrl2 || !s_line) return;
    __x_ABI_CWindows_CFoundation_CTimeSpan zero = { 0 }, end, at;
    end.Duration = (INT64)(dur * 10000000.0);
    at.Duration  = (INT64)(pos * 10000000.0);
    s_line->lpVtbl->put_StartTime(s_line, zero);
    s_line->lpVtbl->put_MinSeekTime(s_line, zero);
    s_line->lpVtbl->put_EndTime(s_line, end);
    s_line->lpVtbl->put_MaxSeekTime(s_line, end);
    s_line->lpVtbl->put_Position(s_line, at);
    s_ctrl2->lpVtbl->UpdateTimelineProperties(s_ctrl2, s_line);
}

static bool create_controls(HWND hwnd) {
    HSTRING cls = NULL;
    if (FAILED(HS(L"Windows.Media.SystemMediaTransportControls", &cls))) return false;
    ISystemMediaTransportControlsInterop *interop = NULL;
    HRESULT hr = p_RoGetActivationFactory(cls, &kIID_Interop, (void **)&interop);
    p_WindowsDeleteString(cls);
    if (FAILED(hr) || !interop) return false;

    hr = interop->lpVtbl->GetForWindow(interop, hwnd, &kIID_Smtc, (void **)&s_ctrl);
    interop->lpVtbl->Release(interop);
    if (FAILED(hr) || !s_ctrl) return false;

    s_ctrl->lpVtbl->QueryInterface(s_ctrl, &kIID_Smtc2, (void **)&s_ctrl2);
    s_ctrl->lpVtbl->get_DisplayUpdater(s_ctrl, &s_upd);

    // Next/Previous stay lit even on a one-file queue — the handlers no-op, and
    // greying them out mid-video just flickers.
    s_ctrl->lpVtbl->put_IsPlayEnabled(s_ctrl, TRUE);
    s_ctrl->lpVtbl->put_IsPauseEnabled(s_ctrl, TRUE);
    s_ctrl->lpVtbl->put_IsStopEnabled(s_ctrl, TRUE);
    s_ctrl->lpVtbl->put_IsNextEnabled(s_ctrl, TRUE);
    s_ctrl->lpVtbl->put_IsPreviousEnabled(s_ctrl, TRUE);
    s_ctrl->lpVtbl->put_IsEnabled(s_ctrl, TRUE);

    s_sink = (Sink *)calloc(1, sizeof(Sink));
    if (!s_sink) return false;
    s_sink->lpVtbl = &kSinkVtbl;
    s_sink->ref = 1;
    if (FAILED(s_ctrl->lpVtbl->add_ButtonPressed(s_ctrl, (BtnSink *)s_sink, &s_token))) return false;

    // Optional — a missing one only costs us the scrubber.
    if (SUCCEEDED(HS(L"Windows.Media.SystemMediaTransportControlsTimelineProperties", &cls))) {
        IInspectable *ins = NULL;
        if (SUCCEEDED(p_RoActivateInstance(cls, &ins)) && ins) {
            ins->lpVtbl->QueryInterface(ins, &kIID_TimelineProps, (void **)&s_line);
            ins->lpVtbl->Release(ins);
        }
        p_WindowsDeleteString(cls);
    }
    return true;
}

static void destroy_controls(void) {
    if (s_ctrl) {
        s_ctrl->lpVtbl->put_IsEnabled(s_ctrl, FALSE);
        s_ctrl->lpVtbl->remove_ButtonPressed(s_ctrl, s_token);
    }
    if (s_line)  s_line->lpVtbl->Release(s_line);
    if (s_upd)   s_upd->lpVtbl->Release(s_upd);
    if (s_ctrl2) s_ctrl2->lpVtbl->Release(s_ctrl2);
    if (s_ctrl)  s_ctrl->lpVtbl->Release(s_ctrl);
    if (s_sink)  ((BtnSink *)s_sink)->lpVtbl->Release((BtnSink *)s_sink);
    s_line = NULL; s_upd = NULL; s_ctrl2 = NULL; s_ctrl = NULL; s_sink = NULL;
}

static void pump_pending(void) {
    char title[512];
    int  state;
    double pos, dur;
    bool meta, st;

    EnterCriticalSection(&g.cs);
    meta = g.meta_dirty; st = g.state_dirty;
    g.meta_dirty = g.state_dirty = false;
    memcpy(title, g.title, sizeof title);
    state = g.state; pos = g.pos; dur = g.dur;
    LeaveCriticalSection(&g.cs);

    if (meta) { apply_meta(title); s_pushed_pos = -1e9; }
    if (meta || st) apply_state(state);   // s_has_track may have just flipped
    // The timeline has no dirty flag: it moves continuously, so it rides the
    // worker's 1s tick and only goes out when it actually shifted.
    if (dur > 0 && (dur != s_pushed_dur || fabs(pos - s_pushed_pos) > 0.35)) {
        apply_timeline(pos, dur);
        s_pushed_pos = pos; s_pushed_dur = dur;
    }
}

static DWORD WINAPI smtc_thread(LPVOID param) {
    HWND hwnd = (HWND)param;
    HRESULT hr = p_RoInitialize(RO_INIT_MULTITHREADED);
    bool inited = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    if (inited && create_controls(hwnd)) g.live = true;
    SetEvent(g.ready);
    if (!g.live) {
        destroy_controls();
        if (SUCCEEDED(hr)) p_RoUninitialize();
        return 0;
    }

    while (!InterlockedCompareExchange(&g.quit, 0, 0)) {
        WaitForSingleObject(g.wake, 1000);
        pump_pending();
    }
    destroy_controls();
    if (SUCCEEDED(hr)) p_RoUninitialize();
    return 0;
}

// Windows labels the media session by resolving the process AppUserModelID
// through the shell's app list, which knows a desktop app by the id on its
// Start Menu shortcut — forge.toml stamps ours (app_id) so the overlay says
// "tivi" rather than the raw "Fezcode.tivi". This key is the notification
// platform's registration for unpackaged apps (display name for toasts). The id
// is read back from the process so it cannot drift from the one main() sets.
// Listed in forge.toml [uninstall].registry_keys so uninstall removes it.
__declspec(dllimport) HRESULT __stdcall GetCurrentProcessExplicitAppUserModelID(PWSTR *app_id);

static void register_display_name(void) {
    PWSTR id = NULL;
    if (FAILED(GetCurrentProcessExplicitAppUserModelID(&id)) || !id) return;
    WCHAR key[512];
    if (_snwprintf(key, 512, L"Software\\Classes\\AppUserModelId\\%ls", id) > 0) {
        HKEY k;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL) == ERROR_SUCCESS) {
            static const WCHAR shown[] = L"tivi";
            RegSetValueExW(k, L"DisplayName", 0, REG_SZ, (const BYTE *)shown, sizeof shown);
            RegCloseKey(k);
        }
    }
    CoTaskMemFree(id);
}

// ---------- public API (UI thread) ----------
bool smtc_start(void *hwnd) {
    if (g.thread) return g.live;
    if (!hwnd || !load_combase()) return false;
    register_display_name();

    InitializeCriticalSection(&g.cs);
    g.wake  = CreateEventW(NULL, FALSE, FALSE, NULL);
    g.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g.wake || !g.ready) return false;

    g.thread = CreateThread(NULL, 0, smtc_thread, hwnd, 0, NULL);
    if (!g.thread) return false;
    // Block briefly: the caller needs the verdict to decide whether to install
    // the legacy key hook instead.
    WaitForSingleObject(g.ready, 5000);
    if (!g.live) { smtc_stop(); return false; }
    return true;
}

void smtc_stop(void) {
    if (g.thread) {
        InterlockedExchange(&g.quit, 1);
        if (g.wake) SetEvent(g.wake);
        WaitForSingleObject(g.thread, 3000);
        CloseHandle(g.thread);
        g.thread = NULL;
    }
    if (g.wake)  { CloseHandle(g.wake);  g.wake = NULL; }
    if (g.ready) { CloseHandle(g.ready); g.ready = NULL; }
    g.live = false;
}

void smtc_now_playing(const char *title) {
    if (!g.live) return;
    EnterCriticalSection(&g.cs);
    snprintf(g.title, sizeof g.title, "%s", title ? title : "");
    g.meta_dirty = true;
    LeaveCriticalSection(&g.cs);
    SetEvent(g.wake);
}

void smtc_set_state(int state) {
    if (!g.live) return;
    bool changed;
    EnterCriticalSection(&g.cs);
    changed = (state != g.state);
    g.state = state;
    if (changed) g.state_dirty = true;
    LeaveCriticalSection(&g.cs);
    if (changed) SetEvent(g.wake);
}

void smtc_set_timeline(double position, double duration) {
    if (!g.live) return;
    EnterCriticalSection(&g.cs);
    g.pos = position; g.dur = duration;
    LeaveCriticalSection(&g.cs);
}

int smtc_poll(void) { return (int)InterlockedExchange(&g_action, MK_NONE); }

#endif /* _WIN32 */
