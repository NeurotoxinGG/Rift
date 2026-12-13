#include "Rift/Lib/Natives/Desktop/Desktop.h"

#include <mutex>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// The display side of AWT: screens, their modes and scales, as Win32GraphicsEnvironment and Win32GraphicsDevice
// ask for them, plus the small toolkit natives a headless program also reaches.
namespace Rift::Runtime {

namespace {

struct Screen {
    HMONITOR monitor = nullptr;
    RECT bounds{};
    std::wstring device;
    float scaleX = 1, scaleY = 1;
};

std::mutex ScreensLock;
std::vector<Screen> Screens;

BOOL CALLBACK AddMonitor(HMONITOR m, HDC, LPRECT, LPARAM) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(m, &info)) {
        Screen s;
        s.monitor = m;
        s.bounds = info.rcMonitor;
        s.device = info.szDevice;
        // The primary monitor is screen 0, as in HotSpot's device array.
        if (info.dwFlags & MONITORINFOF_PRIMARY)
            Screens.insert(Screens.begin(), s);
        else
            Screens.push_back(s);
    }
    return TRUE;
}

void EnumerateScreens() {
    std::lock_guard lock(ScreensLock);
    Screens.clear();
    EnumDisplayMonitors(nullptr, nullptr, AddMonitor, 0);
}

Screen ScreenAt(i32 i) {
    std::lock_guard lock(ScreensLock);
    if (Screens.empty())
        return {};
    return Screens[usize(i) < Screens.size() ? usize(i) : 0];
}

// The effective DPI of a monitor over 96, as per-monitor aware Windows reports it.
float MonitorScale(HMONITOR m, bool vertical) {
    using GetDpi = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static GetDpi getDpi = [] {
        HMODULE shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return shcore ? reinterpret_cast<GetDpi>(GetProcAddress(shcore, "GetDpiForMonitor")) : nullptr;
    }();
    UINT x = 96, y = 96;
    if (getDpi && m && getDpi(m, 0 /* MDT_EFFECTIVE_DPI */, &x, &y) == S_OK)
        return float(vertical ? y : x) / 96.0f;
    HDC dc = GetDC(nullptr);
    int dpi = GetDeviceCaps(dc, vertical ? LOGPIXELSY : LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return float(dpi) / 96.0f;
}

u64 RetFloat(float f) { return std::bit_cast<u32>(f); }
float ArgFloat(const u64* a, u32 i) { return std::bit_cast<float>(u32(a[i])); }

u64 HasDisplays(VmThread&, const u64*) { return GetSystemMetrics(SM_CMONITORS) > 0; }

u64 InitDisplay(VmThread&, const u64*) {
    // java.exe declares per-monitor (v2) DPI awareness in its manifest; a Rift program declares it here.
    using SetContext = BOOL(WINAPI*)(HANDLE);
    if (auto set = reinterpret_cast<SetContext>(GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                               "SetProcessDpiAwarenessContext")))
        set(reinterpret_cast<HANDLE>(-4) /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
    EnumerateScreens();
    return 0;
}

u64 NumScreens(VmThread&, const u64*) {
    EnumerateScreens();
    std::lock_guard lock(ScreensLock);
    return RetInt(i32(Screens.size()));
}

u64 DefaultScreen(VmThread&, const u64*) { return 0; }

u64 XResolution(VmThread&, const u64*) {
    HDC dc = GetDC(nullptr);
    int dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return RetInt(dpi);
}

u64 YResolution(VmThread&, const u64*) {
    HDC dc = GetDC(nullptr);
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    return RetInt(dpi);
}

u64 True(VmThread&, const u64*) { return 1; }
u64 Nothing(VmThread&, const u64*) { return 0; }

u64 InitDevice(VmThread&, const u64*) { return 0; }

u64 InitNativeScale(VmThread&, const u64* a) {
    i32 i = ArgInt(a, 1);
    std::lock_guard lock(ScreensLock);
    if (usize(i) < Screens.size()) {
        Screens[usize(i)].scaleX = MonitorScale(Screens[usize(i)].monitor, false);
        Screens[usize(i)].scaleY = MonitorScale(Screens[usize(i)].monitor, true);
    }
    return 0;
}

u64 SetNativeScale(VmThread&, const u64* a) {
    i32 i = ArgInt(a, 1);
    std::lock_guard lock(ScreensLock);
    if (usize(i) < Screens.size()) {
        Screens[usize(i)].scaleX = ArgFloat(a, 2);
        Screens[usize(i)].scaleY = ArgFloat(a, 3);
    }
    return 0;
}

u64 NativeScaleX(VmThread&, const u64* a) { return RetFloat(ScreenAt(ArgInt(a, 1)).scaleX); }
u64 NativeScaleY(VmThread&, const u64* a) { return RetFloat(ScreenAt(ArgInt(a, 1)).scaleY); }

// The screen's device context, for questions about its pixel formats.
struct ScreenDc {
    HDC dc;
    explicit ScreenDc(i32 screen) {
        Screen s = ScreenAt(screen);
        dc = s.device.empty() ? GetDC(nullptr) : CreateDCW(L"DISPLAY", s.device.c_str(), nullptr, nullptr);
        owned = !s.device.empty();
    }
    ~ScreenDc() {
        if (owned)
            DeleteDC(dc);
        else
            ReleaseDC(nullptr, dc);
    }
    bool owned;
};

u64 MaxConfigs(VmThread&, const u64* a) {
    ScreenDc s(ArgInt(a, 1));
    return RetInt(std::max(1, DescribePixelFormat(s.dc, 1, 0, nullptr)));
}

u64 PixFmtSupported(VmThread&, const u64* a) {
    ScreenDc s(ArgInt(a, 2));
    PIXELFORMATDESCRIPTOR pfd{};
    if (!DescribePixelFormat(s.dc, ArgInt(a, 1), sizeof(pfd), &pfd))
        return 0;
    return (pfd.dwFlags & PFD_DRAW_TO_WINDOW) && (pfd.dwFlags & PFD_SUPPORT_GDI) &&
           !(pfd.dwFlags & PFD_GENERIC_ACCELERATED) && pfd.iPixelType == PFD_TYPE_RGBA;
}

u64 DefaultPixId(VmThread&, const u64* a) {
    ScreenDc s(ArgInt(a, 1));
    return RetInt(GetPixelFormat(s.dc));
}

Object* NewDisplayMode(VmThread& t, const DEVMODEW& dm) {
    return NewObject(t, "java/awt/DisplayMode", "(IIII)V",
                     {u64(i32(dm.dmPelsWidth)), u64(i32(dm.dmPelsHeight)), u64(i32(dm.dmBitsPerPel)),
                      u64(i32(dm.dmDisplayFrequency))});
}

u64 CurrentDisplayMode(VmThread& t, const u64* a) {
    Screen s = ScreenAt(ArgInt(a, 1));
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(s.device.empty() ? nullptr : s.device.c_str(), ENUM_CURRENT_SETTINGS, &dm))
        return 0;
    return Ret(NewDisplayMode(t, dm));
}

u64 EnumDisplayModes(VmThread& t, const u64* a) {
    Screen s = ScreenAt(ArgInt(a, 1));
    Vm& vm = V(t);
    RootScope roots(t);
    Object* list = roots(ArgRef(a, 2));
    JMethod* add = vm.Method("java/util/ArrayList", "add", "(Ljava/lang/Object;)Z");
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(s.device.empty() ? nullptr : s.device.c_str(), i, &dm); ++i) {
        // HotSpot lists the modes of 8 bits and up.
        if (dm.dmBitsPerPel < 8)
            continue;
        Object* mode = NewDisplayMode(t, dm);
        if (!mode)
            return 0;
        vm.Call(t, add, {Ret(list), Ret(mode)});
        if (t.exception)
            return 0;
    }
    return 0;
}

u64 ConfigDisplayMode(VmThread& t, const u64* a) {
    Screen s = ScreenAt(ArgInt(a, 1));
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    dm.dmPelsWidth = DWORD(ArgInt(a, 3));
    dm.dmPelsHeight = DWORD(ArgInt(a, 4));
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (i32 bits = ArgInt(a, 5); bits > 0) {
        dm.dmBitsPerPel = DWORD(bits);
        dm.dmFields |= DM_BITSPERPEL;
    }
    if (i32 rate = ArgInt(a, 6); rate > 0) {
        dm.dmDisplayFrequency = DWORD(rate);
        dm.dmFields |= DM_DISPLAYFREQUENCY;
    }
    LONG r = ChangeDisplaySettingsExW(s.device.empty() ? nullptr : s.device.c_str(), &dm, nullptr, CDS_FULLSCREEN,
                                      nullptr);
    if (r != DISP_CHANGE_SUCCESSFUL)
        return Throw(t, "java/lang/IllegalArgumentException", "Invalid display mode");
    return 0;
}

// Full-screen exclusive mode is the window's own business in GDI: the peer sizes the window over the screen.
u64 EnterFullScreen(VmThread&, const u64*) { return 0; }
u64 ExitFullScreen(VmThread&, const u64* a) {
    Screen s = ScreenAt(ArgInt(a, 1));
    ChangeDisplaySettingsExW(s.device.empty() ? nullptr : s.device.c_str(), nullptr, nullptr, 0, nullptr);
    return 0;
}

u64 MakeColorModel(VmThread& t, const u64* a) {
    ScreenDc s(ArgInt(a, 1));
    int bits = GetDeviceCaps(s.dc, BITSPIXEL) * GetDeviceCaps(s.dc, PLANES);
    if (bits > 16)
        return Ret(NewObject(t, "java/awt/image/DirectColorModel", "(IIII)V",
                             {24, 0xff0000, 0xff00, 0xff}));
    if (bits > 8) {
        // 16 bit screens are 565 unless the device says 555.
        BITMAPINFO* bi = static_cast<BITMAPINFO*>(alloca(sizeof(BITMAPINFOHEADER) + 3 * sizeof(DWORD)));
        std::memset(bi, 0, sizeof(BITMAPINFOHEADER) + 3 * sizeof(DWORD));
        bi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        HBITMAP bmp = CreateCompatibleBitmap(s.dc, 1, 1);
        GetDIBits(s.dc, bmp, 0, 1, nullptr, bi, DIB_RGB_COLORS);
        GetDIBits(s.dc, bmp, 0, 1, nullptr, bi, DIB_RGB_COLORS);
        DeleteObject(bmp);
        auto* masks = reinterpret_cast<DWORD*>(bi->bmiColors);
        if (bi->bmiHeader.biCompression == BI_BITFIELDS && masks[0])
            return Ret(NewObject(t, "java/awt/image/DirectColorModel", "(IIII)V",
                                 {u64(bits), masks[0], masks[1], masks[2]}));
        return Ret(NewObject(t, "java/awt/image/DirectColorModel", "(IIII)V", {16, 0xf800, 0x07e0, 0x001f}));
    }
    // A palette screen: the system palette, as an IndexColorModel.
    PALETTEENTRY entries[256]{};
    UINT n = GetSystemPaletteEntries(s.dc, 0, 256, entries);
    if (!n)
        n = 256;
    Vm& vm = V(t);
    RootScope roots(t);
    RClass* bytes = vm.ArrayClass(vm.PrimitiveClass(BasicType::Byte));
    auto* r = static_cast<Array*>(roots(vm.NewArray(t, bytes, i32(n))));
    auto* g = static_cast<Array*>(roots(vm.NewArray(t, bytes, i32(n))));
    auto* b = static_cast<Array*>(roots(vm.NewArray(t, bytes, i32(n))));
    if (!r || !g || !b)
        return 0;
    for (UINT i = 0; i < n; ++i) {
        r->Elements<u8>()[i] = entries[i].peRed;
        g->Elements<u8>()[i] = entries[i].peGreen;
        b->Elements<u8>()[i] = entries[i].peBlue;
    }
    return Ret(NewObject(t, "java/awt/image/IndexColorModel", "(II[B[B[B)V",
                         {8, u64(n), Ret(r), Ret(g), Ret(b)}));
}

u64 ConfigBounds(VmThread& t, const u64* a) {
    Screen s = ScreenAt(ArgInt(a, 1));
    RECT r = s.bounds;
    if (!s.monitor)
        r = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return Ret(NewObject(t, "java/awt/Rectangle", "(IIII)V",
                         {u64(i32(r.left)), u64(i32(r.top)), u64(i32(r.right - r.left)), u64(i32(r.bottom - r.top))}));
}

} // namespace

void RegisterAwtNatives(Natives& n) {
    n.Register("sun/awt/PlatformGraphicsInfo", "hasDisplays0", "()Z", HasDisplays);
    constexpr std::string_view Env = "sun/awt/Win32GraphicsEnvironment";
    n.Register(Env, "initDisplay", "()V", InitDisplay);
    n.Register(Env, "getNumScreens", "()I", NumScreens);
    n.Register(Env, "getDefaultScreen", "()I", DefaultScreen);
    n.Register(Env, "getXResolution", "()I", XResolution);
    n.Register(Env, "getYResolution", "()I", YResolution);
    n.Register(Env, "isVistaOS", "()Z", True);
    constexpr std::string_view Dev = "sun/awt/Win32GraphicsDevice";
    n.Register(Dev, "initIDs", "()V", Nothing);
    n.Register(Dev, "initDevice", "(I)V", InitDevice);
    n.Register(Dev, "initNativeScale", "(I)V", InitNativeScale);
    n.Register(Dev, "setNativeScale", "(IFF)V", SetNativeScale);
    n.Register(Dev, "getNativeScaleX", "(I)F", NativeScaleX);
    n.Register(Dev, "getNativeScaleY", "(I)F", NativeScaleY);
    n.Register(Dev, "getMaxConfigsImpl", "(I)I", MaxConfigs);
    n.Register(Dev, "isPixFmtSupported", "(II)Z", PixFmtSupported);
    n.Register(Dev, "getDefaultPixIDImpl", "(I)I", DefaultPixId);
    n.Register(Dev, "getCurrentDisplayMode", "(I)Ljava/awt/DisplayMode;", CurrentDisplayMode);
    n.Register(Dev, "enumDisplayModes", "(ILjava/util/ArrayList;)V", EnumDisplayModes);
    n.Register(Dev, "configDisplayMode", "(ILjava/awt/peer/WindowPeer;IIII)V", ConfigDisplayMode);
    n.Register(Dev, "enterFullScreenExclusive", "(ILjava/awt/peer/WindowPeer;)V", EnterFullScreen);
    n.Register(Dev, "exitFullScreenExclusive", "(ILjava/awt/peer/WindowPeer;)V", ExitFullScreen);
    n.Register(Dev, "makeColorModel", "(IZ)Ljava/awt/image/ColorModel;", MakeColorModel);
    n.Register("sun/awt/Win32GraphicsConfig", "initIDs", "()V", Nothing);
    n.Register("sun/awt/Win32GraphicsConfig", "getBounds", "(I)Ljava/awt/Rectangle;", ConfigBounds);
    // Native tracing exists in debug builds of the AWT library only.
    n.Register("sun/awt/DebugSettings", "setCTracingOn", "", Nothing);
    // Rift programs start without a splash screen: there is no instance to close or query.
    n.Register("sun/awt/SunToolkit", "closeSplashScreen", "()V", Nothing);
    n.Register("java/awt/SplashScreen", "_getInstance", "()J", Nothing);
    n.Register("java/awt/SplashScreen", "_isVisible", "(J)Z", Nothing);
    n.Register("java/awt/SplashScreen", "_close", "(J)V", Nothing);
    n.Register("java/awt/SplashScreen", "_getBounds", "(J)Ljava/awt/Rectangle;", Nothing);
    n.Register("java/awt/SplashScreen", "_getImageFileName", "(J)Ljava/lang/String;", Nothing);
    n.Register("java/awt/SplashScreen", "_getImageJarName", "(J)Ljava/lang/String;", Nothing);
    n.Register("java/awt/SplashScreen", "_getScaleFactor", "(J)F", [](VmThread&, const u64*) -> u64 {
        return std::bit_cast<u32>(1.0f);
    });
    n.Register("java/awt/SplashScreen", "_setImageData", "(J[B)Z", Nothing);
    n.Register("java/awt/SplashScreen", "_update", "(J[IIIIII)V", Nothing);
}

} // namespace Rift::Runtime
