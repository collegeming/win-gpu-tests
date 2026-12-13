// Offscreen text-glyph rendering probe.
//
// Answers one question only: after an OFFSCREEN text draw with no window, no
// focus and no compositor, does the readback buffer actually contain ink?
//
// Path A  d3d11_d2d : D3D11 texture (BGRA8, 512x128, RENDER_TARGET) -> D2D
//                     DXGI-surface render target -> DirectWrite DrawTextLayout
//                     black on white -> GPU completion via Map(READ) on a
//                     STAGING copy -> CPU analysis.
// Path B  gdi       : CreateDIBSection (BGRA8 32bpp, top-down, 512x128) ->
//                     white FillRect -> TextOutW black -> GdiFlush -> CPU
//                     analysis of the section bits.
//
// Console subsystem. No window is created, no activation/focus/desktop API is
// touched, nothing is captured from the screen. Output is byte-deterministic
// ASCII plus UTF-8 adapter names.
//
// Exit codes: 0 = every executed path PASS (or --self-test PASS), 2 = setup or
// render or readback failure, or any path FAIL. Nothing is fabricated: on
// failure the exact stage, HRESULT and Win32 code are printed and the path is
// reported FAIL.
//
// A PASS means "dark pixels of a plausible size were found in the readback
// surface for this exact offscreen path". It does not prove on-screen
// presentation, DWM composition, scanout, or that a specific font face was
// used (fallback is not traced).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <d3dcompiler.h>
#include <winver.h>
#include <wrl/client.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr int kWidth = 512;
constexpr int kHeight = 128;
// Text rectangle in surface pixels (half-open: right/bottom exclusive).
constexpr int kTextLeft = 8;
constexpr int kTextTop = 8;
constexpr int kTextRight = 504;
constexpr int kTextBottom = 120;
constexpr wchar_t kText[] = L"TEST 123";
constexpr UINT32 kTextLen = 8;
constexpr wchar_t kFontFamily[] = L"Segoe UI";
constexpr float kFontSize = 48.0f;
constexpr int kDarkLuma = 128;   // ITU-R BT.601 integer luma < 128 is "dark"
constexpr unsigned long long kMinDarkPixels = 50;
constexpr int kMinBBoxWidth = 40;
constexpr int kMinBBoxHeight = 8;

RECT text_rect() {
    RECT r{kTextLeft, kTextTop, kTextRight, kTextBottom};
    return r;
}

FILE* g_log = nullptr;

void out(const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    const int n = _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    const size_t len = (n < 0) ? strlen(buf) : static_cast<size_t>(n);
    fwrite(buf, 1, len, stdout);
    fflush(stdout);
    if (g_log) {
        fwrite(buf, 1, len, g_log);
        fflush(g_log);
    }
}

std::string utf8(const wchar_t* s) {
    if (!s || !*s) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    // n counts the terminating NUL, so size the buffer for n and then drop it.
    std::string result(static_cast<size_t>(n), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, 0, s, -1, result.data(), n, nullptr,
                                           nullptr);
    if (written <= 0) return {};
    result.resize(static_cast<size_t>(written) - 1);
    for (char& c : result)
        if (static_cast<unsigned char>(c) < 32) c = ' ';
    return result;
}

const char* fl_name(D3D_FEATURE_LEVEL fl) {
    switch (fl) {
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        case D3D_FEATURE_LEVEL_10_1: return "10_1";
        case D3D_FEATURE_LEVEL_10_0: return "10_0";
        case D3D_FEATURE_LEVEL_9_3:  return "9_3";
        case D3D_FEATURE_LEVEL_9_2:  return "9_2";
        case D3D_FEATURE_LEVEL_9_1:  return "9_1";
        default:                     return "unknown";
    }
}

void print_module_version(const wchar_t* module, HMODULE loaded) {
    wchar_t path[MAX_PATH]{};
    if (loaded) {
        if (GetModuleFileNameW(loaded, path, MAX_PATH) == 0) path[0] = 0;
    } else {
        const UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (n == 0 || n + 16 >= MAX_PATH) {
            out("module_version name=%s status=path_unavailable win32=%lu\n",
                utf8(module).c_str(), GetLastError());
            return;
        }
        wcscat_s(path, MAX_PATH, L"\\");
        wcscat_s(path, MAX_PATH, module);
    }
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &ignored);
    if (size == 0) {
        out("module_version name=%s status=no_version_resource win32=%lu\n",
            utf8(module).c_str(), GetLastError());
        return;
    }
    std::string data(size, '\0');
    if (!GetFileVersionInfoW(path, 0, size, data.data())) {
        out("module_version name=%s status=query_failed win32=%lu\n",
            utf8(module).c_str(), GetLastError());
        return;
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_size = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &info_size) ||
        !info || info_size < sizeof(VS_FIXEDFILEINFO)) {
        out("module_version name=%s status=no_fixed_info\n", utf8(module).c_str());
        return;
    }
    out("module_version name=%s version=%lu.%lu.%lu.%lu path=%s\n",
        utf8(module).c_str(),
        static_cast<unsigned long>(HIWORD(info->dwFileVersionMS)),
        static_cast<unsigned long>(LOWORD(info->dwFileVersionMS)),
        static_cast<unsigned long>(HIWORD(info->dwFileVersionLS)),
        static_cast<unsigned long>(LOWORD(info->dwFileVersionLS)),
        utf8(path).c_str());
}

void print_environment() {
    DWORD session = 0;
    const BOOL have_session = ProcessIdToSessionId(GetCurrentProcessId(), &session);
    USHORT process_machine = 0;
    USHORT native_machine = 0;
    const BOOL have_machines = IsWow64Process2(GetCurrentProcess(), &process_machine, &native_machine);
    // IsWow64Process2 reports IMAGE_FILE_MACHINE_UNKNOWN for the process side
    // when the process is native, so wow64=no means "not emulated".
    const bool wow64 = have_machines && process_machine != IMAGE_FILE_MACHINE_UNKNOWN;
    out("probe=text_glyph_probe v=1 pid=%lu session=%lu session_query=%s wow64=%s"
        " process_machine=0x%04x native_machine=0x%04x machine_query=%s\n",
        GetCurrentProcessId(), have_session ? session : 0xfffffffful,
        have_session ? "ok" : "failed", wow64 ? "yes" : "no",
        static_cast<unsigned>(process_machine), static_cast<unsigned>(native_machine),
        have_machines ? "ok" : "failed");
    if (!have_session) out("win32=ProcessIdToSessionId code=%lu\n", GetLastError());
    out("surface=%dx%d format=BGRA8 text=\"%s\" font=\"%s\" size_px=%d"
        " text_rect=%d,%d,%d,%d luma_threshold=%d bbox_coords=half_open\n",
        kWidth, kHeight, "TEST 123", "Segoe UI", static_cast<int>(kFontSize),
        kTextLeft, kTextTop, kTextRight, kTextBottom, kDarkLuma);

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    out("dxgi_factory hr=0x%08lx\n", static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        for (UINT i = 0; i < 8; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT next = factory->EnumAdapters1(i, &adapter);
            if (next == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(next)) {
                out("dxgi_adapter[%u] status=enum_failed hr=0x%08lx\n", i,
                    static_cast<unsigned long>(next));
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            const HRESULT got = adapter->GetDesc1(&desc);
            if (FAILED(got)) {
                out("dxgi_adapter[%u] status=desc_failed hr=0x%08lx\n", i,
                    static_cast<unsigned long>(got));
                continue;
            }
            out("dxgi_adapter[%u] name=\"%s\" vendor=0x%04x device=0x%04x subsystem=0x%08x"
                " vram_mb=%llu flags=0x%x software=%s\n",
                i, utf8(desc.Description).c_str(), desc.VendorId, desc.DeviceId,
                desc.SubSysId,
                static_cast<unsigned long long>(desc.DedicatedVideoMemory / (1024ull * 1024ull)),
                desc.Flags, (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "yes" : "no");
        }
    }
    // The version of the loaded D3D11 runtime is what actually executes the
    // draw, so record it rather than assuming an inbox build.
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    if (!d3d11) {
        out("module_version name=d3d11.dll status=load_failed win32=%lu\n", GetLastError());
    } else {
        print_module_version(L"d3d11.dll", d3d11);
        FreeLibrary(d3d11);
    }
}

struct PixelStats {
    unsigned long long dark = 0;
    unsigned long long nonwhite = 0;
    size_t unique_colors = 0;
    bool dark_bbox_valid = false;
    bool nonwhite_bbox_valid = false;
    int dark_left = 0, dark_top = 0, dark_right = 0, dark_bottom = 0;
    int nonwhite_left = 0, nonwhite_top = 0, nonwhite_right = 0, nonwhite_bottom = 0;
};

inline int luma(uint8_t b, uint8_t g, uint8_t r) {
    return (77 * static_cast<int>(r) + 150 * static_cast<int>(g) +
            29 * static_cast<int>(b)) >> 8;
}

void grow_dark(PixelStats& s, int x, int y) {
    if (!s.dark_bbox_valid) {
        s.dark_bbox_valid = true;
        s.dark_left = x; s.dark_top = y; s.dark_right = x + 1; s.dark_bottom = y + 1;
        return;
    }
    if (x < s.dark_left) s.dark_left = x;
    if (y < s.dark_top) s.dark_top = y;
    if (x + 1 > s.dark_right) s.dark_right = x + 1;
    if (y + 1 > s.dark_bottom) s.dark_bottom = y + 1;
}

void grow_nonwhite(PixelStats& s, int x, int y) {
    if (!s.nonwhite_bbox_valid) {
        s.nonwhite_bbox_valid = true;
        s.nonwhite_left = x; s.nonwhite_top = y;
        s.nonwhite_right = x + 1; s.nonwhite_bottom = y + 1;
        return;
    }
    if (x < s.nonwhite_left) s.nonwhite_left = x;
    if (y < s.nonwhite_top) s.nonwhite_top = y;
    if (x + 1 > s.nonwhite_right) s.nonwhite_right = x + 1;
    if (y + 1 > s.nonwhite_bottom) s.nonwhite_bottom = y + 1;
}

// Pure function over a BGRA8 top-down buffer; used by both paths and by
// --self-test with synthetic pixels so the analysis logic is verified without
// any GPU or font involvement.
PixelStats analyze(const uint8_t* data, int pitch, int width, int height, RECT rect) {
    PixelStats s;
    if (rect.left < 0) rect.left = 0;
    if (rect.top < 0) rect.top = 0;
    if (rect.right > width) rect.right = width;
    if (rect.bottom > height) rect.bottom = height;
    if (rect.right <= rect.left || rect.bottom <= rect.top) return s;
    std::unordered_set<uint32_t> colors;
    colors.reserve(static_cast<size_t>((rect.right - rect.left) * (rect.bottom - rect.top)));
    for (int y = rect.top; y < rect.bottom; ++y) {
        const uint8_t* row = data + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        for (int x = rect.left; x < rect.right; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            colors.insert((static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8) | b);
            if (luma(b, g, r) < kDarkLuma) {
                ++s.dark;
                grow_dark(s, x, y);
            }
            if (b != 255 || g != 255 || r != 255) {
                ++s.nonwhite;
                grow_nonwhite(s, x, y);
            }
        }
    }
    s.unique_colors = colors.size();
    return s;
}

const char* verdict_reason(const PixelStats& s) {
    const long long area = static_cast<long long>(kTextRight - kTextLeft) *
                           (kTextBottom - kTextTop);
    if (s.dark <= kMinDarkPixels) return "dark_pixels_too_few";
    if (!s.dark_bbox_valid) return "dark_bbox_missing";
    const int w = s.dark_right - s.dark_left;
    const int h = s.dark_bottom - s.dark_top;
    if (w < kMinBBoxWidth || h < kMinBBoxHeight) return "dark_bbox_too_small";
    if (static_cast<long long>(s.dark) * 10 >= area * 9)
        return "dark_fill_dominates_clear_likely_failed";
    if (s.unique_colors < 2) return "single_color_no_antialiasing_or_no_text";
    return nullptr;
}

void print_result(const char* path, const PixelStats& s) {
    const char* reason = verdict_reason(s);
    char bbox[64] = "none";
    if (s.nonwhite_bbox_valid) {
        _snprintf_s(bbox, sizeof(bbox), _TRUNCATE, "%d,%d,%d,%d", s.nonwhite_left,
                    s.nonwhite_top, s.nonwhite_right, s.nonwhite_bottom);
    }
    char dark_bbox[64] = "none";
    if (s.dark_bbox_valid) {
        _snprintf_s(dark_bbox, sizeof(dark_bbox), _TRUNCATE, "%d,%d,%d,%d", s.dark_left,
                    s.dark_top, s.dark_right, s.dark_bottom);
    }
    out("PATH=%s RESULT=%s dark_pixel_count=%llu nonwhite_pixel_count=%llu"
        " unique_color_count=%zu bbox=%s dark_bbox=%s dark_bbox_size=%dx%d reason=%s\n",
        path, reason ? "FAIL" : "PASS", s.dark, s.nonwhite, s.unique_colors, bbox,
        dark_bbox, s.dark_bbox_valid ? s.dark_right - s.dark_left : 0,
        s.dark_bbox_valid ? s.dark_bottom - s.dark_top : 0,
        reason ? reason : "ok");
}

int g_failures = 0;

int run_d3d11_d2d(bool warp, bool debug_layer) {
    const char* path = "d3d11_d2d";
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;  // required for D2D interop
    if (debug_layer) flags |= D3D11_CREATE_DEVICE_DEBUG;
    const D3D_DRIVER_TYPE driver = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    const char* driver_name = warp ? "warp" : "hardware";
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1,
    };
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_1_0_CORE;
    HRESULT hr = D3D11CreateDevice(nullptr, driver, nullptr, flags, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &got,
                                   &context);
    if (hr == E_INVALIDARG) {
        // Pre-11.1 runtime rejects the 11_1 entry; retry without it.
        hr = D3D11CreateDevice(nullptr, driver, nullptr, flags, levels + 1,
                               ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &device, &got,
                               &context);
        out("PATH=%s note=retried_without_11_1\n", path);
    }
    out("PATH=%s stage=create_device driver=%s flags=0x%x hr=0x%08lx feature_level=%s\n",
        path, driver_name, flags, static_cast<unsigned long>(hr), fl_name(got));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL dark_pixel_count=0 nonwhite_pixel_count=0"
            " unique_color_count=0 bbox=none dark_bbox=none dark_bbox_size=0x0"
            " reason=create_device_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Debug> debug;
    ComPtr<ID3D11InfoQueue> queue;
    const HRESULT debug_hr = device.As(&debug);
    const HRESULT queue_hr = device.As(&queue);
    out("d3d11_runtime debug_layer_requested=%d debug_layer=%s info_queue=%s"
        " debug_hr=0x%08lx info_queue_hr=0x%08lx\n",
        debug_layer ? 1 : 0, SUCCEEDED(debug_hr) ? "present" : "absent",
        SUCCEEDED(queue_hr) ? "present" : "absent",
        static_cast<unsigned long>(debug_hr), static_cast<unsigned long>(queue_hr));

    ComPtr<IDXGIDevice> dxgi_device;
    hr = device.As(&dxgi_device);
    if (SUCCEEDED(hr)) {
        ComPtr<IDXGIAdapter> adapter;
        hr = dxgi_device->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) {
            DXGI_ADAPTER_DESC desc{};
            hr = adapter->GetDesc(&desc);
            if (SUCCEEDED(hr)) {
                out("d3d11_device_adapter name=\"%s\" vendor=0x%04x device=0x%04x"
                    " subsystem=0x%08x dedicated_vram_mb=%llu\n",
                    utf8(desc.Description).c_str(), desc.VendorId, desc.DeviceId,
                    desc.SubSysId,
                    static_cast<unsigned long long>(desc.DedicatedVideoMemory /
                                                    (1024ull * 1024ull)));
            } else {
                out("d3d11_device_adapter status=desc_failed hr=0x%08lx\n",
                    static_cast<unsigned long>(hr));
            }
        } else {
            out("d3d11_device_adapter status=get_adapter_failed hr=0x%08lx\n",
                static_cast<unsigned long>(hr));
        }
    } else {
        out("d3d11_device_adapter status=dxgi_device_failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.CPUAccessFlags = 0;
    ComPtr<ID3D11Texture2D> target;
    hr = device->CreateTexture2D(&desc, nullptr, &target);
    out("PATH=%s stage=create_texture size=%dx%d format=BGRA8 usage=DEFAULT"
        " bind=RENDER_TARGET cpu_access=0 hr=0x%08lx\n", path, kWidth, kHeight,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL dark_pixel_count=0 nonwhite_pixel_count=0"
            " unique_color_count=0 bbox=none dark_bbox=none dark_bbox_size=0x0"
            " reason=create_texture_failed\n", path);
        return 2;
    }

    ComPtr<IDXGISurface> surface;
    hr = target.As(&surface);
    out("PATH=%s stage=query_dxgi_surface hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=dxgi_surface_failed\n", path);
        return 2;
    }

    ComPtr<ID2D1Factory> d2d_factory;
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory.GetAddressOf());
    out("PATH=%s stage=d2d_create_factory hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=d2d_factory_failed\n", path);
        return 2;
    }

    const D2D1_RENDER_TARGET_TYPE rt_type =
        warp ? D2D1_RENDER_TARGET_TYPE_DEFAULT : D2D1_RENDER_TARGET_TYPE_HARDWARE;
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        rt_type, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    hr = d2d_factory->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &rt);
    out("PATH=%s stage=d2d_surface_rt target_type=%s dpi=96 alpha_ignore hr=0x%08lx\n",
        path, warp ? "default" : "hardware", static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=d2d_surface_rt_failed\n", path);
        return 2;
    }
    rt->SetDpi(96.0f, 96.0f);  // 1 DIP == 1 physical surface pixel

    IDWriteFactory* raw_dw = nullptr;
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(&raw_dw));
    out("PATH=%s stage=dwrite_create_factory hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    ComPtr<IDWriteFactory> dwrite;
    dwrite.Attach(raw_dw);
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=dwrite_factory_failed\n", path);
        return 2;
    }

    ComPtr<IDWriteTextFormat> format;
    hr = dwrite->CreateTextFormat(kFontFamily, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                  kFontSize, L"en-US", &format);
    out("PATH=%s stage=dwrite_text_format family=\"Segoe UI\" size_px=48 hr=0x%08lx\n",
        path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=text_format_failed\n", path);
        return 2;
    }
    hr = format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (FAILED(hr)) {
        out("PATH=%s stage=dwrite_no_wrap hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }

    ComPtr<IDWriteTextLayout> layout;
    hr = dwrite->CreateTextLayout(kText, kTextLen, format.Get(),
                                  static_cast<float>(kTextRight - kTextLeft),
                                  static_cast<float>(kTextBottom - kTextTop), &layout);
    out("PATH=%s stage=dwrite_create_layout hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=text_layout_failed\n", path);
        return 2;
    }
    DWRITE_TEXT_METRICS metrics{};
    hr = layout->GetMetrics(&metrics);
    out("PATH=%s stage=dwrite_layout_metrics width=%.2f height=%.2f lines=%u"
        " hr=0x%08lx glyph_runs_traced=no\n", path, metrics.width, metrics.height,
        metrics.lineCount, static_cast<unsigned long>(hr));

    ComPtr<ID2D1SolidColorBrush> brush;
    hr = rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &brush);
    out("PATH=%s stage=d2d_solid_brush hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=solid_brush_failed\n", path);
        return 2;
    }

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));  // opaque white background
    rt->DrawTextLayout(D2D1::Point2F(static_cast<float>(kTextLeft),
                                     static_cast<float>(kTextTop)),
                       layout.Get(), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    hr = rt->EndDraw();
    out("PATH=%s stage=end_draw clear=white text=black hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=end_draw_failed\n", path);
        return 2;
    }

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
    out("PATH=%s stage=create_staging usage=STAGING cpu_access=READ"
        " format=BGRA8 hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=create_staging_failed\n", path);
        return 2;
    }
    context->CopyResource(staging.Get(), target.Get());
    context->Flush();
    out("PATH=%s stage=copy_resource hr=0x%08lx (CopyResource returns void;"
        " errors surface on Map)\n", path, static_cast<unsigned long>(S_OK));

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    out("PATH=%s stage=map_read row_pitch=%u hr=0x%08lx (Map READ blocks until the"
        " copy/GPU work completes; this is the synchronization point)\n",
        path, mapped.RowPitch, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const PixelStats stats = analyze(static_cast<const uint8_t*>(mapped.pData),
                                     static_cast<int>(mapped.RowPitch), kWidth,
                                     kHeight, text_rect());
    context->Unmap(staging.Get(), 0);
    print_result(path, stats);
    if (!verdict_reason(stats)) return 0;
    ++g_failures;
    return 2;
}

int run_gdi() {
    const char* path = "gdi";
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kWidth;
    bmi.bmiHeader.biHeight = -kHeight;  // top-down, matches the D3D11 path
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    SetLastError(0);
    HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    const DWORD dib_error = GetLastError();
    out("PATH=%s stage=create_dibsection size=%dx%d bpp=32 top_down=yes"
        " win32=%lu hbitmap=%p bits=%p\n", path, kWidth, kHeight, dib_error,
        reinterpret_cast<void*>(dib), bits);
    if (!dib || !bits) {
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=create_dibsection_failed win32=%lu\n", path,
            dib_error);
        return 2;
    }

    HDC dc = CreateCompatibleDC(nullptr);
    const DWORD dc_error = GetLastError();
    out("PATH=%s stage=create_compatible_dc win32=%lu hdc=%p\n", path, dc_error,
        reinterpret_cast<void*>(dc));
    if (!dc) {
        DeleteObject(dib);
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=create_dc_failed win32=%lu\n", path, dc_error);
        return 2;
    }
    HGDIOBJ old_bitmap = SelectObject(dc, dib);
    if (!old_bitmap || old_bitmap == HGDI_ERROR) {
        DeleteDC(dc);
        DeleteObject(dib);
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=select_dib_failed win32=%lu\n", path,
            GetLastError());
        return 2;
    }

    HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));
    RECT full{0, 0, kWidth, kHeight};
    SetLastError(0);
    const int filled = FillRect(dc, &full, white);
    const DWORD fill_error = GetLastError();
    out("PATH=%s stage=fill_rect color=white win32=%lu result=%d\n", path, fill_error,
        filled);

    HFONT font = CreateFontW(-static_cast<int>(kFontSize), 0, 0, 0, FW_NORMAL, FALSE,
                             FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                             DEFAULT_PITCH | FF_DONTCARE, kFontFamily);
    const DWORD font_error = GetLastError();
    out("PATH=%s stage=create_font family=\"Segoe UI\" height_px=%d win32=%lu hfont=%p\n",
        path, static_cast<int>(kFontSize), font_error, reinterpret_cast<void*>(font));
    HGDIOBJ old_font = nullptr;
    if (font) {
        old_font = SelectObject(dc, font);
        if (!old_font || old_font == HGDI_ERROR) {
            out("PATH=%s stage=select_font win32=%lu result=FAIL\n", path,
                GetLastError());
            old_font = nullptr;
        }
    }

    wchar_t face[128]{};
    const int face_len = (old_font && old_font != HGDI_ERROR)
                             ? GetTextFaceW(dc, ARRAYSIZE(face), face)
                             : 0;
    out("PATH=%s stage=get_text_face actual_face=\"%s\" face_len=%d win32=%lu"
        " requested_face=%s\n", path, utf8(face).c_str(), face_len, GetLastError(),
        "Segoe UI");

    const int bk = SetBkMode(dc, TRANSPARENT);
    const COLORREF previous = SetTextColor(dc, RGB(0, 0, 0));
    SetLastError(0);
    const BOOL drew = TextOutW(dc, kTextLeft, kTextTop, kText, static_cast<int>(kTextLen));
    const DWORD text_error = drew ? 0 : GetLastError();
    out("PATH=%s stage=text_out text=\"TEST 123\" origin=%d,%d color=black"
        " bk_mode=transparent bk_result=%d prev_color=0x%08lx result=%d win32=%lu\n",
        path, kTextLeft, kTextTop, bk, static_cast<unsigned long>(previous), drew,
        text_error);

    SetLastError(0);
    const BOOL flushed = GdiFlush();
    const DWORD flush_error = GetLastError();
    out("PATH=%s stage=gdi_flush result=%d win32=%lu\n", path, flushed, flush_error);

    // Detach everything before touching the section bits so the CPU view is
    // final and no GDI handle is left selected.
    if (old_font && old_font != HGDI_ERROR) SelectObject(dc, old_font);
    if (font) DeleteObject(font);
    SelectObject(dc, old_bitmap);
    if (white) DeleteObject(white);
    DeleteDC(dc);

    if (!drew || !flushed) {
        DeleteObject(dib);
        ++g_failures;
        out("PATH=%s RESULT=FAIL reason=text_out_or_flush_failed win32=%lu\n", path,
            drew ? flush_error : text_error);
        return 2;
    }

    const PixelStats stats =
        analyze(static_cast<const uint8_t*>(bits), kWidth * 4, kWidth, kHeight,
                text_rect());
    DeleteObject(dib);
    print_result(path, stats);
    if (!verdict_reason(stats)) return 0;
    ++g_failures;
    return 2;
}

// Synthetic pixels only: no device, no font, no GDI. Proves the analyzer and
// the PASS/FAIL gate behave as documented before any hardware run.
int run_self_test() {
    const int pitch = kWidth * 4;
    std::vector<uint8_t> buffer(static_cast<size_t>(pitch) * kHeight);
    auto fill = [&](uint8_t b, uint8_t g, uint8_t r) {
        for (int y = 0; y < kHeight; ++y)
            for (int x = 0; x < kWidth; ++x) {
                uint8_t* p = buffer.data() + static_cast<size_t>(y) * pitch + x * 4;
                p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
            }
    };
    auto put = [&](int x, int y, uint8_t b, uint8_t g, uint8_t r) {
        uint8_t* p = buffer.data() + static_cast<size_t>(y) * pitch + x * 4;
        p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
    };
    int failures = 0;
    int cases = 0;
    auto expect = [&](const char* name, bool ok) {
        ++cases;
        out("SELF_TEST_CASE name=%s result=%s\n", name, ok ? "PASS" : "FAIL");
        if (!ok) ++failures;
    };

    fill(255, 255, 255);
    for (int y = 30; y < 60; ++y)
        for (int x = 20; x < 120; ++x) put(x, y, 0, 0, 0);
    PixelStats s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("white_with_black_block", verdict_reason(s) == nullptr && s.dark == 3000 &&
                                         s.nonwhite == 3000 && s.unique_colors == 2 &&
                                         s.dark_left == 20 && s.dark_top == 30 &&
                                         s.dark_right == 120 && s.dark_bottom == 60);

    fill(255, 255, 255);
    s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("blank_white_must_fail",
           verdict_reason(s) != nullptr && s.dark == 0 && !s.dark_bbox_valid);

    fill(0, 0, 0);
    s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("all_black_must_fail", verdict_reason(s) != nullptr && s.dark > 50000);

    // Many shades prove unique_color_count tracks distinct RGB values, and a
    // small dark block inside a non-white field must still pass on dark bbox.
    for (int y = 0; y < kHeight; ++y)
        for (int x = 0; x < kWidth; ++x) {
            const uint8_t v = static_cast<uint8_t>(200 + ((x + y) % 40));
            put(x, y, v, v, v);
        }
    for (int y = 40; y < 52; ++y)
        for (int x = 60; x < 120; ++x) put(x, y, 0, 0, 0);
    s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("shaded_field_dark_block",
           verdict_reason(s) == nullptr && s.dark == 720 && s.unique_colors >= 40 &&
               s.dark_left == 60 && s.dark_top == 40 && s.dark_right == 120 &&
               s.dark_bottom == 52);

    // Threshold boundary: luma 127 is dark, luma 128 is not.
    fill(255, 255, 255);
    for (int y = 20; y < 40; ++y)
        for (int x = 20; x < 100; ++x) put(x, y, 128, 128, 128);
    s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("luma_128_not_dark", s.dark == 0 && s.nonwhite == 1600);
    for (int y = 20; y < 40; ++y)
        for (int x = 20; x < 100; ++x) put(x, y, 127, 127, 127);
    s = analyze(buffer.data(), pitch, kWidth, kHeight, text_rect());
    expect("luma_127_is_dark", s.dark == 1600);

    out("SELF_TEST=%s cases=%d failures=%d\n", failures ? "FAIL" : "PASS", cases,
        failures);
    return failures ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v2 diagnostic modes. Additive: the full-mode paths above and their verdicts
// are unchanged.
//
// Motivation from the device run: on the target GPU the whole d3d11_d2d chain
// returned hr=0 (device, texture, D2D surface RT, DWrite layout, brush,
// EndDraw, CopyResource, Map all succeeded) but the readback held a single
// colour with zero ink, while GDI on the same machine passed and the same exe
// passed through WARP. That rules out setup failures and points at the draw
// itself. These modes split "the draw" into separately measurable items:
//
//   --mode d2d-primitives   solid geometry fill, 1px geometry stroke and glyphs
//                           in ONE target and ONE readback, so "every D2D draw
//                           is lost" can be told apart from "only glyphs are
//                           lost".
//   --mode dwrite-offscreen one glyph draw per text antialias mode, each into
//                           its own texture and readback (nothing is
//                           overwritten before it is measured).
//   --mode bitmap-brush     a 1x1 known-colour bitmap brush and a 16x16
//                           DrawBitmap, to separate texture sampling from
//                           geometry.
//   --mode a8-contract      the A8_UNORM value contract through Clear, a pixel
//                           shader with and without blending, and a typed UAV
//                           store followed by an SRV sample. Text masks are A8,
//                           so a wrong channel or a truncated fraction looks
//                           exactly like "no glyphs".
//   --mode drawline         one long 2px line, antialiased and aliased, each on
//                           its own target: a solid fill measured correct while
//                           a 1px stroke measured white points at the coverage
//                           rasterizer rather than at the D2D surface path.
//
// Items are judged by presence of the expected pixels, not by the full-mode
// text rule: a solid fill is expected to be 100% dark and single-coloured, so
// "dark must not dominate" and "unique_color_count >= 2" cannot apply.

struct Rgba {
    int b = 0, g = 0, r = 0, a = 0;
};

struct Gpu {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IDWriteTextFormat> format;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_1_0_CORE;
};

struct Target {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<IDXGISurface> surface;
    ComPtr<ID2D1RenderTarget> rt;
};

// A 1px stroke over a 64x64 outline, or a 64x64 fill, is far smaller than the
// text rect, so item bboxes use their own lower bound.
constexpr int kItemMinBBoxWidth = 8;
constexpr int kItemMinBBoxHeight = 4;

void gpu_adapter(const char* path, ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    HRESULT hr = device->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()));
    if (FAILED(hr)) {
        out("MODE=%s adapter status=dxgi_device_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return;
    }
    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi->GetAdapter(&adapter);
    if (FAILED(hr)) {
        out("MODE=%s adapter status=get_adapter_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return;
    }
    DXGI_ADAPTER_DESC desc{};
    hr = adapter->GetDesc(&desc);
    if (FAILED(hr)) {
        out("MODE=%s adapter status=desc_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return;
    }
    out("MODE=%s adapter name=\"%s\" vendor=0x%04x device=0x%04x subsystem=0x%08x"
        " dedicated_vram_mb=%llu\n",
        path, utf8(desc.Description).c_str(), desc.VendorId, desc.DeviceId, desc.SubSysId,
        static_cast<unsigned long long>(desc.DedicatedVideoMemory / (1024ull * 1024ull)));
}

bool gpu_create(const char* path, bool warp, bool debug_layer, Gpu& g) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (debug_layer) flags |= D3D11_CREATE_DEVICE_DEBUG;
    const D3D_DRIVER_TYPE driver = warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,
        D3D_FEATURE_LEVEL_9_1,
    };
    HRESULT hr = D3D11CreateDevice(nullptr, driver, nullptr, flags, levels,
                                   ARRAYSIZE(levels), D3D11_SDK_VERSION, &g.device, &g.fl,
                                   &g.context);
    if (hr == E_INVALIDARG) {
        hr = D3D11CreateDevice(nullptr, driver, nullptr, flags, levels + 1,
                               ARRAYSIZE(levels) - 1, D3D11_SDK_VERSION, &g.device, &g.fl,
                               &g.context);
    }
    out("MODE=%s stage=create_device driver=%s feature_level=%s hr=0x%08lx\n", path,
        warp ? "warp" : "hardware", fl_name(g.fl), static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;

    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g.d2d.GetAddressOf());
    out("MODE=%s stage=d2d_create_factory hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;

    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(g.dwrite.GetAddressOf()));
    out("MODE=%s stage=dwrite_create_factory hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;

    hr = g.dwrite->CreateTextFormat(kFontFamily, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                    kFontSize, L"en-US", &g.format);
    out("MODE=%s stage=dwrite_text_format family=\"Segoe UI\" size_px=48"
        " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

bool target_create(const char* path, const Gpu& g, bool warp, Target& t) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = g.device->CreateTexture2D(&desc, nullptr, &t.tex);
    out("MODE=%s stage=create_texture size=%dx%d format=BGRA8 bind=RENDER_TARGET"
        " hr=0x%08lx\n", path, kWidth, kHeight, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;

    hr = t.tex.As(&t.surface);
    if (FAILED(hr)) {
        out("MODE=%s stage=query_dxgi_surface hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return false;
    }
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        warp ? D2D1_RENDER_TARGET_TYPE_DEFAULT : D2D1_RENDER_TARGET_TYPE_HARDWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f,
        96.0f);
    hr = g.d2d->CreateDxgiSurfaceRenderTarget(t.surface.Get(), &props, &t.rt);
    out("MODE=%s stage=d2d_surface_rt target_type=%s hr=0x%08lx\n", path,
        warp ? "default" : "hardware", static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    t.rt->SetDpi(96.0f, 96.0f);

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = g.device->CreateTexture2D(&staging_desc, nullptr, &t.staging);
    if (FAILED(hr)) {
        out("MODE=%s stage=create_staging hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return false;
    }
    const D2D1_SIZE_U px = t.rt->GetPixelSize();
    FLOAT dpi_x = 0.0f;
    FLOAT dpi_y = 0.0f;
    t.rt->GetDpi(&dpi_x, &dpi_y);
    out("MODE=%s stage=target_ready d2d_pixel_size=%ux%u d2d_dpi=%.1fx%.1f\n", path,
        px.width, px.height, dpi_x, dpi_y);
    return true;
}

bool target_map(const char* path, Gpu& g, Target& t, D3D11_MAPPED_SUBRESOURCE& mapped) {
    g.context->CopyResource(t.staging.Get(), t.tex.Get());
    g.context->Flush();
    const HRESULT hr = g.context->Map(t.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    out("MODE=%s stage=map_read row_pitch=%u hr=0x%08lx\n", path, mapped.RowPitch,
        static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

// Writes the mapped target as a binary PPM so the actual pixels (including
// partial coverage) can be inspected off-device.
void dump_ppm(const char* name, const uint8_t* base, int pitch, int width, int height) {
    char file[512];
    _snprintf_s(file, sizeof(file), _TRUNCATE, "C:\\Users\\USER\\d2d_%s.ppm", name);
    FILE* fp = fopen(file, "wb");
    if (!fp) {
        out("MODE=d2d-batch stage=ppm_open_failed case=%s\n", name);
        return;
    }
    fprintf(fp, "P6\n%d %d\n255\n", width, height);
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        for (int x = 0; x < width; ++x) {
            const uint8_t b = row[x * 4 + 0];
            const uint8_t g8 = row[x * 4 + 1];
            const uint8_t r = row[x * 4 + 2];
            fputc(r, fp);
            fputc(g8, fp);
            fputc(b, fp);
        }
    }
    fclose(fp);
    // Raw copy with the row pitch stripped, so the alpha channel can be checked
    // as well: a primitive composited with alpha 0 leaves RGB untouched but
    // drives destination alpha down, which distinguishes "not drawn" from
    // "drawn with zero coverage".
    char raw[512];
    _snprintf_s(raw, sizeof(raw), _TRUNCATE, "C:\\Users\\USER\\d2d_%s_raw.bin", name);
    FILE* rf = fopen(raw, "wb");
    if (rf) {
        for (int y = 0; y < height; ++y) {
            fwrite(base + static_cast<size_t>(y) * static_cast<size_t>(pitch), 1,
                   static_cast<size_t>(width) * 4, rf);
        }
        fclose(rf);
    }
    out("MODE=d2d-batch stage=ppm_written case=%s file=%s\n", name, file);
}

RECT clipped(RECT r, int width, int height) {
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > width) r.right = width;
    if (r.bottom > height) r.bottom = height;
    return r;
}

Rgba pixel_at(const uint8_t* data, int pitch, int x, int y) {
    const uint8_t* p = data + static_cast<size_t>(y) * static_cast<size_t>(pitch) + x * 4;
    Rgba c;
    c.b = p[0];
    c.g = p[1];
    c.r = p[2];
    c.a = p[3];
    return c;
}

unsigned long long count_color_match(const uint8_t* data, int pitch, RECT rect, Rgba want,
                                     int tolerance) {
    rect = clipped(rect, kWidth, kHeight);
    unsigned long long n = 0;
    for (int y = rect.top; y < rect.bottom; ++y) {
        const uint8_t* row = data + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        for (int x = rect.left; x < rect.right; ++x) {
            const int db = static_cast<int>(row[x * 4 + 0]) - want.b;
            const int dg = static_cast<int>(row[x * 4 + 1]) - want.g;
            const int dr = static_cast<int>(row[x * 4 + 2]) - want.r;
            if (db >= -tolerance && db <= tolerance && dg >= -tolerance &&
                dg <= tolerance && dr >= -tolerance && dr <= tolerance)
                ++n;
        }
    }
    return n;
}

const char* ink_reason(const PixelStats& s) {
    if (s.dark <= kMinDarkPixels) return "dark_pixels_too_few";
    if (!s.dark_bbox_valid) return "dark_bbox_missing";
    const int w = s.dark_right - s.dark_left;
    const int h = s.dark_bottom - s.dark_top;
    if (w < kItemMinBBoxWidth || h < kItemMinBBoxHeight) return "dark_bbox_too_small";
    return nullptr;
}

// Glyph ink is antialiased or at least a mask, never one flat colour over the
// whole region.  A solid fill reports dark == region area with a single unique
// colour, which is a lost coverage term, not text; judge it as such or a blanket
// of one colour passes as "glyph ink".  Fills are legitimately flat, so this is
// a separate judge from ink_reason().
const char* glyph_reason(const PixelStats& s) {
    const char* base = ink_reason(s);
    if (base) return base;
    if (s.unique_colors <= 1) return "single_color_no_glyph_structure";
    const long long area = static_cast<long long>(s.dark_right - s.dark_left) *
                           (s.dark_bottom - s.dark_top);
    if (area > 0 && static_cast<long long>(s.dark) * 100 >= area * 99)
        return "flat_fill_whole_bbox";
    return nullptr;
}

const char* color_reason(unsigned long long matched, long long area) {
    if (area <= 0) return "empty_region";
    if (matched * 10 < static_cast<unsigned long long>(area) * 9)
        return "expected_color_not_dominant";
    return nullptr;
}

const char* line_reason(const PixelStats& s) {
    if (s.dark <= kMinDarkPixels) return "dark_pixels_too_few";
    if (!s.dark_bbox_valid) return "dark_bbox_missing";
    const int w = s.dark_right - s.dark_left;
    const int h = s.dark_bottom - s.dark_top;
    // A 2px stroke is legitimately flat, so only width and a lower bound of
    // one row are required here; the text rule's 40x8 would reject it.
    if (w < 100) return "dark_bbox_too_narrow";
    if (h < 1) return "dark_bbox_too_flat";
    return nullptr;
}

// A half-pixel line can only produce ink through the coverage path, and a
// 50%-covered black-on-white pixel is mid-grey (luma about 127), which the
// luma < 128 rule classifies unpredictably. So a sub-pixel line is judged on
// non-white pixels: any coverage at all, partial or full, proves the AA
// rasterizer produced something. Absence of non-white pixels is the finding.
const char* coverage_reason(const PixelStats& s) {
    if (s.nonwhite <= kMinDarkPixels) return "no_ink_at_all";
    if (!s.nonwhite_bbox_valid) return "nonwhite_bbox_missing";
    const int w = s.nonwhite_right - s.nonwhite_left;
    if (w < 100) return "nonwhite_bbox_too_narrow";
    return nullptr;
}

const char* print_ink_item_with(const char* mode, const char* item, const char* extra,
                                const PixelStats& s, const char* reason) {
    char bbox[64] = "none";
    if (s.nonwhite_bbox_valid) {
        _snprintf_s(bbox, sizeof(bbox), _TRUNCATE, "%d,%d,%d,%d", s.nonwhite_left,
                    s.nonwhite_top, s.nonwhite_right, s.nonwhite_bottom);
    }
    out("MODE=%s ITEM=%s%s RESULT=%s dark_pixel_count=%llu nonwhite_pixel_count=%llu"
        " unique_color_count=%zu bbox=%s dark_bbox_size=%dx%d reason=%s\n",
        mode, item, extra, reason ? "FAIL" : "PASS", s.dark, s.nonwhite, s.unique_colors,
        bbox, s.dark_bbox_valid ? s.dark_right - s.dark_left : 0,
        s.dark_bbox_valid ? s.dark_bottom - s.dark_top : 0, reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

const char* print_ink_item(const char* mode, const char* item, const char* extra,
                           const PixelStats& s) {
    return print_ink_item_with(mode, item, extra, s, ink_reason(s));
}

// Text and glyph draws must show structure, not a flat blanket of one colour.
const char* print_glyph_item(const char* mode, const char* item, const char* extra,
                             const PixelStats& s) {
    return print_ink_item_with(mode, item, extra, s, glyph_reason(s));
}

const char* print_line_item(const char* mode, const char* item, const char* extra,
                            const PixelStats& s) {
    return print_ink_item_with(mode, item, extra, s, line_reason(s));
}

const char* print_color_item(const char* mode, const char* item, Rgba want, Rgba got,
                             unsigned long long matched, long long area,
                             const PixelStats& s) {
    const char* reason = color_reason(matched, area);
    out("MODE=%s ITEM=%s expected_bgra=%d,%d,%d,%d sampled_bgra=%d,%d,%d,%d"
        " matched=%llu region_area=%lld RESULT=%s dark_pixel_count=%llu"
        " nonwhite_pixel_count=%llu unique_color_count=%zu reason=%s\n",
        mode, item, want.b, want.g, want.r, want.a, got.b, got.g, got.r, got.a, matched,
        area, reason ? "FAIL" : "PASS", s.dark, s.nonwhite, s.unique_colors,
        reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

// Item 1: one target, one readback, three independently judged items.
int run_d2d_primitives(bool warp, bool debug_layer) {
    const char* path = "d2d-primitives";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    Target t;
    if (!target_create(path, g, warp, t)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }

    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(),
                                            512.0f - 160.0f, 112.0f, &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s stage=dwrite_create_layout hr=0x%08lx RESULT=FAIL"
            " reason=text_layout_failed\n", path, static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID2D1SolidColorBrush> black;
    hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL"
            " reason=solid_brush_failed\n", path, static_cast<unsigned long>(hr));
        return 2;
    }

    t.rt->BeginDraw();
    t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
    t.rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black.Get());
    // Integer-aligned 1px stroke: path at half pixels covers exactly 1px.
    t.rt->DrawRectangle(D2D1::RectF(80.5f, 8.5f, 143.5f, 71.5f), black.Get(), 1.0f);
    t.rt->DrawTextLayout(D2D1::Point2F(160.0f, 8.0f), layout.Get(), black.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_NONE);
    hr = t.rt->EndDraw();
    out("MODE=%s stage=end_draw items=fill(8,8,64x64) stroke(80.5,8.5,63x63,1px)"
        " text(160,8) hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=end_draw_failed\n", path);
        return 2;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);
    const PixelStats fill = analyze(base, pitch, kWidth, kHeight, RECT{4, 4, 76, 76});
    const PixelStats stroke = analyze(base, pitch, kWidth, kHeight, RECT{76, 4, 148, 76});
    const PixelStats text = analyze(base, pitch, kWidth, kHeight, RECT{152, 4, 508, 124});
    g.context->Unmap(t.staging.Get(), 0);

    print_ink_item(path, "rect_fill", " region=4,4,76,76", fill);
    print_ink_item(path, "rect_stroke", " region=76,4,148,76", stroke);
    print_glyph_item(path, "text", " region=152,4,508,124", text);
    const bool geometry_ink = fill.dark > kMinDarkPixels || stroke.dark > kMinDarkPixels;
    const bool glyph_ink = text.dark > kMinDarkPixels && glyph_reason(text) == nullptr;
    const int failed = (ink_reason(fill) ? 1 : 0) + (ink_reason(stroke) ? 1 : 0) +
                       (glyph_reason(text) ? 1 : 0);
    out("MODE=%s SUMMARY items=3 failed=%d geometry_ink=%s glyph_ink=%s"
        " all_draws_lost=%s\n", path, failed, geometry_ink ? "yes" : "no",
        glyph_ink ? "yes" : "no", (!geometry_ink && !glyph_ink) ? "yes" : "no");
    return failed ? 2 : 0;
}

// Item 3: how many primitives survive inside one D2D batch.
// Geometry, brush and target are identical in every case; the only variable is
// how many primitives share one BeginDraw/EndDraw pair and in what order, so a
// dropped later primitive shows as missing ink in its own region while the
// earlier region stays full.
// Draw tracing for D2D: every interface the context answers QI for (base and
// ID3D11DeviceContext1..4) gets its vtable copied with the Draw / DrawIndexed
// slots replaced by trampolines that log and forward. This shows exactly how
// many draws a D2D batch issues and with what counts, without touching D2D.
constexpr int kVtblCopySlots = 128;
constexpr int kMaxTracedIfaces = 6;
constexpr int kSlotScanFirst = 7;
constexpr int kSlotScanLast = 40;

typedef void(STDMETHODCALLTYPE* DrawIndexedFn)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* DrawFn)(ID3D11DeviceContext*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* DrawInstancedFn)(ID3D11DeviceContext*, UINT, UINT, UINT,
                                               UINT);
typedef void(STDMETHODCALLTYPE* DrawIndexedInstancedFn)(ID3D11DeviceContext*, UINT, UINT, UINT,
                                                         INT, UINT);

enum DrawKind { kDrawIndexed = 0, kDraw = 1, kDrawInstanced = 2, kDrawIndexedInstanced = 3 };

struct TraceStore {
    void** vt = nullptr;
    DrawIndexedFn oi = nullptr;
    DrawFn od = nullptr;
    DrawInstancedFn oi_inst = nullptr;
    DrawIndexedInstancedFn oi_indexed_inst = nullptr;
};

static unsigned g_trace_seq = 0;
static TraceStore g_traced[kMaxTracedIfaces];
static volatile unsigned g_canary_hits = 0;

constexpr int kCloneSlots = 200;

static void canary_slot() { ++g_canary_hits; }

static int trace_slot(void* self) {
    void** vt = *reinterpret_cast<void***>(self);
    for (int i = 0; i < kMaxTracedIfaces; ++i) {
        if (g_traced[i].vt == vt) return i;
    }
    return -1;
}

static void emit_draw(const char* kind, unsigned count, unsigned start, int base, int slot) {
    ++g_trace_seq;
    out("TRACE draw seq=%u kind=%s count=%u start=%u base=%d iface=%d\n",
        g_trace_seq, kind, count, start, base, slot);
}

static void STDMETHODCALLTYPE trace_draw_indexed(ID3D11DeviceContext* self, UINT count,
                                                 UINT start, INT base) {
    const int slot = trace_slot(self);
    emit_draw("DrawIndexed", count, start, base, slot);
    if (slot >= 0 && g_traced[slot].oi) g_traced[slot].oi(self, count, start, base);
}

static void STDMETHODCALLTYPE trace_draw(ID3D11DeviceContext* self, UINT count, UINT start) {
    const int slot = trace_slot(self);
    emit_draw("Draw", count, start, 0, slot);
    if (slot >= 0 && g_traced[slot].od) g_traced[slot].od(self, count, start);
}

static void STDMETHODCALLTYPE trace_draw_instanced(ID3D11DeviceContext* self, UINT count,
                                                   UINT inst, UINT start, UINT base) {
    const int slot = trace_slot(self);
    emit_draw("DrawInstanced", inst, start, base, slot);
    if (slot >= 0 && g_traced[slot].oi_inst) {
        g_traced[slot].oi_inst(self, count, inst, start, base);
    }
}

static void STDMETHODCALLTYPE trace_draw_indexed_instanced(ID3D11DeviceContext* self,
                                                            UINT count, UINT inst, UINT start,
                                                            INT base, UINT inst_base) {
    const int slot = trace_slot(self);
    emit_draw("DrawIndexedInstanced", inst, start, base, slot);
    if (slot >= 0 && g_traced[slot].oi_indexed_inst) {
        g_traced[slot].oi_indexed_inst(self, count, inst, start, base, inst_base);
    }
}

// Copy the interface vtable so the original stays untouched for other users.
static void** clone_vtable(ID3D11DeviceContext* ctx) {
    void** orig = *reinterpret_cast<void***>(ctx);
    void** copy = new void*[kCloneSlots];
    for (int i = 0; i < kCloneSlots; ++i) copy[i] = orig[i];
    *reinterpret_cast<void***>(ctx) = copy;
    return copy;
}

// Put a no-op into one slot, call a known draw method, and see whether the call
// arrived. A slot that is not that draw method is never reached, so the scan
// cannot crash and cannot confuse one method with another.
static int discover_slot(void** copy, ID3D11DeviceContext* ctx, int kind) {
    for (int i = kSlotScanFirst; i <= kSlotScanLast; ++i) {
        void* saved = copy[i];
        copy[i] = reinterpret_cast<void*>(&canary_slot);
        g_canary_hits = 0;
        if (kind == kDrawIndexed) ctx->DrawIndexed(0, 0, 0);
        else if (kind == kDraw) ctx->Draw(0, 0);
        else if (kind == kDrawInstanced) ctx->DrawInstanced(0, 0, 0, 0);
        else ctx->DrawIndexedInstanced(0, 0, 0, 0, 0);
        copy[i] = saved;
        if (g_canary_hits) return i;
    }
    return -1;
}

static void install_draw_trace(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    void** copy = clone_vtable(ctx);
    int idx[4];
    for (int k = 0; k < 4; ++k) idx[k] = discover_slot(copy, ctx, k);
    out("TRACE slots draw_indexed=%d draw=%d draw_instanced=%d"
        " draw_indexed_instanced=%d\n",
        idx[0], idx[1], idx[2], idx[3]);

    TraceStore& st = g_traced[0];
    st.vt = copy;
    if (idx[kDrawIndexed] >= 0) {
        st.oi = reinterpret_cast<DrawIndexedFn>(copy[idx[kDrawIndexed]]);
        copy[idx[kDrawIndexed]] = reinterpret_cast<void*>(&trace_draw_indexed);
    }
    if (idx[kDraw] >= 0) {
        st.od = reinterpret_cast<DrawFn>(copy[idx[kDraw]]);
        copy[idx[kDraw]] = reinterpret_cast<void*>(&trace_draw);
    }
    if (idx[kDrawInstanced] >= 0) {
        st.oi_inst = reinterpret_cast<DrawInstancedFn>(copy[idx[kDrawInstanced]]);
        copy[idx[kDrawInstanced]] = reinterpret_cast<void*>(&trace_draw_instanced);
    }
    if (idx[kDrawIndexedInstanced] >= 0) {
        st.oi_indexed_inst =
            reinterpret_cast<DrawIndexedInstancedFn>(copy[idx[kDrawIndexedInstanced]]);
        copy[idx[kDrawIndexedInstanced]] =
            reinterpret_cast<void*>(&trace_draw_indexed_instanced);
    }
}

typedef HRESULT(STDMETHODCALLTYPE* CreateDeferredContextFn)(ID3D11Device*, UINT,
                                                             ID3D11DeviceContext**);
static CreateDeferredContextFn g_orig_create_deferred = nullptr;

static HRESULT STDMETHODCALLTYPE trace_create_deferred(ID3D11Device* self, UINT flags,
                                                       ID3D11DeviceContext** pp) {
    const HRESULT hr = g_orig_create_deferred(self, flags, pp);
    out("TRACE deferred hr=0x%08lx ctx=%p\n", static_cast<unsigned long>(hr),
        (SUCCEEDED(hr) && pp) ? static_cast<void*>(*pp) : nullptr);
    if (SUCCEEDED(hr) && pp && *pp) install_draw_trace(*pp);
    return hr;
}

// Hook CreateDeferredContext so a deferred context D2D creates gets the same
// draw trace. GetFeatureLevel takes no arguments and has no side effects, so it
// locates the device vtable shift; CreateDeferredContext then uses the same
// shift as Draw/DrawIndexed do on the context vtable.
static void install_device_trace(ID3D11Device* dev) {
    if (!dev) return;
    void*** obj = reinterpret_cast<void***>(dev);
    void** orig = *obj;
    void** copy = new void*[256];
    for (int i = 0; i < 256; ++i) copy[i] = orig[i];
    *obj = copy;

    int feature_slot = -1;
    for (int i = 20; i <= 45; ++i) {
        void* saved = copy[i];
        copy[i] = reinterpret_cast<void*>(&canary_slot);
        g_canary_hits = 0;
        dev->GetFeatureLevel();
        copy[i] = saved;
        if (g_canary_hits) { feature_slot = i; break; }
    }
    const int slot = (feature_slot >= 0) ? feature_slot - 36 + 26 : -1;
    out("TRACE device feature_slot=%d deferred_slot=%d\n", feature_slot, slot);

    if (slot >= 0) {
        void* saved = copy[slot];
        copy[slot] = reinterpret_cast<void*>(&canary_slot);
        g_canary_hits = 0;
        ID3D11DeviceContext* tmp = nullptr;
        dev->CreateDeferredContext(0, &tmp);
        const unsigned hits = g_canary_hits;
        copy[slot] = saved;
        if (tmp) tmp->Release();
        out("TRACE device create_deferred_hits=%u\n", hits);
        if (hits) {
            g_orig_create_deferred = reinterpret_cast<CreateDeferredContextFn>(saved);
            copy[slot] = reinterpret_cast<void*>(&trace_create_deferred);
        }
    }
}


// ---------------------------------------------------------------------------
// vb dump: record every Map() so the D2D batch buffer can be inspected
// ---------------------------------------------------------------------------
// The D2D fill batches show up as one Draw(6N) over a buffer no other case
// writes, so the only way to see what D2D actually put into it is to remember
// the pointer Map() returned and hex dump it afterwards. Slot 14 of the
// context vtable is Map for the canonical ID3D11DeviceContext order (the draw
// slots discovered at runtime match that order), and it is verified with the
// same canary trick before it is patched.
typedef HRESULT(STDMETHODCALLTYPE* MapFn)(ID3D11DeviceContext*, ID3D11Resource*, UINT,
                                          D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);

struct MapRecord {
    void* ptr;
    UINT row;
    UINT depth;
    D3D11_MAP type;
};

constexpr int kMapRecords = 64;
static MapRecord g_map_records[kMapRecords];
static volatile unsigned g_map_count = 0;
static MapFn g_map_orig = nullptr;
static void** g_map_copy = nullptr;

static HRESULT STDMETHODCALLTYPE trace_map(ID3D11DeviceContext* self, ID3D11Resource* res,
                                           UINT sub, D3D11_MAP type, UINT flags,
                                           D3D11_MAPPED_SUBRESOURCE* mapped) {
    const HRESULT hr = g_map_orig ? g_map_orig(self, res, sub, type, flags, mapped) : E_FAIL;
    if (SUCCEEDED(hr) && mapped && mapped->pData) {
        const unsigned n = ++g_map_count;
        MapRecord& r = g_map_records[n % kMapRecords];
        r.ptr = mapped->pData;
        r.row = mapped->RowPitch;
        r.depth = mapped->DepthPitch;
        r.type = type;
    }
    return hr;
}

// Returns true when slot 14 answered a Map call, and leaves the slot patched.
static bool install_map_trace(ID3D11DeviceContext* ctx) {
    if (!ctx || g_map_copy) return g_map_copy != nullptr;
    void** orig = *reinterpret_cast<void***>(ctx);
    void** copy = new void*[kCloneSlots];
    for (int i = 0; i < kCloneSlots; ++i) copy[i] = orig[i];

    // A small dynamic buffer keeps the canary probe harmless: if slot 14 is not
    // Map, the call lands in canary_slot() and nothing else happens.
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = 256;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Device> dev;
    ctx->GetDevice(dev.GetAddressOf()); // returns void; cannot be wrapped in FAILED()
    if (!dev) return false;
    ComPtr<ID3D11Buffer> buf;
    if (FAILED(dev->CreateBuffer(&desc, nullptr, buf.GetAddressOf()))) return false;

    void* saved = copy[14];
    copy[14] = reinterpret_cast<void*>(&canary_slot);
    *reinterpret_cast<void***>(ctx) = copy;
    g_canary_hits = 0;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    ctx->Map(buf.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (mapped.pData) ctx->Unmap(buf.Get(), 0);
    const unsigned hits = g_canary_hits;
    copy[14] = saved;
    out("MODE=vb-dump TRACE map_slot_hits=%u slot14=%s\n", hits,
        hits ? "Map" : "not Map");
    if (!hits) return false;

    g_map_orig = reinterpret_cast<MapFn>(orig[14]);
    copy[14] = reinterpret_cast<void*>(&trace_map);
    g_map_copy = copy;
    return true;
}

static void dump_map_records(const char* path) {
    const unsigned total = g_map_count;
    out("MODE=%s VBMAP maps=%u\n", path, total);
    const unsigned first = total > kMapRecords ? total - kMapRecords + 1 : 1;
    for (unsigned n = first; n <= total; ++n) {
        const MapRecord& r = g_map_records[n % kMapRecords];
        const bool bytes_ok = r.ptr && r.row >= 144 && r.row <= 262144;
        const bool want_bytes = bytes_ok && (n <= first + 2 || n + 2 >= total);
        out("MODE=%s VBMAP seq=%u type=%u row=%u depth=%u dump=%s\n", path, n,
            static_cast<unsigned>(r.type), r.row, r.depth, want_bytes ? "yes" : "no");
        if (!want_bytes) continue;
        const unsigned char* p = static_cast<const unsigned char*>(r.ptr);
        for (int line = 0; line < 12; ++line) {
            char hex[3 * 16 + 1] = {};
            for (int i = 0; i < 16; ++i) {
                static const char* digits = "0123456789abcdef";
                hex[i * 3 + 0] = digits[(p[line * 16 + i] >> 4) & 0xf];
                hex[i * 3 + 1] = digits[p[line * 16 + i] & 0xf];
                hex[i * 3 + 2] = ' ';
            }
            hex[3 * 16] = 0;
            out("MODE=%s VBDATA seq=%u off=%d %s\n", path, n, line * 16, hex);
        }
    }
}
static void dump_last_map(const char* path, const char* label) {
    if (!g_map_count) return;
    const MapRecord* found = nullptr;
    for (unsigned back = 0; back < 8 && back < g_map_count; ++back) {
        const MapRecord& r = g_map_records[(g_map_count - back) % kMapRecords];
        if (r.ptr && r.row >= 144 && r.row != 2048) { found = &r; break; }
    }
    if (!found) { out("MODE=%s VBCASE case=%s dump=none\n", path, label); return; }
    out("MODE=%s VBCASE case=%s type=%u row=%u\n", path, label,
        static_cast<unsigned>(found->type), found->row);
    const unsigned char* q = static_cast<const unsigned char*>(found->ptr);
    for (int line = 0; line < 24; ++line) {
        char hex[3 * 16 + 1] = {};
        for (int k = 0; k < 16; ++k) {
            static const char* digits = "0123456789abcdef";
            hex[k * 3 + 0] = digits[(q[line * 16 + k] >> 4) & 0xf];
            hex[k * 3 + 1] = digits[q[line * 16 + k] & 0xf];
            hex[k * 3 + 2] = (k == 15) ? 0 : (char)0x20;
        }
        out("MODE=%s VBCASE case=%s off=%d %s\n", path, label, line * 16, hex);
    }
}


int run_d2d_batch(bool warp, bool debug_layer) {
    const char* path = "d2d-batch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    if (getenv("DROIDVM_VB_DUMP")) install_map_trace(g.context.Get());

    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(),
                                            512.0f - 224.0f, 112.0f, &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s stage=dwrite_create_layout hr=0x%08lx RESULT=FAIL\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    const RECT reg_a{4, 4, 76, 76};
    const RECT reg_b{76, 4, 148, 76};
    const RECT reg_c{148, 4, 220, 76};
    const RECT reg_text{220, 4, 508, 124};

    int items = 0;
    int failed = 0;
    auto case_run = [&](const char* name, auto&& body,
                        std::initializer_list<std::pair<const char*, RECT>> regions) {
        const unsigned seq_before = g_trace_seq;
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=target_create_failed\n", path, name);
            return;
        }
        ComPtr<ID2D1SolidColorBrush> black;
        hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=solid_brush_failed hr=0x%08lx\n", path,
                name, static_cast<unsigned long>(hr));
            return;
        }
        body(t.rt.Get(), black.Get());
        out("MODE=%s CASE=%s draws=%u\n", path, name, g_trace_seq - seq_before);
        if (getenv("DROIDVM_VB_DUMP")) dump_last_map(path, name);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!target_map(path, g, t, mapped)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=map_read_failed\n", path, name);
            return;
        }
        const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
        const int pitch = static_cast<int>(mapped.RowPitch);
        dump_ppm(name, base, pitch, kWidth, kHeight);
        char extra[128];
        for (const auto& region : regions) {
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " case=%s region=%d,%d,%d,%d", name,
                        static_cast<int>(region.second.left),
                        static_cast<int>(region.second.top),
                        static_cast<int>(region.second.right),
                        static_cast<int>(region.second.bottom));
            const unsigned long long before = g_failures;
            print_ink_item(path, region.first, extra,
                           analyze(base, pitch, kWidth, kHeight, region.second));
            ++items;
            if (g_failures != before) ++failed;
        }
        g.context->Unmap(t.staging.Get(), 0);
    };

    // Patch the immediate context only after D2D created its render target:
    // D2D resolves its device during CreateDxgiSurfaceRenderTarget, and a cloned
    // vtable installed before that point makes the runtime bail out.
    // The cloned-vtable hooks are OFF by default: with them installed the D2D
    // cases draw nothing at all even on WARP, so any "D2D bypasses this
    // context" reading taken while they were on is an artifact of the hook.
    // DROIDVM_TRACE_DRAW=1 turns them back on for calibration work only.
    if (getenv("DROIDVM_TRACE_DRAW") != nullptr) {
        install_draw_trace(g.context.Get());
        install_device_trace(g.device.Get());
        const unsigned calib_before = g_trace_seq;
        g.context->Draw(0, 0);
        g.context->DrawIndexed(0, 0, 0);
        out("TRACE calib draw_slots_seen=%u expected=2\n",
            g_trace_seq - calib_before);
    }

    // Clear-colour control: identical geometry and brush, only the clear colour
    // differs, and these run before any other case.
    case_run(
        "probe_magenta_pair",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0.5f, 0.0f, 0.5f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=probe_magenta_pair stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    case_run(
        "probe_white_pair",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=probe_white_pair stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    case_run(
        "probe_magenta_again",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0.5f, 0.0f, 0.5f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=probe_magenta_again stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});


    // Case 1: two filled rects in one batch.
    case_run(
        "two_fills_one_batch",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_one_batch stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    // Order and axis variants of the two-rect batch: if the loss follows the
    // primitive order rather than the screen position, the reversed case loses
    // the left rect, and the stacked case shows whether the axis matters.
    case_run(
        "two_fills_reversed",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_reversed stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    const RECT reg_top{8, 8, 72, 72};
    const RECT reg_bottom{8, 80, 72, 144};
    case_run(
        "two_fills_stacked",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 80.0f, 72.0f, 144.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_stacked stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_top", reg_top}, {"fill_bottom", reg_bottom}});

    // Same batch with a magenta clear: a lost primitive leaves magenta behind,
    // a primitive that was drawn white would leave white, which the earlier
    // white clear could not tell apart.
    case_run(
        "two_fills_stacked_magenta",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0.5f, 0.0f, 0.5f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 80.0f, 72.0f, 144.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_stacked_magenta stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_top", reg_top}, {"fill_bottom", reg_bottom}});

    case_run(
        "three_fills_reversed",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(152.0f, 8.0f, 216.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=three_fills_reversed stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}, {"fill_c", reg_c}});

    // Case 2: three filled rects in one batch.
    case_run(
        "three_fills_one_batch",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(152.0f, 8.0f, 216.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=three_fills_one_batch stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}, {"fill_c", reg_c}});

    // Case 3: the same two rects, one per batch.
    case_run(
        "two_fills_two_batches",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            const HRESULT first = hr;
            rt->BeginDraw();
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_two_batches stage=end_draw first=0x%08lx"
                " second=0x%08lx\n", path, static_cast<unsigned long>(first),
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    // Case 4: rect then glyphs in one batch (the d2d-primitives shape).
    case_run(
        "fill_then_text_one_batch",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            hr = rt->EndDraw();
            out("MODE=%s CASE=fill_then_text_one_batch stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"text_after_fill", reg_text}});

    // Case 5: glyphs then rect in one batch (order swapped).
    case_run(
        "text_then_fill_one_batch",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=text_then_fill_one_batch stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"text_before_fill", reg_text}, {"fill_a", reg_a}});

    // Layering cases (2026-12-14): fill and glyphs in one batch fail while
    // glyphs alone pass, so the remaining text loss is either visibility of the
    // A8 glyph atlas upload after the fill draw, or per-vertex/layout state.
    // Flush or a batch boundary between the two draws separates those: if the
    // text recovers, the fill draw hides the atlas upload from the batch.
    case_run(
        "fill_then_text_flush",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->Flush();
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            hr = rt->EndDraw();
            out("MODE=%s CASE=fill_then_text_flush stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"text_after_fill", reg_text}});

    case_run(
        "fill_then_text_enddraw",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            const HRESULT first = hr;
            rt->BeginDraw();
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            hr = rt->EndDraw();
            out("MODE=%s CASE=fill_then_text_enddraw stage=end_draw first=0x%08lx"
                " second=0x%08lx\n", path, static_cast<unsigned long>(first),
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"text_after_fill", reg_text}});

    // Text alone, but preceded by a Flush in the same batch: separates "the
    // preceding fill hides the atlas upload" from "a Flush before the text draw
    // changes when the text batch is submitted".
    case_run(
        "text_alone_flush_before",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->Flush();
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            hr = rt->EndDraw();
            out("MODE=%s CASE=text_alone_flush_before stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"text_alone", reg_text}});

    // Negative control for the three cases above: same shape, no Flush and no
    // batch boundary. Must keep failing, otherwise the extra cases changed the
    // behaviour under test rather than isolating it.
    case_run(
        "fill_then_text_nocontrol",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black,
                               D2D1_DRAW_TEXT_OPTIONS_NONE);
            hr = rt->EndDraw();
            out("MODE=%s CASE=fill_then_text_nocontrol stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"text_after_fill", reg_text}});

    // Cases 6-9: how the loss scales with the number of primitives in one
    // batch. Two fills lost the second; three fills lost the second but kept
    // the third. Four and five fills separate "every second primitive of a
    // pair" from "the second of a two-primitive batch".
    const RECT batch_regions[6] = {RECT{4, 4, 76, 76}, RECT{76, 4, 148, 76},
                                   RECT{148, 4, 220, 76}, RECT{220, 4, 292, 76},
                                   RECT{292, 4, 364, 76}, RECT{364, 4, 436, 76}};
    auto fills_case = [&](const char* name, int count, bool flush_between,
                          bool aliased) {
        const unsigned seq_before = g_trace_seq;
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=target_create_failed\n", path, name);
            return;
        }
        ComPtr<ID2D1SolidColorBrush> black;
        hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=solid_brush_failed\n", path, name);
            return;
        }
        if (aliased) t.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        t.rt->BeginDraw();
        t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        for (int i = 0; i < count; ++i) {
            const float x = 8.0f + 72.0f * static_cast<float>(i);
            t.rt->FillRectangle(D2D1::RectF(x, 8.0f, x + 64.0f, 72.0f), black.Get());
            if (flush_between) t.rt->Flush();
        }
        hr = t.rt->EndDraw();
        out("MODE=%s CASE=%s stage=end_draw hr=0x%08lx draws=%u\n", path, name,
            static_cast<unsigned long>(hr), g_trace_seq - seq_before);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!target_map(path, g, t, mapped)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=map_read_failed\n", path, name);
            return;
        }
        const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
        const int pitch = static_cast<int>(mapped.RowPitch);
        dump_ppm(name, base, pitch, kWidth, kHeight);
        char extra[160];
        for (int i = 0; i < count; ++i) {
            char item[32];
            _snprintf_s(item, sizeof(item), _TRUNCATE, "fill_%c", 'a' + i);
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " case=%s region=%d,%d,%d,%d", name,
                        static_cast<int>(batch_regions[i].left),
                        static_cast<int>(batch_regions[i].top),
                        static_cast<int>(batch_regions[i].right),
                        static_cast<int>(batch_regions[i].bottom));
            const unsigned long long before = g_failures;
            print_ink_item(path, item, extra,
                           analyze(base, pitch, kWidth, kHeight, batch_regions[i]));
            ++items;
            if (g_failures != before) ++failed;
        }
        g.context->Unmap(t.staging.Get(), 0);
    };

    fills_case("four_fills_one_batch", 4, false, false);
    fills_case("five_fills_one_batch", 5, false, false);
    fills_case("six_fills_one_batch", 6, false, false);
    fills_case("three_fills_flush_between", 3, true, false);
    fills_case("three_fills_aliased", 3, false, true);

    // Case 13: four rects drawn in reverse order (D, C, B, A). Separates
    // "every second draw in the batch is dropped" (then B and D show up) from
    // "these screen positions are dropped" (then A and C show up again).
    case_run(
        "four_fills_reverse_order",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(224.0f, 8.0f, 288.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(152.0f, 8.0f, 216.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=four_fills_reverse_order stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", batch_regions[0]}, {"fill_b", batch_regions[1]},
         {"fill_c", batch_regions[2]}, {"fill_d", batch_regions[3]}});

    // Case 14: two rects stacked vertically (same x, different y). Tells a
    // horizontal-coordinate effect apart from a per-draw effect.
    case_run(
        "two_fills_vertical",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 4.0f, 72.0f, 58.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 62.0f, 72.0f, 116.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_vertical stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", RECT{4, 2, 76, 60}}, {"fill_b", RECT{4, 60, 76, 120}}});

    // Case 10: same three rects drawn in reverse order. Tells "every second
    // draw is lost" (order based) apart from "these positions are lost"
    // (position based).
    case_run(
        "three_fills_reverse_order",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(152.0f, 8.0f, 216.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=three_fills_reverse_order stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}, {"fill_c", reg_c}});

    // Case 11: two immediately adjacent rects (no gap at all) - separates a
    // per-primitive "empty mask bbox" theory from a position theory.
    case_run(
        "two_fills_adjacent",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(72.0f, 8.0f, 136.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_adjacent stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", RECT{72, 4, 144, 76}}});

    // Case 12: black then mid grey. The PPM dump shows which colour actually
    // landed where, so a colour/alpha mix-up is distinguishable from a lost
    // primitive.
    case_run(
        "two_fills_black_grey",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            ComPtr<ID2D1SolidColorBrush> grey;
            const HRESULT bhr =
                rt->CreateSolidColorBrush(D2D1::ColorF(0.4f, 0.4f, 0.4f, 1.0f), &grey);
            out("MODE=%s CASE=two_fills_black_grey stage=grey_brush hr=0x%08lx\n", path,
                static_cast<unsigned long>(bhr));
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), grey.Get());
            hr = rt->EndDraw();
            out("MODE=%s CASE=two_fills_black_grey stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}});

    // Cases 13-15: a single rect, alone in its own batch, at the positions that
    // disappear when batched. If these PASS the position itself is fine and the
    // loss depends on being the 2nd/4th draw of a batch.
    case_run(
        "one_fill_at_b",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=one_fill_at_b stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_b", reg_b}});
    case_run(
        "one_fill_at_d",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(224.0f, 8.0f, 288.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=one_fill_at_d stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_d", batch_regions[3]}});
    case_run(
        "one_fill_at_e",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(296.0f, 8.0f, 360.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=one_fill_at_e stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_e", batch_regions[4]}});

    // Case 16: three rects drawn A, C, B. Position and draw parity now disagree:
    // parity keeps A and B, a position effect keeps A and C.
    case_run(
        "three_fills_mixed_order",
        [&](ID2D1RenderTarget* rt, ID2D1SolidColorBrush* black) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(152.0f, 8.0f, 216.0f, 72.0f), black);
            rt->FillRectangle(D2D1::RectF(80.0f, 8.0f, 144.0f, 72.0f), black);
            hr = rt->EndDraw();
            out("MODE=%s CASE=three_fills_mixed_order stage=end_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
        },
        {{"fill_a", reg_a}, {"fill_b", reg_b}, {"fill_c", reg_c}});

    dump_map_records(path);
    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// First-glyph-batch probe: one text draw in a fresh process, no fill anywhere.
// The d2d-batch cases show the first text batch of a process failing while every
// later text batch passes, so ordering/flush cases there cannot separate the
// causes. A single text draw isolates whether the very first glyph-atlas upload
// in a process is visible to the draw that samples it.
//   D2D_FIRST_FLUSH=1     -> rt->Flush() between Clear and the text draw
//   D2D_FIRST_SPLIT=1     -> EndDraw() after the Clear, text in a second batch
//   D2D_FIRST_NO_CLEAR=1  -> skip the Clear
int run_first_text(bool warp, bool debug_layer) {
    const char* path = "first-text";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(),
                                            512.0f - 224.0f, 112.0f, &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s stage=dwrite_create_layout hr=0x%08lx RESULT=FAIL\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    Target t;
    if (!target_create(path, g, warp, t)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID2D1SolidColorBrush> black;
    hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=solid_brush_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // D2D_FIRST_TWICE=1: two text batches on the same target, read back after
    // each. The first batch is the failing shape; if the second one draws, the
    // atlas/target recovered without any new target being created, and both
    // draws can be diffed in the UMD state log.
    if (getenv("D2D_FIRST_TWICE") != nullptr) {
        auto read_region = [&](const char* item) {
            g.context->CopyResource(t.staging.Get(), t.tex.Get());
            g.context->Flush();
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(g.context->Map(t.staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                ++g_failures;
                out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
                return;
            }
            const uint8_t* base = static_cast<const uint8_t*>(m.pData);
            const int pitch = static_cast<int>(m.RowPitch);
            print_ink_item(path, item, " region=220,4,508,124",
                           analyze(base, pitch, kWidth, kHeight, RECT{220, 4, 508, 124}));
            g.context->Unmap(t.staging.Get(), 0);
        };
        t.rt->BeginDraw();
        t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        t.rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
        HRESULT h1 = t.rt->EndDraw();
        out("MODE=%s CASE=first_text stage=batch1 hr=0x%08lx\n", path,
            static_cast<unsigned long>(h1));
        read_region("text_first_batch");
        t.rt->BeginDraw();
        t.rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
        HRESULT h2 = t.rt->EndDraw();
        out("MODE=%s CASE=first_text stage=batch2 hr=0x%08lx\n", path,
            static_cast<unsigned long>(h2));
        read_region("text_second_batch");
        out("MODE=%s SUMMARY items=2 failed=%d\n", path, 0);
        return 0;
    }

    const bool flush = getenv("D2D_FIRST_FLUSH") != nullptr;
    const bool split = getenv("D2D_FIRST_SPLIT") != nullptr;
    const bool clear = getenv("D2D_FIRST_NO_CLEAR") == nullptr;
    out("MODE=%s CASE=first_text stage=begin flush=%d split=%d clear=%d\n", path,
        flush ? 1 : 0, split ? 1 : 0, clear ? 1 : 0);

    // D2D_FIRST_WARM=1 draws the same text into a scratch target first, then
    // measures a second, fresh target. Tells "the first glyph draw of a process
    // is lost" apart from "this atlas/target never gets the glyphs".
    if (getenv("D2D_FIRST_WARM") != nullptr) {
        Target w;
        if (target_create(path, g, warp, w)) {
            ComPtr<ID2D1SolidColorBrush> wb;
            w.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &wb);
            w.rt->BeginDraw();
            w.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            if (wb) w.rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(),
                                         wb.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
            const HRESULT whr = w.rt->EndDraw();
            out("MODE=%s CASE=first_text stage=warm_draw hr=0x%08lx\n", path,
                static_cast<unsigned long>(whr));
        }
    }

    HRESULT first = S_OK;
    if (split) {
        t.rt->BeginDraw();
        if (clear) t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        first = t.rt->EndDraw();
    }
    t.rt->BeginDraw();
    if (!split && clear) t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
    if (flush) t.rt->Flush();
    t.rt->DrawTextLayout(D2D1::Point2F(224.0f, 8.0f), layout.Get(), black.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_NONE);
    hr = t.rt->EndDraw();
    out("MODE=%s CASE=first_text stage=end_draw first_hr=0x%08lx hr=0x%08lx\n", path,
        static_cast<unsigned long>(first), static_cast<unsigned long>(hr));

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);
    dump_ppm("first_text", base, pitch, kWidth, kHeight);
    const int before = g_failures;
    print_ink_item(path, "first_text", " region=220,4,508,124",
                   analyze(base, pitch, kWidth, kHeight, RECT{220, 4, 508, 124}));
    const int failed = g_failures - before;
    g.context->Unmap(t.staging.Get(), 0);
    out("MODE=%s SUMMARY items=1 failed=%d\n", path, failed);
    return failed ? 2 : 0;
}

// Instanced-rect probe: the batch shape D2D uses for per-primitive AA (one unit
// quad, one rect per instance, one DrawIndexedInstanced per batch) with no D2D
// involved at all. If this reproduces the d2d-batch loss, the defect is in the
// per-instance vertex path, not in D2D.
const char* kInstRectVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSInst { float4 rect : INSTANCE; };\n"
    "float4 main(VSIn i, VSInst inst) : SV_POSITION {\n"
    "    float2 px = lerp(inst.rect.xy, inst.rect.zw, i.pos);\n"
    "    float2 ndc = float2(px.x / 256.0f - 1.0f, 1.0f - px.y / 64.0f);\n"
    "    return float4(ndc, 0.0f, 1.0f);\n"
    "}\n";

HRESULT a8_compile(const char* path, const char* label, const char* source, const char* hi,
                   const char* lo, ID3DBlob** blob, const char** used);
extern const char* kQuadPsSource;

int run_inst_rect(bool warp, bool debug_layer) {
    const char* path = "inst-rect";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "inst_vs", kInstRectVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "inst_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                         nullptr, ps.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        D3D11_INPUT_ELEMENT_DESC elems[2]{};
        elems[0].SemanticName = "POSITION";
        elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        elems[0].InputSlot = 0;
        elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        elems[1].SemanticName = "INSTANCE";
        elems[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        elems[1].InputSlot = 1;
        elems[1].InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
        elems[1].InstanceDataStepRate = 1;
        hr = g.device->CreateInputLayout(elems, 2, vs_blob->GetBufferPointer(),
                                         vs_blob->GetBufferSize(), layout.GetAddressOf());
    }
    out("MODE=%s stage=shader_objects hr=0x%08lx vs_profile=%s ps_profile=%s\n", path,
        static_cast<unsigned long>(hr), used_vs ? used_vs : "-", used_ps ? used_ps : "-");
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    const float quad[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    const unsigned short indices[6] = {0, 1, 2, 2, 1, 3};
    const float rects[3][4] = {{8.0f, 8.0f, 72.0f, 72.0f},
                               {80.0f, 8.0f, 144.0f, 72.0f},
                               {152.0f, 8.0f, 216.0f, 72.0f}};

    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.ByteWidth = sizeof(quad);
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = quad;
    ComPtr<ID3D11Buffer> vb;
    ComPtr<ID3D11Buffer> ib;
    ComPtr<ID3D11Buffer> inst;
    hr = g.device->CreateBuffer(&bd, &init, vb.GetAddressOf());
    if (SUCCEEDED(hr)) {
        bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        bd.ByteWidth = sizeof(indices);
        init.pSysMem = indices;
        hr = g.device->CreateBuffer(&bd, &init, ib.GetAddressOf());
    }
    if (SUCCEEDED(hr)) {
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.ByteWidth = sizeof(rects);
        init.pSysMem = rects;
        hr = g.device->CreateBuffer(&bd, &init, inst.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    Target t;
    if (!target_create(path, g, warp, t)) return 2;
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(t.tex.Get(), nullptr, rtv.GetAddressOf());
    out("MODE=%s stage=create_rtv hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed\n", path);
        return 2;
    }

    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(kWidth);
    vp.Height = static_cast<float>(kHeight);
    vp.MaxDepth = 1.0f;
    g.context->ClearRenderTargetView(rtv.Get(), white);
    ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
    g.context->OMSetRenderTargets(1, rtvs, nullptr);
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(layout.Get());
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11Buffer* vbs[2] = {vb.Get(), inst.Get()};
    UINT strides[2] = {8, 16};
    UINT offsets[2] = {0, 0};
    g.context->IASetVertexBuffers(0, 2, vbs, strides, offsets);
    g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->DrawIndexedInstanced(6, 3, 0, 0, 0);
    g.context->Flush();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);
    dump_ppm("inst_rect_three", base, pitch, kWidth, kHeight);

    int items = 0;
    int failed = 0;
    const RECT regions[3] = {RECT{4, 4, 76, 76}, RECT{76, 4, 148, 76},
                             RECT{148, 4, 220, 76}};
    for (int i = 0; i < 3; ++i) {
        char item[32];
        char extra[128];
        _snprintf_s(item, sizeof(item), _TRUNCATE, "inst_%c", 'a' + i);
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " case=inst_rect_three instances=3 stride=16 slot=1 region=%d,%d,%d,%d",
                    static_cast<int>(regions[i].left), static_cast<int>(regions[i].top),
                    static_cast<int>(regions[i].right), static_cast<int>(regions[i].bottom));
        const unsigned long long before = g_failures;
        print_ink_item(path, item, extra,
                       analyze(base, pitch, kWidth, kHeight, regions[i]));
        ++items;
        if (g_failures != before) ++failed;
    }
    g.context->Unmap(t.staging.Get(), 0);

    out("MODE=%s SUMMARY items=%d failed=%d instances=3 draw=DrawIndexedInstanced\n", path,
        items, failed);
    return failed ? 2 : 0;
}

// Item 2: one glyph draw per text antialias mode, each on its own texture.
int run_dwrite_offscreen(bool warp, bool debug_layer) {
    const char* path = "dwrite-offscreen";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(),
                                            496.0f, 112.0f, &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s stage=dwrite_create_layout hr=0x%08lx RESULT=FAIL"
            " reason=text_layout_failed\n", path, static_cast<unsigned long>(hr));
        return 2;
    }

    struct AaCase {
        D2D1_TEXT_ANTIALIAS_MODE mode;
        const char* name;
    };
    const AaCase cases[] = {
        {D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE, "aa_cleartype"},
        {D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE, "aa_grayscale"},
        {D2D1_TEXT_ANTIALIAS_MODE_ALIASED, "aa_aliased"},
    };

    int failed = 0;
    for (const AaCase& c : cases) {
        // A fresh texture per case: no case can be hidden by a later draw
        // overwriting the same surface before it is read back.
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path,
                c.name);
            continue;
        }
        t.rt->SetTextAntialiasMode(c.mode);
        const D2D1_TEXT_ANTIALIAS_MODE effective = t.rt->GetTextAntialiasMode();
        ComPtr<ID2D1SolidColorBrush> black;
        hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL\n", path,
                c.name, static_cast<unsigned long>(hr));
            continue;
        }
        t.rt->BeginDraw();
        t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), black.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
        hr = t.rt->EndDraw();
        char extra[96];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " requested_aa=%d effective_aa=%d end_draw_hr=0x%08lx",
                    static_cast<int>(c.mode), static_cast<int>(effective),
                    static_cast<unsigned long>(hr));
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=end_draw_failed\n", path, c.name,
                extra);
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!target_map(path, g, t, mapped)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=map_read_failed\n", path, c.name,
                extra);
            continue;
        }
        const PixelStats s = analyze(static_cast<const uint8_t*>(mapped.pData),
                                     static_cast<int>(mapped.RowPitch), kWidth, kHeight,
                                     text_rect());
        g.context->Unmap(t.staging.Get(), 0);
        if (print_ink_item(path, c.name, extra, s)) ++failed;
    }
    out("MODE=%s SUMMARY items=3 failed=%d textures=3 separate_readbacks=yes\n", path,
        failed);
    return failed ? 2 : 0;
}

// Item 3: known-colour bitmaps, to separate texture sampling from geometry.
int run_bitmap_brush(bool warp, bool debug_layer) {
    const char* path = "bitmap-brush";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    Target t;
    if (!target_create(path, g, warp, t)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }

    const D2D1_BITMAP_PROPERTIES bitmap_props =
        D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                 D2D1_ALPHA_MODE_IGNORE),
                               96.0f, 96.0f);
    const uint8_t red_px[4] = {0, 0, 255, 255};    // BGRA: pure red
    const uint8_t green_px[4] = {0, 255, 0, 255};  // BGRA: pure green
    ComPtr<ID2D1Bitmap> red_bitmap;
    HRESULT hr = t.rt->CreateBitmap(D2D1::SizeU(1, 1), red_px, 4, bitmap_props,
                                    &red_bitmap);
    out("MODE=%s stage=create_bitmap size=1x1 color=red hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=create_bitmap_failed\n", path);
        return 2;
    }
    ComPtr<ID2D1Bitmap> green_bitmap;
    hr = t.rt->CreateBitmap(D2D1::SizeU(1, 1), green_px, 4, bitmap_props, &green_bitmap);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=create_green_bitmap_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID2D1BitmapBrush> brush;
    const D2D1_BITMAP_BRUSH_PROPERTIES brush_props = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
        D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    hr = t.rt->CreateBitmapBrush(red_bitmap.Get(), brush_props, &brush);
    out("MODE=%s stage=create_bitmap_brush extend=clamp interpolation=nearest"
        " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=create_bitmap_brush_failed\n", path);
        return 2;
    }

    t.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);  // keep edges exact
    t.rt->BeginDraw();
    t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
    t.rt->FillRectangle(D2D1::RectF(8.0f, 8.0f, 72.0f, 72.0f), brush.Get());
    t.rt->DrawBitmap(green_bitmap.Get(),
                     D2D1::RectF(200.0f, 8.0f, 264.0f, 72.0f), 1.0f,
                     D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    hr = t.rt->EndDraw();
    out("MODE=%s stage=end_draw items=brush(8,8,64x64) draw_bitmap(200,8,64x64)"
        " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=end_draw_failed\n", path);
        return 2;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);
    // Regions are exactly the drawn rects: the colour gate is a ratio of the
    // region, so padding would count as mismatched pixels.
    const RECT red_rect{8, 8, 72, 72};
    const RECT green_rect{200, 8, 264, 72};
    Rgba want_red{0, 0, 255, 255};
    Rgba want_green{0, 255, 0, 255};
    const Rgba got_red = pixel_at(base, pitch, 40, 40);
    const Rgba got_green = pixel_at(base, pitch, 232, 40);
    const unsigned long long red_matched = count_color_match(base, pitch, red_rect,
                                                             want_red, 2);
    const unsigned long long green_matched = count_color_match(base, pitch, green_rect,
                                                               want_green, 2);
    const PixelStats red_stats = analyze(base, pitch, kWidth, kHeight, red_rect);
    const PixelStats green_stats = analyze(base, pitch, kWidth, kHeight, green_rect);
    g.context->Unmap(t.staging.Get(), 0);

    const long long red_area = static_cast<long long>(red_rect.right - red_rect.left) *
                               (red_rect.bottom - red_rect.top);
    const long long green_area =
        static_cast<long long>(green_rect.right - green_rect.left) *
        (green_rect.bottom - green_rect.top);
    const char* red_reason =
        print_color_item(path, "bitmap_brush_fill", want_red, got_red, red_matched,
                         red_area, red_stats);
    const char* green_reason =
        print_color_item(path, "draw_bitmap", want_green, got_green, green_matched,
                         green_area, green_stats);
    out("MODE=%s SUMMARY items=2 failed=%d sampling_vs_geometry=%s\n", path,
        (red_reason || green_reason) ? 1 : 0,
        red_reason ? "bitmap_sampling_lost" : "bitmap_sampling_ok");
    return (red_reason || green_reason) ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v3: A8_UNORM value contract, and AA-dependent line drawing.
//
// The A8 contract mode answers: for an A8_UNORM render target, does a value
// written by Clear, by a pixel shader, by a blended pixel shader, or by a typed
// UAV store land in the single channel that a readback sees as R?
//
// Every case gets its own texture and its own clear, so no case can be polluted
// by a previous write. Five probe points are read and every one of them must be
// within kA8Tolerance of the expected value.
// ---------------------------------------------------------------------------

constexpr int kA8Size = 256;
constexpr UINT kA8Tolerance = 2;

const char* kA8Vs =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kA8PsHalf =
    "float4 main() : SV_Target {\n"
    "    return float4(1.0, 1.0, 1.0, 0.5);\n"
    "}\n";

// The shader replicates the sampled value into all four channels: for A8_UNORM
// the readback channel and the shader component that carries the value are not
// guaranteed to agree, and this case must measure the sampled value, not the
// component mapping.
const char* kA8PsSample =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main() : SV_Target {\n"
    "    float4 s = src.Load(int3(128, 128, 0));\n"
    "    float v = max(s.r, s.a);\n"
    "    return float4(v, v, v, v);\n"
    "}\n";

// The value is 0.5 in all four channels on purpose: A8_UNORM does not promise
// which shader component it stores, so a value written only to .w would be
// ambiguous here. Storing the same value everywhere makes the expected readback
// (128) independent of the channel question. The channel question is measured
// once, separately, by ps_half_no_blend, which writes .x=1.0 and .w=0.5.
const char* kA8CsStore =
    "RWTexture2D<float4> dst : register(u0);\n"
    "[numthreads(16, 16, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x == 128u && id.y == 128u) dst[id.xy] = float4(0.5, 0.5, 0.5, 0.5);\n"
    "}\n";

HRESULT a8_compile(const char* path, const char* label, const char* source, const char* hi,
                   const char* lo, ID3DBlob** blob, const char** used) {
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(source, strlen(source), label, nullptr, nullptr, "main", hi, 0, 0,
                            blob, &errors);
    if (SUCCEEDED(hr)) {
        *used = hi;
        out("MODE=%s stage=compile_shader shader=%s profile=%s hr=0x%08lx\n", path, label, hi,
            static_cast<unsigned long>(hr));
        return hr;
    }
    if (errors) {
        const char* text = static_cast<const char*>(errors->GetBufferPointer());
        char first[200];
        size_t n = 0;
        while (n < sizeof(first) - 1 && text[n] != 0 && text[n] != '\n' && text[n] != '\r') {
            first[n] = text[n];
            ++n;
        }
        first[n] = 0;
        out("MODE=%s stage=compile_shader shader=%s profile=%s hr=0x%08lx error=\"%s\"\n", path,
            label, hi, static_cast<unsigned long>(hr), first);
        errors->Release();
    }
    ID3DBlob* retry = nullptr;
    hr = D3DCompile(source, strlen(source), label, nullptr, nullptr, "main", lo, 0, 0, &retry,
                    nullptr);
    out("MODE=%s stage=compile_shader shader=%s profile=%s retry_hr=0x%08lx\n", path, label, lo,
        static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        *blob = retry;
        *used = lo;
    }
    return hr;
}

void a8_support(const char* path, ID3D11Device* device) {
    UINT flags = 0;
    const HRESULT hr = device->CheckFormatSupport(DXGI_FORMAT_A8_UNORM, &flags);
    const char* yes_no[] = {"no", "yes"};
    out("MODE=%s stage=format_support fmt=A8_UNORM hr=0x%08lx flags=0x%08x texture2d=%s"
        " render_target=%s blendable=%s shader_sample=%s typed_uav=%s\n", path,
        static_cast<unsigned long>(hr), flags,
        yes_no[(flags & D3D11_FORMAT_SUPPORT_TEXTURE2D) ? 1 : 0],
        yes_no[(flags & D3D11_FORMAT_SUPPORT_RENDER_TARGET) ? 1 : 0],
        yes_no[(flags & D3D11_FORMAT_SUPPORT_BLENDABLE) ? 1 : 0],
        yes_no[(flags & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) ? 1 : 0],
        yes_no[(flags & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ? 1 : 0]);
}

// D2D chooses between very different internal paths from what the device reports
// here: an A8 target it believes is blendable is rendered through the coverage
// shaders, one it believes is not goes elsewhere. A capability that differs from
// the reference driver silently puts D2D on the wrong path, so the whole surface
// D2D consults is printed verbatim.
void d2d_capability_surface(const char* path, ID3D11Device* device) {
    struct Fmt {
        const char* name;
        DXGI_FORMAT fmt;
    };
    const Fmt formats[] = {
        {"B8G8R8A8_UNORM", DXGI_FORMAT_B8G8R8A8_UNORM},
        {"B8G8R8X8_UNORM", DXGI_FORMAT_B8G8R8X8_UNORM},
        {"A8_UNORM", DXGI_FORMAT_A8_UNORM},
        {"R8_UNORM", DXGI_FORMAT_R8_UNORM},
        {"R32_UINT", DXGI_FORMAT_R32_UINT},
        {"R32_FLOAT", DXGI_FORMAT_R32_FLOAT},
        {"R8G8_UNORM", DXGI_FORMAT_R8G8_UNORM},
    };
    for (const Fmt& f : formats) {
        UINT flags = 0;
        const HRESULT hr = device->CheckFormatSupport(f.fmt, &flags);
        UINT nviews = 0;
        const HRESULT hr_views = device->CheckMultisampleQualityLevels(f.fmt, 1, &nviews);
        out("MODE=%s ITEM=cap_%s hr=0x%08lx flags=0x%08x texture2d=%d texture3d=%d"
            " texturecube=%d shader_sample=%d shader_load=%d shader_multisample=%d"
            " render_target=%d blendable=%d depth_stencil=%d"
            " render_target_multisample=%d display=%d"
            " cast_inner=%d mip_autogen=%d gather=%d"
            " typed_uav=%d buffer=%d ms1_hr=0x%08lx\n",
            path, f.name, static_cast<unsigned long>(hr), flags,
            (flags & D3D11_FORMAT_SUPPORT_TEXTURE2D) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_TEXTURE3D) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_TEXTURECUBE) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_SHADER_LOAD) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_RENDER_TARGET) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_BLENDABLE) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_DISPLAY) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_CAST_WITHIN_BIT_LAYOUT) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_SHADER_GATHER) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ? 1 : 0,
            (flags & D3D11_FORMAT_SUPPORT_BUFFER) ? 1 : 0,
            static_cast<unsigned long>(hr_views));
    }
    D3D11_FEATURE_DATA_THREADING threading{};
    const HRESULT hr_threading =
        device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &threading, sizeof(threading));
    D3D11_FEATURE_DATA_DOUBLES doubles{};
    const HRESULT hr_doubles =
        device->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &doubles, sizeof(doubles));
    D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS hw10{};
    const HRESULT hr_hw10 = device->CheckFeatureSupport(D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS,
                                                        &hw10, sizeof(hw10));
    out("MODE=%s ITEM=feat_threading hr=0x%08lx driver_concurrent_creates=%d"
        " driver_command_lists=%d\n", path, static_cast<unsigned long>(hr_threading),
        threading.DriverConcurrentCreates, threading.DriverCommandLists);
    out("MODE=%s ITEM=feat_doubles hr=0x%08lx double_precision=%d\n", path,
        static_cast<unsigned long>(hr_doubles), doubles.DoublePrecisionFloatShaderOps);
    out("MODE=%s ITEM=feat_hw10 hr=0x%08lx compute_shaders_plus_raw_and_structured=%d\n",
        path, static_cast<unsigned long>(hr_hw10),
        hw10.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x);
}

bool a8_target(const char* path, ID3D11Device* device, UINT bind_flags,
               ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11Texture2D>& staging) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kA8Size;
    desc.Height = kA8Size;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &tex);
    out("MODE=%s stage=create_a8_texture size=%dx%d bind=0x%x hr=0x%08lx\n", path, kA8Size,
        kA8Size, bind_flags, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
    out("MODE=%s stage=create_a8_staging hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

struct A8Probe {
    unsigned values[5] = {0, 0, 0, 0, 0};
    unsigned center = 0;
    bool ok = false;
    HRESULT hr_map = E_FAIL;
};

A8Probe a8_read(const char* path, ID3D11DeviceContext* context, ID3D11Texture2D* tex,
                ID3D11Texture2D* staging) {
    A8Probe probe;
    context->CopyResource(staging, tex);
    context->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    probe.hr_map = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(probe.hr_map)) {
        out("MODE=%s stage=map_a8_read hr=0x%08lx\n", path,
            static_cast<unsigned long>(probe.hr_map));
        return probe;
    }
    const int xs[5] = {128, 16, 240, 64, 192};
    const int ys[5] = {128, 16, 240, 192, 64};
    for (int i = 0; i < 5; ++i) {
        const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) +
                             static_cast<size_t>(ys[i]) * mapped.RowPitch;
        probe.values[i] = row[xs[i]];
    }
    probe.center = probe.values[0];
    probe.ok = true;
    context->Unmap(staging, 0);
    return probe;
}

unsigned a8_absdiff(unsigned a, unsigned b) {
    return a > b ? a - b : b - a;
}

// hr_ps is the pixel shader creation/compile result for this case (S_OK for the
// clear-only cases, which use no shader at all). hr_draw is
// ID3D11Device::GetDeviceRemovedReason() taken after the draw plus Flush, since
// ID3D11DeviceContext::Draw returns void; a device removal or hang shows up here
// and nowhere else. hr_map is reported separately on the A8DETAIL line.
//
// Several expected values are allowed where the D3D11 format rules make more than
// one outcome legal for A8_UNORM, e.g. a shader output float4(1,1,1,0.5) may be
// stored from .x (255) or from .w (128) because A8 has a single channel and does
// not fix which shader component feeds it. Every allowed value is listed on the
// A8CASE line, so a legal-but-unexpected mapping is visible instead of being
// reported as a device defect.
const char* print_a8_case_values(const char* mode, const char* name, HRESULT hr_ps,
                                 HRESULT hr_draw, const A8Probe& probe,
                                 const unsigned* expected, int expected_count,
                                 const char* detail) {
    const char* reason = nullptr;
    if (!probe.ok) {
        reason = "map_read_failed";
    } else {
        for (int i = 0; i < 5; ++i) {
            bool matched = false;
            for (int e = 0; e < expected_count; ++e) {
                if (a8_absdiff(probe.values[i], expected[e]) <= kA8Tolerance) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                reason = "value_mismatch";
                break;
            }
        }
    }
    char expected_text[48] = "0";
    size_t used = 0;
    for (int e = 0; e < expected_count && used < sizeof(expected_text) - 8; ++e) {
        const int written = _snprintf_s(expected_text + used, sizeof(expected_text) - used,
                                        _TRUNCATE, e ? "|%u" : "%u", expected[e]);
        if (written <= 0) break;
        used += static_cast<size_t>(written);
    }
    out("A8CASE %s hr_ps=0x%08lx hr_draw=0x%08lx value=%u expected=%s RESULT=%s\n", name,
        static_cast<unsigned long>(hr_ps), static_cast<unsigned long>(hr_draw), probe.center,
        expected_text, reason ? "FAIL" : "PASS");
    out("A8DETAIL %s points=%u,%u,%u,%u,%u tolerance=%u hr_map=0x%08lx detail=%s reason=%s\n",
        name, probe.values[0], probe.values[1], probe.values[2], probe.values[3],
        probe.values[4], kA8Tolerance, static_cast<unsigned long>(probe.hr_map),
        detail ? detail : "-", reason ? reason : "ok");
    out("MODE=%s ITEM=%s RESULT=%s reason=%s\n", mode, name, reason ? "FAIL" : "PASS",
        reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

const char* print_a8_case(const char* mode, const char* name, HRESULT hr_ps, HRESULT hr_draw,
                          const A8Probe& probe, unsigned expected, const char* detail) {
    return print_a8_case_values(mode, name, hr_ps, hr_draw, probe, &expected, 1, detail);
}

int run_a8_contract(bool warp, bool debug_layer) {
    const char* path = "a8-contract";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    a8_support(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    ComPtr<ID3DBlob> ps_half_blob;
    ComPtr<ID3DBlob> ps_sample_blob;
    ComPtr<ID3DBlob> cs_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "a8_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "a8_ps_half", kA8PsHalf, "ps_5_0", "ps_4_0",
                        ps_half_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "a8_ps_sample", kA8PsSample, "ps_5_0", "ps_4_0",
                        ps_sample_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "a8_cs_store", kA8CsStore, "cs_5_0", "cs_4_0",
                        cs_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_half;
    ComPtr<ID3D11PixelShader> ps_sample;
    ComPtr<ID3D11ComputeShader> cs;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_half_blob->GetBufferPointer(),
                                         ps_half_blob->GetBufferSize(), nullptr, &ps_half);
        out("MODE=%s stage=create_ps_half hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_sample_blob->GetBufferPointer(),
                                         ps_sample_blob->GetBufferSize(), nullptr, &ps_sample);
        out("MODE=%s stage=create_ps_sample hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreateComputeShader(cs_blob->GetBufferPointer(),
                                          cs_blob->GetBufferSize(), nullptr, &cs);
        out("MODE=%s stage=create_cs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_BLEND_DESC blend_off{};
    blend_off.RenderTarget[0].BlendEnable = FALSE;
    blend_off.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> bs_off;
    HRESULT hr_blend_off = g.device->CreateBlendState(&blend_off, &bs_off);
    out("MODE=%s stage=create_blend_state name=off hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_blend_off));

    D3D11_BLEND_DESC blend_src_alpha{};
    blend_src_alpha.RenderTarget[0].BlendEnable = TRUE;
    blend_src_alpha.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend_src_alpha.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend_src_alpha.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend_src_alpha.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_src_alpha.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blend_src_alpha.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_src_alpha.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> bs_src_alpha;
    HRESULT hr_blend_src = g.device->CreateBlendState(&blend_src_alpha, &bs_src_alpha);
    out("MODE=%s stage=create_blend_state name=src_alpha_inv_src_alpha alpha=one_zero"
        " hr=0x%08lx\n", path, static_cast<unsigned long>(hr_blend_src));
    if (FAILED(hr_blend_off) || FAILED(hr_blend_src)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_state_create_failed\n", path);
        return 2;
    }

    // Culling off and depth off: these cases must fail on A8 value handling and
    // on nothing else, so no raster state default may silently discard the
    // fullscreen triangle or the covered pixels.
    D3D11_RASTERIZER_DESC raster_desc{};
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_NONE;
    raster_desc.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    HRESULT hr_raster = g.device->CreateRasterizerState(&raster_desc, &raster);
    out("MODE=%s stage=create_rasterizer_state cull=none depth_test=default hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_raster));
    if (FAILED(hr_raster)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rasterizer_state_create_failed\n", path);
        return 2;
    }
    g.context->RSSetState(raster.Get());

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<FLOAT>(kA8Size);
    viewport.Height = static_cast<FLOAT>(kA8Size);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    g.context->RSSetViewports(1, &viewport);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);

    const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float one4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int failed = 0;

    // 1) Clear(0,0,0,0) -> 0
    {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!a8_target(path, g.device.Get(), D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=clear_zero RESULT=FAIL reason=a8_texture_create_failed\n", path);
        } else {
            ComPtr<ID3D11RenderTargetView> rtv;
            HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
            out("MODE=%s stage=create_a8_rtv item=clear_zero hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_rtv));
            if (FAILED(hr_rtv)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=clear_zero RESULT=FAIL reason=rtv_create_failed\n", path);
            } else {
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->ClearRenderTargetView(rtv.Get(), zero4);
                g.context->OMSetRenderTargets(0, nullptr, nullptr);
                g.context->Flush();
                const HRESULT hr_reason = g.device->GetDeviceRemovedReason();
                const A8Probe probe =
                    a8_read(path, g.context.Get(), tex.Get(), staging.Get());
                if (print_a8_case(path, "clear_zero", S_OK, hr_reason, probe, 0,
                                  "clear=0,0,0,0 no_shader"))
                    ++failed;
            }
        }
    }

    // 2) PS float4(1,1,1,0.5), no blend -> 128
    {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!a8_target(path, g.device.Get(), D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=ps_half_no_blend RESULT=FAIL reason=a8_texture_create_failed\n",
                path);
        } else {
            ComPtr<ID3D11RenderTargetView> rtv;
            HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
            out("MODE=%s stage=create_a8_rtv item=ps_half_no_blend hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_rtv));
            if (FAILED(hr_rtv)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=ps_half_no_blend RESULT=FAIL reason=rtv_create_failed\n",
                    path);
            } else {
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->OMSetBlendState(bs_off.Get(), blend_factor, 0xffffffff);
                g.context->PSSetShader(ps_half.Get(), nullptr, 0);
                g.context->ClearRenderTargetView(rtv.Get(), zero4);
                g.context->Draw(3, 0);
                g.context->Flush();
                const HRESULT hr_reason = g.device->GetDeviceRemovedReason();
                g.context->OMSetRenderTargets(0, nullptr, nullptr);
                const A8Probe probe =
                    a8_read(path, g.context.Get(), tex.Get(), staging.Get());
                const unsigned expected[2] = {128, 255};
                if (print_a8_case_values(path, "ps_half_no_blend", S_OK, hr_reason, probe,
                                         expected, 2,
                                         "ps=float4(1,1,1,0.5) blend=off; 128=stored_from_w"
                                         " 255=stored_from_x"))
                    ++failed;
            }
        }
    }

    // 3) Same PS with SRC_ALPHA/INV_SRC_ALPHA blending -> 128
    {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!a8_target(path, g.device.Get(), D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=ps_half_src_alpha_blend RESULT=FAIL"
                " reason=a8_texture_create_failed\n", path);
        } else {
            ComPtr<ID3D11RenderTargetView> rtv;
            HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
            out("MODE=%s stage=create_a8_rtv item=ps_half_src_alpha_blend hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_rtv));
            if (FAILED(hr_rtv)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=ps_half_src_alpha_blend RESULT=FAIL"
                    " reason=rtv_create_failed\n", path);
            } else {
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->OMSetBlendState(bs_src_alpha.Get(), blend_factor, 0xffffffff);
                g.context->PSSetShader(ps_half.Get(), nullptr, 0);
                g.context->ClearRenderTargetView(rtv.Get(), zero4);
                g.context->Draw(3, 0);
                g.context->Flush();
                const HRESULT hr_reason = g.device->GetDeviceRemovedReason();
                g.context->OMSetRenderTargets(0, nullptr, nullptr);
                const A8Probe probe =
                    a8_read(path, g.context.Get(), tex.Get(), staging.Get());
                const unsigned expected[3] = {64, 128, 255};
                if (print_a8_case_values(path, "ps_half_src_alpha_blend", S_OK, hr_reason,
                                         probe, expected, 3,
                                         "blend=src_alpha/inv_src_alpha alpha=one/zero"
                                         " cleared=0; 64_or_128_or_255_are_legal_blends"
                                         " 0_means_blend_dropped_the_source"))
                    ++failed;
            }
        }
    }

    // 4) Clear(0,0,0,1) -> 255
    {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!a8_target(path, g.device.Get(), D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=clear_one RESULT=FAIL reason=a8_texture_create_failed\n", path);
        } else {
            ComPtr<ID3D11RenderTargetView> rtv;
            HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
            out("MODE=%s stage=create_a8_rtv item=clear_one hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_rtv));
            if (FAILED(hr_rtv)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=clear_one RESULT=FAIL reason=rtv_create_failed\n", path);
            } else {
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->ClearRenderTargetView(rtv.Get(), one4);
                g.context->OMSetRenderTargets(0, nullptr, nullptr);
                g.context->Flush();
                const HRESULT hr_reason = g.device->GetDeviceRemovedReason();
                const A8Probe probe =
                    a8_read(path, g.context.Get(), tex.Get(), staging.Get());
                if (print_a8_case(path, "clear_one", S_OK, hr_reason, probe, 255,
                                  "clear=0,0,0,1 no_shader"))
                    ++failed;
            }
        }
    }

    // 5) typed UAV store float4(0,0,0,0.5), then SRV sample -> 128
    {
        ComPtr<ID3D11Texture2D> src_tex, src_staging;
        const UINT src_bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (!a8_target(path, g.device.Get(), src_bind, src_tex, src_staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=uav_store_then_srv RESULT=FAIL"
                " reason=a8_uav_texture_create_failed\n", path);
        } else {
            ComPtr<ID3D11UnorderedAccessView> uav;
            HRESULT hr_uav = g.device->CreateUnorderedAccessView(src_tex.Get(), nullptr, &uav);
            out("MODE=%s stage=create_a8_uav hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_uav));
            ComPtr<ID3D11ShaderResourceView> srv;
            HRESULT hr_srv = g.device->CreateShaderResourceView(src_tex.Get(), nullptr, &srv);
            out("MODE=%s stage=create_a8_srv hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr_srv));
            if (FAILED(hr_uav) || FAILED(hr_srv)) {
                ++failed;
                ++g_failures;
                out("A8CASE uav_store_then_srv hr_ps=0x%08lx hr_draw=0x%08lx value=0"
                    " expected=128 RESULT=FAIL\n", static_cast<unsigned long>(hr_uav),
                    static_cast<unsigned long>(hr_srv));
                out("A8DETAIL uav_store_then_srv points=0,0,0,0,0 tolerance=%u hr_map=0x%08lx"
                    " detail=uav_or_srv_create_failed reason=\n", kA8Tolerance, 0ul);
                out("MODE=%s ITEM=uav_store_then_srv RESULT=FAIL reason=uav_or_srv_create_failed\n",
                    path);
            } else {
                g.context->CSSetShader(cs.Get(), nullptr, 0);
                ID3D11UnorderedAccessView* uavs[1] = {uav.Get()};
                g.context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
                g.context->Dispatch(kA8Size / 16, kA8Size / 16, 1);
                ID3D11UnorderedAccessView* no_uavs[1] = {nullptr};
                g.context->CSSetUnorderedAccessViews(0, 1, no_uavs, nullptr);
                g.context->CSSetShader(nullptr, nullptr, 0);
                g.context->Flush();
                const HRESULT hr_dispatch = g.device->GetDeviceRemovedReason();
                const A8Probe uav_stage =
                    a8_read(path, g.context.Get(), src_tex.Get(), src_staging.Get());

                ComPtr<ID3D11Texture2D> dst_tex, dst_staging;
                if (!a8_target(path, g.device.Get(), D3D11_BIND_RENDER_TARGET, dst_tex,
                               dst_staging)) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s ITEM=uav_store_then_srv RESULT=FAIL"
                        " reason=dst_texture_create_failed\n", path);
                } else {
                    ComPtr<ID3D11RenderTargetView> rtv;
                    HRESULT hr_rtv =
                        g.device->CreateRenderTargetView(dst_tex.Get(), nullptr, &rtv);
                    out("MODE=%s stage=create_a8_rtv item=uav_store_then_srv hr=0x%08lx\n",
                        path, static_cast<unsigned long>(hr_rtv));
                    if (FAILED(hr_rtv)) {
                        ++failed;
                        ++g_failures;
                        out("MODE=%s ITEM=uav_store_then_srv RESULT=FAIL"
                            " reason=rtv_create_failed\n", path);
                    } else {
                        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                        g.context->OMSetBlendState(bs_off.Get(), blend_factor, 0xffffffff);
                        g.context->PSSetShader(ps_sample.Get(), nullptr, 0);
                        g.context->PSSetShaderResources(0, 1, srv.GetAddressOf());
                        g.context->ClearRenderTargetView(rtv.Get(), zero4);
                        g.context->Draw(3, 0);
                        ID3D11ShaderResourceView* no_srvs[1] = {nullptr};
                        g.context->PSSetShaderResources(0, 1, no_srvs);
                        g.context->Flush();
                        const HRESULT hr_reason = g.device->GetDeviceRemovedReason();
                        g.context->OMSetRenderTargets(0, nullptr, nullptr);
                        const A8Probe probe =
                            a8_read(path, g.context.Get(), dst_tex.Get(), dst_staging.Get());
                        char detail[160];
                        _snprintf_s(detail, sizeof(detail), _TRUNCATE,
                                    "uav_stage_value=%u dispatch_hr=0x%08lx uav_store_point=128,128"
                                    " srv_load_point=128,128", uav_stage.center,
                                    static_cast<unsigned long>(hr_dispatch));
                        const unsigned expected[1] = {128};
                        if (print_a8_case_values(path, "uav_store_then_srv", S_OK, hr_reason,
                                                 probe, expected, 1, detail))
                            ++failed;
                    }
                }
            }
        }
    }

    out("MODE=%s SUMMARY cases=5 failed=%d format=A8_UNORM size=%dx%d probe_points=5"
        " tolerance=%u\n", path, failed, kA8Size, kA8Size, kA8Tolerance);
    return failed ? 2 : 0;
}

// Optional companion mode: is the lost 1px stroke an antialiasing-path problem?
int run_drawline(bool warp, bool debug_layer) {
    const char* path = "drawline";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    // Four items, each on its own target. The 2px and 1px integer lines are
    // both fully covered, so they must be dark in the same way the v2 solid fill
    // was; they are the control. The y=100.5 pair is the measurement: a
    // half-pixel line can only paint through the coverage path, and its aliased
    // twin shows what the same geometry looks like with AA switched off.
    struct LineCase {
        D2D1_ANTIALIAS_MODE mode;
        float y;
        float width;
        bool coverage_judged;
        const char* name;
    };
    const LineCase cases[] = {
        {D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, 100.0f, 2.0f, false, "line_2px_integer_aa"},
        {D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, 100.0f, 1.0f, false, "line_1px_integer_aa"},
        {D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, 100.5f, 1.0f, true, "line_1px_half_aa"},
        {D2D1_ANTIALIAS_MODE_ALIASED, 100.5f, 1.0f, false, "line_1px_half_aliased"},
    };

    int failed = 0;
    unsigned long long nonwhite_by_item[ARRAYSIZE(cases)] = {0, 0, 0, 0};
    size_t item_index = 0;
    for (const LineCase& c : cases) {
        const size_t this_index = item_index++;
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path, c.name);
            continue;
        }
        t.rt->SetAntialiasMode(c.mode);
        const D2D1_ANTIALIAS_MODE effective = t.rt->GetAntialiasMode();
        ComPtr<ID2D1SolidColorBrush> black;
        HRESULT hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL\n", path, c.name,
                static_cast<unsigned long>(hr));
            continue;
        }
        t.rt->BeginDraw();
        t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        t.rt->DrawLine(D2D1::Point2F(8.0f, c.y), D2D1::Point2F(240.0f, c.y), black.Get(),
                       c.width);
        hr = t.rt->EndDraw();
        char extra[144];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " y=%.1f width=%.1f requested_aa=%d effective_aa=%d end_draw_hr=0x%08lx",
                    static_cast<double>(c.y), static_cast<double>(c.width),
                    static_cast<int>(c.mode), static_cast<int>(effective),
                    static_cast<unsigned long>(hr));
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=end_draw_failed\n", path, c.name, extra);
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!target_map(path, g, t, mapped)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=map_read_failed\n", path, c.name, extra);
            continue;
        }
        const PixelStats s =
            analyze(static_cast<const uint8_t*>(mapped.pData),
                    static_cast<int>(mapped.RowPitch), kWidth, kHeight, RECT{0, 84, 512, 118});
        g.context->Unmap(t.staging.Get(), 0);
        nonwhite_by_item[this_index] = s.nonwhite;
        if (c.coverage_judged
                ? print_ink_item_with(path, c.name, extra, s, coverage_reason(s))
                : print_line_item(path, c.name, extra, s))
            ++failed;
    }
    out("MODE=%s COVERAGE integer_2px_nonwhite=%llu integer_1px_nonwhite=%llu"
        " half_pixel_aa_nonwhite=%llu half_pixel_aliased_nonwhite=%llu"
        " aa_path=%s\n", path, nonwhite_by_item[0], nonwhite_by_item[1],
        nonwhite_by_item[2], nonwhite_by_item[3],
        nonwhite_by_item[2] > kMinDarkPixels ? "paints_ink" : "paints_nothing");
    out("MODE=%s SUMMARY items=%d failed=%d x=8..240 rows=y100(int) y100.5(half)"
        " judge=dark_run_or_partial_coverage aa=per_primitive_vs_aliased\n", path,
        static_cast<int>(ARRAYSIZE(cases)), failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v4 diagnostic modes. Additive: the v1/v2/v3 modes and their output lines are
// unchanged.
//
// Device state when these were added: a 64x64 D2D FillRectangle and a 1x1
// bitmap brush filled correctly, while a 1px D2D rectangle stroke and
// DrawTextLayout produced a single-colour readback with no ink; GDI text on the
// same device passed, the same exe passed through WARP, and the A8 contract
// (Clear, PS with and without blending, typed UAV store then SRV sample)
// passed 5/5. So A8 store, A8 blend and A8 sample work, and the open questions
// are the upload path, the render-target-to-SRV path, and which D2D primitive
// families need the coverage rasterizer.
//
//   --mode a8-upload    UpdateSubresource of {0,64,128,255} into a 4x4
//                       R8_UNORM (and A8_UNORM when the UMD accepts it)
//                       texture: raw bytes read back, then the same texture
//                       sampled through the default SRV twice, once with the
//                       PS replicating the stored channel into RGB and once
//                       with the PS forcing XYZ to zero and writing the stored
//                       channel into alpha (the (ZERO,ZERO,ZERO,R) shape;
//                       D3D11 has no component mapping on an SRV).
//                       Answers "does an 8-bit upload land" separately from the
//                       typed UAV store that already worked.
//   --mode rt-to-srv    one R8_UNORM texture used as render target and then as
//                       SRV in the same frame: PS 0.5 -> 128 in the R8 target
//                       -> sampled -> 128 in the BGRA target. That is the shape
//                       of a D2D coverage / glyph mask.
//   --mode d2d-aa-modes six D2D primitives, each on its own target and readback:
//                       AA and aliased 1px stroke, AA triangle fill, AA ellipse
//                       fill, and a 1px half-pixel line AA and aliased. A
//                       primitive that needs partial coverage is compared with
//                       the same primitive that does not.
//   --mode text-paths   six glyph paths, each on its own target and readback:
//                       solid brush, bitmap brush, aliased text, a direct
//                       DrawGlyphRun, and a GRAYSCALE draw into an
//                       ALPHA_MODE_IGNORE and an ALPHA_MODE_PREMULTIPLIED
//                       target.
//
// Items keep the v2 rule set: judged by presence of the expected pixels, with an
// expected and an actual number on every line. A mode failure only changes the
// exit code and SUMMARY_MODES.

constexpr int kUploadSize = 4;
constexpr int kRtSize = 8;
constexpr int kTexelTolerance = 2;

const char* fmt_name(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
        case DXGI_FORMAT_A8_UNORM: return "A8_UNORM";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        default: return "other";
    }
}

int int_diff(int a, int b) { return a > b ? a - b : b - a; }

struct SmallRead {
    bool ok = false;
    HRESULT hr_map = E_FAIL;
    int pitch = 0;
    std::vector<uint8_t> bytes;
};

bool small_texture(const char* path, ID3D11Device* device, DXGI_FORMAT fmt, int size,
                   UINT bind, ComPtr<ID3D11Texture2D>& tex,
                   ComPtr<ID3D11Texture2D>& staging) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(size);
    desc.Height = static_cast<UINT>(size);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind;
    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &tex);
    out("MODE=%s stage=create_texture fmt=%s size=%dx%d bind=0x%x hr=0x%08lx\n", path,
        fmt_name(fmt), size, size, bind, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    out("MODE=%s stage=texture_desc fmt=%s size=%dx%d mip=1 array=1 sample=1 usage=DEFAULT"
        " bind=0x%x\n", path, fmt_name(fmt), size, size, bind);
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    const HRESULT hr_staging = device->CreateTexture2D(&staging_desc, nullptr, &staging);
    out("MODE=%s stage=create_staging fmt=%s hr=0x%08lx\n", path, fmt_name(fmt),
        static_cast<unsigned long>(hr_staging));
    return SUCCEEDED(hr_staging);
}

// Copy to staging, Flush, Map(READ) and keep the bytes. Map(READ) is the GPU
// completion point, exactly as in target_map; there is no separate fence.
SmallRead small_read(const char* path, ID3D11DeviceContext* context, ID3D11Texture2D* tex,
                     ID3D11Texture2D* staging, int size, int bytes_per_pixel) {
    SmallRead r;
    context->CopyResource(staging, tex);
    context->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    r.hr_map = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    out("MODE=%s stage=map_read size=%dx%d bpp=%d row_pitch=%u hr=0x%08lx\n", path, size,
        size, bytes_per_pixel, mapped.RowPitch, static_cast<unsigned long>(r.hr_map));
    if (FAILED(r.hr_map)) return r;
    r.pitch = static_cast<int>(mapped.RowPitch);
    r.bytes.assign(static_cast<size_t>(r.pitch) * static_cast<size_t>(size), 0);
    memcpy(r.bytes.data(), mapped.pData, r.bytes.size());
    context->Unmap(staging, 0);
    r.ok = true;
    return r;
}

// Draw state for one fullscreen triangle into a square target of `size` pixels.
// Culling off, no depth, blending off: the cases must fail on the value path and
// on nothing else.
bool small_pipeline(const char* path, Gpu& g, int size, ID3D11VertexShader* vs) {
    D3D11_RASTERIZER_DESC raster_desc{};
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_NONE;
    raster_desc.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    HRESULT hr = g.device->CreateRasterizerState(&raster_desc, &raster);
    out("MODE=%s stage=create_rasterizer_state cull=none hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;

    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = FALSE;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    const HRESULT hr_blend = g.device->CreateBlendState(&blend_desc, &blend);
    out("MODE=%s stage=create_blend_state name=off hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_blend));
    if (FAILED(hr_blend)) return false;

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<FLOAT>(size);
    viewport.Height = static_cast<FLOAT>(size);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    g.context->RSSetViewports(1, &viewport);
    g.context->RSSetState(raster.Get());
    g.context->OMSetBlendState(blend.Get(), blend_factor, 0xffffffff);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs, nullptr, 0);
    return true;
}

void format_bgra_list(char* buf, size_t cap, const Rgba* v, int count) {
    size_t used = 0;
    buf[0] = 0;
    for (int i = 0; i < count; ++i) {
        if (used + 24 >= cap) break;
        const int n = _snprintf_s(buf + used, cap - used, _TRUNCATE,
                                  i ? "|%d,%d,%d,%d" : "%d,%d,%d,%d", v[i].b, v[i].g, v[i].r,
                                  v[i].a);
        if (n <= 0) break;
        used += static_cast<size_t>(n);
    }
}

// Per-texel compare with the expected and the actual vector on one line, plus
// one TEXEL line per mismatching texel so a single bad texel is locatable.
const char* print_texel_item(const char* mode, const char* item, const char* extra,
                             const Rgba* want, const Rgba* got, int count, int tolerance) {
    int bad = 0;
    for (int i = 0; i < count; ++i) {
        if (int_diff(want[i].b, got[i].b) > tolerance ||
            int_diff(want[i].g, got[i].g) > tolerance ||
            int_diff(want[i].r, got[i].r) > tolerance ||
            int_diff(want[i].a, got[i].a) > tolerance)
            ++bad;
    }
    char want_text[512] = "none";
    char got_text[512] = "none";
    format_bgra_list(want_text, sizeof(want_text), want, count);
    format_bgra_list(got_text, sizeof(got_text), got, count);
    const char* reason = bad ? "value_mismatch" : nullptr;
    out("MODE=%s ITEM=%s%s RESULT=%s texels=%d mismatches=%d tolerance=%d expected_bgra=%s"
        " actual_bgra=%s reason=%s\n", mode, item, extra, reason ? "FAIL" : "PASS", count,
        bad, tolerance, want_text, got_text, reason ? reason : "ok");
    for (int i = 0; i < count; ++i) {
        if (int_diff(want[i].b, got[i].b) <= tolerance &&
            int_diff(want[i].g, got[i].g) <= tolerance &&
            int_diff(want[i].r, got[i].r) <= tolerance &&
            int_diff(want[i].a, got[i].a) <= tolerance)
            continue;
        out("MODE=%s TEXEL item=%s index=%d expected_bgra=%d,%d,%d,%d"
            " actual_bgra=%d,%d,%d,%d\n", mode, item, i, want[i].b, want[i].g, want[i].r,
            want[i].a, got[i].b, got[i].g, got[i].r, got[i].a);
    }
    if (reason) ++g_failures;
    return reason;
}

// Whole-surface colour compare: expected one BGRA value for every texel, actual
// reported as the per-channel min/max so a uniform wrong value is visible.
const char* print_plane_item(const char* mode, const char* item, const char* extra,
                             const SmallRead& r, int size, Rgba want, int tolerance) {
    int bad = 0;
    int lo[4] = {255, 255, 255, 255};
    int hi[4] = {0, 0, 0, 0};
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = r.bytes.data() + static_cast<size_t>(y) * r.pitch;
        for (int x = 0; x < size; ++x) {
            const int c[4] = {row[x * 4 + 0], row[x * 4 + 1], row[x * 4 + 2], row[x * 4 + 3]};
            for (int k = 0; k < 4; ++k) {
                if (c[k] < lo[k]) lo[k] = c[k];
                if (c[k] > hi[k]) hi[k] = c[k];
            }
            if (int_diff(c[0], want.b) > tolerance || int_diff(c[1], want.g) > tolerance ||
                int_diff(c[2], want.r) > tolerance || int_diff(c[3], want.a) > tolerance)
                ++bad;
        }
    }
    const char* reason = bad ? "value_mismatch" : nullptr;
    out("MODE=%s ITEM=%s%s RESULT=%s texels=%d mismatches=%d tolerance=%d"
        " expected_bgra=%d,%d,%d,%d actual_min_bgra=%d,%d,%d,%d actual_max_bgra=%d,%d,%d,%d"
        " reason=%s\n", mode, item, extra, reason ? "FAIL" : "PASS", size * size, bad,
        tolerance, want.b, want.g, want.r, want.a, lo[0], lo[1], lo[2], lo[3], hi[0], hi[1],
        hi[2], hi[3], reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

// Single-channel plane compare for an R8/A8 texture read back directly.
const char* print_scalar_item(const char* mode, const char* item, const char* extra,
                              const SmallRead& r, int size, unsigned want, int tolerance) {
    unsigned lo = 255;
    unsigned hi = 0;
    int bad = 0;
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = r.bytes.data() + static_cast<size_t>(y) * r.pitch;
        for (int x = 0; x < size; ++x) {
            const unsigned v = row[x];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            if (int_diff(static_cast<int>(v), static_cast<int>(want)) > tolerance) ++bad;
        }
    }
    const char* reason = bad ? "value_mismatch" : nullptr;
    out("MODE=%s ITEM=%s%s RESULT=%s texels=%d mismatches=%d expected=%u tolerance=%d"
        " actual_min=%u actual_max=%u reason=%s\n", mode, item, extra,
        reason ? "FAIL" : "PASS", size * size, bad, want, tolerance, lo, hi,
        reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

// The identity view of an R8_UNORM texture hands the shader (v,0,0,1) and the
// identity view of an A8_UNORM texture hands it (0,0,0,v), so the meaningful
// channel differs per format; the shaders are separate per format so the
// expected value stays honest instead of a max(r,a) that would read the
// constant alpha of the R8 view.
//
// D3D11 has no component mapping on a shader resource view: the
// Shader4ComponentMapping field belongs to D3D12's D3D12_SHADER_RESOURCE_VIEW_DESC,
// and D3D11_SHADER_RESOURCE_VIEW_DESC has only Format / ViewDimension / the
// per-dimension union (the compiler rejects the field). So the (ZERO,ZERO,ZERO,R)
// shape is produced in the pixel shader from the identity view: the value the
// view hands the shader is what the readback must then show in the target
// alpha channel, with RGB forced to zero. The two shader families below are
// exactly that pair, and the item names say which shape each one measures.
const char* kUploadPsReplicateR =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float4 s = src.Load(int3(int2(pos.xy), 0));\n"
    "    float v = s.r;\n"
    "    return float4(v, v, v, 1.0);\n"
    "}\n";

const char* kUploadPsReplicateA =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float4 s = src.Load(int3(int2(pos.xy), 0));\n"
    "    float v = s.a;\n"
    "    return float4(v, v, v, 1.0);\n"
    "}\n";

// (ZERO,ZERO,ZERO,R) output shape: x/y/z forced to 0, the sampled value in
// alpha only. A readback of (0,0,0,v) proves the value survived the move to the
// alpha channel; anything else shows what the SRV actually handed the shader.
const char* kUploadPsAlphaR =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float4 s = src.Load(int3(int2(pos.xy), 0));\n"
    "    return float4(0.0, 0.0, 0.0, s.r);\n"
    "}\n";

const char* kUploadPsAlphaA =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float4 s = src.Load(int3(int2(pos.xy), 0));\n"
    "    return float4(0.0, 0.0, 0.0, s.a);\n"
    "}\n";

// first-instanced: the first draw of a process is an instanced draw whose
// per-instance attribute arrives through Map(WRITE_DISCARD) right before the
// draw -- the shape D2D uses for a glyph run (DrawIndexedInstanced, count=6,
// instances=N, per-instance integer attributes). Seven instances each cover a
// 1/7 vertical band, and instance i carries (0xDEADBEE0+i, i), so the shader
// only paints band i black when it reads that instance's own pair: zero data
// leaves the cleared white target, and a shifted/stale read paints the wrong
// band or nothing. Per-band ink therefore shows exactly which instances
// arrived.
//   D2D_FIRST_INST_VERTEX=1        per-vertex attribute, 1 instance (band 0)
//   D2D_FIRST_INST_BLACK=1         VS ignores the attribute (pipeline control)
//   D2D_FIRST_INST_STATIC=1        immutable instance buffer with the same data
//   D2D_FIRST_INST_FLUSH=1         extra context->Flush() between Unmap and Draw
//   D2D_FIRST_INST_NOOVERWRITE=1   DEFAULT buffer + Map(WRITE_NO_OVERWRITE)
//   D2D_FIRST_INST_TWICE=1         two Map(WRITE_DISCARD) draws, one per target
const char* kFirstInstVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSInst { uint4 flags : INSTANCE; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i, VSInst s) {\n"
    "    VSOut o;\n"
    "    float band = (float)s.flags.y;\n"
    "    float cx = -1.0 + 2.0 * (band + 0.5) / 7.0;\n"
    "    o.pos = float4(i.pos.x / 7.0 + cx, i.pos.y, 0.0, 1.0);\n"
    "    float miss = (s.flags.x == (0xDEADBEE0u + s.flags.y)) ? 0.0 : 1.0;\n"
    "    o.col = float4(miss, miss, miss, 1.0);\n"
    "    return o; }\n";

const char* kFirstInstXonlyVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSInst { uint4 flags : INSTANCE; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i, VSInst s, uint iid : SV_InstanceID) {\n"
    "    VSOut o; float band = (float)iid;\n"
    "    float cx = -1.0 + 2.0 * (band + 0.5) / 7.0;\n"
    "    o.pos = float4(i.pos.x / 7.0 + cx, i.pos.y, 0.0, 1.0);\n"
    "    float miss = (s.flags.x == 0xDEADBEE0u) ? 0.0 : 1.0;\n"
    "    o.col = float4(miss, miss, miss, 1.0); return o; }\n";

const char* kFirstInstVertexVsSource =
    "struct VSIn { float2 pos : POSITION; uint4 flags : COLOR0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o;\n"
    "    float cx = -1.0 + 1.0 / 7.0;\n"
    "    o.pos = float4(i.pos.x / 7.0 + cx, i.pos.y, 0.0, 1.0);\n"
    "    float miss = (i.flags.x == 0xDEADBEE0u) ? 0.0 : 1.0;\n"
    "    o.col = float4(miss, miss, miss, 1.0);\n"
    "    return o; }\n";

const char* kFirstInstBlackVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f);\n"
    "    o.col = float4(0.0, 0.0, 0.0, 1.0); return o; }\n";

const char* kFirstInstPsSource =
    "float4 main(float4 p : SV_POSITION, float4 c : COLOR0) : SV_Target { return c; }\n";

int run_first_instanced(bool warp, bool debug_layer) {
    const char* path = "first-instanced";
    const int kSize = 256;
    const bool vertex_mode = getenv("D2D_FIRST_INST_VERTEX") != nullptr;
    const bool black_control = getenv("D2D_FIRST_INST_BLACK") != nullptr;
    const bool static_inst = getenv("D2D_FIRST_INST_STATIC") != nullptr;
    const bool flush_after_map = getenv("D2D_FIRST_INST_FLUSH") != nullptr;
    const bool no_overwrite = getenv("D2D_FIRST_INST_NOOVERWRITE") != nullptr;
    const bool twice = getenv("D2D_FIRST_INST_TWICE") != nullptr;
    const bool xonly = getenv("D2D_FIRST_INST_XONLY") != nullptr;
    const UINT instances = vertex_mode ? 1u : 7u;

    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    out("MODE=%s CASE=first_draw stage=begin vertex=%d black=%d static=%d flush=%d"
        " nooverwrite=%d twice=%d instances=%u\n", path, vertex_mode ? 1 : 0,
        black_control ? 1 : 0, static_inst ? 1 : 0, flush_after_map ? 1 : 0,
        no_overwrite ? 1 : 0, twice ? 1 : 0, instances);

    const char* used = nullptr;
    const char* vs_src = black_control ? kFirstInstBlackVsSource
                                       : (xonly ? kFirstInstXonlyVsSource
                                                : (vertex_mode ? kFirstInstVertexVsSource
                                                               : kFirstInstVsSource));
    ComPtr<ID3DBlob> vsb;
    ComPtr<ID3DBlob> psb;
    HRESULT hr = a8_compile(path, "fi_vs", vs_src, "vs_4_0", "vs_4_0", &vsb, &used);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "fi_ps", kFirstInstPsSource, "ps_4_0", "ps_4_0", &psb, &used);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr,
                                      &vs);
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr,
                                         &ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed\n", path);
        return 2;
    }

    const float quad[6][2] = {{-1.0f, -1.0f}, {0.0f, 1.0f}, {-1.0f, 1.0f},
                              {-1.0f, -1.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}};
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = vertex_mode ? 24u * 6u : sizeof(quad);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    std::vector<uint8_t> vb_bytes(bd.ByteWidth, 0);
    if (vertex_mode) {
        for (int i = 0; i < 6; ++i) {
            float* p = reinterpret_cast<float*>(vb_bytes.data() + i * 24);
            p[0] = quad[i][0];
            p[1] = quad[i][1];
            uint32_t* f = reinterpret_cast<uint32_t*>(vb_bytes.data() + i * 24 + 8);
            f[0] = 0xDEADBEE0u;
        }
    } else {
        memcpy(vb_bytes.data(), quad, sizeof(quad));
    }
    D3D11_SUBRESOURCE_DATA binit{};
    binit.pSysMem = vb_bytes.data();
    ComPtr<ID3D11Buffer> vb;
    hr = g.device->CreateBuffer(&bd, &binit, &vb);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vb_create_failed\n", path);
        return 2;
    }
    const uint16_t indices[6] = {0, 1, 2, 3, 4, 5};
    D3D11_BUFFER_DESC id{};
    id.ByteWidth = sizeof(indices);
    id.Usage = D3D11_USAGE_IMMUTABLE;
    id.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA iinit{};
    iinit.pSysMem = indices;
    ComPtr<ID3D11Buffer> ib;
    hr = g.device->CreateBuffer(&id, &iinit, &ib);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ib_create_failed\n", path);
        return 2;
    }

    std::vector<uint32_t> inst_data(4u * instances, 0u);
    for (UINT k = 0; k < instances; ++k) {
        inst_data[4u * k + 0] = 0xDEADBEE0u + k;
        inst_data[4u * k + 1] = k;
    }
    const bool immutable_inst = static_inst || vertex_mode;
    D3D11_BUFFER_DESC ibd{};
    ibd.ByteWidth = static_cast<UINT>(inst_data.size() * sizeof(uint32_t));
    ibd.Usage = immutable_inst ? D3D11_USAGE_IMMUTABLE
                               : (no_overwrite ? D3D11_USAGE_DEFAULT : D3D11_USAGE_DYNAMIC);
    ibd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    ibd.CPUAccessFlags = (immutable_inst || no_overwrite) ? 0u : D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA iinst{};
    iinst.pSysMem = inst_data.data();
    ComPtr<ID3D11Buffer> inst;
    hr = g.device->CreateBuffer(&ibd, (immutable_inst || no_overwrite) ? &iinst : nullptr,
                                &inst);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=inst_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elems[2];
    elems[0] = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    if (vertex_mode) {
        elems[1] = {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_UINT, 0, 8,
                    D3D11_INPUT_PER_VERTEX_DATA, 0};
    } else {
        elems[1] = {"INSTANCE", 0, DXGI_FORMAT_R32G32B32A32_UINT, 1, 0,
                    D3D11_INPUT_PER_INSTANCE_DATA, 1};
    }
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(elems, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(),
                                     &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=layout_create_failed\n", path);
        return 2;
    }

    D3D11_RASTERIZER_DESC rs{};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rs_state;
    hr = g.device->CreateRasterizerState(&rs, &rs_state);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rs_create_failed\n", path);
        return 2;
    }

    struct TargetPair {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11Texture2D> staging;
        ComPtr<ID3D11RenderTargetView> rtv;
    };
    auto make_target = [&](TargetPair& tp) {
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kSize,
                           D3D11_BIND_RENDER_TARGET, tp.tex, tp.staging))
            return false;
        return SUCCEEDED(g.device->CreateRenderTargetView(tp.tex.Get(), nullptr, &tp.rtv));
    };
    TargetPair t1;
    TargetPair t2;
    if (!make_target(t1) || (twice && !make_target(t2))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kSize),
                            static_cast<float>(kSize), 0.0f, 1.0f};
    const UINT stride_vb = vertex_mode ? 24u : 8u;
    const UINT stride_inst = 16u;
    const UINT offsets[2] = {0, 0};
    auto set_pipeline = [&]() {
        g.context->IASetInputLayout(layout.Get());
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        g.context->RSSetViewports(1, &vp);
        g.context->RSSetState(rs_state.Get());
        g.context->VSSetShader(vs.Get(), nullptr, 0);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* vbs[2] = {vb.Get(), vertex_mode ? nullptr : inst.Get()};
        const UINT strides[2] = {stride_vb, stride_inst};
        g.context->IASetVertexBuffers(0, vertex_mode ? 1u : 2u, vbs, strides, offsets);
    };

    int items = 0;
    int failed = 0;
    // Draws the bands into `tp` after `map_kind` (0 none, 1 discard, 2 no-overwrite)
    auto draw_into = [&](TargetPair& tp, int map_kind, const char* tag) {
        ID3D11RenderTargetView* rtvs[1] = {tp.rtv.Get()};
        g.context->OMSetRenderTargets(1, rtvs, nullptr);
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        g.context->ClearRenderTargetView(tp.rtv.Get(), white);
        set_pipeline();
        if (!immutable_inst) {
            D3D11_MAPPED_SUBRESOURCE m{};
            const D3D11_MAP kind = map_kind == 2 ? D3D11_MAP_WRITE_NO_OVERWRITE
                                                 : D3D11_MAP_WRITE_DISCARD;
            hr = g.context->Map(inst.Get(), 0, kind, 0, &m);
            if (FAILED(hr)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s_map RESULT=FAIL reason=map_failed hr=0x%08lx\n", path,
                    tag, static_cast<unsigned long>(hr));
                return;
            }
            memcpy(m.pData, inst_data.data(), inst_data.size() * sizeof(uint32_t));
            g.context->Unmap(inst.Get(), 0);
            out("MODE=%s CASE=%s stage=mapped kind=%s\n", path, tag,
                map_kind == 2 ? "no_overwrite" : "discard");
            if (flush_after_map) {
                out("MODE=%s CASE=%s stage=flush_after_map\n", path, tag);
                g.context->Flush();
            }
        }
        out("MODE=%s CASE=%s stage=draw\n", path, tag);
        g.context->DrawIndexedInstanced(6, instances, 0, 0, 0);
    };

    auto report = [&](TargetPair& tp, const char* tag) {
        const SmallRead back = small_read(path, g.context.Get(), tp.tex.Get(), tp.staging.Get(),
                                          kSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, tag);
            return;
        }
        dump_ppm(tag, back.bytes.data(), back.pitch, kSize, kSize);
        unsigned long long total_dark = 0;
        for (int b = 0; b < 7; ++b) {
            const int x0 = (kSize * b) / 7;
            const int x1 = (kSize * (b + 1)) / 7;
            const PixelStats s = analyze(back.bytes.data(), back.pitch, kSize, kSize,
                                         RECT{x0, 0, x1, kSize});
            total_dark += s.dark;
            char name[64];
            _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_band%d", tag, b);
            char extra[96];
            _snprintf_s(extra, sizeof(extra), _TRUNCATE, " region=%d,0,%d,%d", x0, x1, kSize);
            print_ink_item(path, name, extra, s);
            ++items;
        }
        out("MODE=%s ITEM=%s_total dark_pixel_count=%llu of=%d\n", path, tag, total_dark,
            kSize * kSize);
    };

    if (twice) {
        draw_into(t1, 1, "first");
        draw_into(t2, 1, "second");
        report(t1, "first");
        report(t2, "second");
    } else {
        draw_into(t1, no_overwrite ? 2 : (immutable_inst ? 0 : 1), "first");
        report(t1, "first");
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// atlas-in-batch: the first use of a resource created/updated while a batch is
// already open. D2D's glyph path keeps the coverage bits in a uint buffer (t0)
// and the LUT/atlas in a 2D texture (t1); both are filled per glyph run, and a
// draw that samples them can come before the fill is visible. This mode
// reproduces the shape with plain D3D11 and a sentinel: the shaded output is
// black only when the sampled value equals the sentinel, so a missing resource
// (which fetches 0) shows as white and is caught instead of passing as black.
//   <kind>_before_pass        resources exist before the pass          (control)
//   <kind>_mid_pass           second resource created after the first draw
//   <kind>_mid_pass_prefetch  same + context->Flush() after the create
//   buf_mid_pass_update       second buffer pre-created, UpdateSubresource mid-pass
const char* kAtlasBatchVsSource =
    "struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f); o.uv = i.uv;\n"
    "    return o; }\n";

const char* kAtlasBatchPsTexSource =
    "Texture2D t0 : register(t0);\n"
    "SamplerState s0 : register(s0);\n"
    "float4 main(float4 p : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target {\n"
    "    float s = t0.Sample(s0, uv).r;\n"
    "    float miss = step(0.02, abs(s - 0.25098));\n"
    "    return float4(miss, miss, miss, 1.0);\n"
    "}\n";

const char* kAtlasBatchPsBufSource =
    "Buffer<uint> b0 : register(t0);\n"
    "float4 main(float4 p : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target {\n"
    "    uint idx = (uint)(uv.x * 63.0);\n"
    "    uint v = b0.Load(idx);\n"
    "    float miss = (v == 0xDEADBEEFu) ? 0.0 : 1.0;\n"
    "    return float4(miss, miss, miss, 1.0);\n"
    "}\n";

static bool atlas_make_sentinel_texture(const char* path, ID3D11Device* dev, const char* label,
                                        int size, ComPtr<ID3D11Texture2D>& tex,
                                        ComPtr<ID3D11ShaderResourceView>& srv) {
    std::vector<uint8_t> px(static_cast<size_t>(size) * static_cast<size_t>(size) * 4u, 64);
    for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = static_cast<UINT>(size);
    d.Height = static_cast<UINT>(size);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = px.data();
    init.SysMemPitch = static_cast<UINT>(size * 4);
    const HRESULT hr = dev->CreateTexture2D(&d, &init, &tex);
    out("MODE=%s stage=create_texture label=%s size=%d sentinel=0.25098 hr=0x%08lx\n", path,
        label, size, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    const HRESULT hrv = dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    out("MODE=%s stage=create_srv label=%s hr=0x%08lx\n", path, label,
        static_cast<unsigned long>(hrv));
    return SUCCEEDED(hrv);
}

// initial=true fills the buffer with the sentinel at create time; otherwise it
// starts zeroed and the caller updates it mid-pass.
static bool atlas_make_uint_buffer(const char* path, ID3D11Device* dev, const char* label,
                                   bool initial, ComPtr<ID3D11Buffer>& buf,
                                   ComPtr<ID3D11ShaderResourceView>& srv) {
    std::vector<uint32_t> data(64, initial ? 0xDEADBEEFu : 0u);
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = static_cast<UINT>(data.size() * sizeof(uint32_t));
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = data.data();
    const HRESULT hr = dev->CreateBuffer(&bd, &init, &buf);
    out("MODE=%s stage=create_buffer label=%s bytes=%u sentinel=%s hr=0x%08lx\n", path, label,
        bd.ByteWidth, initial ? "yes" : "zeroed", static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = static_cast<UINT>(data.size());
    const HRESULT hrv = dev->CreateShaderResourceView(buf.Get(), &sd, &srv);
    out("MODE=%s stage=create_buffer_srv label=%s hr=0x%08lx\n", path, label,
        static_cast<unsigned long>(hrv));
    return SUCCEEDED(hrv);
}

int run_atlas_in_batch(bool warp, bool debug_layer) {
    const char* path = "atlas-in-batch";
    const int kSize = 256;
    const int kTexSize = 4;
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* used = nullptr;
    ComPtr<ID3DBlob> vsb;
    ComPtr<ID3DBlob> pstexb;
    ComPtr<ID3DBlob> psbufb;
    HRESULT hr = a8_compile(path, "atlas_vs", kAtlasBatchVsSource, "vs_4_0", "vs_4_0", &vsb,
                            &used);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "atlas_ps_tex", kAtlasBatchPsTexSource, "ps_4_0", "ps_4_0",
                        &pstexb, &used);
    }
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "atlas_ps_buf", kAtlasBatchPsBufSource, "ps_4_0", "ps_4_0",
                        &psbufb, &used);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_tex;
    ComPtr<ID3D11PixelShader> ps_buf;
    hr = g.device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr,
                                      &vs);
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(pstexb->GetBufferPointer(), pstexb->GetBufferSize(),
                                         nullptr, &ps_tex);
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(psbufb->GetBufferPointer(), psbufb->GetBufferSize(),
                                         nullptr, &ps_buf);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed\n", path);
        return 2;
    }
    const D3D11_INPUT_ELEMENT_DESC elems[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(elems, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(),
                                     &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=layout_create_failed\n", path);
        return 2;
    }

    struct V { float x, y, u, v; };
    const V verts[12] = {
        {-1.0f, -1.0f, 0.0f, 1.0f}, {-1.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 1.0f, 0.0f},
        {-1.0f, -1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 1.0f, 0.0f}, {0.0f, -1.0f, 1.0f, 1.0f},
        {0.0f, -1.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f, 0.0f},
        {0.0f, -1.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 0.0f}, {1.0f, -1.0f, 1.0f, 1.0f},
    };
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(verts);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA binit{};
    binit.pSysMem = verts;
    ComPtr<ID3D11Buffer> vb;
    hr = g.device->CreateBuffer(&bd, &binit, &vb);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vb_create_failed\n", path);
        return 2;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    hr = g.device->CreateSamplerState(&sd, &sampler);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=sampler_create_failed\n", path);
        return 2;
    }

    const UINT stride = sizeof(V);
    const UINT offset = 0;
    int items = 0;
    int failed = 0;
    // mode: 0 = both before pass, 1 = second created mid-pass, 2 = create+Flush,
    //       3 = second buffer pre-created zeroed then UpdateSubresource mid-pass
    auto run_case = [&](const char* name, bool is_buffer, int mode) {
        ComPtr<ID3D11Texture2D> tex_a;
        ComPtr<ID3D11ShaderResourceView> srv_a;
        ComPtr<ID3D11Texture2D> tex_b;
        ComPtr<ID3D11ShaderResourceView> srv_b;
        ComPtr<ID3D11Buffer> buf_a;
        ComPtr<ID3D11Buffer> buf_b;
        ComPtr<ID3D11ShaderResourceView> bsrv_a;
        ComPtr<ID3D11ShaderResourceView> bsrv_b;
        const bool ok_a = is_buffer
            ? atlas_make_uint_buffer(path, g.device.Get(), "buf_a", true, buf_a, bsrv_a)
            : atlas_make_sentinel_texture(path, g.device.Get(), "tex_a", kTexSize, tex_a, srv_a);
        if (!ok_a) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=res_a_create_failed\n", path, name);
            return;
        }
        if (mode == 0 || mode == 3) {
            const bool ok_b = is_buffer
                ? atlas_make_uint_buffer(path, g.device.Get(), "buf_b_pre", mode == 0,
                                         buf_b, bsrv_b)
                : atlas_make_sentinel_texture(path, g.device.Get(), "tex_b_pre", kTexSize,
                                              tex_b, srv_b);
            if (!ok_b) {
                ++failed;
                ++g_failures;
                out("MODE=%s CASE=%s RESULT=FAIL reason=res_b_pre_create_failed\n", path, name);
                return;
            }
        }

        ComPtr<ID3D11Texture2D> target;
        ComPtr<ID3D11Texture2D> staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kSize,
                           D3D11_BIND_RENDER_TARGET, target, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=target_create_failed\n", path, name);
            return;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        hr = g.device->CreateRenderTargetView(target.Get(), nullptr, &rtv);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=rtv_create_failed\n", path, name);
            return;
        }
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        g.context->OMSetRenderTargets(1, rtvs, nullptr);
        const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kSize),
                                static_cast<float>(kSize), 0.0f, 1.0f};
        g.context->RSSetViewports(1, &vp);
        g.context->IASetInputLayout(layout.Get());
        g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->VSSetShader(vs.Get(), nullptr, 0);
        g.context->PSSetShader(is_buffer ? ps_buf.Get() : ps_tex.Get(), nullptr, 0);
        g.context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        g.context->ClearRenderTargetView(rtv.Get(), white);

        out("MODE=%s CASE=%s kind=%s mode=%d stage=draw_left\n", path, name,
            is_buffer ? "buffer" : "texture", mode);
        ID3D11ShaderResourceView* srvs_a[1] = {is_buffer ? bsrv_a.Get() : srv_a.Get()};
        g.context->PSSetShaderResources(0, 1, srvs_a);
        g.context->Draw(6, 0);

        if (mode != 0) {
            out("MODE=%s CASE=%s stage=fill_mid_batch\n", path, name);
            if (mode == 3) {
                std::vector<uint32_t> data(64, 0xDEADBEEFu);
                g.context->UpdateSubresource(buf_b.Get(), 0, nullptr, data.data(), 0, 0);
            } else {
                const bool ok_b = is_buffer
                    ? atlas_make_uint_buffer(path, g.device.Get(), "buf_b_mid", true,
                                             buf_b, bsrv_b)
                    : atlas_make_sentinel_texture(path, g.device.Get(), "tex_b_mid", kTexSize,
                                                  tex_b, srv_b);
                if (!ok_b) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s CASE=%s RESULT=FAIL reason=res_b_mid_create_failed\n", path,
                        name);
                    return;
                }
            }
            if (mode == 2) {
                out("MODE=%s CASE=%s stage=flush_after_fill\n", path, name);
                g.context->Flush();
            }
        }
        out("MODE=%s CASE=%s stage=draw_right\n", path, name);
        ID3D11ShaderResourceView* srvs_b[1] = {is_buffer ? bsrv_b.Get() : srv_b.Get()};
        g.context->PSSetShaderResources(0, 1, srvs_b);
        g.context->Draw(6, 6);

        const SmallRead back = small_read(path, g.context.Get(), target.Get(), staging.Get(),
                                          kSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s CASE=%s RESULT=FAIL reason=map_read_failed\n", path, name);
            return;
        }
        dump_ppm(name, back.bytes.data(), back.pitch, kSize, kSize);
        const PixelStats left = analyze(back.bytes.data(), back.pitch, kSize, kSize,
                                        RECT{0, 0, kSize / 2, kSize});
        const PixelStats right = analyze(back.bytes.data(), back.pitch, kSize, kSize,
                                         RECT{kSize / 2, 0, kSize, kSize});
        char extra[160];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE, " case=%s kind=%s mode=%d region=0,0,%d,%d",
                    name, is_buffer ? "buffer" : "texture", mode, kSize / 2, kSize);
        print_ink_item(path, "left_pre_resource", extra, left);
        ++items;
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " case=%s kind=%s mode=%d region=%d,0,%d,%d", name,
                    is_buffer ? "buffer" : "texture", mode, kSize / 2, kSize, kSize);
        const unsigned long long before = g_failures;
        print_ink_item(path, "right_new_resource", extra, right);
        ++items;
        if (g_failures != before) ++failed;
    };

    run_case("tex_before_pass", false, 0);
    run_case("tex_mid_pass", false, 1);
    run_case("tex_mid_pass_prefetch", false, 2);
    run_case("buf_before_pass", true, 0);
    run_case("buf_mid_pass", true, 1);
    run_case("buf_mid_pass_update", true, 3);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
// Mode 5: does UpdateSubresource into an 8-bit texture land, and does the value
// reach a shader through the default SRV in both output shapes?
int run_a8_upload(bool warp, bool debug_layer) {
    const char* path = "a8-upload";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_replicate_r_blob, ps_replicate_a_blob, ps_alpha_r_blob,
        ps_alpha_a_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "upload_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "upload_ps_replicate_r", kUploadPsReplicateR, "ps_5_0",
                        "ps_4_0", ps_replicate_r_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "upload_ps_replicate_a", kUploadPsReplicateA, "ps_5_0",
                        "ps_4_0", ps_replicate_a_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "upload_ps_alpha_r", kUploadPsAlphaR, "ps_5_0", "ps_4_0",
                        ps_alpha_r_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "upload_ps_alpha_a", kUploadPsAlphaA, "ps_5_0", "ps_4_0",
                        ps_alpha_a_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_replicate_r;
    ComPtr<ID3D11PixelShader> ps_replicate_a;
    ComPtr<ID3D11PixelShader> ps_alpha_r;
    ComPtr<ID3D11PixelShader> ps_alpha_a;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_replicate_r_blob->GetBufferPointer(),
                                         ps_replicate_r_blob->GetBufferSize(), nullptr,
                                         &ps_replicate_r);
        out("MODE=%s stage=create_ps_replicate_r hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_replicate_a_blob->GetBufferPointer(),
                                         ps_replicate_a_blob->GetBufferSize(), nullptr,
                                         &ps_replicate_a);
        out("MODE=%s stage=create_ps_replicate_a hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_alpha_r_blob->GetBufferPointer(),
                                         ps_alpha_r_blob->GetBufferSize(), nullptr,
                                         &ps_alpha_r);
        out("MODE=%s stage=create_ps_alpha_r hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_alpha_a_blob->GetBufferPointer(),
                                         ps_alpha_a_blob->GetBufferSize(), nullptr,
                                         &ps_alpha_a);
        out("MODE=%s stage=create_ps_alpha_a hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kUploadSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    // (ZERO,ZERO,ZERO,R) has to be produced by the pixel shader: D3D11 has no
    // component mapping on a shader resource view (that field is D3D12's). See
    // the note above kUploadPsAlphaR.

    const unsigned values[kUploadSize] = {0, 64, 128, 255};
    struct FmtCase {
        DXGI_FORMAT fmt;
        const char* name;
    };
    const FmtCase formats[] = {
        {DXGI_FORMAT_R8_UNORM, "R8_UNORM"},
        {DXGI_FORMAT_A8_UNORM, "A8_UNORM"},
    };
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int failed = 0;
    int skipped = 0;
    int items = 0;

    for (const FmtCase& f : formats) {
        UINT support = 0;
        const HRESULT hr_support = g.device->CheckFormatSupport(f.fmt, &support);
        out("MODE=%s stage=format_support fmt=%s hr=0x%08lx texture2d=%s shader_sample=%s"
            " shader_load=%s\n", path, f.name, static_cast<unsigned long>(hr_support),
            (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) ? "yes" : "no",
            (support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) ? "yes" : "no",
            (support & D3D11_FORMAT_SUPPORT_SHADER_LOAD) ? "yes" : "no");

        ComPtr<ID3D11Texture2D> src, src_staging;
        if (!small_texture(path, g.device.Get(), f.fmt, kUploadSize,
                           D3D11_BIND_SHADER_RESOURCE, src, src_staging)) {
            // An 8-bit format the UMD refuses is recorded as unsupported, not as
            // a crash and not as a value failure: the A8 question is then
            // answered by the R8 case alone.
            out("MODE=%s ITEM=%s_upload_raw RESULT=SKIP reason=format_unsupported\n", path,
                f.name);
            ++skipped;
            continue;
        }

        uint8_t data[kUploadSize * kUploadSize];
        for (int y = 0; y < kUploadSize; ++y)
            for (int x = 0; x < kUploadSize; ++x)
                data[y * kUploadSize + x] = static_cast<uint8_t>(values[x]);
        g.context->UpdateSubresource(src.Get(), 0, nullptr, data,
                                     static_cast<UINT>(kUploadSize),
                                     static_cast<UINT>(kUploadSize * kUploadSize));
        g.context->Flush();
        const HRESULT hr_upload = g.device->GetDeviceRemovedReason();
        out("MODE=%s stage=update_subresource fmt=%s size=%dx%d values=0,64,128,255"
            " src_row_pitch=%d hr_draw=0x%08lx\n", path, f.name, kUploadSize, kUploadSize,
            kUploadSize, static_cast<unsigned long>(hr_upload));

        // 1) the uploaded bytes, read back from the texture itself.
        Rgba want_raw[kUploadSize * kUploadSize];
        Rgba got_raw[kUploadSize * kUploadSize];
        for (int y = 0; y < kUploadSize; ++y)
            for (int x = 0; x < kUploadSize; ++x) {
                const int v = static_cast<int>(values[x]);
                want_raw[y * kUploadSize + x] = Rgba{v, v, v, 255};
                got_raw[y * kUploadSize + x] = Rgba{0, 0, 0, 0};
            }
        const SmallRead raw =
            small_read(path, g.context.Get(), src.Get(), src_staging.Get(), kUploadSize, 1);
        char item[64];
        char extra[192];
        if (!raw.ok) {
            ++failed;
            ++g_failures;
            _snprintf_s(item, sizeof(item), _TRUNCATE, "%s_upload_raw", f.name);
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
        } else {
            for (int y = 0; y < kUploadSize; ++y)
                for (int x = 0; x < kUploadSize; ++x) {
                    const int v =
                        static_cast<int>(raw.bytes[static_cast<size_t>(y) * raw.pitch + x]);
                    got_raw[y * kUploadSize + x] = Rgba{v, v, v, 255};
                }
            _snprintf_s(item, sizeof(item), _TRUNCATE, "%s_upload_raw", f.name);
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " fmt=%s path=UpdateSubresource_then_copy channel=stored_byte_as_bgr"
                        " hr_draw=0x%08lx", f.name, static_cast<unsigned long>(hr_upload));
            ++items;
            if (print_texel_item(path, item, extra, want_raw, got_raw,
                                 kUploadSize * kUploadSize, 0))
                ++failed;
        }

        ComPtr<ID3D11ShaderResourceView> srv;
        const HRESULT hr_srv = g.device->CreateShaderResourceView(src.Get(), nullptr, &srv);
        out("MODE=%s stage=create_srv fmt=%s identity_hr=0x%08lx"
            " component_mapping=ps_side_d3d11_srv_desc_has_no_mapping_field\n", path, f.name,
            static_cast<unsigned long>(hr_srv));
        if (FAILED(hr_srv)) {
            // An SRV the UMD refuses is "this format cannot be sampled", not a
            // value failure: the R8 case carries the answer.
            out("MODE=%s ITEM=%s_identity_replicate RESULT=SKIP reason=srv_create_failed\n",
                path, f.name);
            out("MODE=%s ITEM=%s_map_zzzr_in_ps RESULT=SKIP reason=srv_create_failed\n", path,
                f.name);
            skipped += 2;
            continue;
        }

        // 2) and 3): the same identity SRV sampled by two shaders, one that
        // replicates the stored channel into RGB, one that forces XYZ to zero and
        // puts it in alpha (the (ZERO,ZERO,ZERO,R) output shape).
        struct SampleCase {
            const char* suffix;
            ID3D11PixelShader* ps;
            bool raw_output;
            int alpha;
            const char* note;
        };
        const bool is_a8 = (f.fmt == DXGI_FORMAT_A8_UNORM);
        const SampleCase cases[] = {
            {"identity_replicate", is_a8 ? ps_replicate_a.Get() : ps_replicate_r.Get(),
             false, 255, "ps=stored_channel_replicated_to_rgb_alpha_255"},
            {"map_zzzr_in_ps", is_a8 ? ps_alpha_a.Get() : ps_alpha_r.Get(), true, 0,
             "ps=xyz_zero_alpha=stored_channel_d3d11_has_no_srv_mapping"},
        };
        for (const SampleCase& c : cases) {
            ComPtr<ID3D11Texture2D> dst, dst_staging;
            if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kUploadSize,
                               D3D11_BIND_RENDER_TARGET, dst, dst_staging)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s_%s RESULT=FAIL reason=dst_texture_create_failed\n",
                    path, f.name, c.suffix);
                continue;
            }
            ComPtr<ID3D11RenderTargetView> rtv;
            const HRESULT hr_rtv =
                g.device->CreateRenderTargetView(dst.Get(), nullptr, &rtv);
            out("MODE=%s stage=create_dst_rtv fmt=%s item=%s hr=0x%08lx\n", path, f.name,
                c.suffix, static_cast<unsigned long>(hr_rtv));
            if (FAILED(hr_rtv)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s_%s RESULT=FAIL reason=rtv_create_failed\n", path,
                    f.name, c.suffix);
                continue;
            }
            g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            g.context->ClearRenderTargetView(rtv.Get(), clear);
            g.context->PSSetShader(c.ps, nullptr, 0);
            ID3D11ShaderResourceView* src_view = srv.Get();
            g.context->PSSetShaderResources(0, 1, &src_view);
            g.context->Draw(3, 0);
            ID3D11ShaderResourceView* no_srvs[1] = {nullptr};
            g.context->PSSetShaderResources(0, 1, no_srvs);
            g.context->Flush();
            const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
            g.context->OMSetRenderTargets(0, nullptr, nullptr);

            const SmallRead back = small_read(path, g.context.Get(), dst.Get(),
                                             dst_staging.Get(), kUploadSize, 4);
            _snprintf_s(item, sizeof(item), _TRUNCATE, "%s_%s", f.name, c.suffix);
            if (!back.ok) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
                continue;
            }
            Rgba want[kUploadSize * kUploadSize];
            Rgba got[kUploadSize * kUploadSize];
            for (int y = 0; y < kUploadSize; ++y)
                for (int x = 0; x < kUploadSize; ++x) {
                    const int v = static_cast<int>(values[x]);
                    want[y * kUploadSize + x] =
                        c.raw_output ? Rgba{0, 0, 0, v} : Rgba{v, v, v, c.alpha};
                    const uint8_t* p =
                        back.bytes.data() + static_cast<size_t>(y) * back.pitch + x * 4;
                    got[y * kUploadSize + x] =
                        Rgba{static_cast<int>(p[0]), static_cast<int>(p[1]),
                             static_cast<int>(p[2]), static_cast<int>(p[3])};
                }
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " fmt=%s note=%s hr_draw=0x%08lx", f.name, c.note,
                        static_cast<unsigned long>(hr_draw));
            ++items;
            if (print_texel_item(path, item, extra, want, got, kUploadSize * kUploadSize,
                                 kTexelTolerance))
                ++failed;
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d skipped=%d formats=R8_UNORM,A8_UNORM"
        " size=%dx%d tolerance=%d\n", path, items, failed, skipped, kUploadSize, kUploadSize,
        kTexelTolerance);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// Mode 6: render target and SRV over the same R8_UNORM resource in one frame.
const char* kRtPsConst =
    "float4 main() : SV_Target {\n"
    "    return float4(0.5, 0.5, 0.5, 0.5);\n"
    "}\n";

const char* kRtPsSample =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float4 s = src.Load(int3(int2(pos.xy), 0));\n"
    "    return float4(s.r, s.r, s.r, 1.0);\n"
    "}\n";

int run_rt_to_srv(bool warp, bool debug_layer) {
    const char* path = "rt-to-srv";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_const_blob, ps_sample_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "rt_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "rt_ps_const", kRtPsConst, "ps_5_0", "ps_4_0",
                        ps_const_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "rt_ps_sample", kRtPsSample, "ps_5_0", "ps_4_0",
                        ps_sample_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_const;
    ComPtr<ID3D11PixelShader> ps_sample;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_const_blob->GetBufferPointer(),
                                         ps_const_blob->GetBufferSize(), nullptr, &ps_const);
        out("MODE=%s stage=create_ps_const hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_sample_blob->GetBufferPointer(),
                                         ps_sample_blob->GetBufferSize(), nullptr,
                                         &ps_sample);
        out("MODE=%s stage=create_ps_sample hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kRtSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    int failed = 0;
    // One resource, both bindings: this is how a D2D coverage mask is produced
    // and consumed.
    ComPtr<ID3D11Texture2D> src, src_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, kRtSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, src,
                       src_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=r8_texture_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    const HRESULT hr_rtv = g.device->CreateRenderTargetView(src.Get(), nullptr, &rtv);
    out("MODE=%s stage=create_r8_rtv bind=render_target|shader_resource hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_rtv));
    ComPtr<ID3D11ShaderResourceView> srv;
    const HRESULT hr_srv = g.device->CreateShaderResourceView(src.Get(), nullptr, &srv);
    out("MODE=%s stage=create_r8_srv hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_srv));
    if (FAILED(hr_rtv) || FAILED(hr_srv)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=r8_view_create_failed\n", path);
        return 2;
    }

    // 1) PS 0.5 into the R8 render target.
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->ClearRenderTargetView(rtv.Get(), clear);
    g.context->PSSetShader(ps_const.Get(), nullptr, 0);
    g.context->Draw(3, 0);
    g.context->Flush();
    const HRESULT hr_rt_draw = g.device->GetDeviceRemovedReason();
    g.context->OMSetRenderTargets(0, nullptr, nullptr);
    out("MODE=%s stage=draw_rt ps=const_0.5 target=R8_UNORM size=%dx%d hr_draw=0x%08lx\n",
        path, kRtSize, kRtSize, static_cast<unsigned long>(hr_rt_draw));

    const SmallRead rt =
        small_read(path, g.context.Get(), src.Get(), src_staging.Get(), kRtSize, 1);
    char extra[192];
    if (!rt.ok) {
        ++failed;
        ++g_failures;
        out("MODE=%s ITEM=rt_r8_fill_0p5 RESULT=FAIL reason=map_read_failed\n", path);
    } else {
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " path=RT_write_then_copy ps=const_0.5 store=rn hr_draw=0x%08lx",
                    static_cast<unsigned long>(hr_rt_draw));
        if (print_scalar_item(path, "rt_r8_fill_0p5", extra, rt, kRtSize, 128,
                              kTexelTolerance))
            ++failed;
    }

    // 2) the same resource as SRV, sampled into a BGRA target.
    ComPtr<ID3D11Texture2D> dst, dst_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kRtSize,
                       D3D11_BIND_RENDER_TARGET, dst, dst_staging)) {
        ++failed;
        ++g_failures;
        out("MODE=%s ITEM=rt_then_srv RESULT=FAIL reason=dst_texture_create_failed\n", path);
    } else {
        ComPtr<ID3D11RenderTargetView> dst_rtv;
        const HRESULT hr_dst_rtv =
            g.device->CreateRenderTargetView(dst.Get(), nullptr, &dst_rtv);
        out("MODE=%s stage=create_dst_rtv hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr_dst_rtv));
        if (FAILED(hr_dst_rtv)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=rt_then_srv RESULT=FAIL reason=rtv_create_failed\n", path);
        } else {
            g.context->OMSetRenderTargets(1, dst_rtv.GetAddressOf(), nullptr);
            g.context->ClearRenderTargetView(dst_rtv.Get(), clear);
            g.context->PSSetShader(ps_sample.Get(), nullptr, 0);
            ID3D11ShaderResourceView* views[1] = {srv.Get()};
            g.context->PSSetShaderResources(0, 1, views);
            g.context->Draw(3, 0);
            ID3D11ShaderResourceView* no_srvs[1] = {nullptr};
            g.context->PSSetShaderResources(0, 1, no_srvs);
            g.context->Flush();
            const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
            g.context->OMSetRenderTargets(0, nullptr, nullptr);
            const SmallRead back = small_read(path, g.context.Get(), dst.Get(),
                                             dst_staging.Get(), kRtSize, 4);
            if (!back.ok) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=rt_then_srv RESULT=FAIL reason=map_read_failed\n", path);
            } else {
                _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                            " path=RT_then_SRV_same_resource ps=load_r_replicate_alpha_255"
                            " sample_point=pixel_xy hr_draw=0x%08lx",
                            static_cast<unsigned long>(hr_draw));
                if (print_plane_item(path, "rt_then_srv", extra, back, kRtSize,
                                     Rgba{128, 128, 128, 255}, kTexelTolerance))
                    ++failed;
            }
        }
    }

    out("MODE=%s SUMMARY items=2 failed=%d resource=R8_UNORM size=%dx%d tolerance=%d"
        " bind=render_target|shader_resource\n", path, failed, kRtSize, kRtSize,
        kTexelTolerance);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// Mode 7: which D2D primitive families survive. Same 512x128 BGRA target and
// same black solid brush as d2d-primitives, one fresh target per item.
enum AaDrawKind { kAaRectStroke, kAaTriangleFill, kAaEllipseFill, kAaLine };
enum AaJudge { kJudgeInk, kJudgeLine, kJudgeCoverage };

struct AaItem {
    AaDrawKind draw;
    D2D1_ANTIALIAS_MODE aa;
    AaJudge judge;
    RECT region;
    float line_y;
    float line_width;
    const char* name;
    const char* expected;
};

int run_d2d_aa_modes(bool warp, bool debug_layer) {
    const char* path = "d2d-aa-modes";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID2D1PathGeometry> triangle;
    HRESULT hr = g.d2d->CreatePathGeometry(&triangle);
    out("MODE=%s stage=create_path_geometry hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        ComPtr<ID2D1GeometrySink> sink;
        hr = triangle->Open(&sink);
        if (SUCCEEDED(hr)) {
            sink->BeginFigure(D2D1::Point2F(40.0f, 20.0f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(120.0f, 20.0f));
            sink->AddLine(D2D1::Point2F(80.0f, 100.0f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            hr = sink->Close();
        }
        out("MODE=%s stage=triangle_geometry points=40,20_120,20_80,100 hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=path_geometry_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    const AaItem items[] = {
        {kAaRectStroke, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, kJudgeInk, RECT{76, 4, 148, 76},
         0.0f, 0.0f, "rect_stroke_aa",
         "dark_gt_50_bbox_ge_8x4_outline_63x63_1px_aa_on"},
        {kAaRectStroke, D2D1_ANTIALIAS_MODE_ALIASED, kJudgeInk, RECT{76, 4, 148, 76}, 0.0f,
         0.0f, "rect_stroke_aliased",
         "dark_gt_50_bbox_ge_8x4_outline_63x63_1px_aa_off"},
        {kAaTriangleFill, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, kJudgeInk, RECT{36, 16, 124, 104},
         0.0f, 0.0f, "triangle_fill_aa", "dark_gt_50_bbox_ge_8x4_filled_triangle_aa_on"},
        {kAaEllipseFill, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, kJudgeInk, RECT{36, 20, 124, 108},
         0.0f, 0.0f, "ellipse_fill_aa", "dark_gt_50_bbox_ge_8x4_filled_ellipse_aa_on"},
        {kAaLine, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, kJudgeCoverage, RECT{0, 84, 512, 118},
         100.5f, 1.0f, "line_d2d_aa",
         "nonwhite_gt_50_bbox_width_ge_100_half_pixel_aa_on"},
        {kAaLine, D2D1_ANTIALIAS_MODE_ALIASED, kJudgeLine, RECT{0, 84, 512, 118}, 100.5f,
         1.0f, "line_d2d_aliased",
         "dark_gt_50_bbox_width_ge_100_half_pixel_aa_off"},
    };

    int failed = 0;
    unsigned long long dark_by_item[ARRAYSIZE(items)] = {0, 0, 0, 0, 0, 0};
    size_t index = 0;
    for (const AaItem& item : items) {
        const size_t this_index = index++;
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path,
                item.name);
            continue;
        }
        t.rt->SetAntialiasMode(item.aa);
        const D2D1_ANTIALIAS_MODE effective = t.rt->GetAntialiasMode();
        ComPtr<ID2D1SolidColorBrush> black;
        hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL\n", path,
                item.name, static_cast<unsigned long>(hr));
            continue;
        }
        t.rt->BeginDraw();
        t.rt->Clear(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
        switch (item.draw) {
            case kAaRectStroke:
                t.rt->DrawRectangle(D2D1::RectF(80.5f, 8.5f, 143.5f, 71.5f), black.Get(),
                                    1.0f);
                break;
            case kAaTriangleFill:
                t.rt->FillGeometry(triangle.Get(), black.Get());
                break;
            case kAaEllipseFill:
                t.rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(80.0f, 64.0f), 40.0f, 40.0f),
                                  black.Get());
                break;
            case kAaLine:
                t.rt->DrawLine(D2D1::Point2F(8.0f, item.line_y),
                               D2D1::Point2F(240.0f, item.line_y), black.Get(),
                               item.line_width);
                break;
        }
        hr = t.rt->EndDraw();
        char extra[256];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " region=%d,%d,%d,%d requested_aa=%d effective_aa=%d end_draw_hr=0x%08lx"
                    " expected=%s", static_cast<int>(item.region.left),
                    static_cast<int>(item.region.top), static_cast<int>(item.region.right),
                    static_cast<int>(item.region.bottom), static_cast<int>(item.aa),
                    static_cast<int>(effective), static_cast<unsigned long>(hr),
                    item.expected);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=end_draw_failed\n", path, item.name,
                extra);
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (!target_map(path, g, t, mapped)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=map_read_failed\n", path, item.name,
                extra);
            continue;
        }
        const PixelStats s = analyze(static_cast<const uint8_t*>(mapped.pData),
                                     static_cast<int>(mapped.RowPitch), kWidth, kHeight,
                                     item.region);
        g.context->Unmap(t.staging.Get(), 0);
        dark_by_item[this_index] = s.dark;
        const char* reason = nullptr;
        switch (item.judge) {
            case kJudgeInk: reason = ink_reason(s); break;
            case kJudgeLine: reason = line_reason(s); break;
            case kJudgeCoverage: reason = coverage_reason(s); break;
        }
        if (print_ink_item_with(path, item.name, extra, s, reason)) ++failed;
    }

    out("MODE=%s SUMMARY items=%d failed=%d targets=%d"
        " dark_by_item=%llu,%llu,%llu,%llu,%llu,%llu\n", path,
        static_cast<int>(ARRAYSIZE(items)), failed, static_cast<int>(ARRAYSIZE(items)),
        dark_by_item[0], dark_by_item[1], dark_by_item[2], dark_by_item[3],
        dark_by_item[4], dark_by_item[5]);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// target_create with an explicit D2D alpha mode. A separate function on purpose:
// the v2/v3 modes keep calling target_create and their output lines are not
// touched by the alpha-mode cases.
bool target_create_alpha(const char* path, const Gpu& g, bool warp, D2D1_ALPHA_MODE alpha,
                         const char* alpha_name, Target& t) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kWidth;
    desc.Height = kHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = g.device->CreateTexture2D(&desc, nullptr, &t.tex);
    out("MODE=%s stage=create_texture size=%dx%d format=BGRA8 bind=RENDER_TARGET"
        " alpha_mode=%s hr=0x%08lx\n", path, kWidth, kHeight, alpha_name,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    hr = t.tex.As(&t.surface);
    if (FAILED(hr)) {
        out("MODE=%s stage=query_dxgi_surface alpha_mode=%s hr=0x%08lx\n", path, alpha_name,
            static_cast<unsigned long>(hr));
        return false;
    }
    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        warp ? D2D1_RENDER_TARGET_TYPE_DEFAULT : D2D1_RENDER_TARGET_TYPE_HARDWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha), 96.0f, 96.0f);
    hr = g.d2d->CreateDxgiSurfaceRenderTarget(t.surface.Get(), &props, &t.rt);
    out("MODE=%s stage=d2d_surface_rt target_type=%s alpha_mode=%s hr=0x%08lx\n", path,
        warp ? "default" : "hardware", alpha_name, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    t.rt->SetDpi(96.0f, 96.0f);

    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = g.device->CreateTexture2D(&staging_desc, nullptr, &t.staging);
    if (FAILED(hr)) {
        out("MODE=%s stage=create_staging alpha_mode=%s hr=0x%08lx\n", path, alpha_name,
            static_cast<unsigned long>(hr));
        return false;
    }
    return true;
}

// Mode 8: which glyph path survives.
struct GlyphSource {
    ComPtr<IDWriteFontFace> face;
    UINT16 glyphs[kTextLen] = {0, 0, 0, 0, 0, 0, 0, 0};
    FLOAT advances[kTextLen] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    UINT32 design_units = 0;
    FLOAT ascent_px = 0.0f;
    FLOAT advance_sum = 0.0f;
    bool ok = false;
};

GlyphSource glyph_source(const char* path, const Gpu& g) {
    GlyphSource s;
    ComPtr<IDWriteFontCollection> fonts;
    HRESULT hr = g.dwrite->GetSystemFontCollection(&fonts, FALSE);
    out("MODE=%s stage=get_system_fonts hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return s;
    UINT32 index = 0;
    BOOL exists = FALSE;
    hr = fonts->FindFamilyName(kFontFamily, &index, &exists);
    out("MODE=%s stage=find_family family=\"Segoe UI\" hr=0x%08lx index=%u exists=%s\n", path,
        static_cast<unsigned long>(hr), index, exists ? "yes" : "no");
    if (FAILED(hr) || !exists) return s;
    ComPtr<IDWriteFontFamily> family;
    hr = fonts->GetFontFamily(index, &family);
    out("MODE=%s stage=get_font_family hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return s;
    ComPtr<IDWriteFont> font;
    hr = family->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                      DWRITE_FONT_STYLE_NORMAL, &font);
    out("MODE=%s stage=get_first_matching_font hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return s;
    hr = font->CreateFontFace(&s.face);
    out("MODE=%s stage=create_font_face hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return s;
    DWRITE_FONT_METRICS metrics{};
    s.face->GetMetrics(&metrics);
    s.design_units = metrics.designUnitsPerEm;
    UINT32 codepoints[kTextLen];
    for (UINT32 i = 0; i < kTextLen; ++i) codepoints[i] = static_cast<UINT32>(kText[i]);
    hr = s.face->GetGlyphIndices(codepoints, kTextLen, s.glyphs);
    out("MODE=%s stage=get_glyph_indices count=%u hr=0x%08lx\n", path, kTextLen,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return s;
    DWRITE_GLYPH_METRICS glyph_metrics[kTextLen]{};
    hr = s.face->GetDesignGlyphMetrics(s.glyphs, kTextLen, glyph_metrics, FALSE);
    out("MODE=%s stage=get_design_glyph_metrics count=%u hr=0x%08lx design_units=%u\n", path,
        kTextLen, static_cast<unsigned long>(hr), s.design_units);
    if (FAILED(hr)) return s;
    const FLOAT scale =
        (s.design_units > 0) ? kFontSize / static_cast<FLOAT>(s.design_units) : 0.0f;
    for (UINT32 i = 0; i < kTextLen; ++i) {
        s.advances[i] = static_cast<FLOAT>(glyph_metrics[i].advanceWidth) * scale;
        s.advance_sum += s.advances[i];
    }
    s.ascent_px = static_cast<FLOAT>(metrics.ascent) * scale;
    out("MODE=%s stage=glyph_run_ready glyphs=%u,%u,%u,%u,%u,%u,%u,%u advance_sum=%.2f"
        " ascent_px=%.2f baseline_y=%.2f\n",
        path, s.glyphs[0], s.glyphs[1], s.glyphs[2], s.glyphs[3], s.glyphs[4], s.glyphs[5],
        s.glyphs[6], s.glyphs[7], static_cast<double>(s.advance_sum),
        static_cast<double>(s.ascent_px),
        static_cast<double>(static_cast<FLOAT>(kTextTop) + s.ascent_px));
    s.ok = true;
    return s;
}

int finish_text_item(const char* path, const char* item, const char* extra, Gpu& g,
                     Target& t) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s ITEM=%s%s RESULT=FAIL reason=map_read_failed\n", path, item, extra);
        return 1;
    }
    const PixelStats s = analyze(static_cast<const uint8_t*>(mapped.pData),
                                 static_cast<int>(mapped.RowPitch), kWidth, kHeight,
                                 text_rect());
    dump_ppm(item, static_cast<const uint8_t*>(mapped.pData),
             static_cast<int>(mapped.RowPitch), kWidth, kHeight);
    g.context->Unmap(t.staging.Get(), 0);
    return print_glyph_item(path, item, extra, s) ? 1 : 0;
}

int run_text_paths(bool warp, bool debug_layer) {
    const char* path = "text-paths";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    int failed = 0;
    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(), 496.0f, 112.0f,
                                            &layout);
    out("MODE=%s stage=dwrite_create_layout hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=text_layout_failed\n", path);
        return 2;
    }
    const D2D1_COLOR_F white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);

    // a) DrawTextLayout with a solid black brush: the path the device already
    //    reported as inkless, kept as the control.
    {
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=solid_brush RESULT=FAIL reason=target_create_failed\n", path);
        } else {
            ComPtr<ID2D1SolidColorBrush> black;
            hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
            out("MODE=%s stage=d2d_solid_brush item=solid_brush hr=0x%08lx\n", path,
                static_cast<unsigned long>(hr));
            if (FAILED(hr)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=solid_brush RESULT=FAIL reason=solid_brush_failed\n",
                    path);
            } else {
                t.rt->BeginDraw();
                t.rt->Clear(white);
                t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), black.Get(),
                                     D2D1_DRAW_TEXT_OPTIONS_NONE);
                hr = t.rt->EndDraw();
                char extra[256];
                _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                            " region=%d,%d,%d,%d alpha_mode=ignore brush=solid_black"
                            " effective_text_aa=%d end_draw_hr=0x%08lx"
                            " expected=dark_gt_50_bbox_ge_8x4_glyph_ink",
                            kTextLeft, kTextTop, kTextRight, kTextBottom,
                            static_cast<int>(t.rt->GetTextAntialiasMode()),
                            static_cast<unsigned long>(hr));
                if (FAILED(hr)) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s ITEM=solid_brush%s RESULT=FAIL reason=end_draw_failed\n",
                        path, extra);
                } else {
                    failed += finish_text_item(path, "solid_brush", extra, g, t);
                }
            }
        }
    }

    // b) same layout, 1x1 black bitmap brush (clamp/nearest): separates "this
    //    brush type" from "glyph coverage".
    {
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=bitmap_brush RESULT=FAIL reason=target_create_failed\n", path);
        } else {
            const uint8_t black_px[4] = {0, 0, 0, 255};
            const D2D1_BITMAP_PROPERTIES bitmap_props =
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                         D2D1_ALPHA_MODE_IGNORE),
                                       96.0f, 96.0f);
            ComPtr<ID2D1Bitmap> black_bitmap;
            hr = t.rt->CreateBitmap(D2D1::SizeU(1, 1), black_px, 4, bitmap_props,
                                    &black_bitmap);
            out("MODE=%s stage=create_bitmap item=bitmap_brush size=1x1 color=black"
                " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
            ComPtr<ID2D1BitmapBrush> brush;
            HRESULT hr_brush = E_FAIL;
            if (SUCCEEDED(hr)) {
                const D2D1_BITMAP_BRUSH_PROPERTIES brush_props = D2D1::BitmapBrushProperties(
                    D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                    D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                hr_brush = t.rt->CreateBitmapBrush(black_bitmap.Get(), brush_props, &brush);
                out("MODE=%s stage=create_bitmap_brush item=bitmap_brush extend=clamp"
                    " hr=0x%08lx\n", path, static_cast<unsigned long>(hr_brush));
            }
            if (FAILED(hr) || FAILED(hr_brush)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=bitmap_brush RESULT=FAIL"
                    " reason=bitmap_brush_setup_failed\n", path);
            } else {
                t.rt->BeginDraw();
                t.rt->Clear(white);
                t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), brush.Get(),
                                     D2D1_DRAW_TEXT_OPTIONS_NONE);
                hr = t.rt->EndDraw();
                char extra[256];
                _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                            " region=%d,%d,%d,%d alpha_mode=ignore"
                            " brush=bitmap_1x1_black_clamp effective_text_aa=%d"
                            " end_draw_hr=0x%08lx expected=dark_gt_50_bbox_ge_8x4_glyph_ink",
                            kTextLeft, kTextTop, kTextRight, kTextBottom,
                            static_cast<int>(t.rt->GetTextAntialiasMode()),
                            static_cast<unsigned long>(hr));
                if (FAILED(hr)) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s ITEM=bitmap_brush%s RESULT=FAIL reason=end_draw_failed\n",
                        path, extra);
                } else {
                    failed += finish_text_item(path, "bitmap_brush", extra, g, t);
                }
            }
        }
    }

    // c) antialiasing off, both the geometry and the text mode set.
    {
        Target t;
        if (!target_create(path, g, warp, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=text_aliased RESULT=FAIL reason=target_create_failed\n", path);
        } else {
            t.rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            t.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_ALIASED);
            const int effective_aa = static_cast<int>(t.rt->GetAntialiasMode());
            const int effective_text_aa = static_cast<int>(t.rt->GetTextAntialiasMode());
            ComPtr<ID2D1SolidColorBrush> black;
            hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
            if (FAILED(hr)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=text_aliased stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL\n",
                    path, static_cast<unsigned long>(hr));
            } else {
                t.rt->BeginDraw();
                t.rt->Clear(white);
                t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), black.Get(),
                                     D2D1_DRAW_TEXT_OPTIONS_NONE);
                hr = t.rt->EndDraw();
                char extra[256];
                _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                            " region=%d,%d,%d,%d alpha_mode=ignore brush=solid_black"
                            " effective_aa=%d effective_text_aa=%d end_draw_hr=0x%08lx"
                            " expected=dark_gt_50_bbox_ge_8x4_glyph_ink_no_coverage",
                            kTextLeft, kTextTop, kTextRight, kTextBottom, effective_aa,
                            effective_text_aa, static_cast<unsigned long>(hr));
                if (FAILED(hr)) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s ITEM=text_aliased%s RESULT=FAIL reason=end_draw_failed\n",
                        path, extra);
                } else {
                    failed += finish_text_item(path, "text_aliased", extra, g, t);
                }
            }
        }
    }

    // d) DrawGlyphRun directly: no text layout, no glyph-run cache, explicit
    //    glyph indices and advances from the font face.
    {
        const GlyphSource gs = glyph_source(path, g);
        if (!gs.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=glyph_run RESULT=FAIL reason=font_face_or_metrics_failed\n",
                path);
        } else {
            Target t;
            if (!target_create(path, g, warp, t)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=glyph_run RESULT=FAIL reason=target_create_failed\n", path);
            } else {
                ComPtr<ID2D1SolidColorBrush> black;
                hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f),
                                                &black);
                if (FAILED(hr)) {
                    ++failed;
                    ++g_failures;
                    out("MODE=%s ITEM=glyph_run stage=d2d_solid_brush hr=0x%08lx"
                        " RESULT=FAIL\n", path, static_cast<unsigned long>(hr));
                } else {
                    DWRITE_GLYPH_RUN run{};
                    run.fontFace = gs.face.Get();
                    run.fontEmSize = kFontSize;
                    run.glyphCount = kTextLen;
                    run.glyphIndices = gs.glyphs;
                    run.glyphAdvances = gs.advances;
                    run.glyphOffsets = nullptr;
                    run.isSideways = FALSE;
                    run.bidiLevel = 0;
                    t.rt->BeginDraw();
                    t.rt->Clear(white);
                    // DrawGlyphRun takes a BASELINE origin, not a layout top-left,
                    // so shift down by the font ascent or the glyph bodies would
                    // be drawn above the surface.
                    const FLOAT baseline_y =
                        static_cast<FLOAT>(kTextTop) + gs.ascent_px;
                    // DrawGlyphRun returns void; EndDraw is the error signal.
                    t.rt->DrawGlyphRun(D2D1::Point2F(static_cast<FLOAT>(kTextLeft), baseline_y),
                                       &run, black.Get(), DWRITE_MEASURING_MODE_NATURAL);
                    hr = t.rt->EndDraw();
                    char extra[256];
                    _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                                " region=%d,%d,%d,%d alpha_mode=ignore brush=solid_black"
                                " glyphs=%u advance_sum=%.2f baseline_y=%.2f"
                                " effective_text_aa=%d end_draw_hr=0x%08lx"
                                " expected=dark_gt_50_bbox_ge_8x4_glyph_ink_direct_run",
                                kTextLeft, kTextTop, kTextRight, kTextBottom, kTextLen,
                                static_cast<double>(gs.advance_sum),
                                static_cast<double>(baseline_y),
                                static_cast<int>(t.rt->GetTextAntialiasMode()),
                                static_cast<unsigned long>(hr));
                    if (FAILED(hr)) {
                        ++failed;
                        ++g_failures;
                        out("MODE=%s ITEM=glyph_run%s RESULT=FAIL reason=end_draw_failed\n",
                            path, extra);
                    } else {
                        failed += finish_text_item(path, "glyph_run", extra, g, t);
                    }
                }
            }
        }
    }

    // e) the same GRAYSCALE text draw into an ALPHA_MODE_IGNORE and an
    //    ALPHA_MODE_PREMULTIPLIED target: the alpha mode is the only difference.
    struct AlphaCase {
        D2D1_ALPHA_MODE mode;
        const char* name;
        const char* item;
    };
    const AlphaCase alpha_cases[] = {
        {D2D1_ALPHA_MODE_IGNORE, "ignore", "target_alpha_ignore"},
        {D2D1_ALPHA_MODE_PREMULTIPLIED, "premultiplied", "target_alpha_premultiplied"},
    };
    for (const AlphaCase& c : alpha_cases) {
        Target t;
        if (!target_create_alpha(path, g, warp, c.mode, c.name, t)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed alpha_mode=%s\n",
                path, c.item, c.name);
            continue;
        }
        t.rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        const int effective_text_aa = static_cast<int>(t.rt->GetTextAntialiasMode());
        ComPtr<ID2D1SolidColorBrush> black;
        hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s stage=d2d_solid_brush hr=0x%08lx RESULT=FAIL\n", path,
                c.item, static_cast<unsigned long>(hr));
            continue;
        }
        t.rt->BeginDraw();
        t.rt->Clear(white);
        t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), black.Get(),
                             D2D1_DRAW_TEXT_OPTIONS_NONE);
        hr = t.rt->EndDraw();
        char extra[256];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " region=%d,%d,%d,%d alpha_mode=%s brush=solid_black"
                    " effective_text_aa=%d end_draw_hr=0x%08lx"
                    " expected=dark_gt_50_bbox_ge_8x4_glyph_ink_grayscale",
                    kTextLeft, kTextTop, kTextRight, kTextBottom, c.name, effective_text_aa,
                    static_cast<unsigned long>(hr));
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s%s RESULT=FAIL reason=end_draw_failed\n", path, c.item,
                extra);
            continue;
        }
        failed += finish_text_item(path, c.item, extra, g, t);
    }

    out("MODE=%s SUMMARY items=6 failed=%d targets=6 separate_readbacks=yes"
        " text=\"TEST 123\" font=\"Segoe UI\" size_px=48\n", path, failed);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// ============================================================================
// v5 modes: clip/discard translation, R32_UINT coverage-mask round trips with
// typed Load + countbits, and dual-source blend factors.
//
// Why these three: a D2D antialiased stroke is not MSAA. D2D rasterizes
// coverage into a uint mask texture, then a second pass turns the per-pixel
// coverage into alpha with countbits (a 16x16 cell packs 256 samples, each bit
// one sample) and the mask PS ends with clip(cov - 1/32) so zero-coverage
// cells are dropped. Text is the same machinery with an A8 glyph atlas plus a
// lookup. So the suspects are (1) clip/discard translation to the UMD,
// (2) R32_UINT typed Load and countbits on a texture that was just written, and
// (3) the dual-source blend factors a coverage shader needs. Each mode below
// isolates one of those, with a control that says what the same code does when
// the feature works.
// ============================================================================
constexpr int kClipSize = 64;
constexpr int kMaskSize = 256;
constexpr int kDualSize = 64;

// A full-cover draw either paints everywhere or paints nothing, so the only
// question is whether ink exists; the bbox requirement is kept so a single
// stray dark pixel cannot pass as "the quad was kept".
const char* expect_ink_reason(const PixelStats& s, bool expect_ink) {
    const bool ink = s.dark > kMinDarkPixels;
    if (expect_ink) {
        if (!ink) return "expected_ink_but_dark_zero";
        if (!s.dark_bbox_valid) return "expected_ink_but_no_dark_bbox";
        if (s.dark_right - s.dark_left < kItemMinBBoxWidth)
            return "expected_ink_but_bbox_too_narrow";
        if (s.dark_bottom - s.dark_top < kItemMinBBoxHeight)
            return "expected_ink_but_bbox_too_short";
        return nullptr;
    }
    if (ink) return "expected_discard_but_ink_present";
    return nullptr;
}

// clip() and the discard keyword are two spellings of the same requirement:
// when the coverage expression is negative the pixel must not be written. The
// two variants are kept separate because a translator can support one and drop
// the other.
const char* kClipPs =
    "cbuffer Args : register(b0) { float x; };\n"
    "float4 main() : SV_Target {\n"
    "    clip(x - 0.5);\n"
    "    return float4(0.0, 0.0, 0.0, 1.0);\n"
    "}\n";

const char* kDiscardPs =
    "cbuffer Args : register(b0) { float x; };\n"
    "float4 main() : SV_Target {\n"
    "    if (x - 0.5 < 0.0) discard;\n"
    "    return float4(0.0, 0.0, 0.0, 1.0);\n"
    "}\n";

int run_clip_contract(bool warp, bool debug_layer) {
    const char* path = "clip-contract";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, clip50_blob, discard50_blob, clip40_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "clip_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "clip_ps_clip_ps50", kClipPs, "ps_5_0", "ps_5_0",
                        clip50_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "clip_ps_discard_ps50", kDiscardPs, "ps_5_0", "ps_5_0",
                        discard50_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "clip_ps_clip_ps40", kClipPs, "ps_4_0", "ps_4_0",
                        clip40_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_clip50, ps_discard50, ps_clip40;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(clip50_blob->GetBufferPointer(),
                                         clip50_blob->GetBufferSize(), nullptr, &ps_clip50);
        out("MODE=%s stage=create_ps clip_variant=clip profile=ps_5_0 hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(discard50_blob->GetBufferPointer(),
                                         discard50_blob->GetBufferSize(), nullptr,
                                         &ps_discard50);
        out("MODE=%s stage=create_ps clip_variant=discard profile=ps_5_0 hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(clip40_blob->GetBufferPointer(),
                                         clip40_blob->GetBufferSize(), nullptr, &ps_clip40);
        out("MODE=%s stage=create_ps clip_variant=clip profile=ps_4_0 hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kClipSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = 16;
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cb;
    const HRESULT hr_cb = g.device->CreateBuffer(&cb_desc, nullptr, &cb);
    out("MODE=%s stage=create_constant_buffer bytes=16 usage=dynamic hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_cb));
    if (FAILED(hr_cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=constant_buffer_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr_cb));
        return 2;
    }

    struct ClipCase {
        const char* item;
        ID3D11PixelShader* ps;
        const char* variant;
        const char* profile;
        float x;
        bool expect_ink;
    };
    const ClipCase cases[] = {
        {"clip_keep", ps_clip50.Get(), "clip", "ps_5_0", 0.75f, true},
        {"clip_discard", ps_clip50.Get(), "clip", "ps_5_0", 0.25f, false},
        {"discard_keep", ps_discard50.Get(), "discard", "ps_5_0", 0.75f, true},
        {"discard_discard", ps_discard50.Get(), "discard", "ps_5_0", 0.25f, false},
        {"clip_ps40_keep", ps_clip40.Get(), "clip", "ps_4_0", 0.75f, true},
        {"clip_ps40_discard", ps_clip40.Get(), "clip", "ps_4_0", 0.25f, false},
    };
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    int failed = 0;
    int keep_with_ink = 0;
    int keep_items = 0;
    int discard_without_ink = 0;
    int discard_items = 0;

    for (const ClipCase& c : cases) {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kClipSize,
                           D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path, c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
        if (FAILED(hr_rtv)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
                c.item, static_cast<unsigned long>(hr_rtv));
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE mapped_cb{};
        HRESULT hr_map = g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped_cb);
        if (FAILED(hr_map)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=constant_map_failed hr=0x%08lx\n", path,
                c.item, static_cast<unsigned long>(hr_map));
            continue;
        }
        float args[4] = {c.x, 0.0f, 0.0f, 0.0f};
        memcpy(mapped_cb.pData, args, sizeof(args));
        g.context->Unmap(cb.Get(), 0);

        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->ClearRenderTargetView(rtv.Get(), white);
        ID3D11Buffer* cb_ptr = cb.Get();
        g.context->PSSetConstantBuffers(0, 1, &cb_ptr);
        g.context->PSSetShader(c.ps, nullptr, 0);
        g.context->Draw(3, 0);
        ID3D11Buffer* no_cb = nullptr;
        g.context->PSSetConstantBuffers(0, 1, &no_cb);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);

        const SmallRead back =
            small_read(path, g.context.Get(), tex.Get(), staging.Get(), kClipSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }
        const PixelStats s =
            analyze(back.bytes.data(), back.pitch, kClipSize, kClipSize,
                    RECT{0, 0, kClipSize, kClipSize});
        const char* reason = expect_ink_reason(s, c.expect_ink);
        char extra[320];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " region=0,0,%d,%d variant=%s profile=%s x=%.2f expected=%s"
                    " hr_draw=0x%08lx", kClipSize, kClipSize, c.variant, c.profile,
                    static_cast<double>(c.x), c.expect_ink ? "ink" : "no_ink",
                    static_cast<unsigned long>(hr_draw));
        if (c.expect_ink) {
            ++keep_items;
            if (s.dark > kMinDarkPixels) ++keep_with_ink;
        } else {
            ++discard_items;
            if (s.dark <= kMinDarkPixels) ++discard_without_ink;
        }
        if (print_ink_item_with(path, c.item, extra, s, reason)) ++failed;
    }

    const char* verdict = "mixed";
    if (keep_with_ink == 0) {
        verdict = "always_discards";
    } else if (discard_without_ink == 0) {
        verdict = "always_keeps";
    } else if (keep_with_ink == keep_items && discard_without_ink == discard_items) {
        verdict = "clip_and_discard_respected";
    }
    out("MODE=%s SUMMARY items=%d failed=%d keep_with_ink=%d/%d discard_without_ink=%d/%d"
        " verdict=%s\n", path, keep_items + discard_items, failed, keep_with_ink, keep_items,
        discard_without_ink, discard_items, verdict);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// mask-uint: the coverage-mask shape. A 256x256 R32_UINT texture is written by
// a PS (one uint per pixel, bits 0 and 16 set) and by a typed UAV store, then
// read back both as raw uint (must be exactly 0x00010001) and through a uint
// SRV + countbits in a second pass (must be 2/16 = 0.125 -> about 32/255).
// The array variant indexes an 8-element texture array with a cbuffer value,
// which is how a glyph LUT/mask lookup can be spelled. A result of 0 in the
// countbits items is the bug signature: the mask exists but reads as empty.
// ---------------------------------------------------------------------------
const char* kMaskPsWrite =
    "uint4 main() : SV_Target {\n"
    "    return uint4(65537u, 0u, 0u, 0u);\n"
    "}\n";

const char* kMaskCsStore =
    "RWTexture2D<uint> dst : register(u0);\n"
    "[numthreads(16, 16, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) {\n"
    "    dst[id.xy] = 65537u;\n"
    "}\n";

const char* kMaskPsSample =
    "Texture2D<uint> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint v = src.Load(int3(int2(pos.xy), 0));\n"
    "    float c = (float)countbits(v) / 16.0;\n"
    "    return float4(c, c, c, 1.0);\n"
    "}\n";

// Eight separately bound uint SRVs selected from a cbuffer value. The literal
// shape "Texture2D<uint> g[8]; g[idx]" does NOT compile: HLSL reports
// "X3512: sampler array index must be a literal expression", so a compiled
// shader can only reach one of several masks through a chain like this (or
// through an array-slice coordinate). This item therefore tests the part a
// driver actually has to translate: several uint SRVs bound at once plus a
// non-constant choice between them.
const char* kMaskPsArray =
    "cbuffer Args : register(b0) { uint idx; };\n"
    "Texture2D<uint> g0 : register(t0);\n"
    "Texture2D<uint> g1 : register(t1);\n"
    "Texture2D<uint> g2 : register(t2);\n"
    "Texture2D<uint> g3 : register(t3);\n"
    "Texture2D<uint> g4 : register(t4);\n"
    "Texture2D<uint> g5 : register(t5);\n"
    "Texture2D<uint> g6 : register(t6);\n"
    "Texture2D<uint> g7 : register(t7);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    int3 p = int3(int2(pos.xy), 0);\n"
    "    uint v = g0.Load(p);\n"
    "    if (idx == 1u) v = g1.Load(p);\n"
    "    else if (idx == 2u) v = g2.Load(p);\n"
    "    else if (idx == 3u) v = g3.Load(p);\n"
    "    else if (idx == 4u) v = g4.Load(p);\n"
    "    else if (idx == 5u) v = g5.Load(p);\n"
    "    else if (idx == 6u) v = g6.Load(p);\n"
    "    else if (idx == 7u) v = g7.Load(p);\n"
    "    float c = (float)countbits(v) / 16.0;\n"
    "    return float4(c, c, c, 1.0);\n"
    "}\n";

// Raw uint readback: every texel must be exactly the written value, so the
// actual value is reported as min/max plus the mismatch count.
const char* print_uint_item(const char* mode, const char* item, const char* extra,
                            const SmallRead& r, int size, unsigned want) {
    unsigned lo = 0xFFFFFFFFu;
    unsigned hi = 0;
    int bad = 0;
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = r.bytes.data() + static_cast<size_t>(y) * r.pitch;
        for (int x = 0; x < size; ++x) {
            const uint8_t* p = row + x * 4;
            const unsigned v = static_cast<unsigned>(p[0]) |
                               (static_cast<unsigned>(p[1]) << 8) |
                               (static_cast<unsigned>(p[2]) << 16) |
                               (static_cast<unsigned>(p[3]) << 24);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            if (v != want) ++bad;
        }
    }
    const char* reason = bad ? "value_mismatch" : nullptr;
    out("MODE=%s ITEM=%s%s RESULT=%s texels=%d mismatches=%d expected_uint=0x%08x"
        " actual_min_uint=0x%08x actual_max_uint=0x%08x reason=%s\n", mode, item, extra,
        reason ? "FAIL" : "PASS", size * size, bad, want, lo, hi,
        reason ? reason : "ok");
    if (reason) ++g_failures;
    return reason;
}

int run_mask_uint(bool warp, bool debug_layer) {
    const char* path = "mask-uint";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    UINT support = 0;
    const HRESULT hr_support = g.device->CheckFormatSupport(DXGI_FORMAT_R32_UINT, &support);
    out("MODE=%s stage=format_support fmt=R32_UINT hr=0x%08lx texture2d=%s render_target=%s"
        " shader_load=%s typed_uav=%s\n", path, static_cast<unsigned long>(hr_support),
        (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) ? "yes" : "no",
        (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET) ? "yes" : "no",
        (support & D3D11_FORMAT_SUPPORT_SHADER_LOAD) ? "yes" : "no",
        (support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ? "yes" : "no");

    ComPtr<ID3DBlob> vs_blob, ps_write_blob, ps_sample_blob, ps_array_blob, cs_store_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "mask_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "mask_ps_write", kMaskPsWrite, "ps_5_0", "ps_4_0",
                        ps_write_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "mask_ps_sample", kMaskPsSample, "ps_5_0", "ps_4_0",
                        ps_sample_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "mask_cs_store", kMaskCsStore, "cs_5_0", "cs_4_0",
                        cs_store_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // The eight-SRV variant is optional: if the compiler rejects it the other
    // items still produce values and this one is reported as SKIP, so a probe
    // shader problem never hides the evidence the mode exists to collect.
    const HRESULT hr_array_profile =
        a8_compile(path, "mask_ps_array", kMaskPsArray, "ps_5_0", "ps_5_0",
                   ps_array_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr_array_profile))
        out("MODE=%s stage=optional_shader_unavailable shader=mask_ps_array hr=0x%08lx\n",
            path, static_cast<unsigned long>(hr_array_profile));

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_write, ps_sample, ps_array;
    ComPtr<ID3D11ComputeShader> cs_store;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_write_blob->GetBufferPointer(),
                                         ps_write_blob->GetBufferSize(), nullptr, &ps_write);
        out("MODE=%s stage=create_ps name=write_uint hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_sample_blob->GetBufferPointer(),
                                         ps_sample_blob->GetBufferSize(), nullptr,
                                         &ps_sample);
        out("MODE=%s stage=create_ps name=countbits_sample hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr) && ps_array_blob) {
        hr = g.device->CreatePixelShader(ps_array_blob->GetBufferPointer(),
                                         ps_array_blob->GetBufferSize(), nullptr, &ps_array);
        out("MODE=%s stage=create_ps name=countbits_array hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreateComputeShader(cs_store_blob->GetBufferPointer(),
                                           cs_store_blob->GetBufferSize(), nullptr,
                                           &cs_store);
        out("MODE=%s stage=create_cs name=uav_store_uint hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kMaskSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    // One texture, three bindings: rendered to, stored to by a UAV, sampled.
    ComPtr<ID3D11Texture2D> mask, mask_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kMaskSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE |
                           D3D11_BIND_UNORDERED_ACCESS,
                       mask, mask_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=r32uint_texture_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    const HRESULT hr_rtv = g.device->CreateRenderTargetView(mask.Get(), nullptr, &rtv);
    const HRESULT hr_srv = g.device->CreateShaderResourceView(mask.Get(), nullptr, &srv);
    const HRESULT hr_uav = g.device->CreateUnorderedAccessView(mask.Get(), nullptr, &uav);
    out("MODE=%s stage=create_views rtv_hr=0x%08lx srv_hr=0x%08lx uav_hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_rtv), static_cast<unsigned long>(hr_srv),
        static_cast<unsigned long>(hr_uav));
    const bool have_rtv = SUCCEEDED(hr_rtv);
    const bool have_srv = SUCCEEDED(hr_srv);
    const bool have_uav = SUCCEEDED(hr_uav);

    const unsigned want_uint = 65537u;
    const unsigned want_count = 32u;  // 2/16 * 255 = 31.875
    int failed = 0;
    int items = 0;
    int skipped = 0;
    char extra[320];

    // (a) PS writes one uint per pixel.
    if (!have_rtv) {
        out("MODE=%s ITEM=ps_write_uint RESULT=SKIP reason=rtv_create_failed\n", path);
        ++skipped;
    } else {
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), clear);
        g.context->PSSetShader(ps_write.Get(), nullptr, 0);
        g.context->Draw(3, 0);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);
        const SmallRead back =
            small_read(path, g.context.Get(), mask.Get(), mask_staging.Get(), kMaskSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=ps_write_uint RESULT=FAIL reason=map_read_failed\n", path);
        } else {
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " path=ps_uint4_to_R32_UINT expected=0x00010001"
                        " bits_set=2 hr_draw=0x%08lx", static_cast<unsigned long>(hr_draw));
            if (print_uint_item(path, "ps_write_uint", extra, back, kMaskSize, want_uint))
                ++failed;
        }
    }

    // (b) the same value from a typed UAV store in a compute shader.
    if (!have_uav) {
        out("MODE=%s ITEM=uav_store_uint RESULT=SKIP reason=uav_create_failed\n", path);
        ++skipped;
    } else {
        g.context->CSSetShader(cs_store.Get(), nullptr, 0);
        ID3D11UnorderedAccessView* uav_ptr = uav.Get();
        g.context->CSSetUnorderedAccessViews(0, 1, &uav_ptr, nullptr);
        const UINT groups = static_cast<UINT>(kMaskSize / 16);
        g.context->Dispatch(groups, groups, 1);
        ID3D11UnorderedAccessView* no_uav = nullptr;
        g.context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        g.context->CSSetShader(nullptr, nullptr, 0);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        const SmallRead back =
            small_read(path, g.context.Get(), mask.Get(), mask_staging.Get(), kMaskSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=uav_store_uint RESULT=FAIL reason=map_read_failed\n", path);
        } else {
            _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                        " path=typed_uav_store expected=0x00010001 bits_set=2"
                        " dispatch=%ux%ux1 hr_draw=0x%08lx", groups, groups,
                        static_cast<unsigned long>(hr_draw));
            if (print_uint_item(path, "uav_store_uint", extra, back, kMaskSize, want_uint))
                ++failed;
        }
    }

    // (c) and (d): the mask read through a uint SRV and countbits into BGRA.
    ComPtr<ID3D11Texture2D> out_tex, out_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kMaskSize,
                       D3D11_BIND_RENDER_TARGET, out_tex, out_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=bgra_target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> out_rtv;
    const HRESULT hr_out_rtv = g.device->CreateRenderTargetView(out_tex.Get(), nullptr,
                                                               &out_rtv);
    out("MODE=%s stage=create_bgra_rtv hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_out_rtv));

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = 16;
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cb;
    const HRESULT hr_cb = g.device->CreateBuffer(&cb_desc, nullptr, &cb);
    out("MODE=%s stage=create_constant_buffer bytes=16 usage=dynamic hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_cb));

    struct SampleVariant {
        const char* item;
        ID3D11PixelShader* ps;
        bool array_index;
        const char* note;
    };
    const SampleVariant variants[] = {
        {"countbits_sample", ps_sample.Get(), false,
         "ps=Texture2D_uint_Load_then_countbits_div16"},
        {"countbits_array_index", ps_array.Get(), true,
         "ps=eight_uint_SRVs_cbuffer_selected_idx3_then_countbits"},
    };

    for (const SampleVariant& v : variants) {
        if (!have_srv || FAILED(hr_out_rtv)) {
            out("MODE=%s ITEM=%s RESULT=SKIP reason=srv_or_rtv_create_failed\n", path,
                v.item);
            ++skipped;
            continue;
        }
        if (v.array_index && (FAILED(hr_cb) || !ps_array)) {
            out("MODE=%s ITEM=%s RESULT=SKIP reason=array_variant_unavailable hr=0x%08lx\n",
                path, v.item, static_cast<unsigned long>(hr_cb));
            ++skipped;
            continue;
        }
        if (v.array_index) {
            D3D11_MAPPED_SUBRESOURCE mapped_cb{};
            const HRESULT hr_map =
                g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped_cb);
            if (FAILED(hr_map)) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s RESULT=FAIL reason=constant_map_failed hr=0x%08lx\n",
                    path, v.item, static_cast<unsigned long>(hr_map));
                continue;
            }
            unsigned idx_args[4] = {3u, 0u, 0u, 0u};
            memcpy(mapped_cb.pData, idx_args, sizeof(idx_args));
            g.context->Unmap(cb.Get(), 0);
        }

        ID3D11RenderTargetView* out_rtv_ptr = out_rtv.Get();
        g.context->OMSetRenderTargets(1, &out_rtv_ptr, nullptr);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(out_rtv.Get(), clear);
        if (v.array_index) {
            ID3D11ShaderResourceView* views[8];
            for (int k = 0; k < 8; ++k) views[k] = srv.Get();
            g.context->PSSetShaderResources(0, 8, views);
            ID3D11Buffer* cb_ptr = cb.Get();
            g.context->PSSetConstantBuffers(0, 1, &cb_ptr);
        } else {
            ID3D11ShaderResourceView* view = srv.Get();
            g.context->PSSetShaderResources(0, 1, &view);
        }
        g.context->PSSetShader(v.ps, nullptr, 0);
        g.context->Draw(3, 0);
        ID3D11ShaderResourceView* no_srvs[8] = {nullptr, nullptr, nullptr, nullptr,
                                                nullptr, nullptr, nullptr, nullptr};
        g.context->PSSetShaderResources(0, 8, no_srvs);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);

        const SmallRead back = small_read(path, g.context.Get(), out_tex.Get(),
                                          out_staging.Get(), kMaskSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, v.item);
            continue;
        }
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " path=countbits_of_0x00010001 expected=32_of_255_value_range_31_to_33"
                    " note=%s hr_draw=0x%08lx", v.note, static_cast<unsigned long>(hr_draw));
        if (print_plane_item(path, v.item, extra, back, kMaskSize,
                             Rgba{static_cast<int>(want_count), static_cast<int>(want_count),
                                  static_cast<int>(want_count), 255},
                             2))
            ++failed;
    }

    out("MODE=%s SUMMARY items=%d failed=%d skipped=%d formats=R32_UINT,B8G8R8A8_UNORM"
        " size=%dx%d expected_uint=0x00010001 expected_countbits_value=32\n", path, items,
        failed, skipped, kMaskSize, kMaskSize);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// dualsrc-blend: the blend factors a coverage shader uses. The PS writes an
// opaque black to SV_Target0 and alpha 0.5 to SV_Target1, the target is cleared
// white, and only the SrcBlend/DestBlend factors change between items.
//   src1_alpha   SRC1_ALPHA/INV_SRC1_ALPHA  -> 0.5 black over white = 128 grey
//   src1_color   SRC1_COLOR/INV_SRC1_COLOR  -> source1 rgb is (0,0,0), so the
//                                              factor is 0 and white survives;
//                                              a driver that maps SRC1_COLOR to
//                                              SRC1_ALPHA reports 128 here
//   src_alpha    SRC_ALPHA/INV_SRC_ALPHA    -> source0 alpha is 1, fully black
// ---------------------------------------------------------------------------
const char* kDualPs =
    "struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };\n"
    "PSOut main() {\n"
    "    PSOut o;\n"
    "    o.c0 = float4(0.0, 0.0, 0.0, 1.0);\n"
    "    o.c1 = float4(0.0, 0.0, 0.0, 0.5);\n"
    "    return o;\n"
    "}\n";

int run_dualsrc_blend(bool warp, bool debug_layer) {
    const char* path = "dualsrc-blend";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "dual_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "dual_ps", kDualPs, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr, &ps);
        out("MODE=%s stage=create_ps targets=2 dual_source=yes hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kDualSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    struct BlendCase {
        const char* item;
        D3D11_BLEND src;
        D3D11_BLEND dst;
        const char* factors;
        Rgba want;
        const char* expected_text;
    };
    const BlendCase cases[] = {
        {"src1_alpha_blend", D3D11_BLEND_SRC1_ALPHA, D3D11_BLEND_INV_SRC1_ALPHA,
         "SRC1_ALPHA/INV_SRC1_ALPHA", Rgba{128, 128, 128, 255},
         "0.5_black_over_white_grey_128"},
        {"src1_color_blend", D3D11_BLEND_SRC1_COLOR, D3D11_BLEND_INV_SRC1_COLOR,
         "SRC1_COLOR/INV_SRC1_COLOR", Rgba{255, 255, 255, 255},
         "source1_rgb_black_factor_zero_white_255"},
        {"src_alpha_blend", D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
         "SRC_ALPHA/INV_SRC_ALPHA", Rgba{0, 0, 0, 255}, "source0_alpha_one_black_0"},
    };
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    int failed = 0;
    int items = 0;
    int skipped = 0;

    for (const BlendCase& c : cases) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = c.src;
        bd.RenderTarget[0].DestBlend = c.dst;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        ComPtr<ID3D11BlendState> blend;
        const HRESULT hr_blend = g.device->CreateBlendState(&bd, &blend);
        out("MODE=%s stage=create_blend_state factors=%s hr=0x%08lx\n", path, c.factors,
            static_cast<unsigned long>(hr_blend));
        if (FAILED(hr_blend)) {
            out("MODE=%s ITEM=%s RESULT=SKIP reason=blend_state_create_failed\n", path,
                c.item);
            ++skipped;
            continue;
        }

        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kDualSize,
                           D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path, c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        const HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv);
        if (FAILED(hr_rtv)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
                c.item, static_cast<unsigned long>(hr_rtv));
            continue;
        }
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->ClearRenderTargetView(rtv.Get(), white);
        const FLOAT blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        g.context->OMSetBlendState(blend.Get(), blend_factor, 0xffffffff);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        g.context->Draw(3, 0);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);

        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kDualSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }
        const RECT rect{0, 0, kDualSize, kDualSize};
        const PixelStats s = analyze(back.bytes.data(), back.pitch, kDualSize, kDualSize,
                                     rect);
        const unsigned long long matched =
            count_color_match(back.bytes.data(), back.pitch, rect, c.want, 2);
        const long long area = static_cast<long long>(kDualSize) * kDualSize;
        char extra[320];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " region=0,0,%d,%d blend=%s blend_factor=1,1,1,1"
                    " expected=%s alpha_channel_not_compared hr_draw=0x%08lx", kDualSize,
                    kDualSize, c.factors, c.expected_text,
                    static_cast<unsigned long>(hr_draw));
        // count_color_match compares B/G/R only, so the alpha channel of the
        // readback is reported by analyze/plane stats instead of being asserted.
        if (print_color_item(path, c.item, c.want,
                             Rgba{back.bytes[0], back.bytes[1], back.bytes[2], back.bytes[3]},
                             matched, area, s))
            ++failed;
    }

    out("MODE=%s SUMMARY items=%d failed=%d skipped=%d targets=%d"
        " ps_outputs=SV_Target0_opaque_black,SV_Target1_alpha_0.5\n", path, items, failed,
        skipped, items);
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// forced-sample: does D3D11's ForcedSampleCount survive to the rasterizer?
// ---------------------------------------------------------------------------
// D2D asks for deterministic coverage with ForcedSampleCount rather than multi
// sampling the target: the rasterizer is told to produce 16 coverage samples
// while the attachment stays single sampled, and the coverage shader reads
// SV_Coverage. If that count is dropped, SV_Coverage is 0x0001 for every
// fragment, so every antialiased edge resolves to the same coverage value -- one
// flat colour instead of a gradient.
//
// A full-screen quad covers all samples, so countbits(SV_Coverage)/16 is 1.0 and
// the target must be white. Two levels means the count reached the shader; a
// constant 16/255 means only one coverage sample existed.
const char* kForcedVs =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kForcedPs =
    "float4 main(float4 pos : SV_POSITION, uint cov : SV_Coverage) : SV_Target {\n"
    "    float c = (float)countbits(cov) / 16.0;\n"
    "    return float4(c, c, c, 1.0);\n"
    "}\n";

constexpr int kForcedSize = 64;

int run_forced_sample(bool warp, bool debug_layer) {
    const char* path = "forced-sample";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "forced_vs", kForcedVs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "forced_ps", kForcedPs, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr, &ps);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // Single-sampled target with ForcedSampleCount 16: the combination D2D uses
    // to get coverage without paying for a multisampled surface.
    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kForcedSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed\n", path);
        return 2;
    }

    // ForcedSampleCount lives in D3D11_RASTERIZER_DESC1 and needs the D3D11.1
    // device, so the state is created through ID3D11Device1. A device that
    // cannot be queried for D3D11.1 is itself worth reporting: that is one way
    // the count could never be set.
    ComPtr<ID3D11Device1> device1;
    const HRESULT hr_dev1 = g.device.As(&device1);
    out("MODE=%s stage=query_device1 hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr_dev1));
    if (FAILED(hr_dev1)) {
        ++g_failures;
        out("MODE=%s ITEM=coverage_full_quad RESULT=FAIL reason=no_d3d11_1_device\n", path);
        return 2;
    }

    D3D11_RASTERIZER_DESC1 rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ForcedSampleCount = 16;
    rd.AntialiasedLineEnable = FALSE;
    // CreateRasterizerState1 wants its own interface; RSSetState on the context
    // takes the base one, so keep both and hand the derived state to the base
    // pointer once it exists.
    ComPtr<ID3D11RasterizerState1> raster1;
    hr = device1->CreateRasterizerState1(&rd, &raster1);
    ComPtr<ID3D11RasterizerState> raster;
    if (SUCCEEDED(hr)) hr = raster1.As(&raster);
    out("MODE=%s stage=create_rasterizer forced_sample_count=16 msaa_attachment=1"
        " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rasterizer_create_failed\n", path);
        return 2;
    }

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->ClearRenderTargetView(rtv.Get(), black);
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<FLOAT>(kForcedSize);
    vp.Height = static_cast<FLOAT>(kForcedSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g.context->RSSetViewports(1, &vp);
    g.context->RSSetState(raster.Get());
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->Draw(3, 0);
    g.context->Flush();
    const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
    g.context->OMSetRenderTargets(0, nullptr, nullptr);

    const SmallRead back =
        small_read(path, g.context.Get(), tex.Get(), staging.Get(), kForcedSize, 4);
    if (!back.ok) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const RECT rect{0, 0, kForcedSize, kForcedSize};
    const PixelStats s = analyze(back.bytes.data(), back.pitch, kForcedSize, kForcedSize, rect);
    // The centre pixel is fully covered either way; its value is what tells the
    // two worlds apart.
    const size_t off = static_cast<size_t>(kForcedSize / 2) * back.pitch +
                       static_cast<size_t>(kForcedSize / 2) * 4;
    const int got_r = back.bytes[off + 2];
    // countbits(0x0001)/16 = 16/255; countbits(0xffff)/16 = 255/255.
    const bool sixteen_samples = got_r >= 250;
    const bool one_sample = got_r >= 8 && got_r <= 24;
    char extra[320];
    _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                " region=0,0,%d,%d forced_sample_count=16 expected=255_from_0xffff"
                " one_sample_would_be_16 unique=%zu hr_draw=0x%08lx", kForcedSize,
                kForcedSize, s.unique_colors, static_cast<unsigned long>(hr_draw));
    out("MODE=%s ITEM=coverage_full_quad%s sampled_bgra=%d,%d,%d,%d RESULT=%s"
        " reason=%s\n", path, extra, back.bytes[off + 0], back.bytes[off + 1],
        back.bytes[off + 2], back.bytes[off + 3],
        sixteen_samples ? "PASS" : "FAIL",
        sixteen_samples ? "ok" : (one_sample ? "forced_sample_count_dropped_one_sample"
                                            : "unexpected_coverage_value"));
    if (!sixteen_samples) ++g_failures;
    out("MODE=%s SUMMARY items=1 failed=%d\n", path, sixteen_samples ? 0 : 1);
    return sixteen_samples ? 0 : 2;
}

// ---------------------------------------------------------------------------
// msaa-aa: the antialiasing path a feature level 11.0 device is left with
// ---------------------------------------------------------------------------
// ForcedSampleCount is an 11.1 feature: this stack reports 11.0 (DXVK's default
// probe list in d3d11_main.cpp omits 11_1), so D2D cannot use it and has to fall
// back to a multisampled target plus resolve. If MSAA silently degrades to one
// sample, every edge comes out hard, which is what the AA cases show.
//
// A triangle covers half the target with a diagonal edge. Sampling along that
// edge on a resolved target gives intermediate colours only when more than one
// sample per pixel was actually shaded.
const char* kMsaaVs =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    // p is (0,0) (2,0) (0,2); p-1 gives clip (-1,-1) (1,-1) (-1,1), i.e.\n"
    "    // bottom-left, bottom-right and top-left, so the hypotenuse is the main\n"
    "    // pixel diagonal from (0,0) to (63,63).\n"
    "    o.pos = float4(p.x - 1.0, p.y - 1.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kMsaaPs =
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    // Green against the magenta clear keeps the three states separable in R,G:
    // magenta 255,0 / green fill 0,255 / untouched black 0,0.
    "    return float4(0.0, 1.0, 0.0, 1.0);\n"
    "}\n";

constexpr int kMsaaSize = 64;

// Draws a single triangle whose hypotenuse crosses the target diagonally, at the
// given sample count, resolves it and reports the colour spread along the edge.
static void run_msaa_case(const char* path, Gpu& g, int samples, bool draw, bool clear,
                          ID3D11VertexShader* vs, ID3D11PixelShader* ps) {
    char label[64];
    // The label carries both flags, since a draw without a clear separates a lost
    // draw from a lost deferred clear.
    _snprintf_s(label, sizeof(label), _TRUNCATE, "%s%d%s", draw ? "msaa" : "clear",
                samples, clear ? "" : "noclr");

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kMsaaSize;
    td.Height = kMsaaSize;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = static_cast<UINT>(samples);
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> msaa;
    const HRESULT hr_msaa = g.device->CreateTexture2D(&td, nullptr, &msaa);
    out("MODE=%s ITEM=%s stage=create_msaa samples=%d hr=0x%08lx\n", path, label,
        samples, static_cast<unsigned long>(hr_msaa));
    if (FAILED(hr_msaa)) {
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=msaa_target_unsupported\n", path, label);
        return;
    }

    // ResolveSubresource requires a DEFAULT destination; a STAGING texture is
    // rejected, so the resolve target and the readback staging are separate.
    td.SampleDesc.Count = 1;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = 0;
    ComPtr<ID3D11Texture2D> resolved;
    const HRESULT hr_resolved = g.device->CreateTexture2D(&td, nullptr, &resolved);
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    const HRESULT hr_staging = g.device->CreateTexture2D(&td, nullptr, &staging);
    out("MODE=%s ITEM=%s stage=create_resolve hr_resolved=0x%08lx hr_staging=0x%08lx\n",
        path, label, static_cast<unsigned long>(hr_resolved),
        static_cast<unsigned long>(hr_staging));
    if (FAILED(hr_resolved) || FAILED(hr_staging)) {
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=resolve_target_create_failed\n", path, label);
        return;
    }

    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g.device->CreateRenderTargetView(msaa.Get(), nullptr, &rtv))) {
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=msaa_rtv_create_failed\n", path, label);
        return;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.MultisampleEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    if (FAILED(g.device->CreateRasterizerState(&rd, &raster))) {
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=rasterizer_create_failed\n", path, label);
        return;
    }

    // Magenta clear: a target that stays black means the render target view
    // itself never took the clear, while magenta leaving only the triangle's
    // half in place means the clear worked and the draw was lost.
    const float clear_color[4] = {1.0f, 0.0f, 1.0f, 1.0f};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    if (clear) g.context->ClearRenderTargetView(rtv.Get(), clear_color);
    // Force the clear down to the GPU before the draw runs. Without this the clear
    // stays deferred, and ResolveSubresource short-circuits it straight onto the
    // destination (resolveImageClear), so the multisampled image is never actually
    // cleared and the case proves nothing. Flush invalidates context state, so the
    // render target and shaders are bound again below, and the sequence is
    // identical with and without the flush.
    if (clear) {
        g.context->Flush();
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    }
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<FLOAT>(kMsaaSize);
    vp.Height = static_cast<FLOAT>(kMsaaSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g.context->RSSetViewports(1, &vp);
    g.context->RSSetState(raster.Get());
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs, nullptr, 0);
    g.context->PSSetShader(ps, nullptr, 0);
    if (draw) g.context->Draw(3, 0);
    g.context->OMSetRenderTargets(0, nullptr, nullptr);
    g.context->ResolveSubresource(resolved.Get(), 0, msaa.Get(), 0,
                                  DXGI_FORMAT_B8G8R8A8_UNORM);
    g.context->CopyResource(staging.Get(), resolved.Get());
    g.context->Flush();

    const SmallRead back =
        small_read(path, g.context.Get(), resolved.Get(), staging.Get(), kMsaaSize, 4);
    if (!back.ok) {
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, label);
        return;
    }

    // Walk the whole interior and count distinct values. Sampling along the edge
    // itself only ever gives one coverage value (every pixel there is half
    // covered), so the measurement has to see the fringe as a whole: with more
    // than one sample the diagonal boundary is spread over several levels, with
    // one sample it can only be background and fill.
    std::set<int> seen;
    char edge[512] = {0};
    size_t edge_len = 0;
    int min_v = 255, max_v = 0;
    for (int y = 4; y < kMsaaSize - 4; ++y) {
        for (int x = 4; x < kMsaaSize - 4; ++x) {
            const size_t off =
                static_cast<size_t>(y) * back.pitch + static_cast<size_t>(x) * 4;
            const int r = back.bytes[off + 1];  // green: fill 255, magenta 0
            seen.insert(r);
            if (r < min_v) min_v = r;
            if (r > max_v) max_v = r;
        }
    }
    // Also record the row that crosses the edge, as a compact fingerprint.
    {
        const int y = kMsaaSize / 2;
        for (int x = kMsaaSize / 2 - 10; x <= kMsaaSize / 2 + 10; ++x) {
            const size_t off =
                static_cast<size_t>(y) * back.pitch + static_cast<size_t>(x) * 4;
            {
                // B=untouched black, M=magenta clear, G=green fill, ?=mixed
                const int pr = back.bytes[off + 2];
                const int pg = back.bytes[off + 1];
                const char code = (pr < 8 && pg < 8) ? 'B'
                                : (pr > 247 && pg < 8) ? 'M'
                                : (pr < 8 && pg > 247) ? 'G'
                                : (pr > 8 && pg > 8) ? '?' : '.';
                if (edge_len + 2 < sizeof(edge)) edge[edge_len++] = code;
            }
        }
    }
    // Corner pixel as R,G: 255,0 is the magenta clear surviving (clear worked,
    // draw lost); 0,0 is a black target that took neither clear nor draw.
    const size_t corner_off = static_cast<size_t>(1) * back.pitch + 4;
    const int corner_r = back.bytes[corner_off + 2];
    const int corner_g = back.bytes[corner_off + 1];
    // Two levels means the resolve came out hard; four or more means the fringe
    // unreachable.
    // Two levels means the resolve came out hard; four or more means the fringe
    // survived. A single-sample target has to show two levels, which is the
    // control that the geometry covers the sampled area at all.
    const bool multisampled = (samples == 1) ? (seen.size() >= 2) : (seen.size() >= 4);
    out("MODE=%s ITEM=%s samples=%d corner_rg=%d,%d midrow=[%s] distinct=%zu min=%d max=%d"
        " expected_at_least=4 RESULT=%s reason=%s\n", path, label, samples, corner_r,
        corner_g, edge, seen.size(), min_v, max_v, multisampled ? "PASS" : "FAIL",
        multisampled ? "ok" : "msaa_resolved_as_one_sample");
    if (!multisampled) ++g_failures;
}

int run_msaa_aa(bool warp, bool debug_layer) {
    const char* path = "msaa-aa";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "msaa_vs", kMsaaVs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "msaa_ps", kMsaaPs, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                            vs_blob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                           ps_blob->GetBufferSize(), nullptr, &ps))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed\n", path);
        return 2;
    }

    const int failed_before = g_failures;
    // 1 sample first: same geometry and shaders on a plain target. If this comes
    // out black too, the multisample path was never the problem.
    run_msaa_case(path, g, 1, true, true, vs.Get(), ps.Get());
    run_msaa_case(path, g, 2, true, true, vs.Get(), ps.Get());
    run_msaa_case(path, g, 4, true, true, vs.Get(), ps.Get());
    run_msaa_case(path, g, 8, true, true, vs.Get(), ps.Get());
    run_msaa_case(path, g, 4, false, true, vs.Get(), ps.Get());
    run_msaa_case(path, g, 4, true, false, vs.Get(), ps.Get());
    const int failed = g_failures - failed_before;
    out("MODE=%s SUMMARY items=5 failed=%d\n", path, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// channel-probe: where does D2D's text coverage actually land?
// ---------------------------------------------------------------------------
// Every text item so far judged RGB only. On a B8G8R8A8 target with ALPHA_MODE
// IGNORE, D2D is free to write the glyph coverage into alpha and leave RGB at
// the brush colour, which reads as "one flat colour" in an RGB-only statistic
// while the coverage is in fact present. This mode draws the same text layout
// and reports each channel separately: min/max/distinct per channel plus how
// many pixels have a non-constant alpha. If alpha varies while RGB does not, the
// defect is in the probe's judgement, not in the stack.
struct ChannelStats {
    int min = 255;
    int max = 0;
    size_t distinct = 0;
    unsigned long long varying_pixels = 0;
};

ChannelStats channel_stats(const uint8_t* data, int pitch, RECT rect, int channel) {
    ChannelStats cs;
    std::unordered_set<unsigned char> values;
    rect = clipped(rect, kWidth, kHeight);
    for (int y = rect.top; y < rect.bottom; ++y) {
        const uint8_t* row = data + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        for (int x = rect.left; x < rect.right; ++x) {
            const int v = static_cast<int>(row[x * 4 + channel]);
            if (v < cs.min) cs.min = v;
            if (v > cs.max) cs.max = v;
            values.insert(row[x * 4 + channel]);
        }
    }
    cs.distinct = values.size();
    cs.varying_pixels = (cs.max > cs.min) ? 1ull : 0ull;
    return cs;
}

int run_channel_probe(bool warp, bool debug_layer) {
    const char* path = "channel-probe";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<IDWriteTextLayout> layout;
    HRESULT hr = g.dwrite->CreateTextLayout(kText, kTextLen, g.format.Get(), 496.0f, 112.0f,
                                            &layout);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=text_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    const D2D1_COLOR_F white = D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
    Target t;
    if (!target_create(path, g, warp, t)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID2D1SolidColorBrush> black;
    hr = t.rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f), &black);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=solid_brush_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    t.rt->BeginDraw();
    t.rt->Clear(white);
    t.rt->DrawTextLayout(D2D1::Point2F(8.0f, 8.0f), layout.Get(), black.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_NONE);
    const HRESULT hr_end = t.rt->EndDraw();
    out("MODE=%s stage=end_draw hr=0x%08lx\n", path, static_cast<unsigned long>(hr_end));

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!target_map(path, g, t, mapped)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }
    const uint8_t* base = static_cast<const uint8_t*>(mapped.pData);
    const int pitch = static_cast<int>(mapped.RowPitch);

    // The text region, reported per channel. BGRA byte order means 0=B, 1=G,
    // 2=R, 3=A.
    const RECT text_rect_value = text_rect();
    const ChannelStats ch[4] = {
        channel_stats(base, pitch, text_rect_value, 0),
        channel_stats(base, pitch, text_rect_value, 1),
        channel_stats(base, pitch, text_rect_value, 2),
        channel_stats(base, pitch, text_rect_value, 3),
    };
    const PixelStats s = analyze(base, pitch, kWidth, kHeight, text_rect_value);
    g.context->Unmap(t.staging.Get(), 0);

    out("MODE=%s ITEM=text_channels region=%d,%d,%d,%d"
        " b_min=%d b_max=%d b_distinct=%zu"
        " g_min=%d g_max=%d g_distinct=%zu"
        " r_min=%d r_max=%d r_distinct=%zu"
        " a_min=%d a_max=%d a_distinct=%zu"
        " rgb_distinct=%zu dark_pixels=%llu unique_rgb=%zu expected=coverage_in_some_channel"
        " hr_end=0x%08lx\n",
        path, text_rect_value.left, text_rect_value.top, text_rect_value.right,
        text_rect_value.bottom, ch[0].min, ch[0].max, ch[0].distinct, ch[1].min, ch[1].max,
        ch[1].distinct, ch[2].min, ch[2].max, ch[2].distinct, ch[3].min, ch[3].max,
        ch[3].distinct, s.unique_colors, s.dark, s.unique_colors,
        static_cast<unsigned long>(hr_end));

    // The pass condition is only "some channel carries more than one value":
    // this mode exists to find where the coverage went, not to grade the stack.
    const bool any_varying = ch[0].max > ch[0].min || ch[1].max > ch[1].min ||
                             ch[2].max > ch[2].min || ch[3].max > ch[3].min;
    out("MODE=%s ITEM=text_channels_verdict RESULT=%s reason=%s\n", path,
        any_varying ? "PASS" : "FAIL",
        any_varying ? "some_channel_varies" : "all_channels_constant");
    if (!any_varying) ++g_failures;
    out("MODE=%s SUMMARY items=1 failed=%d\n", path, any_varying ? 0 : 1);
    return any_varying ? 0 : 2;
}

// ---------------------------------------------------------------------------
// caps-probe: the capability surface D2D consults before picking a path
// ---------------------------------------------------------------------------
int run_caps_probe(bool warp, bool debug_layer) {
    const char* path = "caps-probe";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());
    d2d_capability_surface(path, g.device.Get());
    out("MODE=%s SUMMARY items=1 failed=0 note=diff_against_warp_by_item_name\n", path);
    return 0;
}

// ---------------------------------------------------------------------------
// coverage-mask: D2D's own coverage formula, end to end
// ---------------------------------------------------------------------------
// Both coverage modes render into the same size target, so the size is declared
// here, ahead of its first use.
constexpr int kCovSize = 64;

// d2d1.dll's embedded shaders compute geometric coverage as
//     mask = g_coverageTexture[i].Load(...);            // R32_UINT bitmask
//     cov  = (float)countbits(mask) / 16.0;
//     clip(cov - 1.0/32.0);
// This mode feeds one row of masks whose population counts run 0..16 and reads
// the resulting coverage back. A correct chain yields 17 distinct steps; two
// steps mean coverage is being collapsed to on/off, which is what the device
// shows for antialiased edges while the reference keeps the gradient.
const char* kCovMaskPs =
    "Texture2D<uint> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint mask = src.Load(int3(int2(pos.xy), 0));\n"
    "    float cov = (float)countbits(mask) / 16.0;\n"
    "    clip(cov - 1.0 / 32.0);\n"
    "    return float4(cov, cov, cov, 1.0);\n"
    "}\n";

// Masks with exactly n bits set, for n = 0..16. The low n bits are set, which
// keeps the value well inside the 16-sample model D2D uses.
constexpr int kCovMaskSamples = 16;
// The mask texture matches the render target so pos.xy indexes it directly; the
// population count depends only on x, so any row shows the whole ramp.
constexpr int kCovMaskWidth = 64;
constexpr int kCovMaskHeight = 64;

int run_coverage_mask(bool warp, bool debug_layer) {
    const char* path = "coverage-mask";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "covmask_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "covmask_ps", kCovMaskPs, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr, &ps);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // The mask texture: one row of population counts 0..16, uploaded as R32_UINT
    // and read through a uint SRV, which is what D2D's coverage texture is.
    std::vector<unsigned int> masks(static_cast<size_t>(kCovMaskWidth) * kCovMaskHeight, 0u);
    for (int y = 0; y < kCovMaskHeight; ++y) {
        for (int x = 0; x < kCovMaskWidth; ++x) {
            const int n = x % (kCovMaskSamples + 1);
            masks[static_cast<size_t>(y) * kCovMaskWidth + x] =
                (n >= 32) ? 0xffffffffu : ((n == 0) ? 0u : ((1u << n) - 1u));
        }
    }
    D3D11_TEXTURE2D_DESC md{};
    md.Width = kCovMaskWidth;
    md.Height = kCovMaskHeight;
    md.MipLevels = 1;
    md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R32_UINT;
    md.SampleDesc.Count = 1;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = masks.data();
    init.SysMemPitch = kCovMaskWidth * 4;
    ComPtr<ID3D11Texture2D> mask_tex;
    hr = g.device->CreateTexture2D(&md, &init, &mask_tex);
    out("MODE=%s stage=create_mask_texture fmt=R32_UINT size=%dx%d hr=0x%08lx\n", path,
        kCovMaskWidth, kCovMaskHeight, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_texture_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11ShaderResourceView> mask_srv;
    hr = g.device->CreateShaderResourceView(mask_tex.Get(), nullptr, &mask_srv);
    out("MODE=%s stage=create_mask_srv hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_srv_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kCovSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed\n", path);
        return 2;
    }

    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    g.context->ClearRenderTargetView(rtv.Get(), white);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[1] = {mask_srv.Get()};
    g.context->PSSetShaderResources(0, 1, srvs);
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<FLOAT>(kCovSize);
    vp.Height = static_cast<FLOAT>(kCovSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g.context->RSSetViewports(1, &vp);
    g.context->IASetInputLayout(nullptr);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->Draw(3, 0);
    g.context->Flush();
    const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
    ID3D11ShaderResourceView* no_srv = nullptr;
    g.context->PSSetShaderResources(0, 1, &no_srv);
    g.context->OMSetRenderTargets(0, nullptr, nullptr);

    const SmallRead back =
        small_read(path, g.context.Get(), tex.Get(), staging.Get(), kCovSize, 4);
    if (!back.ok) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=map_read_failed\n", path);
        return 2;
    }

    // The mask row is 32 texels over a 64px target, so each texel covers two
    // pixels; sample the left pixel of each texel and collect the distinct
    // coverage values in mask order.
    const int y = kCovSize / 2;
    std::set<int> seen;
    char ramp[400];
    size_t used = 0;
    ramp[0] = 0;
    for (int i = 0; i <= kCovMaskSamples; ++i) {
        const int x = (i * kCovSize) / kCovMaskWidth;
        const int clamped = x < kCovSize ? x : kCovSize - 1;
        const size_t off = static_cast<size_t>(y) * back.pitch +
                           static_cast<size_t>(clamped) * 4;
        const int v = back.bytes[off + 2];
        seen.insert(v);
        const int n = _snprintf_s(ramp + used, sizeof(ramp) - used, _TRUNCATE, "%s%d",
                                  i ? "," : "", v);
        if (n > 0) used += static_cast<size_t>(n);
    }

    // 0 samples must be clipped away (white stays) and the rest must form a
    // rising staircase of distinct levels. Coverage is written as grey here, so
    // full coverage is white, not ink; the discriminating property is the number
    // of distinct steps, which a collapsed on/off chain cannot produce.
    const int first = back.bytes[static_cast<size_t>(y) * back.pitch + 2];
    bool monotonic = true;
    int prev = first;
    for (int i = 1; i <= kCovMaskSamples; ++i) {
        const int x = (i * kCovSize) / kCovMaskWidth;
        const int px = back.bytes[static_cast<size_t>(y) * back.pitch +
                                  static_cast<size_t>(x < kCovSize ? x : kCovSize - 1) * 4 +
                                  2];
        if (px < prev) monotonic = false;
        prev = px;
    }
    const int last_x = (kCovMaskSamples * kCovSize) / kCovMaskWidth;
    const int last = back.bytes[static_cast<size_t>(y) * back.pitch +
                                static_cast<size_t>(last_x < kCovSize ? last_x
                                                                     : kCovSize - 1) * 4 + 2];
    const bool zero_clipped = first >= 250;
    const bool full_coverage = last >= 250;
    const bool steps = seen.size() >= 5;
    const bool rising = monotonic && (last >= 240);
    const bool ok = zero_clipped && full_coverage && steps && rising;
    char extra[360];
    _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                " row=%d masks=popcount_0_to_16 expected=17_step_rising_ramp"
                " distinct=%zu zero_clipped=%s full_coverage=%s rising=%s"
                " hr_draw=0x%08lx", y, seen.size(), zero_clipped ? "yes" : "no",
                full_coverage ? "yes" : "no", rising ? "yes" : "no",
                static_cast<unsigned long>(hr_draw));
    const char* reason = ok ? "ok"
                            : (!steps ? "coverage_quantised_to_two_levels"
                                      : (!zero_clipped ? "zero_coverage_not_clipped"
                                                       : "coverage_ramp_not_rising"));
    out("MODE=%s ITEM=mask_ramp%s ramp=%s RESULT=%s reason=%s\n", path, extra, ramp,
        ok ? "PASS" : "FAIL", reason);
    if (!ok) ++g_failures;
    out("MODE=%s SUMMARY items=1 failed=%d\n", path, ok ? 0 : 1);
    return ok ? 0 : 2;
}

// ---------------------------------------------------------------------------
// interp-probe: does a vertex-varying float actually vary across the triangle?
// ---------------------------------------------------------------------------
// Every earlier varying case sent a constant (0.5), so a pipeline that delivered
// one constant to every fragment would still have passed them. Antialiased
// edges and glyph coverage are both built from values that change per pixel, so
// this mode interpolates a real gradient and then reads it back as a ramp. A
// gradient that comes out flat means the interpolation stage, not the blend or
// the mask, is what turns coverage into a constant.
const char* kInterpVs =
    "struct VSOut { float4 pos : SV_POSITION; float v : VALUE; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    o.v = p.x;\n"
    "    return o;\n"
    "}\n";

// The same geometry with the gradient reversed. Under real interpolation this
// falls from 255 to 0 across the row; under flat semantics every fragment takes
// the provoking vertex value, so the ramp turns into a constant 255 instead of a
// decreasing one. The pair is what separates "interpolates" from "is flat".
const char* kInterpVsReversed =
    "struct VSOut { float4 pos : SV_POSITION; float v : VALUE; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    o.v = 1.0 - p.x;\n"
    "    return o;\n"
    "}\n";

// A diagonal gradient weights both axes, so a single flattened coordinate cannot
// mimic the expected slope.
const char* kInterpVsDiagonal =
    "struct VSOut { float4 pos : SV_POSITION; float v : VALUE; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    o.v = (p.x + p.y) * 0.5;\n"
    "    return o;\n"
    "}\n";

// The PS declares SV_POSITION first so VALUE lands in v1, matching the VS's o1.
// Declaring VALUE alone would put it in v0 while the VS writes o1, and both this
// stack and the reference then read whatever happens to sit in v0 -- the probe
// would be measuring the register mismatch instead of the interpolation.
const char* kInterpPsFloat =
    "float4 main(float4 pos : SV_POSITION, float v : VALUE) : SV_Target {\n"
    "    return float4(v, v, v, 1.0);\n"
    "}\n";

// flat declarations are the shape D2D's glyph shaders use for their packed
// attributes; the same gradient through a flat varying must arrive as a single
// value, which also shows whether flat is honoured at all. SV_POSITION is
// declared first for the same register reason as above.
const char* kInterpPsFlat =
    "float4 main(float4 pos : SV_POSITION, nointerpolation float v : VALUE)"
    " : SV_Target { return float4(v, v, v, 1.0); }\n";

constexpr int kInterpSize = 64;

int run_interp_probe(bool warp, bool debug_layer) {
    const char* path = "interp-probe";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    struct InterpCase {
        const char* item;
        const char* vs_src;
        bool expect_ramp;
        const char* expected_text;
    } cases[] = {
        {"gradient_ramp", kInterpVs, true, "increasing_ramp_spread_ge_96"},
        {"gradient_reversed", kInterpVsReversed, true, "decreasing_ramp_spread_le_minus_96"},
        {"gradient_diagonal", kInterpVsDiagonal, true, "diagonal_ramp_spread_ge_96"},
    };

    int failed = 0;
    int items = 0;
    for (const InterpCase& c : cases) {
        ComPtr<ID3DBlob> vs_blob, ps_blob;
        const char* used_profile = nullptr;
        HRESULT hr = a8_compile(path, c.item, c.vs_src, "vs_5_0", "vs_4_0",
                                vs_blob.GetAddressOf(), &used_profile);
        if (SUCCEEDED(hr))
            hr = a8_compile(path, "interp_ps", kInterpPsFloat, "ps_5_0", "ps_4_0",
                            ps_blob.GetAddressOf(), &used_profile);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n",
                path, c.item, static_cast<unsigned long>(hr));
            continue;
        }
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr, &vs);
        if (SUCCEEDED(hr))
            hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                             ps_blob->GetBufferSize(), nullptr, &ps);
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_create_failed hr=0x%08lx\n",
                path, c.item, static_cast<unsigned long>(hr));
            continue;
        }

        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kInterpSize,
                           D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path, c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed\n", path, c.item);
            continue;
        }

        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->ClearRenderTargetView(rtv.Get(), black);
        g.context->VSSetShader(vs.Get(), nullptr, 0);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<FLOAT>(kInterpSize);
        vp.Height = static_cast<FLOAT>(kInterpSize);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        g.context->RSSetViewports(1, &vp);
        g.context->IASetInputLayout(nullptr);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->Draw(3, 0);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);

        ++items;
        const SmallRead back =
            small_read(path, g.context.Get(), tex.Get(), staging.Get(), kInterpSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }

        const int y = kInterpSize / 2;
        int got[5] = {0, 0, 0, 0, 0};
        const int xs[5] = {0, kInterpSize / 4, kInterpSize / 2, 3 * kInterpSize / 4,
                           kInterpSize - 1};
        char ramp[200];
        size_t used = 0;
        ramp[0] = 0;
        for (int i = 0; i < 5; ++i) {
            const size_t off = static_cast<size_t>(y) * back.pitch +
                               static_cast<size_t>(xs[i]) * 4;
            got[i] = back.bytes[off + 2];
            const int n = _snprintf_s(ramp + used, sizeof(ramp) - used, _TRUNCATE, "%s%d",
                                      i ? "," : "", got[i]);
            if (n > 0) used += static_cast<size_t>(n);
        }
        const int spread = got[4] - got[0];
        // A ramp across the triangle must move by most of the 0..255 range; 96
        // keeps the bar well above one quantisation step while tolerating the row
        // being sampled inside the triangle rather than at its extremes.
        const bool ok = c.expect_ramp ? (spread >= 96 || spread <= -96) : (spread == 0);
        char extra[320];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " row=%d xs=0,%d,%d,%d,%d expected=%s spread=%d hr_draw=0x%08lx", y,
                    kInterpSize / 4, kInterpSize / 2, 3 * kInterpSize / 4, kInterpSize - 1,
                    c.expected_text, spread, static_cast<unsigned long>(hr_draw));
        out("MODE=%s ITEM=%s%s ramp=%s RESULT=%s reason=%s\n", path, c.item, extra, ramp,
            ok ? "PASS" : "FAIL", ok ? "ok" : "interpolated_value_is_constant");
        if (!ok) ++failed;
    }

    if (failed) ++g_failures;
    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// coverage-probe: does fixed-function blend read the destination?
// ---------------------------------------------------------------------------
// The same premultiplied half-covered red is blended over a white and over a
// black clear. A blend that reads the destination gives two different results;
// a blend that was collapsed to "store the source" gives the same result twice,
// and no coverage amount can ever survive. D2D's text and AA output are both
// premultiplied, so this single pair separates "blend ignores dst" from "the
// coverage value itself is wrong".
const char* kCovPsPremulRed =
    "float4 main() : SV_Target { return float4(0.5f, 0.0f, 0.0f, 0.5f); }\n";

// D2D drives analytic coverage through the blend factor: the pixel shader
// writes an opaque colour and OMSetBlendState supplies the coverage amount as
// BLEND_FACTOR/INV_BLEND_FACTOR. If the constant never reaches the hardware the
// draw collapses to "factor is 0" or "factor is 1", which turns every
// antialiased edge into either pure ink or no ink -- exactly the binary uniq=2
// edges the device reports while WARP keeps the gradient.
const char* kCovPsOpaqueBlack =
    "float4 main() : SV_Target { return float4(0.0f, 0.0f, 0.0f, 1.0f); }\n";

// Premultiplied 0.5 red over white is (1.0, 0.5, 0.5) and over black is
// (0.5, 0.0, 0.0); written as BGRA bytes those are 128,128,255 and 0,0,128.
const Rgba kCovOverWhite{128, 128, 255, 255};
const Rgba kCovOverBlack{0, 0, 128, 255};

int run_coverage_probe(bool warp, bool debug_layer) {
    const char* path = "coverage-probe";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_profile = nullptr;
    HRESULT hr = a8_compile(path, "cov_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_profile);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "cov_ps", kCovPsPremulRed, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_profile);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, &vs);
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr, &ps);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // src=ONE, dst=INV_SRC_ALPHA is the premultiplied over-operator D2D uses.
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    hr = g.device->CreateBlendState(&bd, &blend);
    out("MODE=%s stage=create_blend_state factors=ONE/INV_SRC_ALPHA hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_state_create_failed\n", path);
        return 2;
    }

    struct CovCase {
        const char* item;
        float clear[4];
        Rgba want;
        const char* expected_text;
    } cases[] = {
        {"over_white", {1.0f, 1.0f, 1.0f, 1.0f}, kCovOverWhite,
         "premultiplied_0.5_red_over_white_128,128,255"},
        {"over_black", {0.0f, 0.0f, 0.0f, 1.0f}, kCovOverBlack,
         "premultiplied_0.5_red_over_black_0,0,128"},
    };
    int failed = 0;
    int items = 0;
    for (const CovCase& c : cases) {
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kCovSize,
                           D3D11_BIND_RENDER_TARGET, tex, staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path, c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(g.device->CreateRenderTargetView(tex.Get(), nullptr, &rtv))) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed\n", path, c.item);
            continue;
        }
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->ClearRenderTargetView(rtv.Get(), c.clear);
        const FLOAT blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        g.context->OMSetBlendState(blend.Get(), blend_factor, 0xffffffff);
        g.context->VSSetShader(vs.Get(), nullptr, 0);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<FLOAT>(kCovSize);
        vp.Height = static_cast<FLOAT>(kCovSize);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        g.context->RSSetViewports(1, &vp);
        g.context->IASetInputLayout(nullptr);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->Draw(3, 0);
        g.context->Flush();
        const HRESULT hr_draw = g.device->GetDeviceRemovedReason();
        g.context->OMSetRenderTargets(0, nullptr, nullptr);

        const SmallRead back =
            small_read(path, g.context.Get(), tex.Get(), staging.Get(), kCovSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }
        const RECT rect{0, 0, kCovSize, kCovSize};
        const PixelStats s = analyze(back.bytes.data(), back.pitch, kCovSize, kCovSize, rect);
        const unsigned long long matched =
            count_color_match(back.bytes.data(), back.pitch, rect, c.want, 2);
        const long long area = static_cast<long long>(kCovSize) * kCovSize;
        char extra[320];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " region=0,0,%d,%d blend=ONE/INV_SRC_ALPHA ps=premultiplied_0.5_red"
                    " expected=%s hr_draw=0x%08lx", kCovSize, kCovSize, c.expected_text,
                    static_cast<unsigned long>(hr_draw));
        if (print_color_item(path, c.item, c.want,
                             Rgba{back.bytes[0], back.bytes[1], back.bytes[2],
                                  back.bytes[3]},
                             matched, area, s))
            ++failed;
    }

    // The verdict line states the one thing the pair is for: whether the two
    // clears produced different pixels.
    out("MODE=%s SUMMARY items=%d failed=%d blend_reads_dst=%s\n", path, items, failed,
        failed ? "unknown" : "see_items");
    if (failed) ++g_failures;
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v6: vertex/index buffer paths
// ---------------------------------------------------------------------------
// Every earlier mode drew with SV_VertexID and Draw(3, 0): no input layout, no
// vertex buffer, no index buffer. D2D, however, batches geometry through
// vertex and index buffers, and its internal "Atlas blend vertex buffer/index
// buffer" is the only index-buffer user in the text path. These cases cover
// what was previously invisible: explicit vertex buffers, R16 and R32 index
// buffers, dynamic buffers refilled with Map(WRITE_DISCARD), two indexed
// ranges in one frame, and an instanced indexed draw.

const char* kQuadVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "float4 main(VSIn i) : SV_POSITION { return float4(i.pos, 0.0f, 1.0f); }\n";

const char* kQuadVsInstSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "float4 main(VSIn i, uint id : SV_InstanceID) : SV_POSITION {\n"
    "    float2 p = i.pos; p.x += float(id);\n"
    "    return float4(p, 0.0f, 1.0f);\n"
    "}\n";

const char* kQuadPsSource =
    "float4 main() : SV_Target { return float4(0.0f, 0.0f, 0.0f, 1.0f); }\n";

constexpr int kVbSize = 256;
constexpr int kVbMinDark = 5000;

// A quad from x=-1..0, y=-1..1 in NDC: six vertices, no index buffer.
const float kQuad6Left[] = {
    -1.0f, -1.0f, -1.0f, 1.0f, 0.0f, -1.0f,
     0.0f, -1.0f, -1.0f, 1.0f, 0.0f, 1.0f,
};

// The same quad as four vertices plus indices.
const float kQuad4Left[] = {
    -1.0f, -1.0f, -1.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f,
};

// Left and right halves: the second range starts at vertex 4.
const float kQuad4TwoRanges[] = {
    -1.0f, -1.0f, -1.0f, 1.0f, 0.0f, -1.0f, 0.0f, 1.0f,
     0.0f, -1.0f,  0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
};

const unsigned short kIdx6[] = {0, 1, 2, 2, 1, 3};
// The same quad shifted one position right: vertices 4..7 of kQuad4TwoRanges.
const unsigned short kIdx6Right[] = {4, 5, 6, 6, 5, 7};
const unsigned short kIdx12[] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7};
const unsigned int kIdx6_32[] = {0, 1, 2, 2, 1, 3};

bool create_buffer(const char* path, ID3D11Device* device, const void* data, UINT bytes,
                   UINT bind, D3D11_USAGE usage, ComPtr<ID3D11Buffer>& buffer) {
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = bytes;
    desc.Usage = usage;
    desc.BindFlags = bind;
    if (usage == D3D11_USAGE_DYNAMIC) desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = data;
    const HRESULT hr = device->CreateBuffer(&desc, data ? &init : nullptr,
                                            buffer.GetAddressOf());
    out("MODE=%s stage=create_buffer bytes=%u bind=0x%x usage=%u hr=0x%08lx\n", path, bytes,
        bind, static_cast<unsigned>(usage), static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

bool fill_dynamic(const char* path, ID3D11DeviceContext* context, ID3D11Buffer* buffer,
                  const void* data, UINT bytes) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    out("MODE=%s stage=map_write_discard bytes=%u hr=0x%08lx\n", path, bytes,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    memcpy(mapped.pData, data, bytes);
    context->Unmap(buffer, 0);
    return true;
}

void report_vb_item(const char* path, const char* item, const SmallRead& back,
                    bool want_left, bool want_right) {
    const PixelStats left = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                    RECT{4, 4, 124, 252});
    const PixelStats right = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     RECT{132, 4, 252, 252});
    const bool left_ok = left.dark > kVbMinDark;
    const bool right_ok = right.dark > kVbMinDark;
    const bool ok = (!want_left || left_ok) && (!want_right || right_ok);
    const char* reason = ok ? "ok"
        : ((want_left && !left_ok) ? "left_ink_missing"
        : ((want_right && !right_ok) ? "right_ink_missing" : "unexpected_ink"));
    out("MODE=%s ITEM=%s RESULT=%s left_dark=%llu right_dark=%llu want_left=%d"
        " want_right=%d reason=%s\n", path, item, ok ? "PASS" : "FAIL", left.dark,
        right.dark, want_left ? 1 : 0, want_right ? 1 : 0, reason);
    if (!ok) ++g_failures;
}

// ---------------------------------------------------------------------------
// v10: dynamic buffer renaming across draws in one frame
// ---------------------------------------------------------------------------
// D2D batches its geometry through a dynamic vertex buffer that it refills with
// Map(WRITE_DISCARD) for every primitive. If a later Map is handed the same
// allocation an earlier draw still reads, that earlier primitive picks up the
// newer vertices: it lands where the later one belongs and its own half stays
// empty. The cases below vary only how many Maps happen and whether a Flush
// separates them, so a dropped left/right half names the mechanism.
// ---------------------------------------------------------------------------
// v11: the D2D atlas geometry shape
// ---------------------------------------------------------------------------
// D2D keeps one vertex buffer holding many quads and one index buffer, then
// issues one indexed draw per primitive with a base vertex that steps through
// the buffer. d2d-batch showed a three-rectangle batch keeping the first and
// third but losing the second, which no plain Draw/offset case reproduces, so
// these cases use exactly that shape: three quads at a third of the target
// each, one shared vertex buffer, and the four ways to select the quad.
// Full-screen quad: four vertices, drawn with kIdx6.
const float kFullscreen4[] = {-1.0f, -1.0f, -1.0f, 1.0f,
                              1.0f, -1.0f, 1.0f, 1.0f};

const float kThirds[] = {
    // quad 0: x -1.0 .. -0.3333
    -1.0f, -1.0f, -1.0f, 1.0f, -0.3333f, -1.0f, -0.3333f, 1.0f,
    // quad 1: x -0.3333 .. 0.3333
    -0.3333f, -1.0f, -0.3333f, 1.0f, 0.3333f, -1.0f, 0.3333f, 1.0f,
    // quad 2: x 0.3333 .. 1.0
    0.3333f, -1.0f, 0.3333f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
};

const unsigned short kIdx18[] = {0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7, 8, 9, 10, 10, 9, 11};

int run_geom_batch(bool warp, bool debug_layer) {
    const char* path = "geom-batch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "gb_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "gb_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, auto&& draws) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const PixelStats a = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[0]);
        const PixelStats b = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[1]);
        const PixelStats c = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[2]);
        const bool ok = a.dark > kVbMinDark && b.dark > kVbMinDark && c.dark > kVbMinDark;
        out("MODE=%s ITEM=%s RESULT=%s left_dark=%llu mid_dark=%llu right_dark=%llu"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", a.dark, b.dark, c.dark,
            ok ? "ok" : (a.dark <= kVbMinDark ? "left_missing"
                          : (b.dark <= kVbMinDark ? "mid_missing" : "right_missing")));
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    // Control: everything in one indexed draw, 18 indices.
    judge("one_draw_18_indices", [&]() { g.context->DrawIndexed(18, 0, 0); });

    // The D2D atlas shape: six indices reused, base vertex steps the quad.
    judge("three_draws_base_vertex", [&]() {
        g.context->DrawIndexed(6, 0, 0);
        g.context->DrawIndexed(6, 0, 4);
        g.context->DrawIndexed(6, 0, 8);
    });

    // The same selection done through the index-buffer start instead.
    judge("three_draws_index_start", [&]() {
        g.context->DrawIndexed(6, 0, 0);
        g.context->DrawIndexed(6, 6, 0);
        g.context->DrawIndexed(6, 12, 0);
    });

    // Non-indexed control with vertex-buffer offsets.
    judge("three_draws_vb_offsets", [&]() {
        g.context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
        g.context->Draw(6, 0);
        g.context->Draw(6, 4);
        g.context->Draw(6, 8);
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// dyn-append: how D2D actually feeds its vertex buffer.
// ---------------------------------------------------------------------------
// D2D appends one quad per primitive into a single DYNAMIC vertex buffer and
// then issues one draw per quad. Every earlier mode used only DISCARD, WRITE or
// READ maps -- Map(WRITE_NO_OVERWRITE) was never exercised anywhere in this
// probe. A driver that mishandles the append path loses exactly the primitives
// whose vertices land past the first append, which is the d2d-batch signature:
// the 2nd, 4th ... primitive disappears completely (the region keeps the clear
// colour), while a Flush() between primitives restores all of them.
int run_dyn_append(bool warp, bool debug_layer) {
    const char* path = "dyn-append";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "append_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "append_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb;
    if (!create_buffer(path, g.device.Get(), nullptr, 4096, D3D11_BIND_VERTEX_BUFFER,
                       D3D11_USAGE_DYNAMIC, vb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const UINT kQuadBytes = 32;  // four vertices, two floats each
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    // Append one quad at `quad * kQuadBytes`, the way D2D appends a primitive.
    // Map's second argument is a subresource index, never a byte offset, so the
    // offset has to be added to the returned pointer.
    auto append_quad = [&](int quad, D3D11_MAP map_type) -> bool {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT mhr = g.context->Map(vb.Get(), 0, map_type, 0, &mapped);
        out("MODE=%s stage=map quad=%d map_type=%d write_offset=%u hr=0x%08lx\n", path,
            quad, static_cast<int>(map_type), quad * kQuadBytes,
            static_cast<unsigned long>(mhr));
        if (FAILED(mhr)) return false;
        memcpy(static_cast<uint8_t*>(mapped.pData) + quad * kQuadBytes,
               kThirds + quad * 8, kQuadBytes);
        g.context->Unmap(vb.Get(), 0);
        return true;
    };

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, auto&& draws) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const PixelStats a = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[0]);
        const PixelStats b = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[1]);
        const PixelStats c = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[2]);
        const bool ok = a.dark > kVbMinDark && b.dark > kVbMinDark && c.dark > kVbMinDark;
        out("MODE=%s ITEM=%s RESULT=%s left_dark=%llu mid_dark=%llu right_dark=%llu"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", a.dark, b.dark, c.dark,
            ok ? "ok" : (a.dark <= kVbMinDark ? "left_missing"
                          : (b.dark <= kVbMinDark ? "mid_missing" : "right_missing")));
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    // The shape under test: one Map/Unmap per primitive, appending.
    judge("three_appends_no_overwrite", [&]() {
        for (int q = 0; q < 3; ++q) {
            if (!append_quad(q, D3D11_MAP_WRITE_NO_OVERWRITE)) return;
            g.context->Draw(6, static_cast<UINT>(q) * 4);
        }
    });

    // Same appends with a Flush between primitives: d2d-batch recovers fully
    // under Flush(), so this is the reference for "append path is fine".
    judge("three_appends_no_overwrite_flush_between", [&]() {
        for (int q = 0; q < 3; ++q) {
            if (!append_quad(q, D3D11_MAP_WRITE_NO_OVERWRITE)) return;
            g.context->Draw(6, static_cast<UINT>(q) * 4);
            g.context->Flush();
        }
    });

    // One Map for the whole batch, all three quads written, one Unmap: the
    // other way a batching layer can feed a frame.
    judge("one_map_no_overwrite_three_draws", [&]() {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT mhr =
            g.context->Map(vb.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped);
        out("MODE=%s stage=map_one_batch map_type=3 bytes=%u hr=0x%08lx\n", path,
            3 * kQuadBytes, static_cast<unsigned long>(mhr));
        if (FAILED(mhr)) return;
        memcpy(mapped.pData, kThirds, 3 * kQuadBytes);
        g.context->Unmap(vb.Get(), 0);
        g.context->Draw(6, 0);
        g.context->Draw(6, 4);
        g.context->Draw(6, 8);
    });

    // Controls: per-primitive maps that assume no pending use of the range.
    judge("three_appends_write", [&]() {
        for (int q = 0; q < 3; ++q) {
            if (!append_quad(q, D3D11_MAP_WRITE)) return;
            g.context->Draw(6, static_cast<UINT>(q) * 4);
        }
    });

    judge("three_discard_renames", [&]() {
        for (int q = 0; q < 3; ++q) {
            if (!append_quad(q, D3D11_MAP_WRITE_DISCARD)) return;
            g.context->Draw(6, static_cast<UINT>(q) * 4);
        }
    });

    // Discard the buffer for the first quad, then append the other two: a
    // batching layer that grows its buffer does exactly this.
    judge("discard_then_appends", [&]() {
        if (!append_quad(0, D3D11_MAP_WRITE_DISCARD)) return;
        g.context->Draw(6, 0);
        for (int q = 1; q < 3; ++q) {
            if (!append_quad(q, D3D11_MAP_WRITE_NO_OVERWRITE)) return;
            g.context->Draw(6, static_cast<UINT>(q) * 4);
        }
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

    // Six cases where every draw is preceded by exactly one kind of state
    // change. D2D issues one such change per primitive, so whichever kind the
    // driver drops on alternate draws is what loses alternate primitives.
int run_state_per_draw(bool warp, bool debug_layer) {
    const char* path = "state-per-draw";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* kGrayPs =
        "float4 main() : SV_Target { return float4(0.6f, 0.6f, 0.6f, 1.0f); }\n";
    const char* kTexPs =
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "float4 main(float4 p : SV_POSITION) : SV_Target {\n"
        "    return t0.Sample(s0, float2(0.5f, 0.5f));\n"
        "}\n";
    const char* kCbPs =
        "cbuffer C0 : register(b0) { float4 color; };\n"
        "float4 main() : SV_Target { return color; }\n";

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "spd_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    auto make_ps = [&](const char* name, const char* src,
                       ComPtr<ID3D11PixelShader>& ps) -> bool {
        ComPtr<ID3DBlob> blob;
        const char* used_ps = nullptr;
        HRESULT h = a8_compile(path, name, src, "ps_5_0", "ps_4_0",
                               blob.GetAddressOf(), &used_ps);
        if (FAILED(h)) {
            out("MODE=%s stage=%s compile_failed hr=0x%08lx\n", path, name,
                static_cast<unsigned long>(h));
            return false;
        }
        h = g.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                        nullptr, ps.GetAddressOf());
        return SUCCEEDED(h);
    };
    ComPtr<ID3D11PixelShader> ps_black, ps_gray, ps_tex, ps_cb;
    if (!make_ps("spd_ps_black", kQuadPsSource, ps_black) ||
        !make_ps("spd_ps_gray", kGrayPs, ps_gray) ||
        !make_ps("spd_ps_tex", kTexPs, ps_tex) ||
        !make_ps("spd_ps_cb", kCbPs, ps_cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ps_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps_black.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};
    const D3D11_RECT quad_scissor[3] = {{0, 0, 86, kVbSize}, {85, 0, 171, kVbSize},
                                        {170, 0, 256, kVbSize}};
    const D3D11_RECT full_scissor = {0, 0, kVbSize, kVbSize};

    enum Expect { kDark, kGrayMode };
    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, const Expect exp[3], auto&& draws) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        g.context->RSSetScissorRects(1, &full_scissor);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        PixelStats s[3];
        for (int i = 0; i < 3; ++i)
            s[i] = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize, thirds[i]);
        const char* reason[3];
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            if (exp[i] == kDark) {
                reason[i] = s[i].dark > kVbMinDark ? "ok" : "missing";
            } else {
                reason[i] = s[i].nonwhite <= kVbMinDark
                                ? "missing"
                                : (s[i].dark > kVbMinDark / 10 ? "stale_black" : "ok");
            }
            if (strcmp(reason[i], "ok") != 0) ok = false;
        }
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%llu a_nonwhite=%llu b_dark=%llu"
            " b_nonwhite=%llu c_dark=%llu c_nonwhite=%llu reason=%s/%s/%s\n",
            path, item, ok ? "PASS" : "FAIL", s[0].dark, s[0].nonwhite, s[1].dark,
            s[1].nonwhite, s[2].dark, s[2].nonwhite, reason[0], reason[1], reason[2]);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    const Expect all_dark[3] = {kDark, kDark, kDark};
    const Expect alt[3] = {kDark, kGrayMode, kDark};

    // A dropped scissor update would clip the next quad with the previous rect.
    judge("scissor_per_draw", all_dark, [&]() {
        g.context->PSSetShader(ps_black.Get(), nullptr, 0);
        for (int i = 0; i < 3; ++i) {
            g.context->RSSetScissorRects(1, &quad_scissor[i]);
            g.context->DrawIndexed(6, 0, 4 * i);
        }
    });

    // Control for the case above: one static scissor, one indexed draw.
    judge("scissor_static", all_dark, [&]() {
        g.context->PSSetShader(ps_black.Get(), nullptr, 0);
        g.context->RSSetScissorRects(1, &full_scissor);
        g.context->DrawIndexed(18, 0, 0);
    });

    // Equivalent opaque blend states, rebound before every draw.
    ComPtr<ID3D11BlendState> bs_a, bs_b;
    {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g.device->CreateBlendState(&bd, bs_a.GetAddressOf());
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        g.device->CreateBlendState(&bd, bs_b.GetAddressOf());
    }
    const float bf[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    judge("blend_alternate_states", all_dark, [&]() {
        g.context->PSSetShader(ps_black.Get(), nullptr, 0);
        for (int i = 0; i < 3; ++i) {
            g.context->OMSetBlendState(i % 2 ? bs_b.Get() : bs_a.Get(), bf, 0xffffffff);
            g.context->DrawIndexed(6, 0, 4 * i);
        }
    });

    // Pixel shader object swapped per draw; the middle quad must turn gray.
    judge("ps_switch_per_draw", alt, [&]() {
        for (int i = 0; i < 3; ++i) {
            g.context->PSSetShader(i == 1 ? ps_gray.Get() : ps_black.Get(), nullptr, 0);
            g.context->DrawIndexed(6, 0, 4 * i);
        }
    });

    // Constant buffer updated per draw; a stale value paints black, not gray.
    ComPtr<ID3D11Buffer> cb;
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const float init[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = init;
        g.device->CreateBuffer(&bd, &sd, cb.GetAddressOf());
    }
    judge("cb_update_per_draw", alt, [&]() {
        g.context->PSSetShader(ps_cb.Get(), nullptr, 0);
        ID3D11Buffer* cbs = cb.Get();
        g.context->PSSetConstantBuffers(0, 1, &cbs);
        for (int i = 0; i < 3; ++i) {
            const float v = i == 1 ? 0.6f : 0.0f;
            const float color[4] = {v, v, v, 1.0f};
            g.context->UpdateSubresource(cb.Get(), 0, nullptr, color, 0, 0);
            g.context->DrawIndexed(6, 0, 4 * i);
        }
    });

    // 1x1 textures bound per draw; a stale binding paints black, not gray.
    ComPtr<ID3D11Texture2D> t_black, t_gray;
    ComPtr<ID3D11ShaderResourceView> srv_black, srv_gray;
    auto make_1x1 = [&](const char* name, float v, ComPtr<ID3D11Texture2D>& t,
                        ComPtr<ID3D11ShaderResourceView>& srv) -> bool {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 1;
        d.Height = 1;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const uint8_t shade = static_cast<uint8_t>(v * 255.0f + 0.5f);
        const uint8_t px[4] = {shade, shade, shade, 255};
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = px;
        sd.SysMemPitch = 4;
        const HRESULT h = g.device->CreateTexture2D(&d, &sd, t.GetAddressOf());
        out("MODE=%s stage=create_1x1 name=%s hr=0x%08lx\n", path, name,
            static_cast<unsigned long>(h));
        if (FAILED(h)) return false;
        return SUCCEEDED(g.device->CreateShaderResourceView(t.Get(), nullptr,
                                                            srv.GetAddressOf()));
    };
    ComPtr<ID3D11SamplerState> samp;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g.device->CreateSamplerState(&sd, samp.GetAddressOf());
    }
    if (make_1x1("black", 0.0f, t_black, srv_black) &&
        make_1x1("gray", 0.6f, t_gray, srv_gray)) {
        judge("srv_switch_per_draw", alt, [&]() {
            g.context->PSSetShader(ps_tex.Get(), nullptr, 0);
            ID3D11SamplerState* ss = samp.Get();
            g.context->PSSetSamplers(0, 1, &ss);
            for (int i = 0; i < 3; ++i) {
                ID3D11ShaderResourceView* v =
                    i == 1 ? srv_gray.Get() : srv_black.Get();
                g.context->PSSetShaderResources(0, 1, &v);
                g.context->DrawIndexed(6, 0, 4 * i);
            }
        });
    }

    // Full-screen quad drawn three times, each with the viewport limited to
    // one third. D2D's AA composite pass maps a bounding box through the
    // viewport, so a dropped viewport update moves the quad instead of
    // dropping it: the previous third gets overdrawn and the current stays.
    ComPtr<ID3D11Buffer> vb_full;
    if (create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                      D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_full)) {
        const D3D11_VIEWPORT third_view[3] = {
            {0.0f, 0.0f, 86.0f, static_cast<FLOAT>(kVbSize), 0.0f, 1.0f},
            {85.0f, 0.0f, 86.0f, static_cast<FLOAT>(kVbSize), 0.0f, 1.0f},
            {170.0f, 0.0f, 86.0f, static_cast<FLOAT>(kVbSize), 0.0f, 1.0f}};
        auto viewport_case = [&](const char* item, bool vary) {
            g.context->ClearRenderTargetView(rtv.Get(), white);
            g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            ID3D11Buffer* vbs = vb_full.Get();
            g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            g.context->RSSetScissorRects(1, &full_scissor);
            g.context->PSSetShader(ps_black.Get(), nullptr, 0);
            for (int i = 0; i < 3; ++i) {
                if (vary) g.context->RSSetViewports(1, &third_view[i]);
                g.context->DrawIndexed(6, 0, 0);
            }
            g.context->Flush();
            const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                              staging.Get(), kVbSize, 4);
            ++items;
            if (!back.ok) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed", path, item);
                out("%c", 10);
                return;
            }
            char buf[256];
            int off = 0;
            bool ok = true;
            for (int i = 0; i < 3; ++i) {
                const PixelStats s = analyze(back.bytes.data(), back.pitch, kVbSize,
                                             kVbSize, thirds[i]);
                const bool dark = s.dark > kVbMinDark;
                if (!dark) ok = false;
                off += _snprintf_s(buf + off, sizeof(buf) - off, _TRUNCATE,
                                   "%s%c_dark=%llu", i ? " " : "", 'a' + i, s.dark);
            }
            out("MODE=%s ITEM=%s RESULT=%s %s reason=%s", path, item,
                ok ? "PASS" : "FAIL", buf, ok ? "ok" : "third_missing");
            out("%c", 10);
            if (!ok) {
                ++failed;
                ++g_failures;
            }
        };
        viewport_case("viewport_per_draw", true);
        viewport_case("viewport_static", false);
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// rebind-per-draw: re-bind the *same* object before every draw.
// state-per-draw only ever changed values (scissor / blend / PS / CB / SRV /
// viewport). D2D instead re-binds identical RTV, input layout, vertex buffer,
// pixel shader and sampler objects once per primitive. A driver that treats
// "the same object re-bound" as a no-op while the pending command buffer still
// holds a stale pointer loses exactly the alternate primitives.
// ---------------------------------------------------------------------------
int run_rebind_per_draw(bool warp, bool debug_layer) {
    const char* path = "rebind-per-draw";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* kTexPs =
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "float4 main(float4 p : SV_POSITION) : SV_Target {\n"
        "    return t0.Sample(s0, float2(0.5f, 0.5f));\n"
        "}\n";

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "rb_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    auto make_ps = [&](const char* name, const char* src,
                       ComPtr<ID3D11PixelShader>& ps) -> bool {
        ComPtr<ID3DBlob> blob;
        const char* used_ps = nullptr;
        HRESULT h = a8_compile(path, name, src, "ps_5_0", "ps_4_0",
                               blob.GetAddressOf(), &used_ps);
        if (FAILED(h)) {
            out("MODE=%s stage=%s compile_failed hr=0x%08lx\n", path, name,
                static_cast<unsigned long>(h));
            return false;
        }
        h = g.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                        nullptr, ps.GetAddressOf());
        return SUCCEEDED(h);
    };
    ComPtr<ID3D11PixelShader> ps_black, ps_tex;
    if (!make_ps("rb_ps_black", kQuadPsSource, ps_black) ||
        !make_ps("rb_ps_tex", kTexPs, ps_tex)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ps_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    // Explicit states, kept alive so every case re-binds the same object.
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    if (FAILED(g.device->CreateRasterizerState(&rd, raster.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=raster_create_failed\n", path);
        return 2;
    }
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    if (FAILED(g.device->CreateBlendState(&bd, blend.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11SamplerState> samp;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g.device->CreateSamplerState(&sd, samp.GetAddressOf());
    }
    ComPtr<ID3D11Texture2D> t_black;
    ComPtr<ID3D11ShaderResourceView> srv_black;
    {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 1;
        d.Height = 1;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const uint8_t px[4] = {0, 0, 0, 255};
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = px;
        sd.SysMemPitch = 4;
        g.device->CreateTexture2D(&d, &sd, t_black.GetAddressOf());
        g.device->CreateShaderResourceView(t_black.Get(), nullptr,
                                           srv_black.GetAddressOf());
    }

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float bf[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const D3D11_RECT full_scissor = {0, 0, kVbSize, kVbSize};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    int items = 0;
    int failed = 0;
    // rebind_mask bits: 1 RTV, 2 layout, 4 VB, 8 IB, 16 PS, 32 sampler+SRV,
    // 64 blend, 128 raster, 256 topology.
    auto run_case = [&](const char* item, int rebind_mask) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->RSSetState(raster.Get());
        g.context->RSSetScissorRects(1, &full_scissor);
        g.context->OMSetBlendState(blend.Get(), bf, 0xffffffff);
        g.context->IASetInputLayout(layout.Get());
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        g.context->PSSetShader(ps_black.Get(), nullptr, 0);
        for (int i = 0; i < 3; ++i) {
            if (rebind_mask & 1)
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            if (rebind_mask & 2) g.context->IASetInputLayout(layout.Get());
            if (rebind_mask & 4)
                g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
            if (rebind_mask & 8)
                g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            if (rebind_mask & 16) {
                g.context->PSSetShader(ps_black.Get(), nullptr, 0);
            }
            if (rebind_mask & 32) {
                g.context->PSSetShader(ps_tex.Get(), nullptr, 0);
                ID3D11SamplerState* ss = samp.Get();
                g.context->PSSetSamplers(0, 1, &ss);
                ID3D11ShaderResourceView* sv = srv_black.Get();
                g.context->PSSetShaderResources(0, 1, &sv);
            }
            if (rebind_mask & 64)
                g.context->OMSetBlendState(blend.Get(), bf, 0xffffffff);
            if (rebind_mask & 128) g.context->RSSetState(raster.Get());
            if (rebind_mask & 256)
                g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g.context->DrawIndexed(6, 0, 4 * i);
        }
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        PixelStats s[3];
        for (int i = 0; i < 3; ++i)
            s[i] = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize, thirds[i]);
        bool ok = true;
        for (int i = 0; i < 3; ++i)
            if (s[i].dark <= kVbMinDark) ok = false;
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%llu b_dark=%llu c_dark=%llu mask=%d"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", s[0].dark, s[1].dark,
            s[2].dark, rebind_mask, ok ? "ok" : "third_missing");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    run_case("rebind_none", 0);
    run_case("rebind_rtv_per_draw", 1);
    run_case("rebind_layout_per_draw", 2);
    run_case("rebind_vb_per_draw", 4);
    run_case("rebind_ib_per_draw", 8);
    run_case("rebind_ps_per_draw", 16);
    run_case("rebind_sampler_srv_per_draw", 32);
    run_case("rebind_blend_per_draw", 64);
    run_case("rebind_raster_per_draw", 128);
    run_case("rebind_topology_per_draw", 256);
    run_case("rebind_all_per_draw", 0x1ff);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// texarray-mask: the one HLSL shape no earlier probe covered.
// d2d1.dll's own text shaders declare "Texture2D<uint> g_coverageTexture[8]"
// and index the array from a constant buffer, which becomes a real
// Texture2DArray + dynamic slice index. Every probe so far used ArraySize = 1,
// and countbits_array_index faked the array with eight separate textures and a
// chain of if-statements.
// ---------------------------------------------------------------------------
int run_texarray_mask(bool warp, bool debug_layer) {
    const char* path = "texarray-mask";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* kUnormStatic =
        "Texture2DArray g_slices : register(t0);\n"
        "float4 main() : SV_Target {\n"
        "    float f = g_slices.Load(int4(0, 0, 0, 0)).r;\n"
        "    return float4(f, f, f, 1.0f);\n"
        "}\n";
    const char* kUnormDynamic =
        "Texture2DArray g_slices : register(t0);\n"
        "cbuffer Slice : register(b0) { uint g_index; };\n"
        "float4 main() : SV_Target {\n"
        "    float f = g_slices.Load(int4(0, 0, g_index, 0)).r;\n"
        "    return float4(f, f, f, 1.0f);\n"
        "}\n";
    const char* kUintStatic =
        "Texture2DArray<uint> g_slices : register(t0);\n"
        "float4 main() : SV_Target {\n"
        "    uint v = g_slices.Load(int4(0, 0, 0, 0));\n"
        "    float f = float(v) / 255.0f;\n"
        "    return float4(f, f, f, 1.0f);\n"
        "}\n";
    const char* kUintDynamic =
        "Texture2DArray<uint> g_slices : register(t0);\n"
        "cbuffer Slice : register(b0) { uint g_index; };\n"
        "float4 main() : SV_Target {\n"
        "    uint v = g_slices.Load(int4(0, 0, g_index, 0));\n"
        "    float f = float(v) / 255.0f;\n"
        "    return float4(f, f, f, 1.0f);\n"
        "}\n";

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "ta_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    auto make_ps = [&](const char* name, const char* src,
                       ComPtr<ID3D11PixelShader>& ps) -> bool {
        ComPtr<ID3DBlob> blob;
        const char* used_ps = nullptr;
        HRESULT h = a8_compile(path, name, src, "ps_5_0", "ps_4_0",
                               blob.GetAddressOf(), &used_ps);
        if (FAILED(h)) {
            out("MODE=%s stage=%s compile_failed hr=0x%08lx\n", path, name,
                static_cast<unsigned long>(h));
            return false;
        }
        h = g.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                        nullptr, ps.GetAddressOf());
        return SUCCEEDED(h);
    };
    ComPtr<ID3D11PixelShader> ps_unorm_static, ps_unorm_dyn, ps_uint_static,
        ps_uint_dyn;
    if (!make_ps("ta_unorm_static", kUnormStatic, ps_unorm_static) ||
        !make_ps("ta_unorm_dyn", kUnormDynamic, ps_unorm_dyn) ||
        !make_ps("ta_uint_static", kUintStatic, ps_uint_static) ||
        !make_ps("ta_uint_dyn", kUintDynamic, ps_uint_dyn)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ps_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed\n", path);
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());

    // Eight 1x1 slices: slice 0 is black, slice 1 is 60% gray, the rest black.
    auto make_array = [&](const char* name, DXGI_FORMAT fmt,
                          ComPtr<ID3D11Texture2D>& arr,
                          ComPtr<ID3D11ShaderResourceView>& srv) -> bool {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = 1;
        d.Height = 1;
        d.MipLevels = 1;
        d.ArraySize = 8;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_IMMUTABLE;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        uint8_t slices[8] = {0, 153, 0, 0, 0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA sd[8]{};
        for (int i = 0; i < 8; ++i) {
            sd[i].pSysMem = &slices[i];
            sd[i].SysMemPitch = 1;
            sd[i].SysMemSlicePitch = 1;
        }
        const HRESULT h = g.device->CreateTexture2D(&d, sd, arr.GetAddressOf());
        out("MODE=%s stage=create_array name=%s fmt=%s array=8 hr=0x%08lx\n", path, name,
            fmt_name(fmt), static_cast<unsigned long>(h));
        if (FAILED(h)) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd{};
        svd.Format = fmt;
        svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        svd.Texture2DArray.MostDetailedMip = 0;
        svd.Texture2DArray.MipLevels = 1;
        svd.Texture2DArray.FirstArraySlice = 0;
        svd.Texture2DArray.ArraySize = 8;
        const HRESULT h2 =
            g.device->CreateShaderResourceView(arr.Get(), &svd, srv.GetAddressOf());
        out("MODE=%s stage=create_array_srv name=%s hr=0x%08lx\n", path, name,
            static_cast<unsigned long>(h2));
        return SUCCEEDED(h2);
    };
    ComPtr<ID3D11Texture2D> arr_unorm, arr_uint;
    ComPtr<ID3D11ShaderResourceView> srv_unorm, srv_uint;
    if (!make_array("unorm", DXGI_FORMAT_R8_UNORM, arr_unorm, srv_unorm) ||
        !make_array("uint", DXGI_FORMAT_R8_UINT, arr_uint, srv_uint)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=array_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Buffer> cb;
    {
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const uint32_t init[4] = {0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = init;
        g.device->CreateBuffer(&bd, &sd, cb.GetAddressOf());
    }
    ID3D11Buffer* cbs = cb.Get();
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const D3D11_RECT full_scissor = {0, 0, kVbSize, kVbSize};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    enum Expect { kDark, kGrayMode };
    int items = 0;
    int failed = 0;
    // indices == nullptr means "the PS has no dynamic index": draw all three
    // thirds with one binding.
    auto run_case = [&](const char* item, ID3D11PixelShader* ps,
                        ID3D11ShaderResourceView* srv, const int* indices,
                        const Expect exp[3]) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->RSSetScissorRects(1, &full_scissor);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        g.context->PSSetShader(ps, nullptr, 0);
        g.context->PSSetShaderResources(0, 1, &srv);
        for (int i = 0; i < 3; ++i) {
            if (indices) {
                const uint32_t v[4] = {static_cast<uint32_t>(indices[i]), 0, 0, 0};
                g.context->UpdateSubresource(cb.Get(), 0, nullptr, v, 0, 0);
            }
            g.context->DrawIndexed(6, 0, 4 * i);
        }
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        PixelStats s[3];
        for (int i = 0; i < 3; ++i)
            s[i] = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize, thirds[i]);
        const char* reason[3];
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            if (exp[i] == kDark) {
                reason[i] = s[i].dark > kVbMinDark ? "ok" : "missing";
            } else {
                reason[i] = s[i].nonwhite <= kVbMinDark
                                ? "missing"
                                : (s[i].dark > kVbMinDark / 10 ? "stale_black" : "ok");
            }
            if (strcmp(reason[i], "ok") != 0) ok = false;
        }
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%llu a_nonwhite=%llu b_dark=%llu"
            " b_nonwhite=%llu c_dark=%llu c_nonwhite=%llu reason=%s/%s/%s\n",
            path, item, ok ? "PASS" : "FAIL", s[0].dark, s[0].nonwhite, s[1].dark,
            s[1].nonwhite, s[2].dark, s[2].nonwhite, reason[0], reason[1], reason[2]);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    const Expect all_dark[3] = {kDark, kDark, kDark};
    const Expect alt[3] = {kDark, kGrayMode, kDark};
    const Expect all_gray[3] = {kGrayMode, kGrayMode, kGrayMode};
    const int idx_alt[3] = {0, 1, 0};
    const int idx_gray[3] = {1, 1, 1};

    run_case("unorm_static_slice0", ps_unorm_static.Get(), srv_unorm.Get(), nullptr,
             all_dark);
    run_case("unorm_dynamic_alt", ps_unorm_dyn.Get(), srv_unorm.Get(), idx_alt, alt);
    run_case("unorm_dynamic_all_gray", ps_unorm_dyn.Get(), srv_unorm.Get(), idx_gray,
             all_gray);
    run_case("uint_static_slice0", ps_uint_static.Get(), srv_uint.Get(), nullptr,
             all_dark);
    run_case("uint_dynamic_alt", ps_uint_dyn.Get(), srv_uint.Get(), idx_alt, alt);
    run_case("uint_dynamic_all_gray", ps_uint_dyn.Get(), srv_uint.Get(), idx_gray,
             all_gray);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// discard-per-prim: the Context1 surface D2D actually uses.
// D2D's per-primitive AA reuses one coverage atlas: before each primitive it
// invalidates the atlas region and then draws into it. Everything tested so far
// used plain Clear + Draw. ID3D11DeviceContext1 adds DiscardView,
// DiscardResource, ClearView, UpdateSubresource1 and CopySubresourceRegion1,
// none of which any earlier probe touched. A UMD that mishandles a discard as
// "drop everything pending" loses exactly the alternate primitives, and
// ALIASED (no atlas) or an explicit Flush (nothing pending) both stay correct.
// ---------------------------------------------------------------------------
int run_discard_per_prim(bool warp, bool debug_layer) {
    const char* path = "discard-per-prim";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* kMaskWritePs =
        "float4 main() : SV_Target { return float4(1.0f, 1.0f, 1.0f, 1.0f); }\n";
    const char* kCompositePs =
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "float4 main(float4 p : SV_POSITION) : SV_Target {\n"
        "    float m = t0.Sample(s0, p.xy / 256.0f).r;\n"
        "    return float4(0.0f, 0.0f, 0.0f, m);\n"
        "}\n";

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "dp_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    auto make_ps = [&](const char* name, const char* src,
                       ComPtr<ID3D11PixelShader>& ps) -> bool {
        ComPtr<ID3DBlob> blob;
        const char* used_ps = nullptr;
        HRESULT h = a8_compile(path, name, src, "ps_5_0", "ps_4_0",
                               blob.GetAddressOf(), &used_ps);
        if (FAILED(h)) {
            out("MODE=%s stage=%s compile_failed hr=0x%08lx\n", path, name,
                static_cast<unsigned long>(h));
            return false;
        }
        h = g.device->CreatePixelShader(blob.Get()->GetBufferPointer(),
                                        blob->GetBufferSize(), nullptr,
                                        ps.GetAddressOf());
        return SUCCEEDED(h);
    };
    ComPtr<ID3D11PixelShader> ps_mask, ps_comp;
    if (!make_ps("dp_ps_mask", kMaskWritePs, ps_mask) ||
        !make_ps("dp_ps_comp", kCompositePs, ps_comp)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ps_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> target, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, 256,
                       D3D11_BIND_RENDER_TARGET, target, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv_target;
    hr = g.device->CreateRenderTargetView(target.Get(), nullptr,
                                          rtv_target.GetAddressOf());

    ComPtr<ID3D11Texture2D> mask, stage_mask;
    const bool mask_ok =
        SUCCEEDED(hr) &&
        small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, 256,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, mask,
                      stage_mask);
    ComPtr<ID3D11RenderTargetView> rtv_mask;
    ComPtr<ID3D11ShaderResourceView> srv_mask;
    if (!mask_ok ||
        FAILED(g.device->CreateRenderTargetView(mask.Get(), nullptr,
                                                rtv_mask.GetAddressOf())) ||
        FAILED(g.device->CreateShaderResourceView(mask.Get(), nullptr,
                                                  srv_mask.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_create_failed\n", path);
        return 2;
    }
    if (!small_pipeline(path, g, 256, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    hr = g.device->CreateBlendState(&bd, blend.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11SamplerState> samp;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g.device->CreateSamplerState(&sd, samp.GetAddressOf());
    }

    ComPtr<ID3D11Buffer> vb, ib, vb_full, cb;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib) ||
        !create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_full)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = 16;
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        const float init[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = init;
        g.device->CreateBuffer(&cbd, &sd, cb.GetAddressOf());
    }

    // Every Context1 entry point used below needs the 11.1 interface.
    ComPtr<ID3D11DeviceContext1> ctx1;
    hr = g.context.As(&ctx1);
    out("MODE=%s stage=query_context1 hr=0x%08lx present=%s\n", path,
        static_cast<unsigned long>(hr), ctx1 ? "yes" : "no");

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const D3D11_RECT full_scissor = {0, 0, 256, 256};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    enum ClearKind { kClearRtv, kDiscardView, kDiscardResource, kClearView, kNoClear };

    int items = 0;
    int failed = 0;
    auto run_case = [&](const char* item, ClearKind kind, bool flush_between,
                        bool copy_mask) {
        g.context->ClearRenderTargetView(rtv_target.Get(), white);
        g.context->ClearRenderTargetView(rtv_mask.Get(), zero4);
        for (int i = 0; i < 3; ++i) {
            // Pass 1: invalidate the atlas region, then draw coverage into it.
            switch (kind) {
                case kClearRtv:
                    g.context->ClearRenderTargetView(rtv_mask.Get(), zero4);
                    break;
                case kDiscardView:
                    if (ctx1) ctx1->DiscardView(rtv_mask.Get());
                    break;
                case kDiscardResource:
                    if (ctx1) ctx1->DiscardResource(mask.Get());
                    break;
                case kClearView:
                    if (ctx1)
                        ctx1->ClearView(rtv_mask.Get(), zero4, &full_scissor, 1);
                    break;
                case kNoClear:
                    break;
            }
            g.context->OMSetRenderTargets(1, rtv_mask.GetAddressOf(), nullptr);
            g.context->OMSetBlendState(nullptr, zero4, 0xffffffff);
            g.context->RSSetScissorRects(1, &full_scissor);
            g.context->PSSetShader(ps_mask.Get(), nullptr, 0);
            ID3D11Buffer* vbs = vb.Get();
            g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            g.context->DrawIndexed(6, 0, 4 * i);

            // D2D copies the freshly drawn atlas region out before compositing.
            ComPtr<ID3D11Texture2D> snap;
            if (copy_mask) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = 256;
                d.Height = 256;
                d.MipLevels = 1;
                d.ArraySize = 1;
                d.Format = DXGI_FORMAT_R8_UNORM;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_DEFAULT;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                g.device->CreateTexture2D(&d, nullptr, snap.GetAddressOf());
                if (snap) g.context->CopyResource(snap.Get(), mask.Get());
            }

            // Pass 2: composite onto the target.
            g.context->OMSetRenderTargets(1, rtv_target.GetAddressOf(), nullptr);
            g.context->OMSetBlendState(blend.Get(), zero4, 0xffffffff);
            g.context->PSSetShader(ps_comp.Get(), nullptr, 0);
            ID3D11SamplerState* ss = samp.Get();
            g.context->PSSetSamplers(0, 1, &ss);
            ID3D11ShaderResourceView* sv = srv_mask.Get();
            g.context->PSSetShaderResources(0, 1, &sv);
            ID3D11Buffer* vbf = vb_full.Get();
            g.context->IASetVertexBuffers(0, 1, &vbf, &stride, &offset);
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            g.context->DrawIndexed(6, 0, 0);
            ID3D11ShaderResourceView* none = nullptr;
            g.context->PSSetShaderResources(0, 1, &none);
            if (flush_between) g.context->Flush();
        }
        g.context->OMSetRenderTargets(0, nullptr, nullptr);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), target.Get(),
                                          staging.Get(), 256, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        PixelStats s[3];
        for (int i = 0; i < 3; ++i)
            s[i] = analyze(back.bytes.data(), back.pitch, 256, 256, thirds[i]);
        bool ok = true;
        for (int i = 0; i < 3; ++i)
            if (s[i].dark <= kVbMinDark) ok = false;
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%llu b_dark=%llu c_dark=%llu"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", s[0].dark, s[1].dark,
            s[2].dark, ok ? "ok" : "third_missing");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    run_case("clear_rtv_no_flush", kClearRtv, false, false);
    run_case("clear_rtv_flush_between", kClearRtv, true, false);
    run_case("discard_view_no_flush", kDiscardView, false, false);
    run_case("discard_view_flush_between", kDiscardView, true, false);
    run_case("discard_resource_no_flush", kDiscardResource, false, false);
    run_case("clear_view_no_flush", kClearView, false, false);
    run_case("clear_rtv_copy_mask", kClearRtv, false, true);
    run_case("discard_view_copy_mask", kDiscardView, false, true);
    run_case("no_clear_no_flush", kNoClear, false, false);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
int run_deferred_per_prim(bool warp, bool debug_layer) {
    const char* path = "deferred-per-prim";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "df_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "df_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_RASTERIZER_DESC raster_desc{};
    raster_desc.FillMode = D3D11_FILL_SOLID;
    raster_desc.CullMode = D3D11_CULL_NONE;
    raster_desc.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> raster;
    hr = g.device->CreateRasterizerState(&raster_desc, raster.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=raster_create_failed\n", path);
        return 2;
    }
    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = FALSE;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    hr = g.device->CreateBlendState(&blend_desc, blend.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11DeviceContext> deferred;
    hr = g.device->CreateDeferredContext(0, deferred.GetAddressOf());
    out("MODE=%s stage=create_deferred_context hr=0x%08lx present=%s\n", path,
        static_cast<unsigned long>(hr), deferred ? "yes" : "no");
    if (FAILED(hr) || !deferred) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=deferred_context_unavailable\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const D3D11_RECT full_scissor = {0, 0, kVbSize, kVbSize};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    auto set_state = [&](ID3D11DeviceContext* c) {
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<FLOAT>(kVbSize);
        vp.Height = static_cast<FLOAT>(kVbSize);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        c->RSSetViewports(1, &vp);
        c->RSSetState(raster.Get());
        c->RSSetScissorRects(1, &full_scissor);
        c->OMSetBlendState(blend.Get(), blend_factor, 0xffffffff);
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        c->OMSetRenderTargets(1, rtvs, nullptr);
        c->IASetInputLayout(layout.Get());
        c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer* vbs = vb.Get();
        c->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        c->VSSetShader(vs.Get(), nullptr, 0);
        c->PSSetShader(ps.Get(), nullptr, 0);
    };

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, auto&& draws) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->Flush();
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const PixelStats a = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[0]);
        const PixelStats b = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[1]);
        const PixelStats c = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[2]);
        const bool ok = a.dark > kVbMinDark && b.dark > kVbMinDark && c.dark > kVbMinDark;
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%llu b_dark=%llu c_dark=%llu reason=%s\n",
            path, item, ok ? "PASS" : "FAIL", a.dark, b.dark, c.dark,
            ok ? "ok" : (a.dark <= kVbMinDark ? "a_missing"
                          : (b.dark <= kVbMinDark ? "b_missing" : "c_missing")));
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    judge("immediate_three_draws", [&]() {
        set_state(g.context.Get());
        g.context->DrawIndexed(6, 0, 0);
        g.context->DrawIndexed(6, 0, 4);
        g.context->DrawIndexed(6, 0, 8);
    });

    judge("three_lists_restore_false", [&]() {
        for (int i = 0; i < 3; ++i) {
            set_state(deferred.Get());
            deferred->DrawIndexed(6, 0, 4 * i);
            ComPtr<ID3D11CommandList> list;
            const HRESULT h = deferred->FinishCommandList(FALSE, list.GetAddressOf());
            if (FAILED(h)) {
                out("MODE=%s stage=finish_list i=%d hr=0x%08lx\n", path, i,
                    static_cast<unsigned long>(h));
                continue;
            }
            g.context->ExecuteCommandList(list.Get(), FALSE);
        }
    });

    judge("three_lists_restore_true", [&]() {
        for (int i = 0; i < 3; ++i) {
            set_state(deferred.Get());
            deferred->DrawIndexed(6, 0, 4 * i);
            ComPtr<ID3D11CommandList> list;
            const HRESULT h = deferred->FinishCommandList(FALSE, list.GetAddressOf());
            if (FAILED(h)) continue;
            g.context->ExecuteCommandList(list.Get(), TRUE);
        }
    });

    judge("one_list_three_draws", [&]() {
        set_state(deferred.Get());
        deferred->DrawIndexed(6, 0, 0);
        deferred->DrawIndexed(6, 0, 4);
        deferred->DrawIndexed(6, 0, 8);
        ComPtr<ID3D11CommandList> list;
        if (SUCCEEDED(deferred->FinishCommandList(FALSE, list.GetAddressOf())))
            g.context->ExecuteCommandList(list.Get(), FALSE);
    });

    judge("three_lists_clear_inside", [&]() {
        for (int i = 0; i < 3; ++i) {
            set_state(deferred.Get());
            if (i == 0) deferred->ClearRenderTargetView(rtv.Get(), white);
            deferred->DrawIndexed(6, 0, 4 * i);
            ComPtr<ID3D11CommandList> list;
            if (FAILED(deferred->FinishCommandList(FALSE, list.GetAddressOf()))) continue;
            g.context->ExecuteCommandList(list.Get(), FALSE);
        }
    });

    judge("reuse_context_three_lists", [&]() {
        for (int i = 0; i < 3; ++i) {
            set_state(deferred.Get());
            deferred->DrawIndexed(6, 0, 4 * i);
            ComPtr<ID3D11CommandList> list;
            if (FAILED(deferred->FinishCommandList(FALSE, list.GetAddressOf()))) continue;
            g.context->ExecuteCommandList(list.Get(), FALSE);
        }
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
// The quad position comes from a constant buffer read by the vertex shader, the
// colour from the same buffer read by the pixel shader. D2D composites each
// primitive this way: one Map() of a ring buffer per primitive, then a draw.
// If an even-numbered Map() is swallowed the primitive lands on the previous
// primitive's rectangle instead of vanishing, which is exactly the observed
// "every second primitive is missing, missing area equals the clear colour".
const char* kCbRectVsSource =
    "cbuffer R : register(b0) { float4 rect; float4 color; };\n"
    "struct VSIn { float2 pos : POSITION; };\n"
    "float4 main(VSIn i) : SV_POSITION {\n"
    "    float2 t = i.pos * 0.5f + 0.5f;\n"
    "    float2 p = lerp(rect.xy, rect.zw, t);\n"
    "    return float4(p, 0.0f, 1.0f);\n"
    "}\n";

const char* kCbRectPsSource =
    "cbuffer R : register(b0) { float4 rect; float4 color; };\n"
    "float4 main() : SV_Target { return float4(color.rgb, 1.0f); }\n";

struct CbRect {
    float rect[4];
    float color[4];
};

const float kNdcThirds[3][4] = {
    {-1.0f, -1.0f, -0.3333f, 1.0f},
    {-0.3333f, -1.0f, 0.3333f, 1.0f},
    {0.3333f, -1.0f, 1.0f, 1.0f},
};

int run_cb_map_vs(bool warp, bool debug_layer) {
    const char* path = "cb-map-vs";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "cbm_vs", kCbRectVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "cbm_ps", kCbRectPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    CbRect init{};
    memcpy(init.rect, kNdcThirds[0], sizeof(init.rect));
    ComPtr<ID3D11Buffer> cb_default, cb_dyn_a, cb_dyn_b;
    if (!create_buffer(path, g.device.Get(), &init, sizeof(init),
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, cb_default) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(init),
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb_dyn_a) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(init),
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb_dyn_b)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};

    auto make_value = [&](int i) {
        CbRect v{};
        memcpy(v.rect, kNdcThirds[i], sizeof(v.rect));
        v.color[0] = 0.0f;
        v.color[1] = 0.0f;
        v.color[2] = 0.0f;
        v.color[3] = 1.0f;
        return v;
    };

    auto bind_cb = [&](ID3D11Buffer* cb) {
        ID3D11Buffer* cbs = cb;
        g.context->VSSetConstantBuffers(0, 1, &cbs);
        g.context->PSSetConstantBuffers(0, 1, &cbs);
    };

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, auto&& draws) {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const PixelStats a = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[0]);
        const PixelStats b = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[1]);
        const PixelStats c = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[2]);
        const bool ok = a.dark > kVbMinDark && b.dark > kVbMinDark && c.dark > kVbMinDark;
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%d b_dark=%d c_dark=%d reason=%s\n", path,
            item, ok ? "PASS" : "FAIL", a.dark, b.dark, c.dark, ok ? "ok" : "region_empty");
    };

    judge("map_discard_rebind", [&] {
        for (int i = 0; i < 3; ++i) {
            D3D11_MAPPED_SUBRESOURCE m{};
            const CbRect v = make_value(i);
            if (FAILED(g.context->Map(cb_dyn_a.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                return;
            memcpy(m.pData, &v, sizeof(v));
            g.context->Unmap(cb_dyn_a.Get(), 0);
            bind_cb(cb_dyn_a.Get());
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("map_discard_bind_once", [&] {
        bind_cb(cb_dyn_a.Get());
        for (int i = 0; i < 3; ++i) {
            D3D11_MAPPED_SUBRESOURCE m{};
            const CbRect v = make_value(i);
            if (FAILED(g.context->Map(cb_dyn_a.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                return;
            memcpy(m.pData, &v, sizeof(v));
            g.context->Unmap(cb_dyn_a.Get(), 0);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("map_write_rebind", [&] {
        for (int i = 0; i < 3; ++i) {
            D3D11_MAPPED_SUBRESOURCE m{};
            const CbRect v = make_value(i);
            if (FAILED(g.context->Map(cb_dyn_a.Get(), 0, D3D11_MAP_WRITE, 0, &m)))
                return;
            memcpy(m.pData, &v, sizeof(v));
            g.context->Unmap(cb_dyn_a.Get(), 0);
            bind_cb(cb_dyn_a.Get());
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("update_subresource_rebind", [&] {
        for (int i = 0; i < 3; ++i) {
            const CbRect v = make_value(i);
            g.context->UpdateSubresource(cb_default.Get(), 0, nullptr, &v, 0, 0);
            bind_cb(cb_default.Get());
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("two_buffers_map_discard", [&] {
        ID3D11Buffer* ring[2] = {cb_dyn_a.Get(), cb_dyn_b.Get()};
        for (int i = 0; i < 3; ++i) {
            ID3D11Buffer* cb = ring[i % 2];
            D3D11_MAPPED_SUBRESOURCE m{};
            const CbRect v = make_value(i);
            if (FAILED(g.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                return;
            memcpy(m.pData, &v, sizeof(v));
            g.context->Unmap(cb, 0);
            bind_cb(cb);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("map_discard_flush_between", [&] {
        for (int i = 0; i < 3; ++i) {
            D3D11_MAPPED_SUBRESOURCE m{};
            const CbRect v = make_value(i);
            if (FAILED(g.context->Map(cb_dyn_a.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
                return;
            memcpy(m.pData, &v, sizeof(v));
            g.context->Unmap(cb_dyn_a.Get(), 0);
            bind_cb(cb_dyn_a.Get());
            g.context->DrawIndexed(6, 0, 0);
            g.context->Flush();
        }
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
// The shape D2D actually uses for per-primitive antialiasing, which aa-pipeline
// does NOT reproduce: the coverage mask is one atlas that is cleared once per
// batch. Each primitive writes its coverage into its own slot and is then
// composited by sampling the whole atlas back through an SRV -- no clear and no
// flush in between. So slot N is written while slots 0..N-1 are already
// "readable", and the same texture alternates render-target and shader-read
// duty several times inside one batch. If PanVK/DXVK mishandles that
// read-after-write / write-after-read on alternating primitives, the symptom is
// exactly what the real desktop shows: every second primitive vanishes and the
// area keeps the clear colour.
const char* kAtlasVsSource =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o;\n"
    "    o.pos = float4(i.pos, 0.0f, 1.0f);\n"
    "    o.uv = i.pos * 0.5f + 0.5f;\n"
    "    return o;\n"
    "}\n";

const char* kAtlasCoverPsSource =
    "float4 main() : SV_Target { return float4(1.0f, 1.0f, 1.0f, 1.0f); }\n";

const char* kAtlasCompositePsSource =
    "Texture2D g_mask : register(t0);\n"
    "SamplerState g_sampler : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target {\n"
    "    float m = g_mask.Sample(g_sampler, i.uv).r;\n"
    "    return float4(0.0f, 0.0f, 0.0f, m);\n"
    "}\n";

int run_atlas_hazard(bool warp, bool debug_layer) {
    const char* path = "atlas-hazard";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, cover_blob, comp_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "ah_vs", kAtlasVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ah_cover_ps", kAtlasCoverPsSource, "ps_5_0", "ps_4_0",
                        cover_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ah_comp_ps", kAtlasCompositePsSource, "ps_5_0", "ps_4_0",
                        comp_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> cover_ps, comp_ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(cover_blob->GetBufferPointer(),
                                         cover_blob->GetBufferSize(), nullptr,
                                         cover_ps.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(comp_blob->GetBufferPointer(),
                                         comp_blob->GetBufferSize(), nullptr,
                                         comp_ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // The coverage atlas: render target and shader resource at the same time,
    // exactly like D2D's A8 mask.
    ComPtr<ID3D11Texture2D> mask_a, mask_a_staging, mask_b, mask_b_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                       mask_a, mask_a_staging) ||
        !small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                       mask_b, mask_b_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> mask_rtv_a, mask_rtv_b;
    ComPtr<ID3D11ShaderResourceView> mask_srv_a, mask_srv_b;
    hr = g.device->CreateRenderTargetView(mask_a.Get(), nullptr, mask_rtv_a.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateRenderTargetView(mask_b.Get(), nullptr,
                                              mask_rtv_b.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateShaderResourceView(mask_a.Get(), nullptr,
                                                mask_srv_a.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateShaderResourceView(mask_b.Get(), nullptr,
                                                mask_srv_b.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_view_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);

    D3D11_BLEND_DESC comp_blend_desc{};
    comp_blend_desc.RenderTarget[0].BlendEnable = TRUE;
    comp_blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    comp_blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    comp_blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    comp_blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    comp_blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    comp_blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    comp_blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> comp_blend;
    hr = g.device->CreateBlendState(&comp_blend_desc, comp_blend.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=comp_blend_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp_desc.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> samp;
    hr = g.device->CreateSamplerState(&samp_desc, samp.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=sampler_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const D3D11_RECT full_scissor = {0, 0, kVbSize, kVbSize};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};
    // Each primitive's slot inside the atlas, as a scissor rectangle.
    const D3D11_RECT slots[3] = {D3D11_RECT{0, 0, 85, kVbSize},
                                 D3D11_RECT{85, 0, 170, kVbSize},
                                 D3D11_RECT{170, 0, kVbSize, kVbSize}};

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<FLOAT>(kVbSize);
    vp.Height = static_cast<FLOAT>(kVbSize);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g.context->RSSetViewports(1, &vp);

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, int expect_mask, auto&& body) {
        ++items;
        body();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const PixelStats a = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[0]);
        const PixelStats b = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[1]);
        const PixelStats c = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                     thirds[2]);
        const bool ok = a.dark > kVbMinDark && b.dark > kVbMinDark && c.dark > kVbMinDark;
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s a_dark=%d b_dark=%d c_dark=%d reason=%s\n", path,
            item, ok ? "PASS" : "FAIL", a.dark, b.dark, c.dark,
            ok ? "ok" : "region_empty");
    };

    auto bind_draw_target = [&] {
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    };

    // Write one primitive's coverage into its own atlas slot.
    auto write_coverage = [&](ID3D11RenderTargetView* mask_rtv, int slot) {
        g.context->OMSetRenderTargets(1, &mask_rtv, nullptr);
        g.context->RSSetScissorRects(1, &slots[slot]);
        g.context->PSSetShader(cover_ps.Get(), nullptr, 0);
        g.context->OMSetBlendState(nullptr, blend_factor, 0xffffffff);
        g.context->DrawIndexed(6, 0, 0);
    };

    // Composite one atlas slot onto the colour target, scissored to that slot so
    // a lost coverage write leaves its region white instead of being masked by a
    // neighbouring slot.
    auto composite = [&](ID3D11ShaderResourceView* mask_srv, int slot) {
        ID3D11RenderTargetView* rtvs = rtv.Get();
        g.context->OMSetRenderTargets(1, &rtvs, nullptr);
        g.context->RSSetScissorRects(1, &slots[slot]);
        g.context->PSSetShader(comp_ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs = mask_srv;
        g.context->PSSetShaderResources(0, 1, &srvs);
        ID3D11SamplerState* samps = samp.Get();
        g.context->PSSetSamplers(0, 1, &samps);
        g.context->OMSetBlendState(comp_blend.Get(), blend_factor, 0xffffffff);
        g.context->DrawIndexed(6, 0, 0);
        ID3D11ShaderResourceView* none = nullptr;
        g.context->PSSetShaderResources(0, 1, &none);
    };

    // Composite the whole atlas in one draw: every slot lands at once.
    auto composite_all = [&](ID3D11ShaderResourceView* mask_srv) {
        ID3D11RenderTargetView* rtvs = rtv.Get();
        g.context->OMSetRenderTargets(1, &rtvs, nullptr);
        g.context->RSSetScissorRects(1, &full_scissor);
        g.context->PSSetShader(comp_ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs = mask_srv;
        g.context->PSSetShaderResources(0, 1, &srvs);
        ID3D11SamplerState* samps = samp.Get();
        g.context->PSSetSamplers(0, 1, &samps);
        g.context->OMSetBlendState(comp_blend.Get(), blend_factor, 0xffffffff);
        g.context->DrawIndexed(6, 0, 0);
        ID3D11ShaderResourceView* none = nullptr;
        g.context->PSSetShaderResources(0, 1, &none);
    };

    judge("shared_mask_no_clear_per_prim", 7, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
        bind_draw_target();
        for (int i = 0; i < 3; ++i) {
            write_coverage(mask_rtv_a.Get(), i);
            composite(mask_srv_a.Get(), i);
        }
    });

    judge("shared_mask_clear_per_prim", 7, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        bind_draw_target();
        for (int i = 0; i < 3; ++i) {
            g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
            write_coverage(mask_rtv_a.Get(), i);
            composite(mask_srv_a.Get(), i);
        }
    });

    judge("shared_mask_single_composite", 7, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
        bind_draw_target();
        for (int i = 0; i < 3; ++i) write_coverage(mask_rtv_a.Get(), i);
        composite_all(mask_srv_a.Get());
    });

    judge("ping_pong_no_clear_per_prim", 7, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
        g.context->ClearRenderTargetView(mask_rtv_b.Get(), zero);
        bind_draw_target();
        ID3D11RenderTargetView* rtvs[2] = {mask_rtv_a.Get(), mask_rtv_b.Get()};
        ID3D11ShaderResourceView* srvs[2] = {mask_srv_a.Get(), mask_srv_b.Get()};
        for (int i = 0; i < 3; ++i) {
            write_coverage(rtvs[i % 2], i);
            composite(srvs[i % 2], i);
        }
    });

    judge("shared_mask_no_clear_flush_between", 7, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
        bind_draw_target();
        for (int i = 0; i < 3; ++i) {
            write_coverage(mask_rtv_a.Get(), i);
            composite(mask_srv_a.Get(), i);
            g.context->Flush();
        }
    });

    judge("shared_mask_no_clear_two_prims", 3, [&] {
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->ClearRenderTargetView(mask_rtv_a.Get(), zero);
        bind_draw_target();
        for (int i = 0; i < 2; ++i) {
            write_coverage(mask_rtv_a.Get(), i);
            composite(mask_srv_a.Get(), i);
        }
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
// The distinguishing experiment for the "every second primitive is missing"
// pattern. The batch cases so far only recorded whether a region had ink, which
// cannot tell two very different failures apart:
//   A) the even-numbered draw is dropped outright, leaving region i with color i
//   B) the even-numbered draw reuses the previous primitive's rectangle, so it
//      repaints region i-1 with color i and leaves region i untouched
// Giving every primitive its own colour and reading the centre pixel of every
// region separates them: under (B) region 0 shows colour 1, under (A) it still
// shows colour 0. Colours are exact 0.0/1.0 values so the expected byte is
// unambiguous.
struct TrailColor {
    float rgba[4];
    const char* name;
};

const TrailColor kTrailColors[5] = {
    {{0.0f, 0.0f, 0.0f, 1.0f}, "black"},
    {{1.0f, 0.0f, 0.0f, 1.0f}, "red"},
    {{0.0f, 1.0f, 0.0f, 1.0f}, "green"},
    {{0.0f, 0.0f, 1.0f, 1.0f}, "blue"},
    {{0.5f, 0.5f, 0.5f, 1.0f}, "grey"},
};

int run_color_trail(bool warp, bool debug_layer) {
    const char* path = "color-trail";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "ct_vs", kCbRectVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ct_ps", kCbRectPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    CbRect init{};
    ComPtr<ID3D11Buffer> cb_dyn;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(init),
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb_dyn)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    ID3D11Buffer* cbs = cb_dyn.Get();
    g.context->VSSetConstantBuffers(0, 1, &cbs);
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    // Vertical slots: every primitive owns a column of the target, so a
    // primitive that lands on a neighbour's rectangle is visible in the wrong
    // column instead of hiding under the right one.
    struct Slot {
        int x0, x1, center;
    };
    auto make_slots = [&](int count, Slot* slots) {
        for (int i = 0; i < count; ++i) {
            const int x0 = (kVbSize * i) / count;
            const int x1 = (kVbSize * (i + 1)) / count;
            slots[i] = Slot{x0, x1, (x0 + x1) / 2};
        }
    };

    Slot slots[5];
    auto write_primitive = [&](int count, int i, bool flush_between) {
        CbRect v{};
        make_slots(count, slots);
        // NDC x for the slot edges.
        v.rect[0] = 2.0f * (static_cast<float>(slots[i].x0) / kVbSize) - 1.0f;
        v.rect[1] = -1.0f;
        v.rect[2] = 2.0f * (static_cast<float>(slots[i].x1) / kVbSize) - 1.0f;
        v.rect[3] = 1.0f;
        memcpy(v.color, kTrailColors[i].rgba, sizeof(v.color));
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(g.context->Map(cb_dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        memcpy(m.pData, &v, sizeof(v));
        g.context->Unmap(cb_dyn.Get(), 0);
        g.context->DrawIndexed(6, 0, 0);
        if (flush_between) g.context->Flush();
    };

    int items = 0;
    int failed = 0;
    auto judge = [&](const char* item, int count, bool flush_between) {
        ++items;
        make_slots(count, slots);
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        for (int i = 0; i < count; ++i) write_primitive(count, i, flush_between);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        out("MODE=%s ITEM=%s TRACE count=%d\n", path, item, count);
        for (int i = 0; i < count; ++i) {
            const int y = kVbSize / 2;
            const size_t off = static_cast<size_t>(y) * static_cast<size_t>(back.pitch) +
                               static_cast<size_t>(slots[i].center) * 4u;
            const int b = back.bytes[off + 0];
            const int gv = back.bytes[off + 1];
            const int r = back.bytes[off + 2];
            const int er = static_cast<int>(kTrailColors[i].rgba[0] * 255.0f + 0.5f);
            const int eg = static_cast<int>(kTrailColors[i].rgba[1] * 255.0f + 0.5f);
            const int eb = static_cast<int>(kTrailColors[i].rgba[2] * 255.0f + 0.5f);
            // Which of the batch colours this pixel actually is.
            const char* seen = "white";
            for (int k = 0; k < count; ++k) {
                const int kr = static_cast<int>(kTrailColors[k].rgba[0] * 255.0f + 0.5f);
                const int kg = static_cast<int>(kTrailColors[k].rgba[1] * 255.0f + 0.5f);
                const int kb = static_cast<int>(kTrailColors[k].rgba[2] * 255.0f + 0.5f);
                if (std::abs(r - kr) <= 2 && std::abs(gv - kg) <= 2 &&
                    std::abs(b - kb) <= 2) {
                    seen = kTrailColors[k].name;
                    break;
                }
            }
            const bool exact = std::abs(r - er) <= 2 && std::abs(gv - eg) <= 2 &&
                               std::abs(b - eb) <= 2;
            if (!exact) ok = false;
            out("MODE=%s ITEM=%s SLOT=%d expect=%s got=%s rgb=%d,%d,%d %s\n", path, item,
                i, kTrailColors[i].name, seen, r, gv, b, exact ? "" : "<-- mismatch");
        }
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s\n", path, item, ok ? "PASS" : "FAIL",
            ok ? "ok" : "slot_colors_wrong");
    };

    judge("three_distinct_colors", 3, false);
    judge("four_distinct_colors", 4, false);
    judge("five_distinct_colors", 5, false);
    judge("three_distinct_flush_between", 3, true);
    judge("two_distinct_colors", 2, false);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}
// The one combination no probe has covered yet. color-trail draws several
// primitives per batch with per-draw constant buffers and passes, but it runs
// with blending disabled. D2D's per-primitive AA does the opposite of nothing:
// every primitive is a separate draw with the *same* pipeline, only the
// constant buffer changes, and blending is ON (SRC_ALPHA / INV_SRC_ALPHA for
// the coverage, ONE / INV_SRC_ALPHA for premultiplied). If the blend state and
// the per-draw constant buffer interact badly, the even-numbered primitives
// blend with a stale or zero alpha and the target keeps its clear colour --
// exactly the observed symptom, since a primitive that blends with alpha 0 is
// indistinguishable from one that was never drawn.
const char* kCbRectAlphaPsSource =
    "cbuffer R : register(b0) { float4 rect; float4 color; };\n"
    "float4 main() : SV_Target { return float4(color.rgb, color.a); }\n";

// Coverage arriving as an interpolated per-vertex attribute, which is how D2D
// carries the antialiasing of a widened triangle: the inner corners get 1.0 and
// the outer rim gets 0.0, and the hardware interpolates the rest.
const char* kCoverVsSource =
    "cbuffer R : register(b0) { float4 rect; float4 color; };\n"
    "struct VSIn { float2 pos : POSITION; float cov : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float cov : TEXCOORD0; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o;\n"
    "    float2 t = i.pos * 0.5f + 0.5f;\n"
    "    float2 p = lerp(rect.xy, rect.zw, t);\n"
    "    o.pos = float4(p, 0.0f, 1.0f);\n"
    "    o.cov = i.cov;\n"
    "    return o;\n"
    "}\n";

const char* kCoverPsSource =
    "cbuffer R : register(b0) { float4 rect; float4 color; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float cov : TEXCOORD0; };\n"
    "float4 main(VSOut i) : SV_Target { return float4(color.rgb, color.a * i.cov); }\n";

int run_blend_batch(bool warp, bool debug_layer) {
    const char* path = "blend-batch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob, ps_alpha_blob, cover_vs_blob, cover_ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "bb_vs", kCbRectVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "bb_ps", kCbRectPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "bb_ps_alpha", kCbRectAlphaPsSource, "ps_5_0", "ps_4_0",
                        ps_alpha_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "bb_cover_vs", kCoverVsSource, "vs_5_0", "vs_4_0",
                        cover_vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "bb_cover_ps", kCoverPsSource, "ps_5_0", "ps_4_0",
                        cover_ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs, cover_vs;
    ComPtr<ID3D11PixelShader> ps, ps_alpha, cover_ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(cover_vs_blob->GetBufferPointer(),
                                          cover_vs_blob->GetBufferSize(), nullptr,
                                          cover_vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_alpha_blob->GetBufferPointer(),
                                         ps_alpha_blob->GetBufferSize(), nullptr,
                                         ps_alpha.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(cover_ps_blob->GetBufferPointer(),
                                         cover_ps_blob->GetBufferSize(), nullptr,
                                         cover_ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC pos_elem{};
    pos_elem.SemanticName = "POSITION";
    pos_elem.SemanticIndex = 0;
    pos_elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    pos_elem.InputSlot = 0;
    pos_elem.AlignedByteOffset = 0;
    pos_elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout, cover_layout;
    hr = g.device->CreateInputLayout(&pos_elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    D3D11_INPUT_ELEMENT_DESC cover_elems[2] = {pos_elem, pos_elem};
    cover_elems[1].SemanticName = "TEXCOORD";
    cover_elems[1].Format = DXGI_FORMAT_R32_FLOAT;
    cover_elems[1].AlignedByteOffset = 8;
    if (SUCCEEDED(hr))
        hr = g.device->CreateInputLayout(cover_elems, 2,
                                         cover_vs_blob->GetBufferPointer(),
                                         cover_vs_blob->GetBufferSize(),
                                         cover_layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // Three blend states: off, straight alpha, premultiplied.
    auto make_blend = [&](bool enable, D3D11_BLEND src, D3D11_BLEND dst,
                          ComPtr<ID3D11BlendState>& state) {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = enable ? TRUE : FALSE;
        desc.RenderTarget[0].SrcBlend = src;
        desc.RenderTarget[0].DestBlend = dst;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        return SUCCEEDED(g.device->CreateBlendState(&desc, state.GetAddressOf()));
    };
    ComPtr<ID3D11BlendState> blend_off, blend_alpha, blend_premult;
    if (!make_blend(false, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, blend_off) ||
        !make_blend(true, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, blend_alpha) ||
        !make_blend(true, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, blend_premult)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    // Rasterizer and viewport come from small_pipeline; blending is set per case.
    ComPtr<ID3D11Buffer> vb, ib, cover_vb, cover_ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    // The coverage quad: four vertices, position plus a coverage attribute.
    const float cover_quad[4 * 3] = {
        -1.0f, -1.0f, 1.0f,
        -1.0f, 1.0f, 1.0f,
        1.0f, -1.0f, 1.0f,
        1.0f, 1.0f, 1.0f,
    };
    if (!create_buffer(path, g.device.Get(), cover_quad, sizeof(cover_quad),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, cover_vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, cover_ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cover_buffer_create_failed\n", path);
        return 2;
    }

    CbRect init{};
    ComPtr<ID3D11Buffer> cb_dyn;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(init),
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb_dyn)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const UINT cover_stride = 12;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float blend_factor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11Buffer* cbs = cb_dyn.Get();

    struct Slot {
        int x0, x1, center;
    };
    Slot slots[5];
    auto make_slots = [&](int count) {
        for (int i = 0; i < count; ++i) {
            const int x0 = (kVbSize * i) / count;
            const int x1 = (kVbSize * (i + 1)) / count;
            slots[i] = Slot{x0, x1, (x0 + x1) / 2};
        }
    };

    // Every primitive: its own slot, its own colour, alpha 1.0 unless asked.
    auto write_primitive = [&](int count, int i, float alpha, bool flush_between) {
        make_slots(count);
        CbRect v{};
        v.rect[0] = 2.0f * (static_cast<float>(slots[i].x0) / kVbSize) - 1.0f;
        v.rect[1] = -1.0f;
        v.rect[2] = 2.0f * (static_cast<float>(slots[i].x1) / kVbSize) - 1.0f;
        v.rect[3] = 1.0f;
        memcpy(v.color, kTrailColors[i].rgba, sizeof(v.color));
        v.color[3] = alpha;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(g.context->Map(cb_dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
            return;
        memcpy(m.pData, &v, sizeof(v));
        g.context->Unmap(cb_dyn.Get(), 0);
        g.context->DrawIndexed(6, 0, 0);
        if (flush_between) g.context->Flush();
    };

    int items = 0;
    int failed = 0;
    struct Case {
        const char* name;
        int count;
        ID3D11BlendState* blend;
        bool use_alpha_ps;
        bool use_cover_vs;
        float alpha;
        bool flush_between;
    };
    auto judge = [&](const Case& c) {
        ++items;
        make_slots(c.count);
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->IASetInputLayout(c.use_cover_vs ? cover_layout.Get() : layout.Get());
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11Buffer* vbs = c.use_cover_vs ? cover_vb.Get() : vb.Get();
        const UINT this_stride = c.use_cover_vs ? cover_stride : stride;
        g.context->IASetVertexBuffers(0, 1, &vbs, &this_stride, &offset);
        ID3D11Buffer* ibs = c.use_cover_vs ? cover_ib.Get() : ib.Get();
        g.context->IASetIndexBuffer(ibs, DXGI_FORMAT_R16_UINT, 0);
        g.context->VSSetShader(c.use_cover_vs ? cover_vs.Get() : vs.Get(), nullptr, 0);
        g.context->PSSetShader(c.use_alpha_ps ? cover_ps.Get() : ps_alpha.Get(), nullptr, 0);
        g.context->VSSetConstantBuffers(0, 1, &cbs);
        g.context->PSSetConstantBuffers(0, 1, &cbs);
        g.context->OMSetBlendState(c.blend, blend_factor, 0xffffffff);
        for (int i = 0; i < c.count; ++i)
            write_primitive(c.count, i, c.alpha, c.flush_between);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.name);
            return;
        }
        bool ok = true;
        out("MODE=%s ITEM=%s TRACE count=%d alpha=%.2f blend=%s\n", path, c.name, c.count,
            static_cast<double>(c.alpha),
            c.blend == blend_off.Get() ? "off"
                                       : (c.blend == blend_alpha.Get() ? "src_alpha"
                                                                       : "premult"));
        for (int i = 0; i < c.count; ++i) {
            const int y = kVbSize / 2;
            const size_t off = static_cast<size_t>(y) * static_cast<size_t>(back.pitch) +
                               static_cast<size_t>(slots[i].center) * 4u;
            const int b = back.bytes[off + 0];
            const int gv = back.bytes[off + 1];
            const int r = back.bytes[off + 2];
            // Expected colour: the primitive's own colour, composited over the
            // white clear colour when alpha is below one and blending is on.
            const float a = c.blend == blend_off.Get() ? 1.0f : c.alpha;
            const int er = static_cast<int>(
                kTrailColors[i].rgba[0] * 255.0f * a + 255.0f * (1.0f - a) + 0.5f);
            const int eg = static_cast<int>(
                kTrailColors[i].rgba[1] * 255.0f * a + 255.0f * (1.0f - a) + 0.5f);
            const int eb = static_cast<int>(
                kTrailColors[i].rgba[2] * 255.0f * a + 255.0f * (1.0f - a) + 0.5f);
            const bool exact = std::abs(r - er) <= 2 && std::abs(gv - eg) <= 2 &&
                               std::abs(b - eb) <= 2;
            if (!exact) ok = false;
            out("MODE=%s ITEM=%s SLOT=%d expect_rgb=%d,%d,%d got_rgb=%d,%d,%d %s\n", path,
                c.name, i, er, eg, eb, r, gv, b, exact ? "" : "<-- mismatch");
        }
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s\n", path, c.name, ok ? "PASS" : "FAIL",
            ok ? "ok" : "slot_colors_wrong");
    };

    // Black / red / green / blue / grey, all at alpha 1.0: blending is enabled
    // but mathematically an identity, so any difference from color-trail is the
    // blend state's fault alone.
    judge(Case{"blend_off_three", 3, blend_off.Get(), false, false, 1.0f, false});
    judge(Case{"blend_src_alpha_three", 3, blend_alpha.Get(), false, false, 1.0f, false});
    judge(Case{"blend_src_alpha_five", 5, blend_alpha.Get(), false, false, 1.0f, false});
    judge(Case{"blend_premult_three", 3, blend_premult.Get(), false, false, 1.0f, false});
    judge(Case{"blend_src_alpha_flush_three", 3, blend_alpha.Get(), false, false, 1.0f,
               true});
    judge(Case{"blend_src_alpha_half_three", 3, blend_alpha.Get(), false, false, 0.5f,
               false});
    judge(Case{"cover_vs_three", 3, blend_alpha.Get(), true, true, 1.0f, false});
    judge(Case{"cover_vs_five", 5, blend_alpha.Get(), true, true, 1.0f, false});

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// D2D batches several primitives into one constant buffer and gives each draw
// its own window into it with VSSetConstantBuffers1(FirstConstant, NumConstants).
// No earlier probe combined that window with a multi-primitive batch: cb-offset
// measured the window alone (and found FirstConstant ignored) while color-trail
// measured the batch alone, with one Map per draw and no window at all. The
// combination is what the desktop actually does. A driver that ignores
// FirstConstant makes every primitive read window 0, so every primitive lands on
// the first primitive's rectangle with the first primitive's colour -- on screen
// that reads as "the other primitives are missing and the area kept the clear
// colour", which is exactly the reported symptom.
//
// Each window starts at float4 16*i and is 16 float4 wide (both must be
// multiples of 16). A window holds one (rect, color) pair = 2 float4, so the
// pair sits at the window's first two float4 and the rest of the window is zero.
// Colours differ per slot and are read back from the centre pixel of each slot,
// so the log names which window each draw really used.
constexpr UINT kWindowStride = 16;  // float4 slots per window; multiple of 16
constexpr int kMaxWindows = 5;

// Clean isolation of the D3D11.1 constant-buffer window.
//
// The earlier cb-window-batch probe sized its buffer for window 0 alone: window
// i started at float4 16*i and asked for 64 float4, so window 1 ended exactly at
// the end of the buffer and windows 2..4 read past it. Every case that touched
// those windows lost the whole target, earlier good draws included, which left
// two explanations tangled: "FirstConstant is ignored" and "the binding is out
// of bounds and poisons the batch".
//
// This probe removes the ambiguity. The buffer holds kCleanWindows full windows,
// so every binding below is in range, and each case issues exactly one draw of a
// full-screen quad whose rectangle and colour both come from the bound window. A
// window that never reaches the shader leaves the rectangle degenerate, so the
// target keeps the clear colour; a window that reaches the shader paints its own
// colour. Every window is preloaded with a distinct colour, so "read window 0
// instead of window i" shows up as window 0's colour rather than as white.
constexpr UINT kCleanWindows = 16;

// Distinct colours, one per window, so the readback names the window the shader
// actually read instead of only telling painted from unpainted.
struct CleanColor {
    const char* name;
    float rgba[4];
};
const CleanColor kCleanColors[kCleanWindows] = {
    {"black", {0.0f, 0.0f, 0.0f, 1.0f}},
    {"red", {1.0f, 0.0f, 0.0f, 1.0f}},
    {"green", {0.0f, 1.0f, 0.0f, 1.0f}},
    {"blue", {0.0f, 0.0f, 1.0f, 1.0f}},
    {"grey", {0.5f, 0.5f, 0.5f, 1.0f}},
    {"yellow", {1.0f, 1.0f, 0.0f, 1.0f}},
    {"cyan", {0.0f, 1.0f, 1.0f, 1.0f}},
    {"magenta", {1.0f, 0.0f, 1.0f, 1.0f}},
    {"orange", {1.0f, 0.5f, 0.0f, 1.0f}},
    {"purple", {0.5f, 0.0f, 0.5f, 1.0f}},
    {"olive", {0.5f, 0.5f, 0.0f, 1.0f}},
    {"teal", {0.0f, 0.5f, 0.5f, 1.0f}},
    {"navy", {0.0f, 0.0f, 0.5f, 1.0f}},
    {"maroon", {0.5f, 0.0f, 0.0f, 1.0f}},
    {"lime", {0.5f, 1.0f, 0.0f, 1.0f}},
    {"sky", {0.0f, 0.5f, 1.0f, 1.0f}},
};

int run_cb_window_clean(bool warp, bool debug_layer) {
    const char* path = "cb-window-clean";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3D11DeviceContext1> ctx1;
    HRESULT hr = g.context.As(&ctx1);
    out("MODE=%s stage=query_context1 hr=0x%08lx present=%s\n", path,
        static_cast<unsigned long>(hr), ctx1 ? "yes" : "no");
    if (FAILED(hr) || !ctx1) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=context1_unavailable\n", path);
        return 2;
    }

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    hr = a8_compile(path, "cwc_vs", kCbRectVsSource, "vs_5_0", "vs_4_0",
                    vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "cwc_ps", kCbRectPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n",
            path, static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(),
                                     layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    // One full 16-float4 window per slot, so no binding below can run past the
    // end of the buffer and confound the result.
    const UINT cb_bytes = kCleanWindows * kWindowStride * 16u;
    std::vector<CbRect> values(static_cast<size_t>(kCleanWindows) *
                               kWindowStride / 2);
    ComPtr<ID3D11Buffer> cb;
    if (!create_buffer(path, g.device.Get(), values.data(), cb_bytes,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }
    out("MODE=%s stage=cb_bytes bytes=%u windows=%u\n", path, cb_bytes,
        kCleanWindows);

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    // CbRect index of window i: two CbRect per window, the first holding rect and
    // the second holding colour.
    auto rect_index = [](UINT i) { return i * kWindowStride / 2; };

    auto set_rect = [&](UINT window, float x0, float x1) {
        CbRect& v = values[rect_index(window)];
        v.rect[0] = x0;
        v.rect[1] = -1.0f;
        v.rect[2] = x1;
        v.rect[3] = 1.0f;
        memcpy(v.color, kCleanColors[window].rgba, sizeof(v.color));
    };

    // Every window starts as a full-screen quad in its own colour, so a case that
    // paints everything proves the binding reached the shader and a case that
    // paints nothing proves it did not.
    auto fill_fullscreen = [&] {
        for (auto& v : values) v = CbRect{};
        for (UINT i = 0; i < kCleanWindows; ++i) set_rect(i, -1.0f, 1.0f);
    };

    auto upload = [&] {
        g.context->UpdateSubresource(cb.Get(), 0, nullptr, values.data(), 0, 0);
    };

    auto bind_window = [&](UINT first, UINT num) {
        ID3D11Buffer* cbs = cb.Get();
        ctx1->VSSetConstantBuffers1(0, 1, &cbs, &first, &num);
        ctx1->PSSetConstantBuffers1(0, 1, &cbs, &first, &num);
    };

    auto bind_plain = [&] {
        ID3D11Buffer* cbs = cb.Get();
        g.context->VSSetConstantBuffers(0, 1, &cbs);
        g.context->PSSetConstantBuffers(0, 1, &cbs);
    };

    int items = 0;
    int failed = 0;

    // Reads one pixel and compares it against a named colour. `white` means the
    // draw never landed, which for a full-screen quad means the rectangle the
    // shader read was degenerate -- the constant buffer did not reach it.
    auto pixel_check = [&](const char* item, int x, int y, int expect_window,
                           const SmallRead& back, bool& ok) {
        const size_t off = static_cast<size_t>(y) *
                               static_cast<size_t>(back.pitch) +
                           static_cast<size_t>(x) * 4u;
        const int b = back.bytes[off + 0];
        const int gv = back.bytes[off + 1];
        const int r = back.bytes[off + 2];
        const float* want = kCleanColors[expect_window].rgba;
        const int wr = static_cast<int>(want[0] * 255.0f + 0.5f);
        const int wg = static_cast<int>(want[1] * 255.0f + 0.5f);
        const int wb = static_cast<int>(want[2] * 255.0f + 0.5f);
        const bool is_white = r > 250 && gv > 250 && b > 250;
        const bool exact = std::abs(r - wr) <= 2 && std::abs(gv - wg) <= 2 &&
                           std::abs(b - wb) <= 2;
        if (!exact) ok = false;
        out("MODE=%s ITEM=%s at=%d,%d expect=%s got=%s rgb=%d,%d,%d %s\n", path,
            item, x, y, kCleanColors[expect_window].name,
            is_white ? "white" : "other", r, gv, b,
            exact ? "" : "<-- mismatch");
    };

    // One draw per case. Because the quad is full screen, the window decides both
    // where it lands and what colour it carries, and nothing else in the case can
    // mask a failed binding.
    auto single = [&](const char* item, bool plain, UINT first, UINT num,
                      int expect_window) {
        ++items;
        fill_fullscreen();
        upload();
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        if (plain)
            bind_plain();
        else
            bind_window(first, num);
        g.context->DrawIndexed(6, 0, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        pixel_check(item, kVbSize / 2, kVbSize / 2, expect_window, back, ok);
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s first=%u num=%u plain=%s\n", path,
            item, ok ? "PASS" : "FAIL", ok ? "ok" : "window_binding_broken", first,
            num, plain ? "yes" : "no");
    };

    // Two draws into two halves, each with its own window. If a broken window
    // binding also wipes what earlier draws already put down, the first half
    // turns white and this case says so.
    auto pair = [&](const char* item, UINT first_a, UINT first_b,
                    int expect_a, int expect_b) {
        ++items;
        for (auto& v : values) v = CbRect{};
        set_rect(first_a / kWindowStride, -1.0f, 0.0f);
        set_rect(first_b / kWindowStride, 0.0f, 1.0f);
        upload();
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        bind_window(first_a, kWindowStride * 4u);
        g.context->DrawIndexed(6, 0, 0);
        bind_window(first_b, kWindowStride * 4u);
        g.context->DrawIndexed(6, 0, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        pixel_check(item, kVbSize / 4, kVbSize / 2, expect_a, back, ok);
        pixel_check(item, 3 * kVbSize / 4, kVbSize / 2, expect_b, back, ok);
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s first_a=%u first_b=%u\n", path,
            item, ok ? "PASS" : "FAIL", ok ? "ok" : "window_binding_broken",
            first_a, first_b);
    };

    // Control: the plain binding the runtime would use without D3D11.1. If this
    // ever fails, the probe itself is broken.
    single("plain_w0", true, 0, kWindowStride * 4u, 0);

    // Window 0 through the 11.1 entry point. This passed before, so a failure
    // here would mean the entry point broke rather than the window.
    single("window0", false, 0, kWindowStride * 4u, 0);

    // In-range windows away from the start of the buffer, with a full window and
    // with the smallest legal window.
    single("window1_full", false, 16, 64, 1);
    single("window1_narrow", false, 16, 16, 1);
    single("window2_full", false, 32, 64, 2);
    single("window4_full", false, 64, 64, 4);
    single("window8_full", false, 128, 64, 8);
    single("window8_narrow", false, 128, 16, 8);
    single("window15_full", false, 240, 64, 15);

    // Two windows in one batch: the shape D2D actually submits.
    pair("pair_w0_w1", 0, 16, 0, 1);
    pair("pair_w0_w8", 0, 128, 0, 8);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}


int run_cb_window_batch(bool warp, bool debug_layer) {
    const char* path = "cb-window-batch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3D11DeviceContext1> ctx1;
    HRESULT hr = g.context.As(&ctx1);
    out("MODE=%s stage=query_context1 hr=0x%08lx present=%s\n", path,
        static_cast<unsigned long>(hr), ctx1 ? "yes" : "no");
    if (FAILED(hr) || !ctx1) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=context1_unavailable\n", path);
        return 2;
    }

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    hr = a8_compile(path, "cwb_vs", kCbRectVsSource, "vs_5_0", "vs_4_0",
                    vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "cwb_ps", kCbRectPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n",
            path, static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(),
                                     layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    // (kMaxWindows - 1) * 16 float4 of lead-in plus one full window.
    constexpr int kCbRects = (kMaxWindows - 1) * kWindowStride / 2 + kWindowStride / 2;
    const UINT cb_bytes = static_cast<UINT>(kCbRects) * sizeof(CbRect);
    std::vector<CbRect> values(kCbRects);
    ComPtr<ID3D11Buffer> cb;
    if (!create_buffer(path, g.device.Get(), values.data(), cb_bytes,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    struct Slot {
        int x0, x1, center;
    };
    Slot slots[kMaxWindows];

    // CbRect index of window i: 16 float4 per window, 2 float4 per CbRect.
    auto window_rect = [](int i) { return i * static_cast<int>(kWindowStride) / 2; };

    auto make_slots = [&](int count) {
        for (int i = 0; i < count; ++i) {
            const int x0 = (kVbSize * i) / count;
            const int x1 = (kVbSize * (i + 1)) / count;
            slots[i] = Slot{x0, x1, (x0 + x1) / 2};
        }
    };

    auto set_pair = [&](CbRect& v, int i) {
        v.rect[0] = 2.0f * (static_cast<float>(slots[i].x0) / kVbSize) - 1.0f;
        v.rect[1] = -1.0f;
        v.rect[2] = 2.0f * (static_cast<float>(slots[i].x1) / kVbSize) - 1.0f;
        v.rect[3] = 1.0f;
        memcpy(v.color, kTrailColors[i].rgba, sizeof(v.color));
    };

    auto fill_values = [&](int count) {
        make_slots(count);
        for (auto& v : values) v = CbRect{};
        for (int i = 0; i < count; ++i)
            set_pair(values[static_cast<size_t>(window_rect(i))], i);
    };

    auto upload = [&] {
        g.context->UpdateSubresource(cb.Get(), 0, nullptr, values.data(), 0, 0);
    };

    auto bind_window = [&](int i) {
        ID3D11Buffer* cbs = cb.Get();
        const UINT first = static_cast<UINT>(i) * kWindowStride;
        const UINT num = kWindowStride * 4u;
        ctx1->VSSetConstantBuffers1(0, 1, &cbs, &first, &num);
        ctx1->PSSetConstantBuffers1(0, 1, &cbs, &first, &num);
    };

    int items = 0;
    int failed = 0;
    // expect_slot[i] names the window whose colour slot i must show; -1 means the
    // slot must stay at the clear colour, which is how the control below proves
    // that a draw does not paint every slot.
    auto judge = [&](const char* item, int count, const int* expect_slot,
                     auto&& draws) {
        ++items;
        fill_values(count);
        upload();
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        out("MODE=%s ITEM=%s TRACE count=%d\n", path, item, count);
        for (int i = 0; i < count; ++i) {
            const int y = kVbSize / 2;
            const size_t off =
                static_cast<size_t>(y) * static_cast<size_t>(back.pitch) +
                static_cast<size_t>(slots[i].center) * 4u;
            const int b = back.bytes[off + 0];
            const int gv = back.bytes[off + 1];
            const int r = back.bytes[off + 2];
            const int want = expect_slot[i];
            int wr = 255, wg = 255, wb = 255;
            const char* want_name = "white";
            if (want >= 0) {
                wr = static_cast<int>(kTrailColors[want].rgba[0] * 255.0f + 0.5f);
                wg = static_cast<int>(kTrailColors[want].rgba[1] * 255.0f + 0.5f);
                wb = static_cast<int>(kTrailColors[want].rgba[2] * 255.0f + 0.5f);
                want_name = kTrailColors[want].name;
            }
            // Name the colour actually seen so a wrong window is identifiable.
            const char* seen = "white";
            for (int k = 0; k < count; ++k) {
                const int kr =
                    static_cast<int>(kTrailColors[k].rgba[0] * 255.0f + 0.5f);
                const int kg =
                    static_cast<int>(kTrailColors[k].rgba[1] * 255.0f + 0.5f);
                const int kb =
                    static_cast<int>(kTrailColors[k].rgba[2] * 255.0f + 0.5f);
                if (std::abs(r - kr) <= 2 && std::abs(gv - kg) <= 2 &&
                    std::abs(b - kb) <= 2) {
                    seen = kTrailColors[k].name;
                    break;
                }
            }
            const bool exact = std::abs(r - wr) <= 2 && std::abs(gv - wg) <= 2 &&
                               std::abs(b - wb) <= 2;
            if (!exact) ok = false;
            out("MODE=%s ITEM=%s SLOT=%d window=%d expect=%s got=%s rgb=%d,%d,%d %s\n",
                path, item, i, want, want_name, seen, r, gv, b,
                exact ? "" : "<-- mismatch");
        }
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s\n", path, item,
            ok ? "PASS" : "FAIL", ok ? "ok" : "window_ignored_or_wrong");
    };

    const int three_own[kMaxWindows] = {0, 1, 2};
    const int four_own[kMaxWindows] = {0, 1, 2, 3};
    const int five_own[kMaxWindows] = {0, 1, 2, 3, 4};
    // Every draw binds window 0, whose rectangle is the first slot: only slot 0
    // can take ink, the rest must stay white.
    const int first_only[kMaxWindows] = {0, -1, -1};

    judge("three_windows_own", 3, three_own, [&] {
        for (int i = 0; i < 3; ++i) {
            bind_window(i);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("five_windows_own", 5, five_own, [&] {
        for (int i = 0; i < 5; ++i) {
            bind_window(i);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("four_windows_own", 4, four_own, [&] {
        for (int i = 0; i < 4; ++i) {
            bind_window(i);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("three_windows_flush_between", 3, three_own, [&] {
        for (int i = 0; i < 3; ++i) {
            bind_window(i);
            g.context->DrawIndexed(6, 0, 0);
            g.context->Flush();
        }
    });

    // Control for the control: bind with the plain VSSetConstantBuffers, which has
    // no window at all. Every draw then reads cb0[0..1], i.e. window 0, so only
    // slot 0 can take ink. If this passes while the Context1 cases fail, the
    // Context1 binding path is what is broken rather than the window arithmetic.
    judge("plain_bind_all_first", 3, first_only, [&] {
        for (int i = 0; i < 3; ++i) {
            ID3D11Buffer* cbs = cb.Get();
            g.context->VSSetConstantBuffers(0, 1, &cbs);
            g.context->PSSetConstantBuffers(0, 1, &cbs);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    judge("three_windows_all_first", 3, first_only, [&] {
        for (int i = 0; i < 3; ++i) {
            bind_window(0);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    // Window 0 rewritten between draws. This is how a growing D2D batch reuses
    // its run-data window: same binding, new contents, so the driver must not
    // serve the draw from a cached copy of the constant buffer.
    judge("three_windows_rewrite_window0", 3, three_own, [&] {
        for (int i = 0; i < 3; ++i) {
            set_pair(values[0], i);
            upload();
            bind_window(0);
            g.context->DrawIndexed(6, 0, 0);
        }
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}










// Mimics the shape of D2D's per-primitive AA path: every primitive costs two
// draws sharing one 8-bit coverage mask (write the mask, then composite it).
// If alternate primitives go missing here too, the bug is this two-draw shape
// and not anything D2D-internal.
int run_aa_pipeline(bool warp, bool debug_layer) {
    const char* path = "aa-pipeline";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* kMaskWritePs =
        "float4 main() : SV_Target { return float4(1.0f, 1.0f, 1.0f, 1.0f); }\n";
    const char* kCompositePs =
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "float4 main(float4 p : SV_POSITION) : SV_Target {\n"
        "    float m = t0.Sample(s0, p.xy / 256.0f).r;\n"
        "    return float4(0.0f, 0.0f, 0.0f, m);\n"
        "}\n";

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "aa_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed\n", path);
        return 2;
    }
    auto make_ps = [&](const char* name, const char* src,
                       ComPtr<ID3D11PixelShader>& ps) -> bool {
        ComPtr<ID3DBlob> blob;
        const char* used_ps = nullptr;
        HRESULT h = a8_compile(path, name, src, "ps_5_0", "ps_4_0",
                               blob.GetAddressOf(), &used_ps);
        if (FAILED(h)) return false;
        h = g.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                        nullptr, ps.GetAddressOf());
        return SUCCEEDED(h);
    };
    ComPtr<ID3D11PixelShader> ps_mask, ps_comp;
    if (!make_ps("aa_ps_mask", kMaskWritePs, ps_mask) ||
        !make_ps("aa_ps_comp", kCompositePs, ps_comp)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ps_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> target, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, 256,
                       D3D11_BIND_RENDER_TARGET, target, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv_target;
    hr = g.device->CreateRenderTargetView(target.Get(), nullptr,
                                          rtv_target.GetAddressOf());

    ComPtr<ID3D11Texture2D> mask_a, stage_a, mask_b, stage_b;
    const bool masks_ok =
        SUCCEEDED(hr) &&
        small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, 256,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, mask_a,
                      stage_a) &&
        small_texture(path, g.device.Get(), DXGI_FORMAT_R8_UNORM, 256,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, mask_b,
                      stage_b);
    ComPtr<ID3D11RenderTargetView> rtv_a, rtv_b;
    ComPtr<ID3D11ShaderResourceView> srv_a, srv_b;
    if (!masks_ok ||
        FAILED(g.device->CreateRenderTargetView(mask_a.Get(), nullptr, rtv_a.GetAddressOf())) ||
        FAILED(g.device->CreateShaderResourceView(mask_a.Get(), nullptr, srv_a.GetAddressOf())) ||
        FAILED(g.device->CreateRenderTargetView(mask_b.Get(), nullptr, rtv_b.GetAddressOf())) ||
        FAILED(g.device->CreateShaderResourceView(mask_b.Get(), nullptr, srv_b.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_create_failed\n", path);
        return 2;
    }

    if (!small_pipeline(path, g, 256, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> blend;
    hr = g.device->CreateBlendState(&bd, blend.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11SamplerState> samp;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        g.device->CreateSamplerState(&sd, samp.GetAddressOf());
    }

    ComPtr<ID3D11Buffer> vb, ib, vb_full;
    if (!create_buffer(path, g.device.Get(), kThirds, sizeof(kThirds),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx18, sizeof(kIdx18),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib) ||
        !create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_full)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const float zero4[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const RECT thirds[3] = {RECT{4, 4, 80, 252}, RECT{92, 4, 164, 252},
                            RECT{176, 4, 252, 252}};
    const D3D11_RECT full_scissor = {0, 0, 256, 256};

    int items = 0;
    int failed = 0;
    auto run_case = [&](const char* item, int count, bool ping_pong) {
        g.context->ClearRenderTargetView(rtv_target.Get(), white);
        g.context->ClearRenderTargetView(rtv_a.Get(), zero4);
        g.context->ClearRenderTargetView(rtv_b.Get(), zero4);
        for (int i = 0; i < count; ++i) {
            ID3D11RenderTargetView* mask_rtv =
                (ping_pong && (i % 2)) ? rtv_b.Get() : rtv_a.Get();
            ID3D11ShaderResourceView* mask_srv =
                (ping_pong && (i % 2)) ? srv_b.Get() : srv_a.Get();
            // Pass 1: coverage into the 8-bit mask.
            g.context->ClearRenderTargetView(mask_rtv, zero4);
            g.context->OMSetRenderTargets(1, &mask_rtv, nullptr);
            g.context->OMSetBlendState(nullptr, zero4, 0xffffffff);
            g.context->RSSetScissorRects(1, &full_scissor);
            g.context->PSSetShader(ps_mask.Get(), nullptr, 0);
            ID3D11Buffer* vbs = vb.Get();
            g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            g.context->DrawIndexed(6, 0, 4 * i);
            // Pass 2: composite the mask onto the target.
            g.context->OMSetRenderTargets(1, rtv_target.GetAddressOf(), nullptr);
            g.context->OMSetBlendState(blend.Get(), zero4, 0xffffffff);
            g.context->PSSetShader(ps_comp.Get(), nullptr, 0);
            ID3D11SamplerState* ss = samp.Get();
            g.context->PSSetSamplers(0, 1, &ss);
            g.context->PSSetShaderResources(0, 1, &mask_srv);
            ID3D11Buffer* vbf = vb_full.Get();
            g.context->IASetVertexBuffers(0, 1, &vbf, &stride, &offset);
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            g.context->DrawIndexed(6, 0, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        g.context->PSSetShaderResources(0, 1, &none);
        g.context->OMSetRenderTargets(0, nullptr, nullptr);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), target.Get(),
                                          staging.Get(), 256, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        char buf[256];
        int off = 0;
        bool ok = true;
        for (int i = 0; i < count; ++i) {
            const PixelStats s = analyze(back.bytes.data(), back.pitch, 256, 256,
                                         thirds[i]);
            if (s.dark <= kVbMinDark) ok = false;
            off += _snprintf_s(buf + off, sizeof(buf) - off, _TRUNCATE, "%s%c_dark=%llu",
                               i ? " " : "", 'a' + i, s.dark);
        }
        out("MODE=%s ITEM=%s RESULT=%s %s reason=%s\n", path, item, ok ? "PASS" : "FAIL",
            buf, ok ? "ok" : "primitive_missing");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    run_case("aa_one_primitive", 1, false);
    run_case("aa_two_primitives", 2, false);
    run_case("aa_three_primitives", 3, false);
    run_case("aa_three_ping_pong", 3, true);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// Stencil is the one fixed-function stage no earlier mode ever touched: the
// probe suite has no depth-stencil texture, no depth-stencil state and no
// StencilRef anywhere, so a driver that mishandles any of them looks correct.
// A stencil test that rejects a primitive drops it whole -- the area keeps the
// clear colour, with no partial coverage and no AA edge -- which is exactly the
// shape of the reported "every second primitive is missing".
//
// Geometry comes from a vertex buffer with one quad per slot, selected by
// StartVertexLocation, so no constant buffer is bound and the known
// SetConstantBuffers1 window bug cannot leak into these measurements.
//
// The design also avoids needing a per-slot stencil fill, because filling would
// need the very per-draw state update under test. Instead the stencil buffer is
// cleared to one value everywhere and each draw asks for a reference that either
// matches or does not:
//
//   clear stencil = 1, func = EQUAL
//   draw i in slot i, ref = (even ? 1 : 2)  ->  even slots paint, odd stay clear
//   draw i in slot i, ref = (even ? 2 : 1)  ->  odd slots paint, even stay clear
//
// The two cases must give opposite patterns. If the reference update is dropped,
// both cases collapse to one pattern and one of them fails. The control binds
// ref = 1 for every draw and must paint every slot, which proves the slots are
// reachable and the readback honest.
constexpr int kStencilSlots = 5;

// kStencilSlots quads side by side, four vertices each, six indices each.
const float kStencilQuads[] = {
    -1.0f, -1.0f, -1.0f, 1.0f, -0.6f, -1.0f, -0.6f, 1.0f,   // slot 0
    -0.6f, -1.0f, -0.6f, 1.0f, -0.2f, -1.0f, -0.2f, 1.0f,   // slot 1
    -0.2f, -1.0f, -0.2f, 1.0f,  0.2f, -1.0f,  0.2f, 1.0f,   // slot 2
     0.2f, -1.0f,  0.2f, 1.0f,  0.6f, -1.0f,  0.6f, 1.0f,   // slot 3
     0.6f, -1.0f,  0.6f, 1.0f,  1.0f, -1.0f,  1.0f, 1.0f,   // slot 4
};

int run_stencil_batch(bool warp, bool debug_layer) {
    const char* path = "stencil-batch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "st_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "st_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n",
            path, static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(),
                                     layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_TEXTURE2D_DESC ds_desc{};
    ds_desc.Width = static_cast<UINT>(kVbSize);
    ds_desc.Height = static_cast<UINT>(kVbSize);
    ds_desc.MipLevels = 1;
    ds_desc.ArraySize = 1;
    ds_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    ds_desc.SampleDesc.Count = 1;
    ds_desc.Usage = D3D11_USAGE_DEFAULT;
    ds_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> ds_tex;
    hr = g.device->CreateTexture2D(&ds_desc, nullptr, ds_tex.GetAddressOf());
    out("MODE=%s stage=create_depth_stencil fmt=D24S8 hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=depth_stencil_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11DepthStencilView> dsv;
    hr = g.device->CreateDepthStencilView(ds_tex.Get(), nullptr, dsv.GetAddressOf());
    out("MODE=%s stage=create_dsv hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=dsv_create_failed\n", path);
        return 2;
    }

    // Depth off, stencil on, compare EQUAL against the cleared value, no writes:
    // a draw either passes everywhere in its own rectangle or is dropped whole.
    D3D11_DEPTH_STENCIL_DESC ds_on{};
    ds_on.DepthEnable = FALSE;
    ds_on.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ds_on.DepthFunc = D3D11_COMPARISON_ALWAYS;
    ds_on.StencilEnable = TRUE;
    ds_on.StencilReadMask = 0xFF;
    ds_on.StencilWriteMask = 0x00;
    ds_on.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    ds_on.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    ds_on.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    ds_on.FrontFace.StencilFunc = D3D11_COMPARISON_EQUAL;
    ds_on.BackFace = ds_on.FrontFace;
    ComPtr<ID3D11DepthStencilState> ds_equal;
    hr = g.device->CreateDepthStencilState(&ds_on, ds_equal.GetAddressOf());
    out("MODE=%s stage=create_ds_state name=equal hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ds_state_create_failed\n", path);
        return 2;
    }

    D3D11_DEPTH_STENCIL_DESC ds_never = ds_on;
    ds_never.FrontFace.StencilFunc = D3D11_COMPARISON_NEVER;
    ds_never.BackFace.StencilFunc = D3D11_COMPARISON_NEVER;
    ComPtr<ID3D11DepthStencilState> ds_never_state;
    hr = g.device->CreateDepthStencilState(&ds_never, ds_never_state.GetAddressOf());
    out("MODE=%s stage=create_ds_state name=never hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=ds_state_create_failed\n", path);
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb;
    if (!create_buffer(path, g.device.Get(), kStencilQuads, sizeof(kStencilQuads),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11Buffer> st_ib;
    if (!create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, st_ib)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=index_buffer_create_failed\n", path);
        return 2;
    }

    const UINT stride = 8, offset = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    int items = 0;
    int failed = 0;
    // expect_mask bit i set means slot i must carry ink. Draw i uses
    // StartVertexLocation i*4, so draw order and slot order are the same.
    auto judge = [&](const char* item, unsigned expect_mask, auto&& draws) {
        ++items;
        g.context->ClearRenderTargetView(rtv.Get(), white);
        // Stencil cleared to 1: the EQUAL reference that matches is 1.
        g.context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_STENCIL, 1.0f, 1);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
        ID3D11Buffer* vbs = vb.Get();
        g.context->IASetVertexBuffers(0, 1, &vbs, &stride, &offset);
        g.context->IASetIndexBuffer(st_ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        draws();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        unsigned seen_mask = 0;
        const int y = kVbSize / 2;
        for (int i = 0; i < kStencilSlots; ++i) {
            const int center = (kVbSize * (2 * i + 1)) / (2 * kStencilSlots);
            const size_t off = static_cast<size_t>(y) *
                                   static_cast<size_t>(back.pitch) +
                               static_cast<size_t>(center) * 4u;
            const int b = back.bytes[off + 0];
            const int gv = back.bytes[off + 1];
            const int r = back.bytes[off + 2];
            const bool inked = !(r > 250 && gv > 250 && b > 250);
            if (inked) seen_mask |= 1u << i;
            const bool want = (expect_mask & (1u << i)) != 0;
            if (inked != want) ok = false;
            out("MODE=%s ITEM=%s SLOT=%d expect=%s got=%s rgb=%d,%d,%d %s\n", path,
                item, i, want ? "ink" : "clear", inked ? "ink" : "clear", r, gv, b,
                inked == want ? "" : "<-- mismatch");
        }
        if (!ok) ++failed;
        out("MODE=%s ITEM=%s RESULT=%s reason=%s expect_mask=0x%02x seen_mask=0x%02x\n",
            path, item, ok ? "PASS" : "FAIL",
            ok ? "ok" : "stencil_ref_or_state_ignored", expect_mask, seen_mask);
    };

    // Indexed, so the six indices describe one whole quad. A plain Draw(6, 4i)
    // would read two vertices of the next quad and paint only slivers.
    auto draw_slot = [&](int i) {
        g.context->DrawIndexed(6, 0, static_cast<UINT>(i) * 4);
    };

    // Control: every draw asks for the reference that matches the clear value, so
    // every slot must paint. If this fails, the slots or the readback are wrong
    // and the cases below would mean nothing.
    judge("ref_one_all", 0x1Fu, [&] {
        g.context->OMSetDepthStencilState(ds_equal.Get(), 1);
        for (int i = 0; i < kStencilSlots; ++i) draw_slot(i);
    });

    // The pair that must be opposites. Slots are fixed per draw, so the reference
    // alone decides which ones survive.
    judge("ref_alternate_even", 0x15u, [&] {  // slots 0,2,4
        for (int i = 0; i < kStencilSlots; ++i) {
            g.context->OMSetDepthStencilState(ds_equal.Get(),
                                              (i % 2 == 0) ? 1u : 2u);
            draw_slot(i);
        }
    });

    judge("ref_alternate_odd", 0x0Au, [&] {  // slots 1,3
        for (int i = 0; i < kStencilSlots; ++i) {
            g.context->OMSetDepthStencilState(ds_equal.Get(),
                                              (i % 2 == 0) ? 2u : 1u);
            draw_slot(i);
        }
    });

    judge("ref_alternate_flush_between", 0x15u, [&] {
        for (int i = 0; i < kStencilSlots; ++i) {
            g.context->OMSetDepthStencilState(ds_equal.Get(),
                                              (i % 2 == 0) ? 1u : 2u);
            draw_slot(i);
            g.context->Flush();
        }
    });

    // State objects alternating instead of the reference: EQUAL passes, NEVER
    // cannot. Same expected pattern as ref_alternate_even.
    judge("state_alternate_even", 0x15u, [&] {
        for (int i = 0; i < kStencilSlots; ++i) {
            ID3D11DepthStencilState* st =
                (i % 2 == 0) ? ds_equal.Get() : ds_never_state.Get();
            g.context->OMSetDepthStencilState(st, 1);
            draw_slot(i);
        }
    });

    // Stencil write then test: REPLACE the cleared 1 with 3 in slot 0, then the
    // following draw in slot 1 asks for 1 and must still pass, which shows the
    // write stayed inside its own rectangle.
    judge("write_then_test_neighbour", 0x03u, [&] {
        D3D11_DEPTH_STENCIL_DESC ds_replace = ds_on;
        ds_replace.StencilWriteMask = 0xFF;
        ds_replace.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
        ds_replace.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
        ds_replace.BackFace = ds_replace.FrontFace;
        ComPtr<ID3D11DepthStencilState> ds_rep;
        if (FAILED(g.device->CreateDepthStencilState(&ds_replace,
                                                     ds_rep.GetAddressOf()))) {
            out("MODE=%s ITEM=write_then_test_neighbour stage=ds_replace_failed\n",
                path);
            return;
        }
        g.context->OMSetDepthStencilState(ds_rep.Get(), 3);
        draw_slot(0);   // writes stencil 3 into slot 0
        g.context->OMSetDepthStencilState(ds_equal.Get(), 1);
        draw_slot(1);   // slot 1 still holds 1 -> paints
    });

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}


int run_dyn_rename(bool warp, bool debug_layer) {
    const char* path = "dyn-rename";    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "dyn_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "dyn_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    // Big enough for both halves: the offset and index cases fill it with
    // kQuad4TwoRanges and then draw from byte offset 0 and 4*stride.
    ComPtr<ID3D11Buffer> vb_a;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(kQuad4TwoRanges),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_a)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8;

    int items = 0;
    int failed = 0;
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    // Bind, draw the left quad, then refill and draw the right quad through the
    // same buffer. A second Map that reuses the allocation the first draw still
    // reads leaves the left half empty. `flush_between` submits the first draw
    // first, which is the documented way to keep a discarded allocation alive.
    auto two_draws = [&](const char* item, bool flush_between, bool same_buffer) {
        ComPtr<ID3D11Buffer> vb_b;
        if (!same_buffer &&
            !create_buffer(path, g.device.Get(), nullptr, sizeof(kQuad4Left),
                           D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_b)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=buffer_create_failed\n", path, item);
            return;
        }
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vb = vb_a.Get();
        UINT offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        if (!fill_dynamic(path, g.context.Get(), vb_a.Get(), kQuad4Left,
                          sizeof(kQuad4Left))) {
            ++failed;
            ++g_failures;
            return;
        }
        g.context->Draw(6, 0);
        if (flush_between) g.context->Flush();
        ID3D11Buffer* vb2 = same_buffer ? vb_a.Get() : vb_b.Get();
        g.context->IASetVertexBuffers(0, 1, &vb2, &stride, &offset);
        if (!fill_dynamic(path, g.context.Get(), vb2, kQuad4TwoRanges + 8,
                          sizeof(kQuad4Left))) {
            ++failed;
            ++g_failures;
            return;
        }
        g.context->Draw(6, 0);
        g.context->Flush();
        const unsigned long long before = g_failures;
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        report_vb_item(path, item, back, true, true);
        if (g_failures != before) ++failed;
    };

    two_draws("two_maps_one_buffer_no_flush", false, true);
    two_draws("two_maps_one_buffer_flush_between", true, true);
    two_draws("two_maps_two_buffers", false, false);

    // A Map(WRITE_DISCARD) that writes nothing still discards: if the driver
    // shares the allocation with the pending draw, the left half goes empty
    // even though the second draw never touches that buffer again.
    {
        const char* item = "discard_map_without_write";
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        ID3D11Buffer* vb = vb_a.Get();
        UINT offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        bool ok = fill_dynamic(path, g.context.Get(), vb_a.Get(), kQuad4Left,
                              sizeof(kQuad4Left));
        if (ok) g.context->Draw(6, 0);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hr_map = g.context->Map(vb_a.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                              &mapped);
        out("MODE=%s ITEM=%s stage=second_map_no_write hr=0x%08lx\n", path, item,
            static_cast<unsigned long>(hr_map));
        if (SUCCEEDED(hr_map)) g.context->Unmap(vb_a.Get(), 0);
        g.context->Flush();
        const unsigned long long before = g_failures;
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!ok || !back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=setup_failed\n", path, item);
        } else {
            report_vb_item(path, item, back, true, false);
            if (g_failures != before) ++failed;
        }
    }

    // Both halves written by one Map, then two draws that differ only in the
    // vertex buffer offset D2D uses to step between primitives.
    {
        const char* item = "one_map_two_offsets";
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        bool ok = fill_dynamic(path, g.context.Get(), vb_a.Get(), kQuad4TwoRanges,
                              sizeof(kQuad4TwoRanges));
        if (ok) {
            ID3D11Buffer* vb = vb_a.Get();
            UINT offset = 0;
            g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            g.context->Draw(6, 0);
            offset = 4 * stride;
            g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            g.context->Draw(6, 0);
        }
        g.context->Flush();
        const unsigned long long before = g_failures;
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!ok || !back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=setup_failed\n", path, item);
        } else {
            report_vb_item(path, item, back, true, true);
            if (g_failures != before) ++failed;
        }
    }

    // The index buffer side of the same question: one vertex buffer holding both
    // quads, one dynamic index buffer refilled between the two draws.
    {
        const char* item = "two_maps_dynamic_index_buffer";
        ComPtr<ID3D11Buffer> ib;
        bool ok = create_buffer(path, g.device.Get(), nullptr, sizeof(kIdx12),
                                D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DYNAMIC, ib) &&
                  fill_dynamic(path, g.context.Get(), vb_a.Get(), kQuad4TwoRanges,
                               sizeof(kQuad4TwoRanges));
        if (ok) {
            g.context->ClearRenderTargetView(rtv.Get(), white);
            g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            ID3D11Buffer* vb = vb_a.Get();
            UINT offset = 0;
            g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
            ok = fill_dynamic(path, g.context.Get(), ib.Get(), kIdx6, sizeof(kIdx6));
            if (ok) {
                g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
                g.context->DrawIndexed(6, 0, 0);
                ok = fill_dynamic(path, g.context.Get(), ib.Get(), kIdx6Right,
                                  sizeof(kIdx6Right));
                if (ok) g.context->DrawIndexed(6, 0, 0);
            }
        }
        g.context->Flush();
        const unsigned long long before = g_failures;
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!ok || !back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=setup_failed\n", path, item);
        } else {
            report_vb_item(path, item, back, true, true);
            if (g_failures != before) ++failed;
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

int run_vb_paths(bool warp, bool debug_layer) {
    const char* path = "vb-paths";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, vs_inst_blob, ps_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "vb_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "vb_vs_inst", kQuadVsInstSource, "vs_5_0", "vs_5_0",
                        vs_inst_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "vb_ps", kQuadPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs, vs_inst;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    out("MODE=%s stage=create_vs name=plain hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreateVertexShader(vs_inst_blob->GetBufferPointer(),
                                          vs_inst_blob->GetBufferSize(), nullptr,
                                          vs_inst.GetAddressOf());
        out("MODE=%s stage=create_vs name=instanced hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(),
                                         nullptr, ps.GetAddressOf());
        out("MODE=%s stage=create_ps name=opaque_black hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed\n", path);
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elem{};
    elem.SemanticName = "POSITION";
    elem.SemanticIndex = 0;
    elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    elem.InputSlot = 0;
    elem.AlignedByteOffset = 0;
    elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    elem.InstanceDataStepRate = 0;
    ComPtr<ID3D11InputLayout> layout, layout_inst;
    hr = g.device->CreateInputLayout(&elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    out("MODE=%s stage=create_input_layout name=plain hr=0x%08lx\n", path,
        static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) {
        hr = g.device->CreateInputLayout(&elem, 1, vs_inst_blob->GetBufferPointer(),
                                         vs_inst_blob->GetBufferSize(),
                                         layout_inst.GetAddressOf());
        out("MODE=%s stage=create_input_layout name=instanced hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    int items = 0;
    int failed = 0;
    auto read_item = [&](const char* item, bool want_left, bool want_right, auto&& draw) {
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        g.context->ClearRenderTargetView(rtv.Get(), white);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        draw();
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const unsigned long long before = g_failures;
        report_vb_item(path, item, back, want_left, want_right);
        if (g_failures != before) ++failed;
    };

    // Case 1: static vertex buffer, Draw(6, 0), no index buffer.
    ComPtr<ID3D11Buffer> vb6;
    if (!create_buffer(path, g.device.Get(), kQuad6Left, sizeof(kQuad6Left),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb6)) {
        ++g_failures;
    } else {
        g.context->IASetInputLayout(layout.Get());
        g.context->VSSetShader(vs.Get(), nullptr, 0);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* vb = vb6.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        read_item("static_vb_nonindexed", true, false,
                  [&]() { g.context->Draw(6, 0); });
    }

    // Case 2: static vertex buffer + R16 index buffer.
    ComPtr<ID3D11Buffer> vb4, ib16;
    if (!create_buffer(path, g.device.Get(), kQuad4Left, sizeof(kQuad4Left),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb4) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib16)) {
        ++g_failures;
    } else {
        ID3D11Buffer* vb = vb4.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetIndexBuffer(ib16.Get(), DXGI_FORMAT_R16_UINT, 0);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        read_item("static_vb_indexed_r16", true, false,
                  [&]() { g.context->DrawIndexed(6, 0, 0); });
    }

    // Case 3: the same draw with R32 indices.
    ComPtr<ID3D11Buffer> ib32;
    if (!create_buffer(path, g.device.Get(), kIdx6_32, sizeof(kIdx6_32),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib32)) {
        ++g_failures;
    } else {
        ID3D11Buffer* vb = vb4.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetIndexBuffer(ib32.Get(), DXGI_FORMAT_R32_UINT, 0);
        read_item("static_vb_indexed_r32", true, false,
                  [&]() { g.context->DrawIndexed(6, 0, 0); });
    }

    // Case 4: dynamic vertex buffer filled through Map(WRITE_DISCARD).
    ComPtr<ID3D11Buffer> vb_dyn6;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(kQuad6Left),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn6) ||
        !fill_dynamic(path, g.context.Get(), vb_dyn6.Get(), kQuad6Left,
                      sizeof(kQuad6Left))) {
        ++g_failures;
    } else {
        ID3D11Buffer* vb = vb_dyn6.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        read_item("dynamic_vb_nonindexed", true, false,
                  [&]() { g.context->Draw(6, 0); });
    }

    // Case 5: dynamic vertex and index buffers, indexed draw.
    ComPtr<ID3D11Buffer> vb_dyn4, ib_dyn16;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(kQuad4Left),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn4) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DYNAMIC, ib_dyn16) ||
        !fill_dynamic(path, g.context.Get(), vb_dyn4.Get(), kQuad4Left,
                      sizeof(kQuad4Left)) ||
        !fill_dynamic(path, g.context.Get(), ib_dyn16.Get(), kIdx6, sizeof(kIdx6))) {
        ++g_failures;
    } else {
        ID3D11Buffer* vb = vb_dyn4.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetIndexBuffer(ib_dyn16.Get(), DXGI_FORMAT_R16_UINT, 0);
        read_item("dynamic_vb_indexed_r16", true, false,
                  [&]() { g.context->DrawIndexed(6, 0, 0); });
    }

    // Case 6: one buffer pair, two indexed ranges in one frame.
    ComPtr<ID3D11Buffer> vb_dyn8, ib_dyn12;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(kQuad4TwoRanges),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn8) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(kIdx12),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DYNAMIC, ib_dyn12) ||
        !fill_dynamic(path, g.context.Get(), vb_dyn8.Get(), kQuad4TwoRanges,
                      sizeof(kQuad4TwoRanges)) ||
        !fill_dynamic(path, g.context.Get(), ib_dyn12.Get(), kIdx12, sizeof(kIdx12))) {
        ++g_failures;
    } else {
        ID3D11Buffer* vb = vb_dyn8.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetIndexBuffer(ib_dyn12.Get(), DXGI_FORMAT_R16_UINT, 0);
        read_item("two_ranges_dynamic", true, true, [&]() {
            g.context->DrawIndexed(6, 0, 0);
            g.context->DrawIndexed(6, 6, 0);
        });
    }

    // Case 7: instanced indexed draw, one instance per half.
    if (vb4 && ib16) {
        g.context->IASetInputLayout(layout_inst.Get());
        g.context->VSSetShader(vs_inst.Get(), nullptr, 0);
        ID3D11Buffer* vb = vb4.Get();
        UINT stride = 8, offset = 0;
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        g.context->IASetIndexBuffer(ib16.Get(), DXGI_FORMAT_R16_UINT, 0);
        read_item("instanced_indexed", true, true,
                  [&]() { g.context->DrawIndexedInstanced(6, 2, 0, 0, 0); });
    } else {
        ++failed;
        ++g_failures;
        out("MODE=%s ITEM=instanced_indexed RESULT=FAIL reason=buffer_create_failed\n",
            path);
    }

    out("MODE=%s SUMMARY items=%d failed=%d size=%dx%d\n", path, items, failed, kVbSize,
        kVbSize);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v6: R32_UINT mask write vs readback
// ---------------------------------------------------------------------------
// mask-uint showed a PS write of 0x00010001 to an R32_UINT render target
// reading back as zero, while a UAV store of the same value passed. That
// texture carried RENDER_TARGET|SHADER_RESOURCE|UNORDERED_ACCESS at once, so
// three explanations remain: the PS write is lost, the direct map of an
// integer target is lost, or an image bound for storage cannot be a color
// attachment on this driver. This mode separates them: a PS write read back
// through an SRV shader, a ClearRenderTargetView read back both ways, and the
// same pair again on a texture that also carries the UAV bind.

int run_mask_write_srv(bool warp, bool debug_layer) {
    const char* path = "mask-write-srv";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_write_blob, ps_sample_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "mws_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "mws_ps_write", kMaskPsWrite, "ps_5_0", "ps_4_0",
                        ps_write_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "mws_ps_sample", kMaskPsSample, "ps_5_0", "ps_4_0",
                        ps_sample_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps_write, ps_sample;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_write_blob->GetBufferPointer(),
                                         ps_write_blob->GetBufferSize(), nullptr,
                                         ps_write.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_sample_blob->GetBufferPointer(),
                                         ps_sample_blob->GetBufferSize(), nullptr,
                                         ps_sample.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed\n", path);
        return 2;
    }
    if (!small_pipeline(path, g, kMaskSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> out_tex, out_staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kMaskSize,
                       D3D11_BIND_RENDER_TARGET, out_tex, out_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=bgra_target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> out_rtv;
    hr = g.device->CreateRenderTargetView(out_tex.Get(), nullptr, out_rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=bgra_rtv_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> mask_a, stage_a, mask_b, stage_b;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kMaskSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, mask_a,
                       stage_a) ||
        !small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kMaskSize,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE |
                           D3D11_BIND_UNORDERED_ACCESS,
                       mask_b, stage_b)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_texture_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv_a, rtv_b;
    ComPtr<ID3D11ShaderResourceView> srv_a, srv_b;
    ComPtr<ID3D11UnorderedAccessView> uav_b;
    const HRESULT hr_ra = g.device->CreateRenderTargetView(mask_a.Get(), nullptr,
                                                           rtv_a.GetAddressOf());
    const HRESULT hr_sa = g.device->CreateShaderResourceView(mask_a.Get(), nullptr,
                                                             srv_a.GetAddressOf());
    const HRESULT hr_rb = g.device->CreateRenderTargetView(mask_b.Get(), nullptr,
                                                           rtv_b.GetAddressOf());
    const HRESULT hr_sb = g.device->CreateShaderResourceView(mask_b.Get(), nullptr,
                                                             srv_b.GetAddressOf());
    const HRESULT hr_ub = g.device->CreateUnorderedAccessView(mask_b.Get(), nullptr,
                                                              uav_b.GetAddressOf());
    out("MODE=%s stage=create_views no_uav rtv=0x%08lx srv=0x%08lx"
        " with_uav rtv=0x%08lx srv=0x%08lx uav=0x%08lx\n", path,
        static_cast<unsigned long>(hr_ra), static_cast<unsigned long>(hr_sa),
        static_cast<unsigned long>(hr_rb), static_cast<unsigned long>(hr_sb),
        static_cast<unsigned long>(hr_ub));
    if (FAILED(hr_ra) || FAILED(hr_sa) || FAILED(hr_rb) || FAILED(hr_sb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=mask_view_create_failed\n", path);
        return 2;
    }

    int items = 0;
    int failed = 0;

    // ClearRenderTargetView converts the float to the view format, so an
    // integer view needs the numeric value here, not its bit pattern: passing
    // 0x00010001 as a float gives a denormal that converts back to 0.
    auto clear_bits = [&](ID3D11RenderTargetView* rtv, unsigned bits) {
        const float color[4] = {static_cast<float>(bits), 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv, color);
    };

    auto srv_readback = [&](ID3D11ShaderResourceView* srv, const char* item) {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        g.context->ClearRenderTargetView(out_rtv.Get(), black);
        g.context->OMSetRenderTargets(1, out_rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps_sample.Get(), nullptr, 0);
        g.context->PSSetShaderResources(0, 1, &srv);
        g.context->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        g.context->PSSetShaderResources(0, 1, &none);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), out_tex.Get(),
                                          out_staging.Get(), kMaskSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        unsigned lo = 255, hi = 0;
        int bad = 0;
        for (int y = 0; y < kMaskSize; ++y) {
            const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
            for (int x = 0; x < kMaskSize; ++x) {
                const unsigned v = row[x * 4];
                if (v < lo) lo = v;
                if (v > hi) hi = v;
                if (v < 30 || v > 34) ++bad;
            }
        }
        const bool ok = (bad == 0);
        out("MODE=%s ITEM=%s RESULT=%s expected_gray=32 tolerance=2 mismatches=%d"
            " actual_min=%u actual_max=%u reason=%s\n", path, item, ok ? "PASS" : "FAIL",
            bad, lo, hi, ok ? "ok" : "value_mismatch");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    auto direct_readback = [&](ID3D11Texture2D* tex, ID3D11Texture2D* staging,
                               const char* item) {
        const SmallRead back = small_read(path, g.context.Get(), tex, staging, kMaskSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const unsigned want = 65537u;
        const unsigned long long before = g_failures;
        print_uint_item(path, item, " path=direct_map_after_clear", back, kMaskSize, want);
        if (g_failures != before) ++failed;
    };

    auto write_mask = [&](ID3D11RenderTargetView* rtv) {
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv, zero);
        g.context->OMSetRenderTargets(1, &rtv, nullptr);
        g.context->PSSetShader(ps_write.Get(), nullptr, 0);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        g.context->Flush();
    };

    write_mask(rtv_a.Get());
    srv_readback(srv_a.Get(), "no_uav_ps_write_srv");

    clear_bits(rtv_a.Get(), 65537u);
    srv_readback(srv_a.Get(), "no_uav_clear_srv");
    direct_readback(mask_a.Get(), stage_a.Get(), "no_uav_clear_direct");

    write_mask(rtv_b.Get());
    srv_readback(srv_b.Get(), "with_uav_ps_write_srv");

    // A fresh texture that is never cleared: if the PS write survives here but
    // not after a ClearRenderTargetView, the clear is being submitted after the
    // draw (deferred-clear ordering) rather than the integer write being lost.
    ComPtr<ID3D11Texture2D> mask_c, stage_c;
    if (small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kMaskSize,
                      D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, mask_c,
                      stage_c)) {
        ComPtr<ID3D11RenderTargetView> rtv_c;
        ComPtr<ID3D11ShaderResourceView> srv_c;
        const HRESULT hr_rc = g.device->CreateRenderTargetView(mask_c.Get(), nullptr,
                                                               rtv_c.GetAddressOf());
        const HRESULT hr_sc = g.device->CreateShaderResourceView(mask_c.Get(), nullptr,
                                                                 srv_c.GetAddressOf());
        out("MODE=%s stage=create_views no_clear rtv=0x%08lx srv=0x%08lx\n", path,
            static_cast<unsigned long>(hr_rc), static_cast<unsigned long>(hr_sc));
        if (SUCCEEDED(hr_rc) && SUCCEEDED(hr_sc)) {
            g.context->OMSetRenderTargets(1, rtv_c.GetAddressOf(), nullptr);
            g.context->PSSetShader(ps_write.Get(), nullptr, 0);
            g.context->Draw(3, 0);
            ID3D11RenderTargetView* no_rtv = nullptr;
            g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
            g.context->Flush();
            srv_readback(srv_c.Get(), "no_clear_ps_write_srv");
        } else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=no_clear_ps_write_srv RESULT=FAIL"
                " reason=view_create_failed\n", path);
        }
    } else {
        ++failed;
        ++g_failures;
        out("MODE=%s ITEM=no_clear_ps_write_srv RESULT=FAIL"
            " reason=texture_create_failed\n", path);
    }

    clear_bits(rtv_b.Get(), 65537u);
    srv_readback(srv_b.Get(), "with_uav_clear_srv");
    direct_readback(mask_b.Get(), stage_b.Get(), "with_uav_clear_direct");

    out("MODE=%s SUMMARY items=%d failed=%d size=%dx%d expected_uint=0x00010001"
        " expected_gray=32\n", path, items, failed, kMaskSize, kMaskSize);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v6: integer render-target matrix
// ---------------------------------------------------------------------------
// The R32_UINT mask write reads back as zero on the device while the same
// shader passes on WARP. This mode asks whether that is specific to R32_UINT,
// to integer targets in general, or to rasterisation into integer formats,
// with float targets as the control. Every case writes one known value with a
// pixel shader and compares the raw map bytes, so a conversion cannot hide a
// missing write.

const char* kUintPsR32 = "uint4 main() : SV_Target { return uint4(65537u, 0u, 0u, 0u); }\n";
const char* kUintPsR16 = "uint4 main() : SV_Target { return uint4(4660u, 0u, 0u, 0u); }\n";
const char* kUintPsR8 = "uint4 main() : SV_Target { return uint4(7u, 0u, 0u, 0u); }\n";
const char* kUintPsRGBA =
    "uint4 main() : SV_Target { return uint4(1u, 2u, 3u, 4u); }\n";
const char* kFloatPsHalf =
    "float4 main() : SV_Target { return float4(0.5f, 0.5f, 0.5f, 1.0f); }\n";
const char* kFloatPsQuarter =
    "float4 main() : SV_Target { return float4(0.25f, 0.25f, 0.25f, 1.0f); }\n";

int run_uint_rt_matrix(bool warp, bool debug_layer) {
    const char* path = "uint-rt-matrix";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "matrix_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr) || !small_pipeline(path, g, 64, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=setup_failed\n", path);
        return 2;
    }

    struct Case {
        const char* item;
        DXGI_FORMAT fmt;
        int bpp;
        const char* ps;
        const uint8_t* want;
        int want_len;
    };
    static const uint8_t want_r32[] = {0x01, 0x00, 0x01, 0x00};
    static const uint8_t want_r16[] = {0x34, 0x12};
    static const uint8_t want_r8[] = {0x07};
    static const uint8_t want_rgba[] = {0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
                                        0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00};
    static const uint8_t want_f32[] = {0x00, 0x00, 0x00, 0x3F};
    static const uint8_t want_bgra[] = {0x40, 0x40, 0x40, 0xFF};
    const Case cases[] = {
        {"r32_uint_65537", DXGI_FORMAT_R32_UINT, 4, kUintPsR32, want_r32, 4},
        {"r16_uint_4660", DXGI_FORMAT_R16_UINT, 2, kUintPsR16, want_r16, 2},
        {"r8_uint_7", DXGI_FORMAT_R8_UINT, 1, kUintPsR8, want_r8, 1},
        {"rgba32_uint_1_2_3_4", DXGI_FORMAT_R32G32B32A32_UINT, 16, kUintPsRGBA, want_rgba,
         16},
        {"r32_float_0p5", DXGI_FORMAT_R32_FLOAT, 4, kFloatPsHalf, want_f32, 4},
        {"bgra8_unorm_0p25", DXGI_FORMAT_B8G8R8A8_UNORM, 4, kFloatPsQuarter, want_bgra, 4},
    };

    int items = 0;
    int failed = 0;
    for (const Case& c : cases) {
        ComPtr<ID3DBlob> ps_blob;
        hr = a8_compile(path, c.item, c.ps, "ps_5_0", "ps_4_0", ps_blob.GetAddressOf(), &used);
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(hr))
            hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                             ps_blob->GetBufferSize(), nullptr,
                                             ps.GetAddressOf());
        ++items;
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_create_failed\n", path, c.item);
            continue;
        }
        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), c.fmt, 64,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, tex,
                           staging)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=texture_create_failed\n", path,
                c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
                c.item, static_cast<unsigned long>(hr));
            continue;
        }
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          64, c.bpp);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }
        int mismatches = 0;
        unsigned first = 0;
        for (int y = 0; y < 64; ++y) {
            const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
            for (int x = 0; x < 64; ++x) {
                const uint8_t* p = row + x * c.bpp;
                if (memcmp(p, c.want, static_cast<size_t>(c.want_len)) != 0) {
                    if (!mismatches) {
                        first = 0;
                        for (int i = 0; i < c.want_len && i < 4; ++i)
                            first |= static_cast<unsigned>(p[i]) << (8 * i);
                    }
                    ++mismatches;
                }
            }
        }
        const bool ok = (mismatches == 0);
        out("MODE=%s ITEM=%s RESULT=%s mismatches=%d first_actual_hex=0x%08x"
            " want_len=%d reason=%s\n", path, c.item, ok ? "PASS" : "FAIL", mismatches,
            first, c.want_len, ok ? "ok" : "value_mismatch");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d size=64x64 cases=r32/r16/r8/rgba32/float/bgra\n",
        path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v6: integer target ordering
// ---------------------------------------------------------------------------
// If a UAV store survives but a pixel-shader write does not, the write can be
// lost in two very different places: the graphics pipeline may be rejected on
// this integer attachment, or a pending clear may run after the draw. Storing
// with a compute shader first puts the image in a defined state; a PS draw
// after that has no pending clear left to lose against. The value that comes
// back then separates "draw dropped" from "clear ordering".

const char* kOrderCsStore =
    "RWTexture2D<uint> dst : register(u0);\n"
    "[numthreads(16, 16, 1)]\n"
    "void main(uint3 id : SV_DispatchThreadID) { dst[id.xy] = 0x11111111u; }\n";

int run_uint_order(bool warp, bool debug_layer) {
    const char* path = "uint-order";
    const int size = 64;
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob, cs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "order_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "order_ps", kMaskPsWrite, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "order_cs", kOrderCsStore, "cs_5_0", "cs_4_0",
                        cs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateComputeShader(cs_blob->GetBufferPointer(),
                                           cs_blob->GetBufferSize(), nullptr,
                                           cs.GetAddressOf());
    if (FAILED(hr) || !small_pipeline(path, g, size, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=setup_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, size,
                       D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE |
                           D3D11_BIND_UNORDERED_ACCESS,
                       tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=texture_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    const HRESULT hr_rtv = g.device->CreateRenderTargetView(tex.Get(), nullptr,
                                                            rtv.GetAddressOf());
    const HRESULT hr_uav = g.device->CreateUnorderedAccessView(tex.Get(), nullptr,
                                                               uav.GetAddressOf());
    out("MODE=%s stage=create_views rtv=0x%08lx uav=0x%08lx\n", path,
        static_cast<unsigned long>(hr_rtv), static_cast<unsigned long>(hr_uav));
    if (FAILED(hr_rtv) || FAILED(hr_uav)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=view_create_failed\n", path);
        return 2;
    }

    auto uav_store = [&]() {
        g.context->CSSetShader(cs.Get(), nullptr, 0);
        ID3D11UnorderedAccessView* u = uav.Get();
        g.context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        const UINT groups = static_cast<UINT>(size / 16);
        g.context->Dispatch(groups, groups, 1);
        ID3D11UnorderedAccessView* none = nullptr;
        g.context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        g.context->CSSetShader(nullptr, nullptr, 0);
        g.context->Flush();
    };
    auto ps_draw = [&]() {
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* none = nullptr;
        g.context->OMSetRenderTargets(1, &none, nullptr);
        g.context->Flush();
    };

    int items = 0;
    int failed = 0;
    auto report = [&](const char* item, const SmallRead& back) {
        unsigned lo = 0xFFFFFFFFu, hi = 0;
        for (int y = 0; y < size; ++y) {
            const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
            for (int x = 0; x < size; ++x) {
                const uint8_t* p = row + x * 4;
                const unsigned v = static_cast<unsigned>(p[0]) |
                                   (static_cast<unsigned>(p[1]) << 8) |
                                   (static_cast<unsigned>(p[2]) << 16) |
                                   (static_cast<unsigned>(p[3]) << 24);
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
        }
        out("MODE=%s ITEM=%s actual_min=0x%08x actual_max=0x%08x\n", path, item, lo, hi);
    };

    // A: compute store first, then a pixel-shader draw into the same target.
    uav_store();
    ps_draw();
    ++items;
    {
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), size, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=uav_then_ps RESULT=FAIL reason=map_read_failed\n", path);
        } else {
            report("uav_then_ps", back);
            out("MODE=%s ITEM=uav_then_ps RESULT=INFO expected_ps=0x00010001"
                " expected_if_dropped=0x11111111\n", path);
        }
    }

    // B: pixel-shader draw first, then a compute store (control: the store must
    // win, proving both paths reach the same image).
    ps_draw();
    uav_store();
    ++items;
    {
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                          staging.Get(), size, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=ps_then_uav RESULT=FAIL reason=map_read_failed\n", path);
        } else {
            report("ps_then_uav", back);
            out("MODE=%s ITEM=ps_then_uav RESULT=INFO expected=0x11111111\n", path);
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// v7: extreme integer render-target values
// ---------------------------------------------------------------------------
// The matrix mode writes values small enough to survive a float round trip.
// These cases use bit patterns that cannot: 0x7FC00001 is a NaN bit pattern as
// float, 0x80000001 and 0xFFFFFFFF are not representable in a 32-bit float,
// and 0xDEADBEEF is outside the exact integer range. A bit-exact readback
// therefore proves the pixel-shader integer result reached the target without
// a float->uint conversion; an all-zero readback proves the integer write was
// dropped instead. The R32_FLOAT control writes the same 0x7FC00001 bit
// pattern through asfloat from a constant buffer and compares the raw map
// bytes, so the readback path itself is shown not to convert.

const char* kExtremePsR32Nan =
    "uint4 main() : SV_Target { return uint4(0x7FC00001u, 0u, 0u, 0u); }\n";
const char* kExtremePsR32Dead =
    "uint4 main() : SV_Target { return uint4(0xDEADBEEFu, 0u, 0u, 0u); }\n";
const char* kExtremePsRgba =
    "uint4 main() : SV_Target {\n"
    "    return uint4(0x80000001u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0xDEADBEEFu);\n"
    "}\n";
const char* kExtremePsFloatNan =
    "cbuffer C : register(b0) { uint g_bits; };\n"
    "float4 main() : SV_Target { return float4(asfloat(g_bits), 0.0f, 0.0f, 0.0f); }\n";

void format_uints(char* buf, size_t cap, const unsigned* v, int count) {
    size_t used = 0;
    buf[0] = 0;
    for (int i = 0; i < count; ++i) {
        if (used + 16 >= cap) break;
        const int n = _snprintf_s(buf + used, cap - used, _TRUNCATE,
                                  i ? ",0x%08x" : "0x%08x", v[i]);
        if (n <= 0) break;
        used += static_cast<size_t>(n);
    }
}

struct ExtremeScan {
    int mismatches = 0;
    bool all_zero = true;
    bool ok = false;
    unsigned lo[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    unsigned hi[4] = {0, 0, 0, 0};
};

ExtremeScan extreme_scan(const SmallRead& back, int size, int channels,
                         const unsigned* want) {
    ExtremeScan s;
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
        for (int x = 0; x < size; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * channels * 4;
            bool zero = true;
            bool match = true;
            for (int c = 0; c < channels; ++c) {
                const unsigned v = static_cast<unsigned>(p[c * 4 + 0]) |
                                   (static_cast<unsigned>(p[c * 4 + 1]) << 8) |
                                   (static_cast<unsigned>(p[c * 4 + 2]) << 16) |
                                   (static_cast<unsigned>(p[c * 4 + 3]) << 24);
                if (v != 0) zero = false;
                if (v < s.lo[c]) s.lo[c] = v;
                if (v > s.hi[c]) s.hi[c] = v;
                if (v != want[c]) match = false;
            }
            if (!zero) s.all_zero = false;
            if (!match) ++s.mismatches;
        }
    }
    s.ok = (s.mismatches == 0);
    return s;
}

int run_uint_rt_extreme(bool warp, bool debug_layer) {
    const char* path = "uint-rt-extreme";
    const int size = 64;
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "extreme_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr) || !small_pipeline(path, g, size, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=setup_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Buffer> bits_cb;
    const unsigned bits[4] = {0x7FC00001u, 0u, 0u, 0u};
    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = static_cast<UINT>(sizeof(bits));
    cb_desc.Usage = D3D11_USAGE_IMMUTABLE;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cb_init{};
    cb_init.pSysMem = bits;
    const HRESULT hr_cb = g.device->CreateBuffer(&cb_desc, &cb_init,
                                                 bits_cb.GetAddressOf());
    out("MODE=%s stage=create_constant_buffer bytes=%zu hr=0x%08lx\n", path,
        sizeof(bits), static_cast<unsigned long>(hr_cb));
    if (FAILED(hr_cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=constant_buffer_failed\n", path);
        return 2;
    }

    struct ExtremeCase {
        const char* item;
        DXGI_FORMAT fmt;
        const char* fmt_text;
        int channels;
        const char* ps;
        bool bind_bits;
        unsigned want[4];
    };
    const ExtremeCase cases[] = {
        {"r32_uint_nan_bits", DXGI_FORMAT_R32_UINT, "R32_UINT", 1, kExtremePsR32Nan,
         false, {0x7FC00001u, 0u, 0u, 0u}},
        {"r32_uint_deadbeef", DXGI_FORMAT_R32_UINT, "R32_UINT", 1, kExtremePsR32Dead,
         false, {0xDEADBEEFu, 0u, 0u, 0u}},
        {"rgba32_uint_extremes", DXGI_FORMAT_R32G32B32A32_UINT, "RGBA32_UINT", 4,
         kExtremePsRgba, false,
         {0x80000001u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0xDEADBEEFu}},
        {"r32_float_nan_bits", DXGI_FORMAT_R32_FLOAT, "R32_FLOAT", 1,
         kExtremePsFloatNan, true, {0x7FC00001u, 0u, 0u, 0u}},
    };

    int items = 0;
    int failed = 0;
    int uint_cases = 0;
    int uint_failed = 0;
    int uint_zero = 0;
    bool control_ok = false;
    for (const ExtremeCase& c : cases) {
        const bool control = (c.fmt == DXGI_FORMAT_R32_FLOAT);
        ComPtr<ID3DBlob> ps_blob;
        hr = a8_compile(path, c.item, c.ps, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used);
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(hr))
            hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                             ps_blob->GetBufferSize(), nullptr,
                                             ps.GetAddressOf());
        ++items;
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            if (!control) {
                ++uint_cases;
                ++uint_failed;
            }
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_create_failed\n", path,
                c.item);
            continue;
        }
        if (!control) ++uint_cases;

        ComPtr<ID3D11Texture2D> tex, staging;
        if (!small_texture(path, g.device.Get(), c.fmt, size,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, tex,
                           staging)) {
            ++failed;
            ++g_failures;
            if (!control) ++uint_failed;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=texture_create_failed\n", path,
                c.item);
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
        if (FAILED(hr)) {
            ++failed;
            ++g_failures;
            if (!control) ++uint_failed;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
                c.item, static_cast<unsigned long>(hr));
            continue;
        }
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        if (c.bind_bits) {
            ID3D11Buffer* cb = bits_cb.Get();
            g.context->PSSetConstantBuffers(0, 1, &cb);
        }
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        if (c.bind_bits) {
            ID3D11Buffer* no_cb = nullptr;
            g.context->PSSetConstantBuffers(0, 1, &no_cb);
        }
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          size, c.channels * 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            if (!control) ++uint_failed;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, c.item);
            continue;
        }
        const ExtremeScan scan = extreme_scan(back, size, c.channels, c.want);
        char want_text[160], lo_text[160], hi_text[160];
        format_uints(want_text, sizeof(want_text), c.want, c.channels);
        format_uints(lo_text, sizeof(lo_text), scan.lo, c.channels);
        format_uints(hi_text, sizeof(hi_text), scan.hi, c.channels);
        const char* reason = scan.ok ? "ok" : (scan.all_zero ? "all_zero" : "value_mismatch");
        out("MODE=%s ITEM=%s RESULT=%s fmt=%s texels=%d mismatches=%d expected=%s"
            " actual_min=%s actual_max=%s all_zero=%s reason=%s\n", path, c.item,
            scan.ok ? "PASS" : "FAIL", c.fmt_text, size * size, scan.mismatches,
            want_text, lo_text, hi_text, scan.all_zero ? "yes" : "no", reason);
        if (!scan.ok) {
            ++failed;
            ++g_failures;
            if (!control) {
                ++uint_failed;
                if (scan.all_zero) ++uint_zero;
            }
        } else if (control) {
            control_ok = true;
        }
    }

    const int uint_exact = uint_cases - uint_failed;
    out("MODE=%s SUMMARY items=%d failed=%d driver=%s uint_cases=%d uint_exact=%d"
        " uint_all_zero=%d control_float_nan_exact=%s\n", path, items, failed,
        warp ? "warp" : "hardware", uint_cases, uint_exact, uint_zero,
        control_ok ? "yes" : "no");
    if (uint_cases > 0 && uint_failed == 0) {
        out("MODE=%s VERDICT=integer_output_bit_exact driver=%s items=%d"
            " float_to_uint_conversion=excluded\n", path, warp ? "warp" : "hardware",
            uint_cases);
    } else if (uint_cases > 0 && uint_zero == uint_cases) {
        out("MODE=%s VERDICT=integer_write_dropped driver=%s all_zero_items=%d"
            " confirmation=%s\n", path, warp ? "warp" : "hardware", uint_zero,
            warp ? "warp_should_not_drop_so_mode_or_driver_is_broken"
                 : "umd_drops_ps_integer_write");
    } else {
        out("MODE=%s VERDICT=integer_value_mismatch driver=%s exact=%d/%d all_zero=%d\n",
            path, warp ? "warp" : "hardware", uint_exact, uint_cases, uint_zero);
    }
    return failed ? 2 : 0;
}

// ---- typed-buffer-srv -------------------------------------------------------
//
// The failing D2D shader fetches uvec4 from image<u32> dim=Buffer, i.e. a typed
// texel buffer SRV, while text-paths/d2d-primitives use no integer render
// target at all. This mode isolates that path: one buffer, one SRV, one draw
// and one readback per case, every case storing to R32_FLOAT so the readback is
// a raw byte compare. The 64 words are 0x00010001, 0xDEADBEEF, 0x7FC00001,
// 0x12345678 and 1..64 (the four specials replace 1..4); pixel column x reads
// element x through SV_Position.x. The uint cases bitcast with asfloat, the
// float case moves Buffer<float> unchanged. 0x00010001 and 1..64 become
// denormals through asfloat and 0xDEADBEEF/0x7FC00001 are NaNs, so the item
// lines count denormal/nan columns separately; a denormal flush must not be
// misread as a typed-buffer failure. The Texture2D<uint> case is the
// known-good control and the Buffer<float> case separates a uint path from a
// buffer-view path. WARP must be bit exact.

const char* kTypedPsBufferUint =
    "Buffer<uint> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint v = src.Load((uint)pos.x);\n"
    "    return float4(asfloat(v), 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsStructuredUint =
    "StructuredBuffer<uint> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint v = src.Load((uint)pos.x);\n"
    "    return float4(asfloat(v), 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsRawUint =
    "ByteAddressBuffer src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint v = src.Load((uint)pos.x * 4u);\n"
    "    return float4(asfloat(v), 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsTexture2dUint =
    "Texture2D<uint> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    uint v = src.Load(int3((int)pos.x, 0, 0));\n"
    "    return float4(asfloat(v), 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsBufferFloat =
    "Buffer<float> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    return float4(src.Load((uint)pos.x), 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsTexture2dFloatLoad =
    "Texture2D<float> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float v = src.Load(int3((int)pos.x, (int)pos.y, 0));\n"
    "    return float4(v, 0.0f, 0.0f, 0.0f);\n"
    "}\n";
const char* kTypedPsTexture2dBgra8Load =
    "Texture2D<float4> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    return src.Load(int3((int)pos.x, (int)pos.y, 0));\n"
    "}\n";

const char* srv_dim_text(D3D11_SRV_DIMENSION dim) {
    switch (dim) {
        case D3D11_SRV_DIMENSION_BUFFER: return "BUFFER";
        case D3D11_SRV_DIMENSION_BUFFEREX: return "BUFFEREX";
        case D3D11_SRV_DIMENSION_TEXTURE2D: return "TEXTURE2D";
        default: return "other";
    }
}

const char* srv_format_text(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32_UINT: return "R32_UINT";
        case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
        case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case DXGI_FORMAT_R8_UNORM: return "R8_UNORM";
        case DXGI_FORMAT_R32_TYPELESS: return "R32_TYPELESS";
        case DXGI_FORMAT_UNKNOWN: return "UNKNOWN";
        default: return "other";
    }
}

struct InitDataCheck {
    bool checked = false;
    bool ok = false;
    int mismatches = 0;
    HRESULT hr_create = E_FAIL;
    HRESULT hr_map = E_FAIL;
    unsigned first[4] = {0, 0, 0, 0};
    unsigned last[4] = {0, 0, 0, 0};
};

void copy_first_last(unsigned* first, unsigned* last, const unsigned* v, int count) {
    const int tail = count > 4 ? count - 4 : 0;
    for (int i = 0; i < 4 && i < count; ++i) {
        first[i] = v[i];
        last[i] = v[tail + i];
    }
}

// Copy the resource back through a STAGING buffer and compare the words the
// probe uploaded. The staging buffer keeps the structured/raw flags first and
// falls back to a plain staging buffer if the runtime refuses them.
InitDataCheck check_buffer_initial(ID3D11Device* device, ID3D11DeviceContext* context,
                                   ID3D11Buffer* buffer, UINT misc, UINT stride,
                                   const unsigned* want, int count) {
    InitDataCheck c;
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(count) * 4;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = misc;
    desc.StructureByteStride = stride;
    ComPtr<ID3D11Buffer> staging;
    c.hr_create = device->CreateBuffer(&desc, nullptr, staging.GetAddressOf());
    if (FAILED(c.hr_create) && (misc != 0 || stride != 0)) {
        desc.MiscFlags = 0;
        desc.StructureByteStride = 0;
        c.hr_create = device->CreateBuffer(&desc, nullptr, staging.GetAddressOf());
    }
    if (FAILED(c.hr_create)) return c;
    context->CopyResource(staging.Get(), buffer);
    context->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    c.hr_map = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(c.hr_map)) return c;
    const unsigned* got = static_cast<const unsigned*>(mapped.pData);
    for (int i = 0; i < count; ++i) {
        if (got[i] != want[i]) ++c.mismatches;
    }
    copy_first_last(c.first, c.last, got, count);
    context->Unmap(staging.Get(), 0);
    c.checked = true;
    c.ok = (c.mismatches == 0);
    return c;
}

InitDataCheck check_texture_initial(ID3D11Device* device, ID3D11DeviceContext* context,
                                    ID3D11Texture2D* tex,
                                    const D3D11_TEXTURE2D_DESC& tex_desc,
                                    const unsigned* want, int count) {
    InitDataCheck c;
    D3D11_TEXTURE2D_DESC desc = tex_desc;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> staging;
    c.hr_create = device->CreateTexture2D(&desc, nullptr, staging.GetAddressOf());
    if (FAILED(c.hr_create)) return c;
    context->CopyResource(staging.Get(), tex);
    context->Flush();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    c.hr_map = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(c.hr_map)) return c;
    const unsigned* got = static_cast<const unsigned*>(mapped.pData);
    for (int i = 0; i < count; ++i) {
        if (got[i] != want[i]) ++c.mismatches;
    }
    copy_first_last(c.first, c.last, got, count);
    context->Unmap(staging.Get(), 0);
    c.checked = true;
    c.ok = (c.mismatches == 0);
    return c;
}

bool typed_bits_denormal(unsigned v) {
    return (v & 0x7F800000u) == 0 && (v & 0x007FFFFFu) != 0;
}

bool typed_bits_nan(unsigned v) {
    return (v & 0x7F800000u) == 0x7F800000u && (v & 0x007FFFFFu) != 0;
}

struct ColumnScan {
    int mismatches = 0;
    int bad_columns = 0;
    bool all_zero = true;
    bool ok = false;
    unsigned lo = 0xFFFFFFFFu;
    unsigned hi = 0;
    unsigned row0[64] = {0};
    bool bad[64] = {false};
    int denormal_expected = 0;
    int denormal_bad = 0;
    int nan_expected = 0;
    int nan_bad = 0;
};

ColumnScan column_scan(const SmallRead& back, int size, const unsigned* want) {
    ColumnScan s;
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
        for (int x = 0; x < size; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            const unsigned v = static_cast<unsigned>(p[0]) |
                               (static_cast<unsigned>(p[1]) << 8) |
                               (static_cast<unsigned>(p[2]) << 16) |
                               (static_cast<unsigned>(p[3]) << 24);
            if (y == 0) s.row0[x] = v;
            if (v != 0) s.all_zero = false;
            if (v < s.lo) s.lo = v;
            if (v > s.hi) s.hi = v;
            if (v != want[x]) {
                ++s.mismatches;
                if (!s.bad[x]) {
                    s.bad[x] = true;
                    ++s.bad_columns;
                }
            }
        }
    }
    for (int x = 0; x < size; ++x) {
        if (typed_bits_denormal(want[x])) {
            ++s.denormal_expected;
            if (s.bad[x]) ++s.denormal_bad;
        }
        if (typed_bits_nan(want[x])) {
            ++s.nan_expected;
            if (s.bad[x]) ++s.nan_bad;
        }
    }
    s.ok = (s.mismatches == 0);
    return s;
}

// Per-texel comparison for the 2D texture Load cases: every pixel is one
// 32-bit word (raw float bits, or packed BGRA8 bytes), so the 32x32 result can
// be checked without any float interpretation. The top-left 4x4 tile is kept
// for a compact expected/actual print.
struct TexelScan {
    int mismatches = 0;
    int first_bad = -1;
    unsigned want_bad = 0;
    unsigned got_bad = 0;
    bool all_zero = true;
    bool ok = false;
    unsigned lo = 0xFFFFFFFFu;
    unsigned hi = 0;
    unsigned tile[16] = {0};
};

TexelScan texel_scan(const SmallRead& back, int width, int height, int bpp,
                     const unsigned* want) {
    TexelScan s;
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
        for (int x = 0; x < width; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * bpp;
            const unsigned v = static_cast<unsigned>(p[0]) |
                               (static_cast<unsigned>(p[1]) << 8) |
                               (static_cast<unsigned>(p[2]) << 16) |
                               (static_cast<unsigned>(p[3]) << 24);
            if (x < 4 && y < 4) s.tile[y * 4 + x] = v;
            if (v != 0) s.all_zero = false;
            if (v < s.lo) s.lo = v;
            if (v > s.hi) s.hi = v;
            const int index = y * width + x;
            if (v != want[index]) {
                ++s.mismatches;
                if (s.first_bad < 0) {
                    s.first_bad = index;
                    s.want_bad = want[index];
                    s.got_bad = v;
                }
            }
        }
    }
    s.ok = (s.mismatches == 0);
    return s;
}

int run_typed_buffer_srv(bool warp, bool debug_layer) {
    const char* path = "typed-buffer-srv";
    const int size = 64;
    const int count = 64;
    unsigned data[64];
    for (int i = 0; i < count; ++i) data[i] = static_cast<unsigned>(i + 1);
    data[0] = 0x00010001u;
    data[1] = 0xDEADBEEFu;
    data[2] = 0x7FC00001u;
    data[3] = 0x12345678u;

    out("MODE=%s stage=data words=%d bytes=%zu values=0x00010001,0xdeadbeef,"
        "0x7fc00001,0x12345678,1..64\n", path, count, sizeof(data));

    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "typed_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr) || !small_pipeline(path, g, size, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=setup_failed\n", path);
        return 2;
    }

    enum SourceKind { kTypedUint, kStructuredUint, kRawUint, kTexture2dUint, kTypedFloat };
    struct TypedCase {
        const char* item;
        const char* ps;
        SourceKind kind;
        DXGI_FORMAT srv_format;
        D3D11_SRV_DIMENSION srv_dim;
        UINT misc;
        UINT stride;
    };
    const TypedCase cases[] = {
        {"typed_buffer_r32_uint", kTypedPsBufferUint, kTypedUint, DXGI_FORMAT_R32_UINT,
         D3D11_SRV_DIMENSION_BUFFER, 0, 0},
        {"structured_buffer_uint", kTypedPsStructuredUint, kStructuredUint,
         DXGI_FORMAT_UNKNOWN, D3D11_SRV_DIMENSION_BUFFER,
         D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4},
        {"raw_byteaddress_uint", kTypedPsRawUint, kRawUint, DXGI_FORMAT_R32_TYPELESS,
         D3D11_SRV_DIMENSION_BUFFEREX, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0},
        {"texture2d_uint_control", kTypedPsTexture2dUint, kTexture2dUint,
         DXGI_FORMAT_R32_UINT, D3D11_SRV_DIMENSION_TEXTURE2D, 0, 0},
        {"typed_buffer_r32_float", kTypedPsBufferFloat, kTypedFloat,
         DXGI_FORMAT_R32_FLOAT, D3D11_SRV_DIMENSION_BUFFER, 0, 0},
    };

    int items = 0;
    int failed = 0;
    int uint_buffer_cases = 0;
    int uint_buffer_exact = 0;
    bool typed_uint_ok = false;
    bool structured_ok = false;
    bool raw_ok = false;
    bool texture_ok = false;
    bool float_ok = false;
    bool texture2d_float_ok = false;
    bool texture2d_bgra8_ok = false;
    int denormal_expected_total = 0;
    int denormal_bad_total = 0;
    int nan_expected_total = 0;
    int nan_bad_total = 0;

    auto fail_item = [&](const char* item, const char* reason) {
        ++failed;
        ++g_failures;
        out("MODE=%s ITEM=%s RESULT=FAIL reason=%s\n", path, item, reason);
    };

    for (const TypedCase& c : cases) {
        ++items;
        const bool uint_buffer = (c.kind == kTypedUint ||
                                  c.kind == kStructuredUint ||
                                  c.kind == kRawUint);
        if (uint_buffer) ++uint_buffer_cases;

        ComPtr<ID3DBlob> ps_blob;
        const char* ps_hi = "ps_5_0";
        const char* ps_lo = (c.kind == kStructuredUint || c.kind == kRawUint)
                                ? "ps_5_0"
                                : "ps_4_0";
        hr = a8_compile(path, c.item, c.ps, ps_hi, ps_lo,
                        ps_blob.GetAddressOf(), &used);
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(hr))
            hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                             ps_blob->GetBufferSize(), nullptr,
                                             ps.GetAddressOf());
        if (FAILED(hr)) {
            fail_item(c.item, "shader_create_failed");
            continue;
        }

        ComPtr<ID3D11Buffer> buffer;
        ComPtr<ID3D11Texture2D> source_tex;
        D3D11_TEXTURE2D_DESC source_desc{};
        if (c.kind == kTexture2dUint) {
            source_desc.Width = static_cast<UINT>(count);
            source_desc.Height = 1;
            source_desc.MipLevels = 1;
            source_desc.ArraySize = 1;
            source_desc.Format = DXGI_FORMAT_R32_UINT;
            source_desc.SampleDesc.Count = 1;
            source_desc.Usage = D3D11_USAGE_DEFAULT;
            source_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = data;
            init.SysMemPitch = static_cast<UINT>(count) * 4;
            hr = g.device->CreateTexture2D(&source_desc, &init,
                                           source_tex.GetAddressOf());
            out("MODE=%s ITEM=%s stage=create_source_texture fmt=R32_UINT size=%dx1"
                " data=64_words hr=0x%08lx\n", path, c.item, count,
                static_cast<unsigned long>(hr));
            if (FAILED(hr)) {
                fail_item(c.item, "source_texture_create_failed");
                continue;
            }
        } else {
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = static_cast<UINT>(count) * 4;
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = c.misc;
            desc.StructureByteStride = c.stride;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = data;
            hr = g.device->CreateBuffer(&desc, &init, buffer.GetAddressOf());
            out("MODE=%s ITEM=%s stage=create_buffer bytes=%d usage=IMMUTABLE"
                " bind=SHADER_RESOURCE misc=0x%x stride=%u hr=0x%08lx\n", path,
                c.item, count * 4, c.misc, c.stride,
                static_cast<unsigned long>(hr));
            if (FAILED(hr)) {
                fail_item(c.item, "buffer_create_failed");
                continue;
            }
        }

        const InitDataCheck initial =
            (c.kind == kTexture2dUint)
                ? check_texture_initial(g.device.Get(), g.context.Get(),
                                        source_tex.Get(), source_desc, data, count)
                : check_buffer_initial(g.device.Get(), g.context.Get(),
                                       buffer.Get(), c.misc, c.stride, data, count);
        char first_text[160], last_text[160];
        format_uints(first_text, sizeof(first_text), initial.first, 4);
        format_uints(last_text, sizeof(last_text), initial.last, 4);
        out("MODE=%s ITEM=%s stage=%s_initial bytes=%zu mismatches=%d first=%s last=%s"
            " create_hr=0x%08lx map_hr=0x%08lx result=%s\n", path, c.item,
            c.kind == kTexture2dUint ? "texture" : "buffer", sizeof(data),
            initial.mismatches, first_text, last_text,
            static_cast<unsigned long>(initial.hr_create),
            static_cast<unsigned long>(initial.hr_map),
            !initial.checked ? "SKIP" : (initial.ok ? "PASS" : "FAIL"));
        if (initial.checked && !initial.ok) {
            fail_item(c.item, "initial_data_mismatch");
            continue;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = c.srv_format;
        srv_desc.ViewDimension = c.srv_dim;
        switch (c.srv_dim) {
            case D3D11_SRV_DIMENSION_BUFFER:
                srv_desc.Buffer.FirstElement = 0;
                srv_desc.Buffer.NumElements = static_cast<UINT>(count);
                break;
            case D3D11_SRV_DIMENSION_BUFFEREX:
                srv_desc.BufferEx.FirstElement = 0;
                srv_desc.BufferEx.NumElements = static_cast<UINT>(count);
                srv_desc.BufferEx.Flags =
                    (c.kind == kRawUint) ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0;
                break;
            case D3D11_SRV_DIMENSION_TEXTURE2D:
                srv_desc.Texture2D.MostDetailedMip = 0;
                srv_desc.Texture2D.MipLevels = 1;
                break;
            default:
                break;
        }
        ID3D11Resource* source = nullptr;
        if (c.kind == kTexture2dUint) source = source_tex.Get();
        else source = buffer.Get();
        ComPtr<ID3D11ShaderResourceView> srv;
        hr = g.device->CreateShaderResourceView(source, &srv_desc, srv.GetAddressOf());
        if (c.srv_dim == D3D11_SRV_DIMENSION_TEXTURE2D) {
            out("MODE=%s ITEM=%s stage=srv_desc format=%s viewdim=%s mip=0 levels=1"
                " hr=0x%08lx\n", path, c.item, srv_format_text(c.srv_format),
                srv_dim_text(c.srv_dim), static_cast<unsigned long>(hr));
        } else if (c.srv_dim == D3D11_SRV_DIMENSION_BUFFEREX) {
            out("MODE=%s ITEM=%s stage=srv_desc format=%s viewdim=%s first=0 last=%d"
                " elements=%d flags=0x%x hr=0x%08lx\n", path, c.item,
                srv_format_text(c.srv_format), srv_dim_text(c.srv_dim), count - 1,
                count, srv_desc.BufferEx.Flags, static_cast<unsigned long>(hr));
        } else {
            out("MODE=%s ITEM=%s stage=srv_desc format=%s viewdim=%s first=0 last=%d"
                " elements=%d hr=0x%08lx\n", path, c.item,
                srv_format_text(c.srv_format), srv_dim_text(c.srv_dim), count - 1,
                count, static_cast<unsigned long>(hr));
        }
        if (FAILED(hr)) {
            fail_item(c.item, "srv_create_failed");
            continue;
        }

        ComPtr<ID3D11Texture2D> target, staging;
        if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R32_FLOAT, size,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                           target, staging)) {
            fail_item(c.item, "target_create_failed");
            continue;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        hr = g.device->CreateRenderTargetView(target.Get(), nullptr, rtv.GetAddressOf());
        if (FAILED(hr)) {
            fail_item(c.item, "rtv_create_failed");
            continue;
        }
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* bound = srv.Get();
        g.context->PSSetShaderResources(0, 1, &bound);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        ID3D11ShaderResourceView* no_srv = nullptr;
        g.context->PSSetShaderResources(0, 1, &no_srv);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), target.Get(),
                                          staging.Get(), size, 4);
        if (!back.ok) {
            fail_item(c.item, "map_read_failed");
            continue;
        }

        const ColumnScan scan = column_scan(back, size, data);
        denormal_expected_total += scan.denormal_expected;
        denormal_bad_total += scan.denormal_bad;
        nan_expected_total += scan.nan_expected;
        nan_bad_total += scan.nan_bad;
        char expected_text[1200], row0_text[1200];
        format_uints(expected_text, sizeof(expected_text), data, count);
        format_uints(row0_text, sizeof(row0_text), scan.row0, count);
        out("MODE=%s ITEM=%s RESULT=%s target=R32_FLOAT size=%dx%d texels=%d"
            " mismatches=%d bad_columns=%d expected=%s actual_min=0x%08x"
            " actual_max=0x%08x all_zero=%s denormal_expected=%d denormal_bad=%d"
            " nan_expected=%d nan_bad=%d reason=%s\n", path, c.item,
            scan.ok ? "PASS" : "FAIL", size, size, size * size, scan.mismatches,
            scan.bad_columns, expected_text, scan.lo, scan.hi,
            scan.all_zero ? "yes" : "no", scan.denormal_expected,
            scan.denormal_bad, scan.nan_expected, scan.nan_bad,
            scan.ok ? "ok" : (scan.all_zero ? "all_zero" : "value_mismatch"));
        out("MODE=%s ITEM=%s stage=row0_actual values=%s\n", path, c.item,
            row0_text);

        if (!scan.ok) {
            ++failed;
            ++g_failures;
        } else if (uint_buffer) {
            ++uint_buffer_exact;
        }
        if (c.kind == kTypedUint) typed_uint_ok = scan.ok;
        else if (c.kind == kStructuredUint) structured_ok = scan.ok;
        else if (c.kind == kRawUint) raw_ok = scan.ok;
        else if (c.kind == kTexture2dUint) texture_ok = scan.ok;
        else float_ok = scan.ok;
    }

    // The failing D2D shader also does three 2D texture OpImageFetch calls, so
    // two texture Load cases use the same raw-bits discipline: the PS loads the
    // stored texel and writes it out again, and the readback is compared as
    // words (raw float bits, or the four packed BGRA8 bytes).
    auto run_texture_load = [&](const char* item, const char* ps_source,
                                DXGI_FORMAT fmt, const unsigned* words,
                                const unsigned* tile, int width, int height) -> bool {
        const int texel_bytes = 4;
        ComPtr<ID3DBlob> lps_blob;
        HRESULT lhr = a8_compile(path, item, ps_source, "ps_5_0", "ps_4_0",
                                 lps_blob.GetAddressOf(), &used);
        ComPtr<ID3D11PixelShader> lps;
        if (SUCCEEDED(lhr))
            lhr = g.device->CreatePixelShader(lps_blob->GetBufferPointer(),
                                              lps_blob->GetBufferSize(), nullptr,
                                              lps.GetAddressOf());
        if (FAILED(lhr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_create_failed\n", path,
                item);
            return false;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_desc.Width = static_cast<UINT>(width);
        src_desc.Height = static_cast<UINT>(height);
        src_desc.MipLevels = 1;
        src_desc.ArraySize = 1;
        src_desc.Format = fmt;
        src_desc.SampleDesc.Count = 1;
        src_desc.Usage = D3D11_USAGE_DEFAULT;
        src_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> src;
        lhr = g.device->CreateTexture2D(&src_desc, nullptr, src.GetAddressOf());
        out("MODE=%s ITEM=%s stage=create_source_texture fmt=%s size=%dx%d"
            " upload=UpdateSubresource hr=0x%08lx\n", path, item,
            srv_format_text(fmt), width, height,
            static_cast<unsigned long>(lhr));
        if (FAILED(lhr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=source_texture_create_failed\n",
                path, item);
            return false;
        }
        g.context->UpdateSubresource(src.Get(), 0, nullptr, words,
                                     static_cast<UINT>(width) * texel_bytes, 0);

        D3D11_SHADER_RESOURCE_VIEW_DESC src_srv_desc{};
        src_srv_desc.Format = fmt;
        src_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        src_srv_desc.Texture2D.MostDetailedMip = 0;
        src_srv_desc.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> src_srv;
        lhr = g.device->CreateShaderResourceView(src.Get(), &src_srv_desc,
                                                 src_srv.GetAddressOf());
        out("MODE=%s ITEM=%s stage=srv_desc format=%s viewdim=%s mip=0 levels=1"
            " hr=0x%08lx\n", path, item, srv_format_text(fmt),
            srv_dim_text(D3D11_SRV_DIMENSION_TEXTURE2D),
            static_cast<unsigned long>(lhr));
        if (FAILED(lhr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=srv_create_failed\n", path,
                item);
            return false;
        }

        if (!small_pipeline(path, g, width, vs.Get())) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=pipeline_failed\n", path, item);
            return false;
        }

        ComPtr<ID3D11Texture2D> target, staging;
        if (!small_texture(path, g.device.Get(), fmt, width,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                           target, staging)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path,
                item);
            return false;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        lhr = g.device->CreateRenderTargetView(target.Get(), nullptr,
                                               rtv.GetAddressOf());
        if (FAILED(lhr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed\n", path, item);
            return false;
        }
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(lps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* bound = src_srv.Get();
        g.context->PSSetShaderResources(0, 1, &bound);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        ID3D11ShaderResourceView* no_srv = nullptr;
        g.context->PSSetShaderResources(0, 1, &no_srv);
        g.context->Flush();
        const SmallRead lback = small_read(path, g.context.Get(), target.Get(),
                                           staging.Get(), width, texel_bytes);
        if (!lback.ok) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return false;
        }

        const TexelScan lscan = texel_scan(lback, width, height, texel_bytes, words);
        char tile_expected[220], tile_actual[220];
        format_uints(tile_expected, sizeof(tile_expected), tile, 16);
        format_uints(tile_actual, sizeof(tile_actual), lscan.tile, 16);
        out("MODE=%s ITEM=%s RESULT=%s source=%s target=%s size=%dx%d texels=%d"
            " upload=UpdateSubresource mismatches=%d first_bad=%d want=0x%08x"
            " got=0x%08x actual_min=0x%08x actual_max=0x%08x all_zero=%s"
            " expected_tile=%s reason=%s\n", path, item,
            lscan.ok ? "PASS" : "FAIL", srv_format_text(fmt),
            srv_format_text(fmt), width, height, width * height, lscan.mismatches,
            lscan.first_bad, lscan.want_bad, lscan.got_bad, lscan.lo, lscan.hi,
            lscan.all_zero ? "yes" : "no", tile_expected,
            lscan.ok ? "ok" : (lscan.all_zero ? "all_zero" : "value_mismatch"));
        out("MODE=%s ITEM=%s stage=tile_actual values=%s\n", path, item,
            tile_actual);
        return lscan.ok;
    };

    const int texture_side = 32;
    const unsigned float_tile[16] = {
        0x3F800000u, 0x00010001u, 0xDEADBEEFu, 0x7FC00001u,
        0xBF800000u, 0x3F000000u, 0x12345678u, 0x00000000u,
        0x7FC00001u, 0xDEADBEEFu, 0x3F800000u, 0x00010001u,
        0x00000000u, 0x12345678u, 0x3F000000u, 0xBF800000u,
    };
    unsigned float_words[texture_side * texture_side];
    for (int y = 0; y < texture_side; ++y) {
        for (int x = 0; x < texture_side; ++x) {
            float_words[y * texture_side + x] = float_tile[(y % 4) * 4 + (x % 4)];
        }
    }

    unsigned bgra8_tile[16];
    for (int ty = 0; ty < 4; ++ty) {
        for (int tx = 0; tx < 4; ++tx) {
            const unsigned b = static_cast<unsigned>(tx * 64);
            const unsigned g = static_cast<unsigned>(ty * 64);
            const unsigned r = static_cast<unsigned>((tx + ty) * 32);
            bgra8_tile[ty * 4 + tx] =
                b | (g << 8) | (r << 16) | (255u << 24);
        }
    }
    unsigned bgra8_words[texture_side * texture_side];
    for (int y = 0; y < texture_side; ++y) {
        for (int x = 0; x < texture_side; ++x) {
            bgra8_words[y * texture_side + x] = bgra8_tile[(y % 4) * 4 + (x % 4)];
        }
    }

    ++items;
    if (run_texture_load("texture2d_float_load", kTypedPsTexture2dFloatLoad,
                         DXGI_FORMAT_R32_FLOAT, float_words, float_tile,
                         texture_side, texture_side)) {
        texture2d_float_ok = true;
    } else {
        ++failed;
        ++g_failures;
    }
    ++items;
    if (run_texture_load("texture2d_bgra8_load", kTypedPsTexture2dBgra8Load,
                         DXGI_FORMAT_B8G8R8A8_UNORM, bgra8_words, bgra8_tile,
                         texture_side, texture_side)) {
        texture2d_bgra8_ok = true;
    } else {
        ++failed;
        ++g_failures;
    }

    out("MODE=%s SUMMARY items=%d failed=%d driver=%s uint_buffer_cases=%d"
        " uint_buffer_exact=%d typed_r32_uint=%s structured_uint=%s"
        " raw_byteaddress=%s texture2d_control=%s typed_r32_float=%s"
        " texture2d_float_load=%s texture2d_bgra8_load=%s"
        " denormal_expected=%d denormal_bad=%d nan_expected=%d nan_bad=%d\n", path,
        items, failed, warp ? "warp" : "hardware", uint_buffer_cases,
        uint_buffer_exact, typed_uint_ok ? "yes" : "no",
        structured_ok ? "yes" : "no", raw_ok ? "yes" : "no",
        texture_ok ? "yes" : "no", float_ok ? "yes" : "no",
        texture2d_float_ok ? "yes" : "no", texture2d_bgra8_ok ? "yes" : "no",
        denormal_expected_total, denormal_bad_total, nan_expected_total,
        nan_bad_total);
    if (failed == 0) {
        out("MODE=%s VERDICT=typed_buffer_srv_bit_exact driver=%s items=%d\n", path,
            warp ? "warp" : "hardware", items);
    } else if (uint_buffer_cases > 0 && uint_buffer_exact == 0 && texture_ok &&
               float_ok) {
        out("MODE=%s VERDICT=uint_buffer_srv_broken driver=%s uint_buffer=0/%d"
            " texture2d_control=exact float_buffer_control=exact\n", path,
            warp ? "warp" : "hardware", uint_buffer_cases);
    } else if (uint_buffer_cases > 0 && uint_buffer_exact == 0 && texture_ok) {
        out("MODE=%s VERDICT=buffer_srv_broken driver=%s uint_buffer=0/%d"
            " texture2d_control=exact float_buffer_control=failed\n", path,
            warp ? "warp" : "hardware", uint_buffer_cases);
    } else if (!texture_ok) {
        out("MODE=%s VERDICT=inconclusive driver=%s texture2d_control=not_exact"
            " uint_buffer=%d/%d\n", path, warp ? "warp" : "hardware",
            uint_buffer_exact, uint_buffer_cases);
    } else {
        out("MODE=%s VERDICT=typed_buffer_srv_partial driver=%s uint_buffer=%d/%d"
            " texture2d_control=exact float_buffer_control=%s\n", path,
            warp ? "warp" : "hardware", uint_buffer_exact, uint_buffer_cases,
            float_ok ? "exact" : "failed");
    }
    return failed ? 2 : 0;
}

// ---- upload-paths ----------------------------------------------------------

// The upload path is the other half of the text failure: glyph bitmaps and LUTs
// are first written into a texture or buffer, then fetched. If the upload lands
// in the wrong place, or not at all, everything downstream reads zero. These
// cases write a known 32x32 block through each upload mechanism and compare the
// fetched bytes with the block, including the expected zero outside the box.

const char* kUploadPsR8Load =
    "Texture2D<float> src : register(t0);\n"
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    float v = src.Load(int3((int)pos.x, (int)pos.y, 0));\n"
    "    return float4(v, v, v, 1.0f);\n"
    "}\n";

struct ByteScan {
    int checked = 0;
    int mismatches = 0;
    int inside_mismatches = 0;
    int outside_mismatches = 0;
    int first_bad = -1;
    unsigned want_bad = 0;
    unsigned got_bad = 0;
    bool all_zero = true;
    bool ok = false;
    unsigned lo = 0xFF;
    unsigned hi = 0;
};

// check[] is 0 (do not judge), 1 (outside the written box, expected 0) or
// 2 (inside the box, expected pattern). The split lets a lost write be told
// apart from a shifted write.
ByteScan byte_scan(const SmallRead& back, int width, int height,
                   const uint8_t* want, const uint8_t* check) {
    ByteScan s;
    for (int y = 0; y < height; ++y) {
        const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
        for (int x = 0; x < width; ++x) {
            const int index = y * width + x;
            if (check[index] == 0) continue;
            ++s.checked;
            const unsigned v = row[x];
            if (v != 0) s.all_zero = false;
            if (v < s.lo) s.lo = v;
            if (v > s.hi) s.hi = v;
            if (v != want[index]) {
                ++s.mismatches;
                if (check[index] == 2) ++s.inside_mismatches;
                else ++s.outside_mismatches;
                if (s.first_bad < 0) {
                    s.first_bad = index;
                    s.want_bad = want[index];
                    s.got_bad = v;
                }
            }
        }
    }
    s.ok = (s.mismatches == 0);
    return s;
}

int run_upload_paths(bool warp, bool debug_layer) {
    const char* path = "upload-paths";
    const int size = 64;
    const int box_x = 4;
    const int box_y = 4;
    const int box_w = 32;
    const int box_h = 32;

    uint8_t pattern[32 * 32];
    for (int y = 0; y < box_h; ++y) {
        for (int x = 0; x < box_w; ++x) {
            pattern[y * box_w + x] =
                static_cast<uint8_t>((x * 8 + y * 4) & 0xFF);
        }
    }

    uint8_t want_all[64 * 64];
    uint8_t check_all[64 * 64];
    uint8_t want_box[64 * 64];
    uint8_t check_box[64 * 64];
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const int index = y * size + x;
            const bool inside = x >= box_x && x < box_x + box_w &&
                                y >= box_y && y < box_y + box_h;
            const uint8_t v =
                inside ? pattern[(y - box_y) * box_w + (x - box_x)] : 0;
            want_all[index] = v;
            check_all[index] = inside ? 2 : 1;
            want_box[index] = v;
            check_box[index] = inside ? 2 : 0;
        }
    }

    out("MODE=%s stage=data box=%d,%d..%d,%d block=32x32 pattern=gradient"
        " outside=clear0\n", path, box_x, box_y, box_x + box_w, box_y + box_h);

    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "upload_vs", kA8Vs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr))
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
    if (FAILED(hr) || !small_pipeline(path, g, size, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=setup_failed\n", path);
        return 2;
    }

    ComPtr<ID3DBlob> r8_blob;
    hr = a8_compile(path, "upload_ps_r8_load", kUploadPsR8Load, "ps_5_0",
                    "ps_4_0", r8_blob.GetAddressOf(), &used);
    ComPtr<ID3D11PixelShader> r8_ps;
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(r8_blob->GetBufferPointer(),
                                         r8_blob->GetBufferSize(), nullptr,
                                         r8_ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=r8_ps_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3DBlob> buf_blob;
    hr = a8_compile(path, "upload_ps_buffer_uint", kTypedPsBufferUint, "ps_5_0",
                    "ps_4_0", buf_blob.GetAddressOf(), &used);
    ComPtr<ID3D11PixelShader> buffer_ps;
    if (SUCCEEDED(hr))
        hr = g.device->CreatePixelShader(buf_blob->GetBufferPointer(),
                                         buf_blob->GetBufferSize(), nullptr,
                                         buffer_ps.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_ps_create_failed\n", path);
        return 2;
    }

    auto clear_tex_zero = [&](const char* item, ID3D11Texture2D* tex) -> bool {
        ComPtr<ID3D11RenderTargetView> rtv;
        HRESULT lhr =
            g.device->CreateRenderTargetView(tex, nullptr, rtv.GetAddressOf());
        out("MODE=%s ITEM=%s stage=clear_zero_create_rtv hr=0x%08lx\n", path, item,
            static_cast<unsigned long>(lhr));
        if (FAILED(lhr)) return false;
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        g.context->Flush();
        out("MODE=%s ITEM=%s stage=clear_zero color=0,0,0,0 hr=0x%08lx\n", path,
            item, 0L);
        return true;
    };

    auto make_tex_srv = [&](const char* item, ID3D11Texture2D* tex,
                            DXGI_FORMAT fmt,
                            ComPtr<ID3D11ShaderResourceView>& srv) -> HRESULT {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        const HRESULT lhr =
            g.device->CreateShaderResourceView(tex, &sd, srv.GetAddressOf());
        out("MODE=%s ITEM=%s stage=srv_desc format=%s viewdim=TEXTURE2D mip=0"
            " levels=1 hr=0x%08lx\n", path, item, srv_format_text(fmt),
            static_cast<unsigned long>(lhr));
        return lhr;
    };

    auto render_to_readback = [&](const char* item, ID3D11ShaderResourceView* srv,
                                  ID3D11PixelShader* ps, DXGI_FORMAT fmt,
                                  int bpp, SmallRead* back) -> bool {
        ComPtr<ID3D11Texture2D> target, staging;
        if (!small_texture(path, g.device.Get(), fmt, size,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                           target, staging)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=target_create_failed\n", path,
                item);
            return false;
        }
        ComPtr<ID3D11RenderTargetView> rtv;
        HRESULT lhr = g.device->CreateRenderTargetView(target.Get(), nullptr,
                                                       rtv.GetAddressOf());
        if (FAILED(lhr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=rtv_create_failed"
                " hr=0x%08lx\n", path, item, static_cast<unsigned long>(lhr));
            return false;
        }
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), zero);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->PSSetShader(ps, nullptr, 0);
        ID3D11ShaderResourceView* bound = srv;
        g.context->PSSetShaderResources(0, 1, &bound);
        g.context->Draw(3, 0);
        ID3D11RenderTargetView* no_rtv = nullptr;
        g.context->OMSetRenderTargets(1, &no_rtv, nullptr);
        ID3D11ShaderResourceView* no_srv = nullptr;
        g.context->PSSetShaderResources(0, 1, &no_srv);
        g.context->Flush();
        *back = small_read(path, g.context.Get(), target.Get(), staging.Get(),
                           size, bpp);
        if (!back->ok) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return false;
        }
        return true;
    };

    auto print_byte_item = [&](const char* item, const ByteScan& b) {
        out("MODE=%s ITEM=%s RESULT=%s target=R8_UNORM size=%dx%d texels=%d"
            " checked=%d mismatches=%d inside_mismatches=%d"
            " outside_mismatches=%d expected=gradient_box actual_min=%u"
            " actual_max=%u all_zero=%s first_bad=%d want=%u got=%u reason=%s\n",
            path, item, b.ok ? "PASS" : "FAIL", size, size, size * size,
            b.checked, b.mismatches, b.inside_mismatches, b.outside_mismatches,
            b.lo, b.hi, b.all_zero ? "yes" : "no", b.first_bad, b.want_bad,
            b.got_bad, b.ok ? "ok" : (b.all_zero ? "all_zero" : "value_mismatch"));
    };

    int items = 0;
    int failed = 0;
    bool update_ok = false;
    bool copy_ok = false;
    bool buffer_ok = false;
    bool dyn_tex_ok = false;

    // 1. UpdateSubresource with a destination box into a cleared DEFAULT texture.
    ++items;
    {
        const char* item = "texture_update_box";
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(size);
        desc.Height = static_cast<UINT>(size);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex;
        HRESULT lhr = g.device->CreateTexture2D(&desc, nullptr, tex.GetAddressOf());
        out("MODE=%s ITEM=%s stage=create usage=DEFAULT bind=RT|SRV fmt=R8_UNORM"
            " size=%dx%d hr=0x%08lx\n", path, item, size, size,
            static_cast<unsigned long>(lhr));
        bool ok = false;
        if (SUCCEEDED(lhr) && clear_tex_zero(item, tex.Get())) {
            D3D11_BOX dst_box{};
            dst_box.left = static_cast<UINT>(box_x);
            dst_box.top = static_cast<UINT>(box_y);
            dst_box.front = 0;
            dst_box.right = static_cast<UINT>(box_x + box_w);
            dst_box.bottom = static_cast<UINT>(box_y + box_h);
            dst_box.back = 1;
            g.context->UpdateSubresource(tex.Get(), 0, &dst_box, pattern, box_w, 0);
            out("MODE=%s ITEM=%s stage=update_box dst_box=%d,%d..%d,%d"
                " src_pitch=%d bytes=%d hr=0x%08lx\n", path, item, box_x, box_y,
                box_x + box_w, box_y + box_h, box_w, box_w * box_h, 0L);
            ComPtr<ID3D11ShaderResourceView> srv;
            lhr = make_tex_srv(item, tex.Get(), DXGI_FORMAT_R8_UNORM, srv);
            SmallRead back;
            if (SUCCEEDED(lhr) && render_to_readback(item, srv.Get(), r8_ps.Get(),
                                                     DXGI_FORMAT_R8_UNORM, 1,
                                                     &back)) {
                const ByteScan b = byte_scan(back, size, size, want_all, check_all);
                print_byte_item(item, b);
                ok = b.ok;
            } else {
                out("MODE=%s ITEM=%s RESULT=FAIL reason=update_readback_failed\n",
                    path, item);
            }
        } else {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=update_setup_failed\n", path,
                item);
        }
        if (ok) update_ok = true;
        else {
            ++failed;
            ++g_failures;
        }
    }

    // 2. CopySubresourceRegion from a known staging texture into a cleared
    //    DEFAULT texture at (4,4).
    ++items;
    {
        const char* item = "texture_copy_box";
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(size);
        desc.Height = static_cast<UINT>(size);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> dst;
        HRESULT lhr = g.device->CreateTexture2D(&desc, nullptr, dst.GetAddressOf());
        out("MODE=%s ITEM=%s stage=create usage=DEFAULT bind=RT|SRV fmt=R8_UNORM"
            " size=%dx%d hr=0x%08lx\n", path, item, size, size,
            static_cast<unsigned long>(lhr));
        bool ok = false;
        if (SUCCEEDED(lhr) && clear_tex_zero(item, dst.Get())) {
            D3D11_TEXTURE2D_DESC stage_desc = desc;
            stage_desc.Width = static_cast<UINT>(box_w);
            stage_desc.Height = static_cast<UINT>(box_h);
            stage_desc.Usage = D3D11_USAGE_STAGING;
            stage_desc.BindFlags = 0;
            stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            stage_desc.MiscFlags = 0;
            ComPtr<ID3D11Texture2D> src;
            lhr = g.device->CreateTexture2D(&stage_desc, nullptr,
                                            src.GetAddressOf());
            out("MODE=%s ITEM=%s stage=create_staging_source fmt=R8_UNORM"
                " size=%dx%d usage=STAGING cpu=WRITE hr=0x%08lx\n", path, item,
                box_w, box_h, static_cast<unsigned long>(lhr));
            if (SUCCEEDED(lhr)) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                lhr = g.context->Map(src.Get(), 0, D3D11_MAP_WRITE, 0, &mapped);
                out("MODE=%s ITEM=%s stage=map_write row_pitch=%u hr=0x%08lx\n",
                    path, item, mapped.RowPitch,
                    static_cast<unsigned long>(lhr));
                if (SUCCEEDED(lhr)) {
                    for (int y = 0; y < box_h; ++y) {
                        memcpy(static_cast<uint8_t*>(mapped.pData) +
                                   static_cast<size_t>(y) * mapped.RowPitch,
                               pattern + y * box_w, box_w);
                    }
                    g.context->Unmap(src.Get(), 0);
                    D3D11_BOX src_box{};
                    src_box.left = 0;
                    src_box.top = 0;
                    src_box.front = 0;
                    src_box.right = static_cast<UINT>(box_w);
                    src_box.bottom = static_cast<UINT>(box_h);
                    src_box.back = 1;
                    g.context->CopySubresourceRegion(dst.Get(), 0, box_x, box_y,
                                                     0, src.Get(), 0, &src_box);
                    out("MODE=%s ITEM=%s stage=copy_region dst=%d,%d,0"
                        " src_box=0,0..%d,%d hr=0x%08lx\n", path, item, box_x,
                        box_y, box_w, box_h, 0L);
                    ComPtr<ID3D11ShaderResourceView> srv;
                    lhr = make_tex_srv(item, dst.Get(), DXGI_FORMAT_R8_UNORM, srv);
                    SmallRead back;
                    if (SUCCEEDED(lhr) &&
                        render_to_readback(item, srv.Get(), r8_ps.Get(),
                                           DXGI_FORMAT_R8_UNORM, 1, &back)) {
                        const ByteScan b =
                            byte_scan(back, size, size, want_all, check_all);
                        print_byte_item(item, b);
                        ok = b.ok;
                    } else {
                        out("MODE=%s ITEM=%s RESULT=FAIL"
                            " reason=copy_readback_failed\n", path, item);
                    }
                } else {
                    out("MODE=%s ITEM=%s RESULT=FAIL reason=staging_map_failed\n",
                        path, item);
                }
            } else {
                out("MODE=%s ITEM=%s RESULT=FAIL reason=staging_create_failed\n",
                    path, item);
            }
        } else {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=copy_setup_failed\n", path,
                item);
        }
        if (ok) copy_ok = true;
        else {
            ++failed;
            ++g_failures;
        }
    }

    // 3. DYNAMIC buffer: Map(WRITE_DISCARD), write 64 uint words, fetch through
    //    a typed SRV and store the raw bits into R32_FLOAT.
    ++items;
    {
        const char* item = "dynamic_buffer_map";
        unsigned data[64];
        for (int i = 0; i < 64; ++i) data[i] = static_cast<unsigned>(i + 1);
        data[0] = 0x00010001u;
        data[1] = 0xDEADBEEFu;
        data[2] = 0x7FC00001u;
        data[3] = 0x12345678u;
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 64 * 4;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> buffer;
        HRESULT lhr = g.device->CreateBuffer(&desc, nullptr,
                                             buffer.GetAddressOf());
        out("MODE=%s ITEM=%s stage=create usage=DYNAMIC bytes=%d cpu=WRITE"
            " hr=0x%08lx\n", path, item, 64 * 4,
            static_cast<unsigned long>(lhr));
        bool ok = false;
        if (SUCCEEDED(lhr)) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            lhr = g.context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                 &mapped);
            out("MODE=%s ITEM=%s stage=map_write_discard row_pitch=%u"
                " hr=0x%08lx\n", path, item, mapped.RowPitch,
                static_cast<unsigned long>(lhr));
            if (SUCCEEDED(lhr)) {
                memcpy(mapped.pData, data, sizeof(data));
                g.context->Unmap(buffer.Get(), 0);
                out("MODE=%s ITEM=%s stage=unmap words=%d bytes=%zu\n", path, item,
                    static_cast<int>(sizeof(data) / sizeof(data[0])),
                    sizeof(data));
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DXGI_FORMAT_R32_UINT;
                sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                sd.Buffer.FirstElement = 0;
                sd.Buffer.NumElements = 64;
                ComPtr<ID3D11ShaderResourceView> srv;
                lhr = g.device->CreateShaderResourceView(buffer.Get(), &sd,
                                                         srv.GetAddressOf());
                out("MODE=%s ITEM=%s stage=srv_desc format=R32_UINT viewdim=BUFFER"
                    " first=0 elements=64 hr=0x%08lx\n", path, item,
                    static_cast<unsigned long>(lhr));
                SmallRead back;
                if (SUCCEEDED(lhr) &&
                    render_to_readback(item, srv.Get(), buffer_ps.Get(),
                                       DXGI_FORMAT_R32_FLOAT, 4, &back)) {
                    const ColumnScan scan = column_scan(back, size, data);
                    char expected_text[1200], row0_text[1200];
                    format_uints(expected_text, sizeof(expected_text), data, 64);
                    format_uints(row0_text, sizeof(row0_text), scan.row0, 64);
                    out("MODE=%s ITEM=%s RESULT=%s target=R32_FLOAT size=%dx%d"
                        " texels=%d mismatches=%d bad_columns=%d expected=%s"
                        " actual_min=0x%08x actual_max=0x%08x all_zero=%s"
                        " denormal_expected=%d denormal_bad=%d nan_expected=%d"
                        " nan_bad=%d reason=%s\n", path, item,
                        scan.ok ? "PASS" : "FAIL", size, size, size * size,
                        scan.mismatches, scan.bad_columns, expected_text, scan.lo,
                        scan.hi, scan.all_zero ? "yes" : "no",
                        scan.denormal_expected, scan.denormal_bad,
                        scan.nan_expected, scan.nan_bad,
                        scan.ok ? "ok"
                                : (scan.all_zero ? "all_zero"
                                                 : "value_mismatch"));
                    out("MODE=%s ITEM=%s stage=row0_actual values=%s\n", path,
                        item, row0_text);
                    ok = scan.ok;
                } else {
                    out("MODE=%s ITEM=%s RESULT=FAIL"
                        " reason=buffer_readback_failed\n", path, item);
                }
            } else {
                out("MODE=%s ITEM=%s RESULT=FAIL reason=buffer_map_failed\n",
                    path, item);
            }
        } else {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=buffer_create_failed\n", path,
                item);
        }
        if (ok) buffer_ok = true;
        else {
            ++failed;
            ++g_failures;
        }
    }

    // 4. DYNAMIC texture: Map(WRITE_DISCARD) and write only the 32x32 block at
    //    (4,4). The rest of a discarded dynamic texture is undefined, so only
    //    the written block is judged.
    ++items;
    {
        const char* item = "dynamic_texture_map";
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(size);
        desc.Height = static_cast<UINT>(size);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Texture2D> tex;
        HRESULT lhr = g.device->CreateTexture2D(&desc, nullptr, tex.GetAddressOf());
        out("MODE=%s ITEM=%s stage=create usage=DYNAMIC bind=SRV fmt=R8_UNORM"
            " size=%dx%d cpu=WRITE hr=0x%08lx\n", path, item, size, size,
            static_cast<unsigned long>(lhr));
        bool ok = false;
        if (SUCCEEDED(lhr)) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            lhr = g.context->Map(tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                 &mapped);
            out("MODE=%s ITEM=%s stage=map_write_discard row_pitch=%u"
                " hr=0x%08lx\n", path, item, mapped.RowPitch,
                static_cast<unsigned long>(lhr));
            if (SUCCEEDED(lhr)) {
                for (int y = 0; y < box_h; ++y) {
                    memcpy(static_cast<uint8_t*>(mapped.pData) +
                               static_cast<size_t>(box_y + y) * mapped.RowPitch +
                               box_x,
                           pattern + y * box_w, box_w);
                }
                g.context->Unmap(tex.Get(), 0);
                out("MODE=%s ITEM=%s stage=unmap block=%d,%d..%d,%d judged=block\n",
                    path, item, box_x, box_y, box_x + box_w, box_y + box_h);
                ComPtr<ID3D11ShaderResourceView> srv;
                lhr = make_tex_srv(item, tex.Get(), DXGI_FORMAT_R8_UNORM, srv);
                SmallRead back;
                if (SUCCEEDED(lhr) &&
                    render_to_readback(item, srv.Get(), r8_ps.Get(),
                                       DXGI_FORMAT_R8_UNORM, 1, &back)) {
                    const ByteScan b =
                        byte_scan(back, size, size, want_box, check_box);
                    print_byte_item(item, b);
                    ok = b.ok;
                } else {
                    out("MODE=%s ITEM=%s RESULT=FAIL"
                        " reason=dynamic_texture_readback_failed\n", path, item);
                }
            } else {
                out("MODE=%s ITEM=%s RESULT=FAIL reason=dynamic_texture_map_failed\n",
                    path, item);
            }
        } else {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=dynamic_texture_create_failed\n",
                path, item);
        }
        if (ok) dyn_tex_ok = true;
        else {
            ++failed;
            ++g_failures;
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d driver=%s texture_update_box=%s"
        " texture_copy_box=%s dynamic_buffer_map=%s dynamic_texture_map=%s\n",
        path, items, failed, warp ? "warp" : "hardware",
        update_ok ? "yes" : "no", copy_ok ? "yes" : "no",
        buffer_ok ? "yes" : "no", dyn_tex_ok ? "yes" : "no");
    if (failed == 0) {
        out("MODE=%s VERDICT=upload_paths_bit_exact driver=%s items=%d\n", path,
            warp ? "warp" : "hardware", items);
    } else if (!update_ok && !copy_ok) {
        out("MODE=%s VERDICT=update_and_copy_broken driver=%s"
            " dynamic_buffer=%s dynamic_texture=%s\n", path,
            warp ? "warp" : "hardware", buffer_ok ? "exact" : "failed",
            dyn_tex_ok ? "exact" : "failed");
    } else if (!buffer_ok) {
        out("MODE=%s VERDICT=dynamic_buffer_broken driver=%s\n", path,
            warp ? "warp" : "hardware");
    } else if (!dyn_tex_ok) {
        out("MODE=%s VERDICT=dynamic_texture_broken driver=%s\n", path,
            warp ? "warp" : "hardware");
    } else {
        out("MODE=%s VERDICT=upload_paths_partial driver=%s\n", path,
            warp ? "warp" : "hardware");
    }
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// mixed-fetch: D2D's text shader (persisted as fs.8ed1f4d2...) reads a
// Buffer<uint> and a Texture2D<float4> in the same draw: five OpImageFetch on
// image<u32, Buffer> plus three on image<f32, 2D>. Every earlier mode bound a
// single resource kind, so a descriptor/binding bug that only shows when both
// are alive would not have been visible. Each case draws one fullscreen quad
// into its own cleared 64x64 BGRA8 target and checks the centre pixel.
// ---------------------------------------------------------------------------

const char* kMixedVs =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

// Buffer only, but through the same bitcast-then-signed-convert shape the text
// shader uses: asint(sum) then (float) -> ConvertSToF.
const char* kMixedPsBufferOnly =
    "Buffer<uint> gBits : register(t0);\n"
    "float4 main() : SV_Target {\n"
    "    uint s = gBits.Load(0u) + gBits.Load(1u) + gBits.Load(2u) + gBits.Load(3u)\n"
    "           + gBits.Load(4u);\n"
    "    float v = (float)asint(s) / 255.0;\n"
    "    return float4(v, v, v, 1.0);\n"
    "}\n";

const char* kMixedPsTextureOnly =
    "Texture2D<float4> gLut : register(t0);\n"
    "float4 main() : SV_Target {\n"
    "    return gLut.Load(int3(33, 0, 0));\n"
    "}\n";

const char* kMixedPsBoth =
    "Buffer<uint> gBits : register(t0);\n"
    "Texture2D<float4> gLut : register(t1);\n"
    "float4 main() : SV_Target {\n"
    "    uint s = gBits.Load(0u) + gBits.Load(1u) + gBits.Load(2u) + gBits.Load(3u)\n"
    "           + gBits.Load(4u);\n"
    "    float cov = (float)asint(s) / 255.0;\n"
    "    float4 lut = gLut.Load(int3((int)(s + 217u), 0, 0));\n"
    "    return float4(lut.rgb * cov, 1.0);\n"
    "}\n";

// The LUT texture is 512x1 BGRA8; texel x holds (x & 255) in every channel.
constexpr int kMixedLutWidth = 512;
constexpr int kMixedTarget = 64;

bool mixed_lut_texture(const char* path, Gpu& g, ComPtr<ID3D11Texture2D>& tex,
                       ComPtr<ID3D11ShaderResourceView>& srv) {
    std::vector<uint8_t> px(static_cast<size_t>(kMixedLutWidth) * 4, 0);
    for (int x = 0; x < kMixedLutWidth; ++x) {
        const uint8_t v = static_cast<uint8_t>(x & 255);
        px[static_cast<size_t>(x) * 4 + 0] = v;
        px[static_cast<size_t>(x) * 4 + 1] = v;
        px[static_cast<size_t>(x) * 4 + 2] = v;
        px[static_cast<size_t>(x) * 4 + 3] = 255;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kMixedLutWidth;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = px.data();
    init.SysMemPitch = kMixedLutWidth * 4;
    HRESULT hr = g.device->CreateTexture2D(&td, &init, tex.GetAddressOf());
    out("MODE=%s stage=create_lut_texture width=%d height=1 fmt=BGRA8 hr=0x%08lx\n", path,
        kMixedLutWidth, static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    hr = g.device->CreateShaderResourceView(tex.Get(), &sd, srv.GetAddressOf());
    out("MODE=%s stage=create_lut_srv hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

bool mixed_uint_buffer(const char* path, Gpu& g, ComPtr<ID3D11Buffer>& buf,
                       ComPtr<ID3D11ShaderResourceView>& srv) {
    const uint32_t values[5] = {51u, 51u, 51u, 51u, 51u};  // sum 255
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(values);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = values;
    HRESULT hr = g.device->CreateBuffer(&bd, &init, buf.GetAddressOf());
    out("MODE=%s stage=create_uint_buffer bytes=%u hr=0x%08lx\n", path,
        static_cast<unsigned>(sizeof(values)), static_cast<unsigned long>(hr));
    if (FAILED(hr)) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.FirstElement = 0;
    sd.Buffer.NumElements = 5;
    hr = g.device->CreateShaderResourceView(buf.Get(), &sd, srv.GetAddressOf());
    out("MODE=%s stage=create_uint_srv hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}

int run_mixed_fetch(bool warp, bool debug_layer) {
    const char* path = "mixed-fetch";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "mixed_vs", kMixedVs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    ComPtr<ID3D11VertexShader> vs;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(),
                                      nullptr, vs.GetAddressOf());
    out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kMixedTarget,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    out("MODE=%s stage=create_rtv hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Buffer> bits;
    ComPtr<ID3D11ShaderResourceView> bits_srv;
    if (!mixed_uint_buffer(path, g, bits, bits_srv)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=uint_buffer_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11Texture2D> lut;
    ComPtr<ID3D11ShaderResourceView> lut_srv;
    if (!mixed_lut_texture(path, g, lut, lut_srv)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=lut_texture_failed\n", path);
        return 2;
    }

    // name, PS source, whether the buffer is bound at t0, whether the LUT is
    // bound at t1 (or t0 when alone), expected centre BGRA.
    struct Case {
        const char* name;
        const char* ps_src;
        bool bind_buffer;
        bool bind_lut;
        int expected[4];
    };
    const Case cases[] = {
        {"buffer_only", kMixedPsBufferOnly, true, false, {255, 255, 255, 255}},
        {"texture_only", kMixedPsTextureOnly, false, true, {33, 33, 33, 255}},
        // sum 255 -> coverage 1.0, LUT index 255 + 217 = 472 -> texel 216.
        {"buffer_and_texture", kMixedPsBoth, true, true, {216, 216, 216, 255}},
    };

    int failed = 0;
    for (const Case& c : cases) {
        ComPtr<ID3DBlob> ps_blob;
        const char* ps_used = nullptr;
        HRESULT ps_hr = a8_compile(path, c.name, c.ps_src, "ps_5_0", "ps_4_0",
                                   ps_blob.GetAddressOf(), &ps_used);
        if (FAILED(ps_hr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=ps_compile_failed hr=0x%08lx\n", path,
                c.name, static_cast<unsigned long>(ps_hr));
            ++failed;
            continue;
        }
        ComPtr<ID3D11PixelShader> ps;
        ps_hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                            ps_blob->GetBufferSize(), nullptr,
                                            ps.GetAddressOf());
        if (FAILED(ps_hr)) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=ps_create_failed hr=0x%08lx\n", path,
                c.name, static_cast<unsigned long>(ps_hr));
            ++failed;
            continue;
        }
        if (!small_pipeline(path, g, kMixedTarget, vs.Get())) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=pipeline_failed\n", path, c.name);
            ++failed;
            continue;
        }
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->ClearRenderTargetView(rtv.Get(), clear);
        ID3D11RenderTargetView* rtv_array[1] = {rtv.Get()};
        g.context->OMSetRenderTargets(1, rtv_array, nullptr);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* srvs[2] = {nullptr, nullptr};
        if (c.bind_lut && !c.bind_buffer) srvs[0] = lut_srv.Get();
        if (c.bind_buffer) srvs[0] = bits_srv.Get();
        if (c.bind_buffer && c.bind_lut) srvs[1] = lut_srv.Get();
        g.context->PSSetShaderResources(0, 2, srvs);
        g.context->Draw(6, 0);
        const SmallRead back =
            small_read(path, g.context.Get(), tex.Get(), staging.Get(), kMixedTarget, 4);
        if (!back.ok) {
            out("MODE=%s ITEM=%s RESULT=FAIL reason=readback_failed\n", path, c.name);
            ++failed;
            continue;
        }
        const size_t off = static_cast<size_t>(kMixedTarget / 2) * back.pitch +
                           static_cast<size_t>(kMixedTarget / 2) * 4;
        const int got[4] = {back.bytes[off + 0], back.bytes[off + 1], back.bytes[off + 2],
                            back.bytes[off + 3]};
        bool ok = true;
        for (int i = 0; i < 4; ++i) {
            if (abs(got[i] - c.expected[i]) > 2) ok = false;
        }
        out("MODE=%s ITEM=%s RESULT=%s got=%d,%d,%d,%d expected=%d,%d,%d,%d\n", path,
            c.name, ok ? "PASS" : "FAIL", got[0], got[1], got[2], got[3], c.expected[0],
            c.expected[1], c.expected[2], c.expected[3]);
        if (!ok) ++failed;
        ID3D11ShaderResourceView* none[2] = {nullptr, nullptr};
        g.context->PSSetShaderResources(0, 2, none);
    }

    if (failed) ++g_failures;
    out("MODE=%s SUMMARY cases=%d failed=%d\n", path,
        static_cast<int>(sizeof(cases) / sizeof(cases[0])), failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// int-attribs: the D2D text vertex shader takes five attributes and forwards
// four of them to the pixel shader as flat integers (the glyph index and run
// data); the failing PS receives them as uint4 at one location with one flat
// component each. Every earlier geometry mode used float attributes only, so a
// broken integer vertex attribute fetch would have been invisible. Each case
// draws one fullscreen quad with a known bit pattern and reads back the centre.
// ---------------------------------------------------------------------------

const char* kIntVsPos =
    "struct VSIn { float2 pos : POSITION; };\n"
    "float4 main(VSIn i) : SV_POSITION { return float4(i.pos, 0.0, 1.0); }\n";

const char* kIntVsFloat4 =
    "struct VSIn { float2 pos : POSITION; float4 g : GLYPH; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : GLYPH; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.g = i.g; return o; }\n";

const char* kIntVsUint4 =
    "struct VSIn { float2 pos : POSITION; uint4 g : GLYPH; };\n"
    "struct VSOut { float4 pos : SV_POSITION; nointerpolation uint4 g : GLYPH; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.g = i.g; return o; }\n";

const char* kIntVsUint1 =
    "struct VSIn { float2 pos : POSITION; uint g : G16; };\n"
    "struct VSOut { float4 pos : SV_POSITION; nointerpolation uint g : G16; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.g = i.g; return o; }\n";

// 0x2A63 -> low byte 99, high byte 42; g.y -> 7. Written as x,y,z so the BGRA
// readback is 7,42,99,255.
const char* kIntPsUint4 =
    "struct PSIn { nointerpolation uint4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(float(i.g.x & 255u), float((i.g.x >> 8) & 255u),\n"
    "                  float(i.g.y & 255u), 255.0) / 255.0;\n"
    "}\n";

const char* kIntPsFloat4 =
    "struct PSIn { float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntPsUint1 =
    "struct PSIn { nointerpolation uint g : G16; };\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(float(i.g & 255u), float((i.g >> 8) & 255u), 0.0, 255.0) / 255.0;\n"
    "}\n";

const char* kIntPsConst = "float4 main() : SV_Target { return float4(0.0, 0.0, 0.0, 1.0); }\n";

const char* kIntVsConstVarying =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : GLYPH; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.g = float4(0.5, 0.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kIntVsTexcoordVarying =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : TEXCOORD0; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.g = float4(0.5, 0.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kIntPsTexcoordVarying =
    "struct PSIn { float4 g : TEXCOORD0; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntVsColorVarying =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : COLOR0; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.g = float4(0.5, 0.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

const char* kIntPsColorVarying =
    "struct PSIn { float4 g : COLOR0; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntPsRed = "float4 main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n";

// Cases that mirror the real D2D glyph shader interface: the pixel shader
// takes SV_Position (which occupies input register 0) plus a user varying at
// register 1, so the DXBC registers agree across the two stages.
const char* kIntPsGlyphSvpos =
    "struct PSIn { float4 pos : SV_Position; float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntPsNopGlyphSvpos =
    "struct PSIn { float4 pos : SV_Position; noperspective float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntVsG16 =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; nointerpolation uint g : G16; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.g = 0x00010001u;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsG16Svpos =
    "struct PSIn { float4 pos : SV_Position; nointerpolation uint g : G16; };\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(float(i.g & 255u) / 255.0, float((i.g >> 8) & 255u) / 255.0, 0.0, 1.0);\n"
    "}\n";

// The reverse of g16_svpos: the pixel shader demands flat but the vertex
// shader declares a smooth float varying. The dumped D2D pairs show exactly
// this shape (flat/noPerspective on the FS inputs, nothing on the VS outputs).
const char* kIntPsFlatGlyphSvpos =
    "struct PSIn { float4 pos : SV_Position; nointerpolation float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

// v20: the text pair's exact varying shapes under aligned registers. The VS
// writes a const vec2 at register 1 (noperspective on the FS side) and four
// const scalars packed into register 2 components 0-3 (flat on the FS side).
const char* kIntVsTextShape =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut {\n"
    "    float4 pos : SV_POSITION;\n"
    "    float2 t : TEXY;\n"
    "    float4 pad : PADY;\n"
    "    float a : G8; float b : G9; float c : G10; float d : G11;\n"
    "};\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.t = float2(0.25, 0.75);\n"
    "    o.pad = 0.0;\n"
    "    o.a = 0.25; o.b = 0.5; o.c = 0.75; o.d = 1.0;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsTextShape =
    "struct PSIn {\n"
    "    float4 pos : SV_Position;\n"
    "    float2 t : TEXY;\n"
    "    float4 pad : PADY;\n"
    "    nointerpolation float a : G8;\n"
    "    nointerpolation float b : G9;\n"
    "    nointerpolation float c : G10;\n"
    "    nointerpolation float d : G11;\n"
    "};\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(i.t.y + i.a - 0.5, i.t.x + i.b - 0.5, i.c, i.d);\n"
    "}\n";

// Per-instance float attribute at slot 1 with SV_Position in the PS, so the
// register indices align across the stages.
const char* kIntVsPerInst =
    "struct VSIn { float2 pos : POSITION; float4 g : GINST; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : GLYPH; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.g = i.g;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsPerInst =
    "struct PSIn { float4 pos : SV_Position; float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

// v21: isolate which part of the failing text shape breaks delivery. The
// per-instance reversal could also be plain multi-component attribute
// handling, so per-vertex 4-component and 2-component attributes get their
// own cases here too.
const char* kIntVsAttr4 =
    "struct VSIn { float2 pos : POSITION; float4 g : GINST; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : GLYPH; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.g = i.g;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsAttr4 =
    "struct PSIn { float4 pos : SV_Position; float4 g : GLYPH; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.g.rgb, 1.0); }\n";

const char* kIntVsAttr2 =
    "struct VSIn { float2 pos : POSITION; float2 g : GINST; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 t : TEXY; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.t = i.g;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsAttr2 =
    "struct PSIn { float4 pos : SV_Position; float2 t : TEXY; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.t.y, i.t.x, 0.0, 1.0); }\n";

const char* kIntVsAttr2Two =
    "struct VSIn { float2 pos : POSITION; float2 a : GA; float2 b : GB; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 t : TEXY; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.t = float2(i.a.x, i.b.y);\n"
    "    return o;\n"
    "}\n";

const char* kIntVsTextVec2 =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 t : TEXY; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.t = float2(0.25, 0.75);\n"
    "    return o;\n"
    "}\n";

const char* kIntPsTextVec2 =
    "struct PSIn { float4 pos : SV_Position; noperspective float2 t : TEXY; };\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.t.y, i.t.x, 0.0, 1.0); }\n";

const char* kIntVsTextFlat4 =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut {\n"
    "    float4 pos : SV_POSITION;\n"
    "    float a : G8; float b : G9; float c : G10; float d : G11;\n"
    "};\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.a = 0.25; o.b = 0.5; o.c = 0.75; o.d = 1.0;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsTextFlat4 =
    "struct PSIn {\n"
    "    float4 pos : SV_Position;\n"
    "    nointerpolation float a : G8;\n"
    "    nointerpolation float b : G9;\n"
    "    nointerpolation float c : G10;\n"
    "    nointerpolation float d : G11;\n"
    "};\n"
    "float4 main(PSIn i) : SV_Target { return float4(i.a, i.b, i.c, i.d); }\n";

// Minimal mixed-width repro: SV_Position + a 2-wide varying + a used 4-wide
// varying. If the linkage packs by cumulative components instead of
// (location, component) pairs, the second varying reads shifted data.
const char* kIntVsShiftCheck =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 t : TEXY; float4 u : PADY; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.t = float2(0.25, 0.75);\n"
    "    o.u = float4(0.1, 0.2, 0.3, 0.4);\n"
    "    return o;\n"
    "}\n";

const char* kIntPsShiftCheck =
    "struct PSIn { float4 pos : SV_Position; float2 t : TEXY; float4 u : PADY; };\n"
    "float4 main(PSIn i) : SV_Target { return i.u; }\n";

// v23: narrow the trigger. text_shape_nopad keeps the exact real-D2D glyph
// interface (SV_Position, vec2, four packed flat scalars, no unused pad);
// pack_after_vec2_fail would then be independent of the unused input.
const char* kIntVsTextNoPad =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut {\n"
    "    float4 pos : SV_POSITION;\n"
    "    float2 t : TEXY;\n"
    "    float a : G8; float b : G9; float c : G10; float d : G11;\n"
    "};\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.t = float2(0.25, 0.75);\n"
    "    o.a = 0.25; o.b = 0.5; o.c = 0.75; o.d = 1.0;\n"
    "    return o;\n"
    "}\n";

const char* kIntPsTextNoPad =
    "struct PSIn {\n"
    "    float4 pos : SV_Position;\n"
    "    noperspective float2 t : TEXY;\n"
    "    nointerpolation float a : G8;\n"
    "    nointerpolation float b : G9;\n"
    "    nointerpolation float c : G10;\n"
    "    nointerpolation float d : G11;\n"
    "};\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(i.t.y + i.a - 0.5, i.t.x + i.b - 0.5, i.c, i.d);\n"
    "}\n";

// v24: identical shape but the four scalars stay smooth — tells apart a
// flat-only mapping bug from a generic split-row (4 rows x mask 0x1) bug.
const char* kIntPsTextNoPadSmooth =
    "struct PSIn {\n"
    "    float4 pos : SV_Position;\n"
    "    noperspective float2 t : TEXY;\n"
    "    float a : G8; float b : G9; float c : G10; float d : G11;\n"
    "};\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(i.t.y + i.a - 0.5, i.t.x + i.b - 0.5, i.c, i.d);\n"
    "}\n";

// Reverse order: the packed scalars precede the vec2.
const char* kIntVsPackFirst =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut {\n"
    "    float4 pos : SV_POSITION;\n"
    "    float a : G8; float b : G9; float c : G10; float d : G11;\n"
    "    float2 t : TEXY;\n"
    "};\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.a = 0.25; o.b = 0.5; o.c = 0.75; o.d = 1.0;\n"
    "    o.t = float2(0.25, 0.75);\n"
    "    return o;\n"
    "}\n";

const char* kIntPsPackFirst =
    "struct PSIn {\n"
    "    float4 pos : SV_Position;\n"
    "    nointerpolation float a : G8;\n"
    "    nointerpolation float b : G9;\n"
    "    nointerpolation float c : G10;\n"
    "    nointerpolation float d : G11;\n"
    "    noperspective float2 t : TEXY;\n"
    "};\n"
    "float4 main(PSIn i) : SV_Target {\n"
    "    return float4(i.t.y + i.a - 0.5, i.t.x + i.b - 0.5, i.c, i.d);\n"
    "}\n";

const char* kIntVsDerived =
    "struct VSIn { float2 pos : POSITION; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float4 g : GLYPH; };\n"
    "VSOut main(VSIn i) {\n"
    "    VSOut o; o.pos = float4(i.pos, 0.0, 1.0);\n"
    "    o.g = float4(i.pos.x * 0.5 + 0.5, 0.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

constexpr int kIntSize = 256;

void write_bmp(const char* item, const SmallRead& r, int size) {
    char file[260];
    _snprintf_s(file, sizeof(file), _TRUNCATE, "C:\\Users\\USER\\ia_%s.bmp", item);
    FILE* f = nullptr;
    if (fopen_s(&f, file, "wb") != 0 || !f) return;
    const int row = size * 4;
    const unsigned int data_size = static_cast<unsigned int>(row * size);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER));
    fh.bfSize = fh.bfOffBits + data_size;
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = size;
    ih.biHeight = size;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = data_size;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (int y = size - 1; y >= 0; --y)
        fwrite(r.bytes.data() + static_cast<size_t>(y) * r.pitch,
               static_cast<size_t>(row), 1, f);
    fclose(f);
    out("MODE=%s stage=write_bmp item=%s file=%s\n", "int-attribs", item, file);
}

void reflect_signatures(const char* path, const char* name, ID3DBlob* vs_blob,
                        ID3DBlob* ps_blob) {    ID3DBlob* blobs[2] = {vs_blob, ps_blob};
    const char* which[2] = {"vs", "ps"};
    for (int b = 0; b < 2; ++b) {
        ComPtr<ID3D11ShaderReflection> refl;
        HRESULT hr = D3DReflect(blobs[b]->GetBufferPointer(), blobs[b]->GetBufferSize(),
                                __uuidof(ID3D11ShaderReflection),
                                reinterpret_cast<void**>(refl.GetAddressOf()));
        if (FAILED(hr)) {
            out("MODE=%s stage=reflect name=%s who=%s hr=0x%08lx\n", path, name, which[b],
                static_cast<unsigned long>(hr));
            continue;
        }
        D3D11_SHADER_DESC d{};
        refl->GetDesc(&d);
        out("MODE=%s stage=reflect name=%s who=%s inputs=%u outputs=%u\n", path, name,
            which[b], d.InputParameters, d.OutputParameters);
        for (UINT i = 0; i < d.InputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            if (SUCCEEDED(refl->GetInputParameterDesc(i, &p)))
                out("MODE=%s stage=reflect name=%s who=%s in[%u] sem=%s%u reg=%u comp=%u"
                    " mask=0x%x\n", path, name, which[b], i, p.SemanticName,
                    p.SemanticIndex, p.Register, p.ComponentType, p.Mask);
        }
        for (UINT i = 0; i < d.OutputParameters; ++i) {
            D3D11_SIGNATURE_PARAMETER_DESC p{};
            if (SUCCEEDED(refl->GetOutputParameterDesc(i, &p)))
                out("MODE=%s stage=reflect name=%s who=%s out[%u] sem=%s%u reg=%u comp=%u"
                    " mask=0x%x\n", path, name, which[b], i, p.SemanticName,
                    p.SemanticIndex, p.Register, p.ComponentType, p.Mask);
        }
    }
}

// Fullscreen quad, two triangles, y flipped in NDC is irrelevant here.
const float kIntPos6[] = {
    -1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f,
};

int run_int_attribs(bool warp, bool debug_layer) {
    const char* path = "int-attribs";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_pos_blob, vs_float_blob, vs_uint4_blob, vs_uint1_blob;
    ComPtr<ID3DBlob> ps_float_blob, ps_uint4_blob, ps_uint1_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "ia_vs_pos", kIntVsPos, "vs_5_0", "vs_5_0",
                            vs_pos_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_vs_float4", kIntVsFloat4, "vs_5_0", "vs_5_0",
                        vs_float_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_vs_uint4", kIntVsUint4, "vs_5_0", "vs_5_0",
                        vs_uint4_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_vs_uint1", kIntVsUint1, "vs_5_0", "vs_5_0",
                        vs_uint1_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_ps_float4", kIntPsFloat4, "ps_5_0", "ps_5_0",
                        ps_float_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_ps_uint4", kIntPsUint4, "ps_5_0", "ps_5_0",
                        ps_uint4_blob.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "ia_ps_uint1", kIntPsUint1, "ps_5_0", "ps_5_0",
                        ps_uint1_blob.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    struct Pair {
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
        ComPtr<ID3DBlob> vs_blob;
    };
    Pair float4_pair, uint4_pair, uint1_pair;
    auto make_pair = [&](const char* name, ID3DBlob* vs_blob, ID3DBlob* ps_blob,
                         Pair& pair) {
        pair.vs_blob = vs_blob;
        HRESULT h = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                                 vs_blob->GetBufferSize(), nullptr,
                                                 pair.vs.GetAddressOf());
        if (SUCCEEDED(h))
            h = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                            ps_blob->GetBufferSize(), nullptr,
                                            pair.ps.GetAddressOf());
        out("MODE=%s stage=create_shader_pair name=%s hr=0x%08lx\n", path, name,
            static_cast<unsigned long>(h));
        return SUCCEEDED(h);
    };
    if (!make_pair("float4", vs_float_blob.Get(), ps_float_blob.Get(), float4_pair) ||
        !make_pair("uint4", vs_uint4_blob.Get(), ps_uint4_blob.Get(), uint4_pair) ||
        !make_pair("uint1", vs_uint1_blob.Get(), ps_uint1_blob.Get(), uint1_pair)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kIntSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_failed\n", path);
        return 2;
    }

    int items = 0;
    int failed = 0;
    auto check_center = [&](const char* item, Pair& pair, const int expected[4]) {
        g.context->OMSetRenderTargets(0, nullptr, nullptr);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kIntSize, 4);
        ++items;
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const size_t off = static_cast<size_t>(kIntSize / 2) * back.pitch +
                           static_cast<size_t>(kIntSize / 2) * 4;
        const int got[4] = {back.bytes[off + 0], back.bytes[off + 1], back.bytes[off + 2],
                            back.bytes[off + 3]};
        auto sample = [&](int x, int* dst) {
            const size_t o = static_cast<size_t>(kIntSize / 2) * back.pitch +
                             static_cast<size_t>(x) * 4;
            dst[0] = back.bytes[o + 0];
            dst[1] = back.bytes[o + 1];
            dst[2] = back.bytes[o + 2];
            dst[3] = back.bytes[o + 3];
        };
        int s0[4], s64[4], s192[4], s255[4];
        sample(0, s0); sample(64, s64); sample(192, s192); sample(255, s255);
        out("MODE=%s ITEM=%s SAMPLES x0=%d,%d,%d,%d x64=%d,%d,%d,%d x128=%d,%d,%d,%d"
            " x192=%d,%d,%d,%d x255=%d,%d,%d,%d\n", path, item, s0[0], s0[1], s0[2], s0[3],
            s64[0], s64[1], s64[2], s64[3], got[0], got[1], got[2], got[3], s192[0],
            s192[1], s192[2], s192[3], s255[0], s255[1], s255[2], s255[3]);
        write_bmp(item, back, kIntSize);
        bool ok = true;
        for (int i = 0; i < 4; ++i) {
            if (abs(got[i] - expected[i]) > 1) ok = false;
        }
        out("MODE=%s ITEM=%s RESULT=%s got=%d,%d,%d,%d expected=%d,%d,%d,%d\n", path,
            item, ok ? "PASS" : "FAIL", got[0], got[1], got[2], got[3], expected[0],
            expected[1], expected[2], expected[3]);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
        (void)pair;
    };
    auto dump_grid = [&](const char* item) {
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kIntSize, 4);
        if (!back.ok) return;
        out("MODE=%s ITEM=%s GRID_BEGIN\n", path, item);
        for (int gy = 0; gy < 16; ++gy) {
            char line[17];
            const int y = 8 + gy * 16;
            for (int gx = 0; gx < 16; ++gx) {
                const int x = 8 + gx * 16;
                const size_t o = static_cast<size_t>(y) * back.pitch +
                                 static_cast<size_t>(x) * 4;
                line[gx] = "0123456789abcdef"[static_cast<int>(back.bytes[o + 2]) >> 4];
            }
            line[16] = 0;
            out("MODE=%s ITEM=%s GRID y=%d %s\n", path, item, y, line);
        }
        out("MODE=%s ITEM=%s GRID_END\n", path, item);
    };

    auto draw_quad = [&](Pair& pair, ComPtr<ID3D11InputLayout>& layout,
                         ID3D11Buffer* vb0, UINT stride0, ID3D11Buffer* vb1, UINT stride1,
                         bool instanced) {
        if (!small_pipeline(path, g, kIntSize, pair.vs.Get())) return false;
        const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        g.context->ClearRenderTargetView(rtv.Get(), magenta);
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        g.context->OMSetRenderTargets(1, rtvs, nullptr);
        g.context->IASetInputLayout(layout.Get());
        g.context->VSSetShader(pair.vs.Get(), nullptr, 0);
        g.context->PSSetShader(pair.ps.Get(), nullptr, 0);
        ID3D11Buffer* vbs[2] = {vb0, vb1};
        UINT strides[2] = {stride0, stride1};
        UINT offsets[2] = {0, 0};
        g.context->IASetVertexBuffers(0, vb1 ? 2 : 1, vbs, strides, offsets);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (instanced)
            g.context->DrawInstanced(6, 1, 0, 0);
        else
            g.context->Draw(6, 0);
        return true;
    };

    auto build_pair = [&](const char* name, const char* vs_src, const char* ps_src,
                          Pair& p) -> bool {
        ComPtr<ID3DBlob> vb, pb;
        const char* u = nullptr;
        HRESULT h = a8_compile(path, name, vs_src, "vs_5_0", "vs_5_0", vb.GetAddressOf(), &u);
        if (SUCCEEDED(h))
            h = a8_compile(path, name, ps_src, "ps_5_0", "ps_5_0", pb.GetAddressOf(), &u);
        if (SUCCEEDED(h)) {
            p.vs_blob = vb;
            h = g.device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(),
                                             nullptr, p.vs.GetAddressOf());
        }
        if (SUCCEEDED(h))
            h = g.device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(),
                                            nullptr, p.ps.GetAddressOf());
        out("MODE=%s stage=create_shader_pair name=%s hr=0x%08lx\n", path, name,
            static_cast<unsigned long>(h));
        if (SUCCEEDED(h)) reflect_signatures(path, name, vb.Get(), pb.Get());
        return SUCCEEDED(h);
    };

    // Case 0: clear only, no draw. If this is not magenta the clear itself is
    // not reaching the target and every later sample is suspect.
    {
        Pair p;
        if (!build_pair("clear_only", kIntVsPos, kIntPsConst, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=clear_only RESULT=FAIL reason=shader_failed\n", path);
        } else {
            small_pipeline(path, g, kIntSize, p.vs.Get());
            const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
            g.context->ClearRenderTargetView(rtv.Get(), magenta);
            const int expected[4] = {255, 0, 255, 255};
            check_center("clear_only", p, expected);
            dump_grid("clear_only");
        }
    }

    // Case A: constant black on a magenta clear; if the centre stays magenta the
    // quad never reached it, if it is black the draw and write mask work.
    {
        Pair p;
        if (!build_pair("pos_only", kIntVsPos, kIntPsConst, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=pos_only_black RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 0, 255};
                check_center("pos_only_black", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=pos_only_black RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case B: colour derived from POSITION only; proves the VS->PS varying path
    // with a single vertex element.
    {
        Pair p;
        if (!build_pair("pos_derived", kIntVsDerived, kIntPsFloat4, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=pos_derived RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("pos_derived", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=pos_derived RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case C: constant varying 0.5 -> 128; isolates the VS->PS link from any
    // attribute fetch beyond position.
    {
        Pair p;
        if (!build_pair("pos_const_varying", kIntVsConstVarying, kIntPsFloat4, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=pos_const_varying RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("pos_const_varying", p, expected);
                dump_grid("pos_const_varying");
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=pos_const_varying RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case D: standard TEXCOORD semantic, constant varying.
    {
        Pair p;
        if (!build_pair("texcoord_varying", kIntVsTexcoordVarying, kIntPsTexcoordVarying, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=texcoord_varying RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("texcoord_varying", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=texcoord_varying RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case E: standard COLOR semantic, constant varying.
    {
        Pair p;
        if (!build_pair("color_varying", kIntVsColorVarying, kIntPsColorVarying, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=color_varying RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("color_varying", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=color_varying RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case F: no varying at all, constant red; proves the write path.
    {
        Pair p;
        if (!build_pair("red_control", kIntVsPos, kIntPsRed, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=red_control RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 255, 255};
                check_center("red_control", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=red_control RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case G: SV_Position plus GLYPH in the PS, so both stages put the user
    // varying at register 1 (the D2D glyph shader shape).
    {
        Pair p;
        if (!build_pair("glyph_svpos", kIntVsConstVarying, kIntPsGlyphSvpos, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=glyph_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("glyph_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=glyph_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case H: same shape but the varying is noperspective.
    {
        Pair p;
        if (!build_pair("glyph_nop_svpos", kIntVsConstVarying, kIntPsNopGlyphSvpos, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=glyph_nop_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("glyph_nop_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=glyph_nop_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case I: SV_Position plus a flat uint varying, the second D2D interface
    // shape; checks flat integer delivery rather than interpolation.
    {
        Pair p;
        if (!build_pair("g16_svpos", kIntVsG16, kIntPsG16Svpos, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=g16_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 1, 255};
                check_center("g16_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=g16_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case J: flat demanded by the PS while the VS writes a smooth float; the
    // mismatch the real D2D shader pairs present on this driver.
    {
        Pair p;
        if (!build_pair("flat_mismatch", kIntVsConstVarying, kIntPsFlatGlyphSvpos, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=flat_mismatch RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 0, 128, 255};
                check_center("flat_mismatch", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=flat_mismatch RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case S1: scissor enabled with a rect covering the target; the center
    // must show the drawn red. D2D clips text batches through scissor rects.
    {
        Pair p;
        if (!build_pair("scissor_full", kIntVsPos, kIntPsRed, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=scissor_full RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            D3D11_RASTERIZER_DESC rd{};
            rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
            rd.ScissorEnable = TRUE; rd.DepthClipEnable = TRUE;
            ComPtr<ID3D11RasterizerState> rs;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) &&
                SUCCEEDED(g.device->CreateRasterizerState(&rd, rs.GetAddressOf()))) {
                if (!small_pipeline(path, g, kIntSize, p.vs.Get())) {
                    ++failed; ++g_failures;
                    out("MODE=%s ITEM=scissor_full RESULT=FAIL reason=pipeline\n", path);
                } else {
                    D3D11_RECT full = {0, 0, (LONG)kIntSize, (LONG)kIntSize};
                    g.context->RSSetState(rs.Get());
                    g.context->RSSetScissorRects(1, &full);
                    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                    g.context->ClearRenderTargetView(rtv.Get(), magenta);
                    ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
                    g.context->OMSetRenderTargets(1, rtvs, nullptr);
                    g.context->IASetInputLayout(layout.Get());
                    g.context->VSSetShader(p.vs.Get(), nullptr, 0);
                    g.context->PSSetShader(p.ps.Get(), nullptr, 0);
                    ID3D11Buffer* vbs[1] = {vb.Get()};
                    UINT strides[1] = {8}; UINT offs[1] = {0};
                    g.context->IASetVertexBuffers(0, 1, vbs, strides, offs);
                    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    g.context->Draw(6, 0);
                    const int expected[4] = {0, 0, 255, 255};
                    check_center("scissor_full", p, expected);
                }
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=scissor_full RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case S2: scissor restricted to a corner; the center must stay magenta.
    {
        Pair p;
        if (!build_pair("scissor_corner", kIntVsPos, kIntPsRed, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=scissor_corner RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            D3D11_RASTERIZER_DESC rd{};
            rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE;
            rd.ScissorEnable = TRUE; rd.DepthClipEnable = TRUE;
            ComPtr<ID3D11RasterizerState> rs;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) &&
                SUCCEEDED(g.device->CreateRasterizerState(&rd, rs.GetAddressOf()))) {
                if (!small_pipeline(path, g, kIntSize, p.vs.Get())) {
                    ++failed; ++g_failures;
                    out("MODE=%s ITEM=scissor_corner RESULT=FAIL reason=pipeline\n", path);
                } else {
                    D3D11_RECT corner = {0, 0, 8, 8};
                    g.context->RSSetState(rs.Get());
                    g.context->RSSetScissorRects(1, &corner);
                    const float magenta[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                    g.context->ClearRenderTargetView(rtv.Get(), magenta);
                    ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
                    g.context->OMSetRenderTargets(1, rtvs, nullptr);
                    g.context->IASetInputLayout(layout.Get());
                    g.context->VSSetShader(p.vs.Get(), nullptr, 0);
                    g.context->PSSetShader(p.ps.Get(), nullptr, 0);
                    ID3D11Buffer* vbs[1] = {vb.Get()};
                    UINT strides[1] = {8}; UINT offs[1] = {0};
                    g.context->IASetVertexBuffers(0, 1, vbs, strides, offs);
                    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    g.context->Draw(6, 0);
                    const int expected[4] = {255, 0, 255, 255};
                    check_center("scissor_corner", p, expected);
                }
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=scissor_corner RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case T: the text pair's exact varying shape, registers aligned
    // (SV_Position v0, vec2 v1, pad v2, four flat scalars packed at v3).
    {
        Pair p;
        if (!build_pair("text_shape", kIntVsTextShape, kIntPsTextShape, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=text_shape RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                // Reference value: fxc packs the VS struct leftovers into prior
                // registers (G8->o1.z ... G11->o2.y) while the PS starts a new
                // register for the group, and D3D11 routes by (register,
                // component) slot. Verified byte-identical on MS WARP x64,
                // NVIDIA x64, and this driver.
                const int expected[4] = {0, 191, 255, 0};
                check_center("text_shape", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=text_shape RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case U: per-instance attribute at slot 1 feeding a register-aligned
    // varying, the glyph instancing shape.
    {
        Pair p;
        if (!build_pair("perinst_svpos", kIntVsPerInst, kIntPsPerInst, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=perinst_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e[2] = {};
            e[0].SemanticName = "POSITION"; e[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[0].InputSlot = 0; e[0].AlignedByteOffset = 0;
            e[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            e[1].SemanticName = "GINST"; e[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            e[1].InputSlot = 1; e[1].AlignedByteOffset = 0;
            e[1].InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
            e[1].InstanceDataStepRate = 1;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(e, 2, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            static const float kInstData[4] = {0.25f, 0.5f, 0.75f, 1.0f};
            ComPtr<ID3D11Buffer> inst;
            ComPtr<ID3D11Buffer> pos;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, pos) &&
                create_buffer(path, g.device.Get(), kInstData, sizeof(kInstData),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, inst)) {
                draw_quad(p, layout, pos.Get(), 8, inst.Get(), 16, true);
                const int expected[4] = {191, 128, 64, 255};
                check_center("perinst_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=perinst_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case V: per-vertex float4 attribute feeding an aligned varying.
    {
        Pair p;
        if (!build_pair("attr4_svpos", kIntVsAttr4, kIntPsAttr4, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=attr4_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            static const float V[36] = {
                -1,-1, 0.25f,0.5f,0.75f,1.0f,   -1,1, 0.25f,0.5f,0.75f,1.0f,
                 1,-1, 0.25f,0.5f,0.75f,1.0f,    1,-1, 0.25f,0.5f,0.75f,1.0f,
                -1,1, 0.25f,0.5f,0.75f,1.0f,     1,1, 0.25f,0.5f,0.75f,1.0f,
            };
            D3D11_INPUT_ELEMENT_DESC e[2] = {};
            e[0].SemanticName = "POSITION"; e[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[0].InputSlot = 0; e[0].AlignedByteOffset = 0;
            e[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            e[1].SemanticName = "GINST"; e[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            e[1].InputSlot = 0; e[1].AlignedByteOffset = 8;
            e[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(e, 2, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), V, sizeof(V),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 24, nullptr, 0, false);
                const int expected[4] = {191, 128, 64, 255};
                check_center("attr4_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=attr4_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case W: per-vertex float2 attribute, aligned registers.
    {
        Pair p;
        if (!build_pair("attr2_svpos", kIntVsAttr2, kIntPsAttr2, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=attr2_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            static const float V[24] = {
                -1,-1, 0.25f,0.75f,  -1,1, 0.25f,0.75f,   1,-1, 0.25f,0.75f,
                 1,-1, 0.25f,0.75f,  -1,1, 0.25f,0.75f,   1,1, 0.25f,0.75f,
            };
            D3D11_INPUT_ELEMENT_DESC e[2] = {};
            e[0].SemanticName = "POSITION"; e[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[0].InputSlot = 0; e[0].AlignedByteOffset = 0;
            e[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            e[1].SemanticName = "GINST"; e[1].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[1].InputSlot = 0; e[1].AlignedByteOffset = 8;
            e[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(e, 2, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), V, sizeof(V),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 16, nullptr, 0, false);
                const int expected[4] = {0, 64, 191, 255};
                check_center("attr2_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=attr2_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case X: two separate float2 attributes in one buffer.
    {
        Pair p;
        if (!build_pair("attr2two_svpos", kIntVsAttr2Two, kIntPsAttr2, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=attr2two_svpos RESULT=FAIL reason=shader_failed\n", path);
        } else {
            static const float V[36] = {
                -1,-1, 0.75f,0.5f, 0.25f,0.25f,  -1,1, 0.75f,0.5f, 0.25f,0.25f,
                 1,-1, 0.75f,0.5f, 0.25f,0.25f,   1,-1, 0.75f,0.5f, 0.25f,0.25f,
                -1,1, 0.75f,0.5f, 0.25f,0.25f,    1,1, 0.75f,0.5f, 0.25f,0.25f,
            };
            D3D11_INPUT_ELEMENT_DESC e[3] = {};
            e[0].SemanticName = "POSITION"; e[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[0].InputSlot = 0; e[0].AlignedByteOffset = 0;
            e[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            e[1].SemanticName = "GA"; e[1].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[1].InputSlot = 0; e[1].AlignedByteOffset = 8;
            e[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            e[2].SemanticName = "GB"; e[2].Format = DXGI_FORMAT_R32G32_FLOAT;
            e[2].InputSlot = 0; e[2].AlignedByteOffset = 16;
            e[2].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(e, 3, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), V, sizeof(V),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 24, nullptr, 0, false);
                const int expected[4] = {0, 191, 64, 255};
                check_center("attr2two_svpos", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=attr2two_svpos RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Y: the text shape split — noperspective vec2 only.
    {
        Pair p;
        if (!build_pair("text_vec2", kIntVsTextVec2, kIntPsTextVec2, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=text_vec2 RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {0, 64, 191, 255};
                check_center("text_vec2", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=text_vec2 RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Z: the text shape split — four packed flat scalars only.
    {
        Pair p;
        if (!build_pair("text_flat4", kIntVsTextFlat4, kIntPsTextFlat4, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=text_flat4 RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {191, 128, 64, 255};
                check_center("text_flat4", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=text_flat4 RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Y2: minimal mixed-width repro, three inputs only.
    {
        Pair p;
        if (!build_pair("shift_check", kIntVsShiftCheck, kIntPsShiftCheck, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=shift_check RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {77, 51, 26, 102};
                check_center("shift_check", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=shift_check RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Y3: the real D2D glyph interface — no unused pad.
    {
        Pair p;
        if (!build_pair("text_nopad", kIntVsTextNoPad, kIntPsTextNoPad, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=text_nopad RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                // Reference value; see the text_shape note.
                const int expected[4] = {0, 191, 255, 0};
                check_center("text_nopad", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=text_nopad RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Y3b: identical to text_nopad but the scalars stay smooth.
    {
        Pair p;
        if (!build_pair("text_nopad_smooth", kIntVsTextNoPad, kIntPsTextNoPadSmooth, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=text_nopad_smooth RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                // Reference value; see the text_shape note.
                const int expected[4] = {0, 191, 255, 0};
                check_center("text_nopad_smooth", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=text_nopad_smooth RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case Y4: same varyings, scalars first.
    {
        Pair p;
        if (!build_pair("pack_first", kIntVsPackFirst, kIntPsPackFirst, p)) {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=pack_first RESULT=FAIL reason=shader_failed\n", path);
        } else {
            D3D11_INPUT_ELEMENT_DESC e{};
            e.SemanticName = "POSITION"; e.Format = DXGI_FORMAT_R32G32_FLOAT;
            e.InputSlot = 0; e.AlignedByteOffset = 0;
            e.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(&e, 1, p.vs_blob->GetBufferPointer(),
                                                    p.vs_blob->GetBufferSize(),
                                                    layout.GetAddressOf());
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) &&
                create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                              D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(p, layout, vb.Get(), 8, nullptr, 0, false);
                const int expected[4] = {191, 64, 128, 255};
                check_center("pack_first", p, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=pack_first RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case 1: float4 attribute control, both attributes in slot 0.
    {
        struct V { float pos[2]; float g[4]; };
        const float v = 99.0f / 255.0f, w = 42.0f / 255.0f, z = 7.0f / 255.0f;
        V data[6];
        for (int i = 0; i < 6; ++i) {
            data[i].pos[0] = kIntPos6[i * 2];
            data[i].pos[1] = kIntPos6[i * 2 + 1];
            data[i].g[0] = v; data[i].g[1] = w; data[i].g[2] = z; data[i].g[3] = 1.0f;
        }
        D3D11_INPUT_ELEMENT_DESC elems[2] = {};
        elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        elems[0].InputSlot = 0; elems[0].AlignedByteOffset = 0;
        elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        elems[1].SemanticName = "GLYPH"; elems[1].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        elems[1].InputSlot = 0; elems[1].AlignedByteOffset = 8;
        elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        ComPtr<ID3D11InputLayout> layout;
        HRESULT h = g.device->CreateInputLayout(elems, 2, float4_pair.vs_blob->GetBufferPointer(),
                                                float4_pair.vs_blob->GetBufferSize(),
                                                layout.GetAddressOf());
        out("MODE=%s stage=create_layout name=float4 hr=0x%08lx\n", path,
            static_cast<unsigned long>(h));
        ComPtr<ID3D11Buffer> vb;
        if (SUCCEEDED(h) && create_buffer(path, g.device.Get(), data, sizeof(data),
                                          D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
            draw_quad(float4_pair, layout, vb.Get(), sizeof(V), nullptr, 0, false);
            const int expected[4] = {7, 42, 99, 255};
            check_center("float4_control", float4_pair, expected);
            dump_grid("float4_control");
        } else {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=float4_control RESULT=FAIL reason=setup_failed\n", path);
        }
    }

    // Cases 2-4: uint4 attribute, one slot or two, per vertex or per instance.
    {
        struct VU { float pos[2]; unsigned int g[4]; };
        VU data[6];
        for (int i = 0; i < 6; ++i) {
            data[i].pos[0] = kIntPos6[i * 2];
            data[i].pos[1] = kIntPos6[i * 2 + 1];
            data[i].g[0] = 0x2A63u;  // low 99, high 42
            data[i].g[1] = 7u;
            data[i].g[2] = 3u;
            data[i].g[3] = 4u;
        }
        const int expected[4] = {7, 42, 99, 255};

        // 2: both attributes in slot 0, stride 24.
        {
            D3D11_INPUT_ELEMENT_DESC elems[2] = {};
            elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            elems[0].InputSlot = 0; elems[0].AlignedByteOffset = 0;
            elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            elems[1].SemanticName = "GLYPH";
            elems[1].Format = DXGI_FORMAT_R32G32B32A32_UINT;
            elems[1].InputSlot = 0; elems[1].AlignedByteOffset = 8;
            elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(
                elems, 2, uint4_pair.vs_blob->GetBufferPointer(),
                uint4_pair.vs_blob->GetBufferSize(), layout.GetAddressOf());
            out("MODE=%s stage=create_layout name=uint4_one_slot hr=0x%08lx\n", path,
                static_cast<unsigned long>(h));
            ComPtr<ID3D11Buffer> vb;
            if (SUCCEEDED(h) && create_buffer(path, g.device.Get(), data, sizeof(data),
                                              D3D11_BIND_VERTEX_BUFFER,
                                              D3D11_USAGE_DEFAULT, vb)) {
                draw_quad(uint4_pair, layout, vb.Get(), sizeof(VU), nullptr, 0, false);
                check_center("uint4_per_vertex", uint4_pair, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=uint4_per_vertex RESULT=FAIL reason=setup_failed\n", path);
            }
        }

        // 3: two slots, both per vertex.
        {
            D3D11_INPUT_ELEMENT_DESC elems[2] = {};
            elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            elems[0].InputSlot = 0; elems[0].AlignedByteOffset = 0;
            elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            elems[1].SemanticName = "GLYPH";
            elems[1].Format = DXGI_FORMAT_R32G32B32A32_UINT;
            elems[1].InputSlot = 1; elems[1].AlignedByteOffset = 0;
            elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(
                elems, 2, uint4_pair.vs_blob->GetBufferPointer(),
                uint4_pair.vs_blob->GetBufferSize(), layout.GetAddressOf());
            out("MODE=%s stage=create_layout name=uint4_two_slots hr=0x%08lx\n", path,
                static_cast<unsigned long>(h));
            ComPtr<ID3D11Buffer> pos, glyph;
            bool ok = SUCCEEDED(h) &&
                      create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                                    D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, pos);
            unsigned int glyphs[6 * 4];
            for (int i = 0; i < 6; ++i) {
                glyphs[i * 4 + 0] = 0x2A63u;
                glyphs[i * 4 + 1] = 7u;
                glyphs[i * 4 + 2] = 3u;
                glyphs[i * 4 + 3] = 4u;
            }
            ok = ok && create_buffer(path, g.device.Get(), glyphs, sizeof(glyphs),
                                     D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, glyph);
            if (ok) {
                draw_quad(uint4_pair, layout, pos.Get(), 8, glyph.Get(), 16, false);
                check_center("uint4_two_slots", uint4_pair, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=uint4_two_slots RESULT=FAIL reason=setup_failed\n", path);
            }
        }

        // 4: glyph data per instance, one instance.
        {
            D3D11_INPUT_ELEMENT_DESC elems[2] = {};
            elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
            elems[0].InputSlot = 0; elems[0].AlignedByteOffset = 0;
            elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
            elems[1].SemanticName = "GLYPH";
            elems[1].Format = DXGI_FORMAT_R32G32B32A32_UINT;
            elems[1].InputSlot = 1; elems[1].AlignedByteOffset = 0;
            elems[1].InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
            elems[1].InstanceDataStepRate = 1;
            ComPtr<ID3D11InputLayout> layout;
            HRESULT h = g.device->CreateInputLayout(
                elems, 2, uint4_pair.vs_blob->GetBufferPointer(),
                uint4_pair.vs_blob->GetBufferSize(), layout.GetAddressOf());
            out("MODE=%s stage=create_layout name=uint4_per_instance hr=0x%08lx\n", path,
                static_cast<unsigned long>(h));
            ComPtr<ID3D11Buffer> pos, glyph;
            const unsigned int gdata[4] = {0x2A63u, 7u, 3u, 4u};
            bool ok = SUCCEEDED(h) &&
                      create_buffer(path, g.device.Get(), kIntPos6, sizeof(kIntPos6),
                                    D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, pos);
            ok = ok && create_buffer(path, g.device.Get(), gdata, sizeof(gdata),
                                     D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, glyph);
            if (ok) {
                draw_quad(uint4_pair, layout, pos.Get(), 8, glyph.Get(), 16, true);
                check_center("uint4_per_instance", uint4_pair, expected);
            } else {
                ++failed; ++g_failures;
                out("MODE=%s ITEM=uint4_per_instance RESULT=FAIL reason=setup_failed\n", path);
            }
        }
    }

    // Case 5: R32_UINT attribute, 0x2A63 -> 99/42.
    {
        struct V16 { float pos[2]; unsigned int g; };
        V16 data[6];
        for (int i = 0; i < 6; ++i) {
            data[i].pos[0] = kIntPos6[i * 2];
            data[i].pos[1] = kIntPos6[i * 2 + 1];
            data[i].g = 0x2A63u;
            // no padding field
        }
        D3D11_INPUT_ELEMENT_DESC elems[2] = {};
        elems[0].SemanticName = "POSITION"; elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        elems[0].InputSlot = 0; elems[0].AlignedByteOffset = 0;
        elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        elems[1].SemanticName = "G16"; elems[1].Format = DXGI_FORMAT_R32_UINT;
        elems[1].InputSlot = 0; elems[1].AlignedByteOffset = 8;
        elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
        ComPtr<ID3D11InputLayout> layout;
        HRESULT h = g.device->CreateInputLayout(
            elems, 2, uint1_pair.vs_blob->GetBufferPointer(),
            uint1_pair.vs_blob->GetBufferSize(), layout.GetAddressOf());
        out("MODE=%s stage=create_layout name=r32_uint hr=0x%08lx\n", path,
            static_cast<unsigned long>(h));
        ComPtr<ID3D11Buffer> vb;
        if (SUCCEEDED(h) && create_buffer(path, g.device.Get(), data, sizeof(data),
                                          D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
            draw_quad(uint1_pair, layout, vb.Get(), sizeof(V16), nullptr, 0, false);
            const int expected[4] = {0, 42, 99, 255};
            check_center("r32_uint", uint1_pair, expected);
        } else {
            ++failed; ++g_failures;
            out("MODE=%s ITEM=r32_uint RESULT=FAIL reason=setup_failed\n", path);
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// srv-offset: a shader resource view whose first element is not element 0.
//
// Every earlier mode created its views at FirstElement 0 of a whole resource,
// so a driver could hand the shader the resource base and never translate a
// view-relative index without any probe noticing. D2D's glyph path does not
// stay at the base: the mask fetch is Load(int3(x,y,0)) into a large atlas, and
// a run of run data can be a Buffer view into the middle of a bigger upload.
//
// Three shapes are measured, each with its own draw and its own exact readback:
//   buffer FirstElement    a Buffer<uint> view that starts at element 7, so
//                          shader Load(0) must answer 1007, not 1000
//   MostDetailedMip        a Texture2D<uint> view whose mip 0 is mip 2 of the
//                          resource, so a Load must answer 300, not 100
//   atlas sub-rect         no view offset at all; the sub-range is only the
//                          Load coordinate, which is what the atlas really does
//                          (control: two fetches in one draw, inside the rect
//                          and outside it, so a dropped draw cannot pass)
//
// The values land in an R32_UINT target so the comparison is bit exact; a UNORM
// colour target would round and could hide an off-by-one.
// ---------------------------------------------------------------------------

constexpr int kSrvSize = 64;
constexpr UINT kSrvWords = 256;    // R32_UINT elements in the offset buffer
constexpr UINT kSrvFirst = 7;      // FirstElement of the offset view
constexpr UINT kSrvCount = 200;    // NumElements of the offset view
constexpr UINT kSrvBase = 1000;    // texel[i] = kSrvBase + i
constexpr int kSrvAtlasSize = 64;  // side of the control atlas
constexpr UINT kSrvAtlasIn = 777;  // value inside the atlas sub-rect

// The fullscreen quad is the same six-vertex SV_VertexID shape every geometry
// mode in this file uses: no input layout, no vertex buffer, culling off.
const char* kSrvVs =
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    VSOut o;\n"
    "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

// Buffer<uint> fetched at a literal index. The index is the only difference
// between the no-offset control and the offset case, so the source is built per
// case instead of being written out twice.
std::string srv_buffer_ps(UINT index) {
    std::string s = "Buffer<uint> gBuf : register(t0);\n";
    s += "uint4 main() : SV_Target {\n";
    s += "    return uint4(gBuf.Load(" + std::to_string(index) + "u), 0u, 0u, 0u);\n";
    s += "}\n";
    return s;
}

// Mip 0 of the *view*, which is mip 2 of the resource once MostDetailedMip
// reaches the shader. A view that ignored it would answer 100.
const char* kSrvPsMip =
    "Texture2D<uint> gTex : register(t0);\n"
    "uint4 main() : SV_Target {\n"
    "    return uint4(gTex.Load(int3(0, 0, 0)), 0u, 0u, 0u);\n"
    "}\n";

// The atlas shape: no view offset, the sub-range is only the coordinate, which
// is what a glyph atlas really does. Two fetches, two draws: an R32_UINT target
// keeps .x only, so two values cannot ride in one pixel. The outside fetch adds
// the tag so that "0" can never be a dropped draw, and a view that ignored the
// sub-rectangle answers tag + inside instead.
constexpr UINT kSrvAtlasTag = 1000;

std::string srv_atlas_ps(UINT x, UINT y) {
    std::string s = "Texture2D<uint> gTex : register(t0);\n";
    s += "uint4 main() : SV_Target {\n";
    s += "    return uint4(gTex.Load(int3(" + std::to_string(x) + ", " + std::to_string(y) +
         ", 0)) + " + std::to_string(kSrvAtlasTag) + "u, 0u, 0u, 0u);\n";
    s += "}\n";
    return s;
}

// Expected-value judge for a single uint channel.
//
// alt1/alt2 name the two wrong answers worth naming, so the log carries the
// verdict instead of leaving the reader to subtract offsets. A case whose
// readback equals the value a dropped view offset would produce reports that
// specific reason; anything else is a plain value_mismatch.
struct UintExpect {
    unsigned want = 0;
    unsigned alt1 = 0;
    const char* alt1_reason = nullptr;
    unsigned alt2 = 0;
    const char* alt2_reason = nullptr;
};

void srv_report_uint(const char* mode, const char* item, const char* extra, const SmallRead& r,
                     int size, const UintExpect& e) {
    unsigned lo = 0xFFFFFFFFu;
    unsigned hi = 0;
    int bad = 0;
    for (int y = 0; y < size; ++y) {
        const uint8_t* row = r.bytes.data() + static_cast<size_t>(y) * r.pitch;
        for (int x = 0; x < size; ++x) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            const unsigned v = static_cast<unsigned>(p[0]) |
                               (static_cast<unsigned>(p[1]) << 8) |
                               (static_cast<unsigned>(p[2]) << 16) |
                               (static_cast<unsigned>(p[3]) << 24);
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            if (v != e.want) ++bad;
        }
    }
    const char* reason = bad ? "value_mismatch" : "ok";
    const bool uniform = lo == hi;
    if (bad && uniform && e.alt1_reason && lo == e.alt1) reason = e.alt1_reason;
    if (bad && uniform && e.alt2_reason && lo == e.alt2) reason = e.alt2_reason;
    out("MODE=%s ITEM=%s%s RESULT=%s texels=%d mismatches=%d expected_uint=0x%08x"
        " actual_min_uint=0x%08x actual_max_uint=0x%08x reason=%s\n", mode, item, extra,
        bad ? "FAIL" : "PASS", size * size, bad, e.want, lo, hi, reason);
    if (bad) ++g_failures;
}

int run_srv_offset(bool warp, bool debug_layer) {
    const char* path = "srv-offset";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "srv_vs", kSrvVs, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used);
    ComPtr<ID3D11VertexShader> vs;
    if (SUCCEEDED(hr)) {
        hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                          vs_blob->GetBufferSize(), nullptr,
                                          vs.GetAddressOf());
        out("MODE=%s stage=create_vs hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=vs_setup_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kSrvSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    out("MODE=%s stage=create_rtv fmt=R32_UINT size=%d hr=0x%08lx\n", path, kSrvSize,
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    // --- resource 1: 256 x R32_UINT, texel[i] = 1000 + i -------------------
    std::vector<uint32_t> words(kSrvWords);
    for (UINT i = 0; i < kSrvWords; ++i) words[i] = kSrvBase + i;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = static_cast<UINT>(words.size() * sizeof(uint32_t));
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA buf_init{};
    buf_init.pSysMem = words.data();
    ComPtr<ID3D11Buffer> buf;
    hr = g.device->CreateBuffer(&bd, &buf_init, buf.GetAddressOf());
    out("MODE=%s stage=create_offset_buffer bytes=%u elements=%u texel0=%u texel255=%u"
        " hr=0x%08lx\n", path, bd.ByteWidth, kSrvWords, words[0], words[kSrvWords - 1],
        static_cast<unsigned long>(hr));

    ComPtr<ID3D11ShaderResourceView> srv_all, srv_off;
    if (SUCCEEDED(hr)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = kSrvWords;
        hr = g.device->CreateShaderResourceView(buf.Get(), &sd, srv_all.GetAddressOf());
        out("MODE=%s stage=create_srv view=buffer first_element=0 num_elements=%u"
            " hr=0x%08lx\n", path, kSrvWords, static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = kSrvFirst;
        sd.Buffer.NumElements = kSrvCount;
        hr = g.device->CreateShaderResourceView(buf.Get(), &sd, srv_off.GetAddressOf());
        out("MODE=%s stage=create_srv view=buffer first_element=%u num_elements=%u"
            " first_texel=%u hr=0x%08lx\n", path, kSrvFirst, kSrvCount, words[kSrvFirst],
            static_cast<unsigned long>(hr));
    }

    // --- resource 2: 4x4 R32_UINT, three mips, mip n holds 100*(n+1) ------
    uint32_t mip0[16], mip1[4], mip2[1];
    for (int i = 0; i < 16; ++i) mip0[i] = 100;
    for (int i = 0; i < 4; ++i) mip1[i] = 200;
    mip2[0] = 300;
    ComPtr<ID3D11Texture2D> mip_tex;
    ComPtr<ID3D11ShaderResourceView> srv_mip;
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = 4;
        td.Height = 4;
        td.MipLevels = 3;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA mips[3] = {};
        mips[0].pSysMem = mip0;
        mips[0].SysMemPitch = 4 * 4;
        mips[1].pSysMem = mip1;
        mips[1].SysMemPitch = 2 * 4;
        mips[2].pSysMem = mip2;
        mips[2].SysMemPitch = 1 * 4;
        hr = g.device->CreateTexture2D(&td, mips, mip_tex.GetAddressOf());
        out("MODE=%s stage=create_mip_texture size=4x4 mips=3 fmt=R32_UINT"
            " mip_values=100,200,300 hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 2;
        sd.Texture2D.MipLevels = 1;
        hr = g.device->CreateShaderResourceView(mip_tex.Get(), &sd, srv_mip.GetAddressOf());
        out("MODE=%s stage=create_srv view=texture2d most_detailed_mip=2 mip_levels=1"
            " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    }

    // --- resource 3: 64x64 R32_UINT atlas, only (16,16)-(47,47) is non-zero -
    std::vector<uint32_t> atlas(static_cast<size_t>(kSrvAtlasSize) * kSrvAtlasSize, 0);
    for (int y = 16; y < 48; ++y) {
        for (int x = 16; x < 48; ++x) {
            atlas[static_cast<size_t>(y) * kSrvAtlasSize + x] = kSrvAtlasIn;
        }
    }
    ComPtr<ID3D11Texture2D> atlas_tex;
    ComPtr<ID3D11ShaderResourceView> srv_atlas;
    if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kSrvAtlasSize;
        td.Height = kSrvAtlasSize;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = atlas.data();
        init.SysMemPitch = kSrvAtlasSize * 4;
        hr = g.device->CreateTexture2D(&td, &init, atlas_tex.GetAddressOf());
        out("MODE=%s stage=create_atlas size=%dx%d rect=16,16,47,47 inside_value=%u"
            " hr=0x%08lx\n", path, kSrvAtlasSize, kSrvAtlasSize, kSrvAtlasIn,
            static_cast<unsigned long>(hr));
    }
    if (SUCCEEDED(hr)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        hr = g.device->CreateShaderResourceView(atlas_tex.Get(), &sd,
                                                srv_atlas.GetAddressOf());
        out("MODE=%s stage=create_srv view=atlas most_detailed_mip=0 mip_levels=1"
            " hr=0x%08lx\n", path, static_cast<unsigned long>(hr));
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=resource_setup_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    int items = 0;
    int failed = 0;
    const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    // Compiles the PS, draws one fullscreen quad with `srv` bound at t0 and
    // hands the readback to `judge`. Every case clears the target first, so the
    // target state at the draw is always known.
    auto run_case = [&](const char* item, const char* ps_src, ID3D11ShaderResourceView* srv,
                        const char* extra, const UintExpect& e) {
        ++items;
        if (!small_pipeline(path, g, kSrvSize, vs.Get())) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=pipeline_failed\n", path, item);
            return;
        }
        ComPtr<ID3DBlob> ps_blob;
        const char* ps_used = nullptr;
        HRESULT ps_hr = a8_compile(path, item, ps_src, "ps_5_0", "ps_4_0",
                                   ps_blob.GetAddressOf(), &ps_used);
        if (SUCCEEDED(ps_hr)) {
            ComPtr<ID3D11PixelShader> ps;
            ps_hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                               ps_blob->GetBufferSize(), nullptr,
                                               ps.GetAddressOf());
            if (SUCCEEDED(ps_hr)) {
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->ClearRenderTargetView(rtv.Get(), clear);
                g.context->PSSetShader(ps.Get(), nullptr, 0);
                g.context->PSSetShaderResources(0, 1, &srv);
                g.context->Draw(6, 0);
                ID3D11ShaderResourceView* none = nullptr;
                g.context->PSSetShaderResources(0, 1, &none);
                g.context->OMSetRenderTargets(0, nullptr, nullptr);
                g.context->Flush();
            }
        }
        if (FAILED(ps_hr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=ps_setup_failed hr=0x%08lx\n", path,
                item, static_cast<unsigned long>(ps_hr));
            return;
        }
        const SmallRead back =
            small_read(path, g.context.Get(), tex.Get(), staging.Get(), kSrvSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const int before = g_failures;
        srv_report_uint(path, item, extra, back, kSrvSize, e);
        if (g_failures != before) ++failed;
    };

    // control: the same buffer with no view offset. If this fails the upload is
    // broken and neither offset item means anything.
    {
        const std::string src = srv_buffer_ps(0);
        UintExpect e;
        e.want = kSrvBase;
        run_case("buffer_load0_no_offset", src.c_str(), srv_all.Get(),
                 " view=whole first_element=0 num_elements=256 load_index=0", e);
    }
    // The offset view: Load(0) must answer element 7 of the buffer.
    {
        const std::string src = srv_buffer_ps(0);
        char extra[260];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " view=buffer first_element=%u num_elements=%u load_index=0"
                    " ignored_value=%u", kSrvFirst, kSrvCount, kSrvBase);
        UintExpect e;
        e.want = kSrvBase + kSrvFirst;
        e.alt1 = kSrvBase;
        e.alt1_reason = "srv_element_offset_ignored";
        run_case("buffer_load0_offset", src.c_str(), srv_off.Get(), extra, e);
    }
    {
        const std::string src = srv_buffer_ps(3);
        char extra[260];
        _snprintf_s(extra, sizeof(extra), _TRUNCATE,
                    " view=buffer first_element=%u num_elements=%u load_index=3"
                    " ignored_value=%u", kSrvFirst, kSrvCount, kSrvBase + 3);
        UintExpect e;
        e.want = kSrvBase + kSrvFirst + 3;
        e.alt1 = kSrvBase + 3;
        e.alt1_reason = "srv_element_offset_ignored";
        run_case("buffer_load3_offset", src.c_str(), srv_off.Get(), extra, e);
    }
    {
        UintExpect e;
        e.want = 300;
        e.alt1 = 100;
        e.alt1_reason = "srv_texture_mip_offset_ignored";
        run_case("texture_mip2_load", kSrvPsMip, srv_mip.Get(),
                 " view=texture2d most_detailed_mip=2 mip_levels=1 load_mip=0"
                 " ignored_value=100", e);
    }

    // --- the atlas control: two draws, one per side of the sub-rect --------
    {
        const std::string in_src = srv_atlas_ps(32, 32);
        UintExpect e;
        e.want = kSrvAtlasTag + kSrvAtlasIn;
        e.alt1 = kSrvAtlasTag;
        e.alt1_reason = "atlas_draw_dropped";
        run_case("atlas_subrect_inside", in_src.c_str(), srv_atlas.Get(),
                 " view=atlas most_detailed_mip=0 load=int3(32,32,0) rect=16,16,47,47"
                 " tag=1000 ignored_value=1000",
                 e);
    }
    {
        const std::string out_src = srv_atlas_ps(4, 4);
        UintExpect e;
        e.want = kSrvAtlasTag;
        e.alt1 = kSrvAtlasTag + kSrvAtlasIn;
        e.alt1_reason = "atlas_subrect_ignored";
        run_case("atlas_subrect_outside", out_src.c_str(), srv_atlas.Get(),
                 " view=atlas most_detailed_mip=0 load=int3(4,4,0) rect=16,16,47,47"
                 " tag=1000 ignored_value=1777",
                 e);
    }

    out("MODE=%s SUMMARY items=%d failed=%d driver=%s\n", path, items, failed,
        warp ? "warp" : "hardware");
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// cb-offset: constant-buffer binding at a non-zero FirstConstant.
//
// VSSetConstantBuffers1 binds a window into a bigger constant buffer, and the
// shader's cb0[0] is then the constant at FirstConstant. D2D's glyph shader
// takes its run data from exactly such a window. No earlier mode ever bound a
// constant buffer anywhere but 0, so a driver that dropped the window looked
// identical to a correct one.
//
// Two things the API contract forces, both of which shape this mode:
//   * FirstConstant and NumConstants must each be a multiple of 16, and
//     NumConstants must be in [0..4096]. A call with 8 and 4 is dropped by the
//     runtime before it reaches the driver, which would measure nothing, so the
//     window here is 16/16. The values are still told apart by slot: slot 0
//     reads 16 (not 0) once the window is honoured.
//   * An access outside [FirstConstant, FirstConstant+NumConstants) reads 0.
//     cb_num_constants_bound samples slot 20, outside a 16-wide window: 0 means
//     the window was enforced, 36 means only FirstConstant was applied and the
//     whole tail was still visible, 20 means neither was.
//
// The constants are filled with cb[i] = float4(i, i+0.25, i+0.5, i+0.75), so
// every slot carries its own index in .x and the correct answer is known
// without reading the shader. The VS forwards a literal slot as a varying and
// the PS writes it to an R32_UINT target, so the readback names the slot the VS
// actually read.
//
// The PS declares float4 pos : SV_POSITION before the varying on purpose: with
// the varying first it lands in v0 while the VS writes o1 and the item measures
// a register mismatch instead of the constant.
// ---------------------------------------------------------------------------

constexpr int kCbSize = 64;        // side of the 64x64 readback target
constexpr UINT kCbConstants = 64;  // float4 slots in the buffer (1024 bytes)
constexpr UINT kCbFirst = 16;      // FirstConstant: multiple of 16
constexpr UINT kCbCount = 16;      // NumConstants: multiple of 16

const char* kCbPsValue =
    "struct PSIn { float4 pos : SV_POSITION; float4 v : TEXCOORD0; };\n"
    "uint4 main(PSIn i) : SV_Target {\n"
    "    float f = i.v.x;\n"
    "    uint u = 0xFFFFFFFFu;\n"
    "    if (f >= 0.0 && f <= 4095.0) u = (uint)(f + 0.5);\n"
    "    return uint4(u, 0u, 0u, 0u);\n"
    "}\n";

const char* kCbPsWhite =
    "float4 main(float4 pos : SV_POSITION) : SV_Target {\n"
    "    return float4(1.0, 1.0, 1.0, 1.0);\n"
    "}\n";

// The slot is the only difference between the value cases, so the VS source is
// built per case. A literal index is deliberate: the compiler folds it into the
// constant load offset, which is the shape the glyph shader uses.
std::string cbv_value_vs(UINT index) {
    std::string s = "cbuffer Args : register(b0) { float4 c[64]; };\n";
    s += "struct VSOut { float4 pos : SV_POSITION; float4 v : TEXCOORD0; };\n";
    s += "VSOut main(uint id : SV_VertexID) {\n";
    s += "    float2 p = float2(float((id << 1) & 2u), float(id & 2u));\n";
    s += "    VSOut o;\n";
    s += "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n";
    s += "    o.v = c[" + std::to_string(index) + "];\n";
    s += "    return o;\n";
    s += "}\n";
    return s;
}

// The geometry control: cb0[0] is a translation and cb0[1] a scale, the way a
// glyph VS places its quad. With cb[0].x = 0 and cb[1].x = 1 the quad covers
// pixels 16..48 of a 64-wide target, so white at x=20 and clear at x=54 proves
// both slots were fetched from the positions they were written to; a constant
// buffer that never reached the VS would collapse the quad to zero width and
// leave no ink at all.
// The vertex order is the same (id<<1)&2 quad the rest of this file draws: six
// vertices whose two triangles are both non-degenerate.
const char* kCbGeomVs =
    "cbuffer Args : register(b0) { float4 c[64]; };\n"
    "struct VSOut { float4 pos : SV_POSITION; };\n"
    "VSOut main(uint id : SV_VertexID) {\n"
    "    float2 q = float2(float((id << 1) & 2u), float(id & 2u));\n"
    "    float x = q.x - 1.0;\n"
    "    float y = 1.0 - q.y;\n"
    "    VSOut o;\n"
    "    o.pos = float4(x * 0.5 * c[1].x + c[0].x, y, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n";

// Geometry judge: one sample inside the expected coverage, one outside it. Both
// are on the target's centre row, far from the covered/clear edge at x=32.
void cb_report_geometry(const char* path, const char* item, const SmallRead& back, int inside_x,
                        int outside_x, int y) {
    const size_t in_off =
        static_cast<size_t>(y) * back.pitch + static_cast<size_t>(inside_x) * 4;
    const size_t out_off =
        static_cast<size_t>(y) * back.pitch + static_cast<size_t>(outside_x) * 4;
    const int in_bgr[3] = {back.bytes[in_off + 0], back.bytes[in_off + 1],
                           back.bytes[in_off + 2]};
    const int out_bgr[3] = {back.bytes[out_off + 0], back.bytes[out_off + 1],
                            back.bytes[out_off + 2]};
    const int in_luma = (in_bgr[0] + in_bgr[1] + in_bgr[2]) / 3;
    const int out_luma = (out_bgr[0] + out_bgr[1] + out_bgr[2]) / 3;
    const bool inside_ok = in_luma >= 200;
    const bool outside_ok = out_luma <= 55;
    const bool ok = inside_ok && outside_ok;
    const char* reason =
        ok ? "ok" : (!inside_ok ? "expected_ink_but_missing" : "unexpected_ink");
    out("MODE=%s ITEM=%s RESULT=%s inside_x=%d inside_bgr=%d,%d,%d outside_x=%d"
        " outside_bgr=%d,%d,%d y=%d reason=%s\n", path, item, ok ? "PASS" : "FAIL", inside_x,
        in_bgr[0], in_bgr[1], in_bgr[2], outside_x, out_bgr[0], out_bgr[1], out_bgr[2], y,
        reason);
    if (!ok) ++g_failures;
}

int run_cb_offset(bool warp, bool debug_layer) {
    const char* path = "cb-offset";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    // VSSetConstantBuffers1 lives on ID3D11DeviceContext1 and needs the 11.1
    // runtime interface, which is present on Windows 8 and later regardless of
    // the device feature level. If the query fails the offset items are SKIP,
    // not PASS: a case that could not run is never counted as a success.
    ComPtr<ID3D11DeviceContext1> ctx1;
    const HRESULT hr_ctx1 = g.context.As(&ctx1);
    out("MODE=%s stage=query_context1 hr=0x%08lx available=%d feature_level=%s\n", path,
        static_cast<unsigned long>(hr_ctx1), SUCCEEDED(hr_ctx1) ? 1 : 0, fl_name(g.fl));

    std::vector<float> cbuf(static_cast<size_t>(kCbConstants) * 4);
    for (UINT i = 0; i < kCbConstants; ++i) {
        cbuf[i * 4 + 0] = static_cast<float>(i);
        cbuf[i * 4 + 1] = static_cast<float>(i) + 0.25f;
        cbuf[i * 4 + 2] = static_cast<float>(i) + 0.5f;
        cbuf[i * 4 + 3] = static_cast<float>(i) + 0.75f;
    }
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = static_cast<UINT>(cbuf.size() * sizeof(float));
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cb_init{};
    cb_init.pSysMem = cbuf.data();
    ComPtr<ID3D11Buffer> cb;
    HRESULT hr = g.device->CreateBuffer(&cbd, &cb_init, cb.GetAddressOf());
    out("MODE=%s stage=create_constant_buffer bytes=%u constants=%u c0x=%.2f c16x=%.2f"
        " c20x=%.2f c36x=%.2f hr=0x%08lx\n", path, cbd.ByteWidth, kCbConstants,
        static_cast<double>(cbuf[0]), static_cast<double>(cbuf[64]),
        static_cast<double>(cbuf[80]), static_cast<double>(cbuf[144]),
        static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=constant_buffer_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> geom_tex, geom_staging, val_tex, val_staging;
    ComPtr<ID3D11RenderTargetView> geom_rtv, val_rtv;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kCbSize,
                       D3D11_BIND_RENDER_TARGET, geom_tex, geom_staging) ||
        !small_texture(path, g.device.Get(), DXGI_FORMAT_R32_UINT, kCbSize,
                       D3D11_BIND_RENDER_TARGET, val_tex, val_staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    hr = g.device->CreateRenderTargetView(geom_tex.Get(), nullptr, geom_rtv.GetAddressOf());
    if (SUCCEEDED(hr))
        hr = g.device->CreateRenderTargetView(val_tex.Get(), nullptr, val_rtv.GetAddressOf());
    out("MODE=%s stage=create_rtv formats=BGRA8,R32_UINT size=%d hr=0x%08lx\n", path,
        kCbSize, static_cast<unsigned long>(hr));
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    int items = 0;
    int failed = 0;

    // The slot is cleared to NULL before every bind, so a previous case's window
    // can never be mistaken for this one's. VSSetConstantBuffers1 returns void:
    // a dropped call leaves no HRESULT anywhere, which is why the readback is
    // the only evidence these items accept.
    auto bind_cb = [&](bool windowed) -> bool {
        ID3D11Buffer* null_cb = nullptr;
        g.context->VSSetConstantBuffers(0, 1, &null_cb);
        ID3D11Buffer* cb_ptr = cb.Get();
        if (!windowed) {
            g.context->VSSetConstantBuffers(0, 1, &cb_ptr);
            return true;
        }
        if (!ctx1) return false;
        const UINT first = kCbFirst;
        const UINT count = kCbCount;
        ctx1->VSSetConstantBuffers1(0, 1, &cb_ptr, &first, &count);
        return true;
    };

    auto run_value_case = [&](const char* item, UINT shader_slot, const UintExpect& e,
                              const char* extra, bool windowed) {
        ++items;
        const std::string src = cbv_value_vs(shader_slot);
        ComPtr<ID3DBlob> vs_blob, ps_blob;
        const char* used = nullptr;
        HRESULT h = a8_compile(path, item, src.c_str(), "vs_5_0", "vs_4_0",
                              vs_blob.GetAddressOf(), &used);
        ComPtr<ID3D11VertexShader> vs;
        if (SUCCEEDED(h))
            h = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                             vs_blob->GetBufferSize(), nullptr,
                                             vs.GetAddressOf());
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(h))
            h = a8_compile(path, item, kCbPsValue, "ps_5_0", "ps_4_0",
                           ps_blob.GetAddressOf(), &used);
        if (SUCCEEDED(h))
            h = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                            ps_blob->GetBufferSize(), nullptr,
                                            ps.GetAddressOf());
        if (FAILED(h) || !small_pipeline(path, g, kCbSize, vs.Get())) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=shader_setup_failed hr=0x%08lx\n", path,
                item, static_cast<unsigned long>(h));
            return;
        }
        if (!bind_cb(windowed)) {
            out("MODE=%s ITEM=%s RESULT=SKIP reason=context1_unavailable\n", path, item);
            return;
        }
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g.context->OMSetRenderTargets(1, val_rtv.GetAddressOf(), nullptr);
        g.context->ClearRenderTargetView(val_rtv.Get(), clear);
        g.context->PSSetShader(ps.Get(), nullptr, 0);
        g.context->Draw(6, 0);
        ID3D11Buffer* null_cb = nullptr;
        g.context->VSSetConstantBuffers(0, 1, &null_cb);
        g.context->OMSetRenderTargets(0, nullptr, nullptr);
        g.context->Flush();
        const SmallRead back =
            small_read(path, g.context.Get(), val_tex.Get(), val_staging.Get(), kCbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        const int before = g_failures;
        srv_report_uint(path, item, extra, back, kCbSize, e);
        if (g_failures != before) ++failed;
    };

    // --- control 1: whole buffer, geometry placed by cb0[0] and cb0[1] -----
    {
        ++items;
        ComPtr<ID3DBlob> vs_blob, ps_blob;
        const char* used = nullptr;
        HRESULT h = a8_compile(path, "cb_full_geometry", kCbGeomVs, "vs_5_0", "vs_4_0",
                              vs_blob.GetAddressOf(), &used);
        ComPtr<ID3D11VertexShader> vs;
        if (SUCCEEDED(h))
            h = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                             vs_blob->GetBufferSize(), nullptr,
                                             vs.GetAddressOf());
        ComPtr<ID3D11PixelShader> ps;
        if (SUCCEEDED(h))
            h = a8_compile(path, "cb_full_geometry", kCbPsWhite, "ps_5_0", "ps_4_0",
                           ps_blob.GetAddressOf(), &used);
        if (SUCCEEDED(h))
            h = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                            ps_blob->GetBufferSize(), nullptr,
                                            ps.GetAddressOf());
        if (FAILED(h) || !small_pipeline(path, g, kCbSize, vs.Get())) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=cb_full_geometry RESULT=FAIL reason=shader_setup_failed"
                " hr=0x%08lx\n", path, static_cast<unsigned long>(h));
        } else {
            bind_cb(false);
            const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            g.context->OMSetRenderTargets(1, geom_rtv.GetAddressOf(), nullptr);
            g.context->ClearRenderTargetView(geom_rtv.Get(), black);
            g.context->PSSetShader(ps.Get(), nullptr, 0);
            g.context->Draw(6, 0);
            ID3D11Buffer* null_cb = nullptr;
            g.context->VSSetConstantBuffers(0, 1, &null_cb);
            g.context->OMSetRenderTargets(0, nullptr, nullptr);
            g.context->Flush();
            const SmallRead back = small_read(path, g.context.Get(), geom_tex.Get(),
                                              geom_staging.Get(), kCbSize, 4);
            if (!back.ok) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=cb_full_geometry RESULT=FAIL reason=map_read_failed\n",
                    path);
            } else {
                const int before = g_failures;
                cb_report_geometry(path, "cb_full_geometry", back, 20, 54, kCbSize / 2);
                if (g_failures != before) ++failed;
            }
        }
    }

    // --- control 2: whole buffer, exact value out of cb0[2] ---------------
    {
        UintExpect e;
        e.want = 2;
        e.alt1 = 0;
        e.alt1_reason = "constant_buffer_not_bound";
        run_value_case("cb_full_value", 2, e,
                       " binding=whole first_constant=0 shader_slot=2 ignored_value=0",
                       false);
    }

    // --- the window cases -------------------------------------------------
    {
        UintExpect e;
        e.want = kCbFirst;
        e.alt1 = 0;
        e.alt1_reason = "constant_buffer_first_constant_ignored";
        run_value_case("cb_first_const", 0, e,
                       " binding=window first_constant=16 num_constants=16 shader_slot=0"
                       " ignored_value=0",
                       true);
    }
    {
        UintExpect e;
        e.want = kCbFirst + 4;
        e.alt1 = 4;
        e.alt1_reason = "constant_buffer_first_constant_ignored";
        run_value_case("cb_first_const_plus_shader_offset", 4, e,
                       " binding=window first_constant=16 num_constants=16 shader_slot=4"
                       " ignored_value=4",
                       true);
    }
    {
        // Slot 20 is past the 16-wide window: the contract says 0. 36 means the
        // window start was applied but its length was not; 20 means neither was.
        // A 0 here is also what an unbound constant buffer answers, so this item
        // only means something together with cb_first_const, which fails on 0.
        UintExpect e;
        e.want = 0;
        e.alt1 = kCbFirst + 20;
        e.alt1_reason = "constant_buffer_num_constants_ignored";
        e.alt2 = 20;
        e.alt2_reason = "constant_buffer_first_constant_ignored";
        run_value_case("cb_num_constants_bound", 20, e,
                       " binding=window first_constant=16 num_constants=16 shader_slot=20"
                       " expect_out_of_window_zero alt_values=36,20",
                       true);
    }

    out("MODE=%s SUMMARY items=%d failed=%d driver=%s\n", path, items, failed,
        warp ? "warp" : "hardware");
    return failed ? 2 : 0;
}

// ---------------------------------------------------------------------------
// rt-mask: per-channel render target write masks (ClearType composition)
// ---------------------------------------------------------------------------
// Every earlier mode left RenderTargetWriteMask at ALL. The UMD draw trace of
// D2D shows blend states with mask 1, 2, 4 and 8: that is how ClearType
// coverage is composed, one colour channel per pass. A driver that ignores or
// misapplies the mask loses exactly those passes, so the mask axis is tested
// alone here: same quad, same shader, only the mask and the colour change.
const char* kMaskColorPsSource =
    "cbuffer C : register(b0) { float4 c; };\n"
    "float4 main() : SV_Target { return c; }\n";

int run_rt_mask(bool warp, bool debug_layer) {
    const char* path = "rt-mask";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "mask_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "mask_ps", kMaskColorPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    out("MODE=%s TRACE shaders vs=%s ps=%s\n", path, used_vs ? used_vs : "?",
        used_ps ? used_ps : "?");

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC pos_elem{};
    pos_elem.SemanticName = "POSITION";
    pos_elem.SemanticIndex = 0;
    pos_elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    pos_elem.InputSlot = 0;
    pos_elem.AlignedByteOffset = 0;
    pos_elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&pos_elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);

    ComPtr<ID3D11Buffer> vb, ib, cb;
    if (!create_buffer(path, g.device.Get(), kFullscreen4, sizeof(kFullscreen4),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdx6, sizeof(kIdx6),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(float) * 4,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8;
    const UINT offset = 0;
    g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
    g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    ID3D11Buffer* cbs = cb.Get();
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    auto make_mask = [&](UINT8 mask, ComPtr<ID3D11BlendState>& state) {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = FALSE;
        desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = mask;
        const HRESULT hr_state = g.device->CreateBlendState(&desc, state.GetAddressOf());
        out("MODE=%s stage=create_blend_state mask=0x%x hr=0x%08lx\n", path, mask,
            static_cast<unsigned long>(hr_state));
        return SUCCEEDED(hr_state);
    };
    ComPtr<ID3D11BlendState> bs_all, bs_rgb, bs_alpha, bs_r, bs_g, bs_b;
    if (!make_mask(D3D11_COLOR_WRITE_ENABLE_ALL, bs_all) || !make_mask(0x7, bs_rgb) ||
        !make_mask(0x8, bs_alpha) || !make_mask(0x1, bs_r) || !make_mask(0x2, bs_g) ||
        !make_mask(0x4, bs_b)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    auto set_color = [&](float r, float gv, float b, float a) {
        const float c[4] = {r, gv, b, a};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        memcpy(mapped.pData, c, sizeof(c));
        g.context->Unmap(cb.Get(), 0);
        return true;
    };
    auto sample = [&](const SmallRead& back, int x, int y, int rgba[4]) {
        const size_t o = static_cast<size_t>(y) * static_cast<size_t>(back.pitch) +
                         static_cast<size_t>(x) * 4u;
        rgba[0] = back.bytes[o + 2];
        rgba[1] = back.bytes[o + 1];
        rgba[2] = back.bytes[o + 0];
        rgba[3] = back.bytes[o + 3];
    };
    int items = 0;
    int failed = 0;
    auto report = [&](const char* item, const int want[4], const int got[4]) {
        const bool ok = std::abs(got[0] - want[0]) <= 2 && std::abs(got[1] - want[1]) <= 2 &&
                        std::abs(got[2] - want[2]) <= 2 && std::abs(got[3] - want[3]) <= 2;
        const char* reason = "ok";
        if (!ok) {
            if (got[0] == 255 && got[1] == 255 && got[2] == 255 && got[3] == 255)
                reason = "target_unchanged_clear_visible";
            else if (got[3] != want[3] && got[0] == want[0] && got[1] == want[1] &&
                     got[2] == want[2])
                reason = "alpha_channel_wrong";
            else
                reason = "channel_value_wrong";
        }
        out("MODE=%s ITEM=%s RESULT=%s want=%d,%d,%d,%d got=%d,%d,%d,%d reason=%s\n", path,
            item, ok ? "PASS" : "FAIL", want[0], want[1], want[2], want[3], got[0], got[1],
            got[2], got[3], reason);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };
    auto judge_point = [&](const char* item, int cr, int cg, int cbv, int ca,
                           ID3D11BlendState* state, float r, float gv, float b, float a,
                           const int want[4]) {
        ++items;
        const float clear4[4] = {cr / 255.0f, cg / 255.0f, cbv / 255.0f, ca / 255.0f};
        g.context->ClearRenderTargetView(rtv.Get(), clear4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->OMSetBlendState(state, nullptr, 0xffffffff);
        set_color(r, gv, b, a);
        g.context->DrawIndexed(6, 0, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        int got[4] = {0, 0, 0, 0};
        sample(back, kVbSize / 2, kVbSize / 2, got);
        report(item, want, got);
    };

    // A: mask ALL over a black target: every channel takes the shader value.
    {
        const int want_all[4] = {255, 255, 255, 255};
        judge_point("mask_all_channels", 0, 0, 0, 255, bs_all.Get(), 1.0f, 1.0f, 1.0f,
                    1.0f, want_all);
    }
    // B: mask RGB only: colour lands, alpha keeps the cleared 255.
    {
        const int want_rgb[4] = {0, 0, 0, 255};
        judge_point("mask_rgb_only_keeps_alpha", 255, 255, 255, 255, bs_rgb.Get(), 0.0f,
                    0.0f, 0.0f, 0.0f, want_rgb);
    }
    // C: mask alpha only: alpha takes the shader value, colour keeps the clear.
    {
        const int want_alpha[4] = {255, 255, 255, 0};
        judge_point("mask_alpha_only", 255, 255, 255, 255, bs_alpha.Get(), 0.0f, 0.0f,
                    0.0f, 0.0f, want_alpha);
    }
    // D/E/F: one channel each, the ClearType coverage write.
    {
        const int want_r[4] = {255, 0, 0, 255};
        judge_point("mask_r_only", 0, 0, 0, 255, bs_r.Get(), 1.0f, 0.0f, 0.0f, 1.0f,
                    want_r);
        const int want_g[4] = {0, 255, 0, 255};
        judge_point("mask_g_only", 0, 0, 0, 255, bs_g.Get(), 0.0f, 1.0f, 0.0f, 1.0f,
                    want_g);
        const int want_b[4] = {0, 0, 255, 255};
        judge_point("mask_b_only", 0, 0, 0, 255, bs_b.Get(), 0.0f, 0.0f, 1.0f, 1.0f,
                    want_b);
    }
    // G: three passes, one channel each, no Flush between them. This is the
    // exact ClearType composition shape: if any pass is dropped one channel
    // stays at the clear value and the white text pixel never forms.
    {
        ++items;
        const float black4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        g.context->ClearRenderTargetView(rtv.Get(), black4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->OMSetBlendState(bs_r.Get(), nullptr, 0xffffffff);
        set_color(1.0f, 0.0f, 0.0f, 1.0f);
        g.context->DrawIndexed(6, 0, 0);
        g.context->OMSetBlendState(bs_g.Get(), nullptr, 0xffffffff);
        set_color(0.0f, 1.0f, 0.0f, 1.0f);
        g.context->DrawIndexed(6, 0, 0);
        g.context->OMSetBlendState(bs_b.Get(), nullptr, 0xffffffff);
        set_color(0.0f, 0.0f, 1.0f, 1.0f);
        g.context->DrawIndexed(6, 0, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=cleartype_three_passes RESULT=FAIL reason=map_read_failed\n",
                path);
        } else {
            int got[4] = {0, 0, 0, 0};
            sample(back, kVbSize / 2, kVbSize / 2, got);
            const int want[4] = {255, 255, 255, 255};
            report("cleartype_three_passes", want, got);
        }
    }
    // H: two rectangles in one batch, each pass confined by a scissor and
    // writing a different channel. D2D separates glyph cells this way; losing
    // the second draw leaves its half at the clear colour.
    {
        ++items;
        ComPtr<ID3D11RasterizerState> raster_scissor;
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = TRUE;
        const HRESULT hr_rs =
            g.device->CreateRasterizerState(&rd, raster_scissor.GetAddressOf());
        out("MODE=%s stage=create_rasterizer_state scissor=on hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr_rs));
        const float black4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        g.context->ClearRenderTargetView(rtv.Get(), black4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->RSSetState(raster_scissor.Get());
        D3D11_RECT left{0, 0, kVbSize / 2, kVbSize};
        D3D11_RECT right{kVbSize / 2, 0, kVbSize, kVbSize};
        g.context->RSSetScissorRects(1, &left);
        g.context->OMSetBlendState(bs_r.Get(), nullptr, 0xffffffff);
        set_color(1.0f, 0.0f, 0.0f, 1.0f);
        g.context->DrawIndexed(6, 0, 0);
        g.context->RSSetScissorRects(1, &right);
        g.context->OMSetBlendState(bs_b.Get(), nullptr, 0xffffffff);
        set_color(0.0f, 0.0f, 1.0f, 1.0f);
        g.context->DrawIndexed(6, 0, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=two_scissor_masks RESULT=FAIL reason=map_read_failed\n",
                path);
        } else {
            int left_got[4] = {0, 0, 0, 0};
            int right_got[4] = {0, 0, 0, 0};
            sample(back, kVbSize / 4, kVbSize / 2, left_got);
            sample(back, kVbSize * 3 / 4, kVbSize / 2, right_got);
            const int left_want[4] = {255, 0, 0, 255};
            const int right_want[4] = {0, 0, 255, 255};
            report("two_scissor_masks_left", left_want, left_got);
            ++items;
            report("two_scissor_masks_right", right_want, right_got);
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// ---------------------------------------------------------------------------
// quad-many: non-indexed draws that carry more than one quad
// ---------------------------------------------------------------------------
// Every earlier multi-primitive case drew with an index buffer. The UMD draw
// trace of D2D shows the fill batches as plain Draw(12)/Draw(18): six vertices
// per rectangle, no index buffer, and a blend state change in between. The
// suite never issued a non-indexed draw of more than one quad, so that shape is
// tested here with three colour-coded thirds of the target.
const float kThirds6[] = {
    // quad 0 (red)
    -1.0f, -1.0f, -1.0f, 1.0f, -0.3333f, -1.0f,
    -0.3333f, -1.0f, -1.0f, 1.0f, -0.3333f, 1.0f,
    // quad 1 (green)
    -0.3333f, -1.0f, -0.3333f, 1.0f, 0.3333f, -1.0f,
    0.3333f, -1.0f, -0.3333f, 1.0f, 0.3333f, 1.0f,
    // quad 2 (blue)
    0.3333f, -1.0f, 0.3333f, 1.0f, 1.0f, -1.0f,
    1.0f, -1.0f, 0.3333f, 1.0f, 1.0f, 1.0f,
};

int run_quad_many(bool warp, bool debug_layer) {
    const char* path = "quad-many";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "qm_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "qm_ps", kMaskColorPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    out("MODE=%s TRACE shaders vs=%s ps=%s\n", path, used_vs ? used_vs : "?",
        used_ps ? used_ps : "?");

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC pos_elem{};
    pos_elem.SemanticName = "POSITION";
    pos_elem.SemanticIndex = 0;
    pos_elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    pos_elem.InputSlot = 0;
    pos_elem.AlignedByteOffset = 0;
    pos_elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&pos_elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ComPtr<ID3D11Buffer> vb_static, vb_dyn, cb;
    if (!create_buffer(path, g.device.Get(), kThirds6, sizeof(kThirds6),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_static) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(kThirds6),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(float) * 4,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8;
    const UINT offset = 0;
    ID3D11Buffer* cbs = cb.Get();
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    auto make_mask = [&](UINT8 mask, ComPtr<ID3D11BlendState>& state) {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = FALSE;
        desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = mask;
        return SUCCEEDED(g.device->CreateBlendState(&desc, state.GetAddressOf()));
    };
    ComPtr<ID3D11BlendState> bs_all, bs_rgb;
    if (!make_mask(D3D11_COLOR_WRITE_ENABLE_ALL, bs_all) || !make_mask(0x7, bs_rgb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    auto set_color = [&](float r, float gv, float b, float a) {
        const float c[4] = {r, gv, b, a};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        memcpy(mapped.pData, c, sizeof(c));
        g.context->Unmap(cb.Get(), 0);
        return true;
    };
    auto upload_dynamic = [&]() {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(vb_dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        memcpy(mapped.pData, kThirds6, sizeof(kThirds6));
        g.context->Unmap(vb_dyn.Get(), 0);
        return true;
    };

    int items = 0;
    int failed = 0;
    const float colors[3][4] = {{1.0f, 0.0f, 0.0f, 1.0f},
                                {0.0f, 1.0f, 0.0f, 1.0f},
                                {0.0f, 0.0f, 1.0f, 1.0f}};
    const int want[3][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    const int xs[3] = {kVbSize / 6, kVbSize / 2, kVbSize * 5 / 6};

    auto report_case = [&](const char* item, const SmallRead& back, int quads) {
        ++items;
        bool ok = true;
        int got[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
        for (int i = 0; i < quads; ++i) {
            const size_t o = static_cast<size_t>(kVbSize / 2) *
                                 static_cast<size_t>(back.pitch) +
                             static_cast<size_t>(xs[i]) * 4u;
            got[i][0] = back.bytes[o + 2];
            got[i][1] = back.bytes[o + 1];
            got[i][2] = back.bytes[o + 0];
            if (std::abs(got[i][0] - want[i][0]) > 2 || std::abs(got[i][1] - want[i][1]) > 2 ||
                std::abs(got[i][2] - want[i][2]) > 2)
                ok = false;
        }
        const char* reason = "ok";
        if (!ok) {
            if (got[1][0] == 0 && got[1][1] == 0 && got[1][2] == 0) reason = "quad1_lost";
            else if (got[2][0] == 0 && got[2][1] == 0 && got[2][2] == 0) reason = "quad2_lost";
            else if (got[0][0] == 0 && got[0][1] == 0 && got[0][2] == 0) reason = "quad0_lost";
            else reason = "channel_value_wrong";
        }
        out("MODE=%s ITEM=%s RESULT=%s quads=%d got0=%d,%d,%d got1=%d,%d,%d got2=%d,%d,%d"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", quads, got[0][0], got[0][1],
            got[0][2], got[1][0], got[1][1], got[1][2], got[2][0], got[2][1], got[2][2],
            reason);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    const float black4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    auto begin = [&]() {
        g.context->ClearRenderTargetView(rtv.Get(), black4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->OMSetBlendState(bs_all.Get(), nullptr, 0xffffffff);
    };
    auto read_back = [&]() {
        g.context->Flush();
        return small_read(path, g.context.Get(), tex.Get(), staging.Get(), kVbSize, 4);
    };

    // A: one non-indexed draw of 18 vertices, static buffer.
    {
        begin();
        g.context->IASetVertexBuffers(0, 1, vb_static.GetAddressOf(), &stride, &offset);
        set_color(colors[0][0], colors[0][1], colors[0][2], colors[0][3]);
        g.context->Draw(18, 0);
        const SmallRead back = read_back();
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=one_draw_18_static RESULT=FAIL reason=map_read_failed\n", path);
        } else {
            // One colour only: all three thirds must carry it, so the second
            // and third quad are detected by ink, not by their own colour.
            ++items;
            bool ok = true;
            for (int i = 0; i < 3; ++i) {
                const size_t o = static_cast<size_t>(kVbSize / 2) *
                                     static_cast<size_t>(back.pitch) +
                                 static_cast<size_t>(xs[i]) * 4u;
                if (back.bytes[o + 2] < 200) ok = false;
            }
            out("MODE=%s ITEM=one_draw_18_static RESULT=%s reason=%s\n", path,
                ok ? "PASS" : "FAIL", ok ? "ok" : "some_third_has_no_ink");
            if (!ok) {
                ++failed;
                ++g_failures;
            }
        }
    }

    // B: three non-indexed Draw(6, start) with per-quad colour.
    {
        begin();
        g.context->IASetVertexBuffers(0, 1, vb_static.GetAddressOf(), &stride, &offset);
        for (int i = 0; i < 3; ++i) {
            set_color(colors[i][0], colors[i][1], colors[i][2], colors[i][3]);
            g.context->Draw(6, static_cast<UINT>(i * 6));
        }
        const SmallRead back = read_back();
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=three_draws_start_vertex RESULT=FAIL reason=map_read_failed\n",
                path);
        } else {
            report_case("three_draws_start_vertex", back, 3);
        }
    }

    // C: one non-indexed draw of 12 vertices straight out of a dynamic buffer.
    {
        begin();
        if (!upload_dynamic()) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=one_draw_12_dynamic RESULT=FAIL reason=map_write_failed\n", path);
        } else {
            g.context->IASetVertexBuffers(0, 1, vb_dyn.GetAddressOf(), &stride, &offset);
            set_color(colors[0][0], colors[0][1], colors[0][2], colors[0][3]);
            g.context->Draw(12, 0);
            const SmallRead back = read_back();
            if (!back.ok) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=one_draw_12_dynamic RESULT=FAIL reason=map_read_failed\n",
                    path);
            } else {
                ++items;
                bool ok = true;
                for (int i = 0; i < 2; ++i) {
                    const size_t o = static_cast<size_t>(kVbSize / 2) *
                                         static_cast<size_t>(back.pitch) +
                                     static_cast<size_t>(xs[i]) * 4u;
                    if (back.bytes[o + 2] < 200) ok = false;
                }
                out("MODE=%s ITEM=one_draw_12_dynamic RESULT=%s reason=%s\n", path,
                    ok ? "PASS" : "FAIL", ok ? "ok" : "second_quad_has_no_ink");
                if (!ok) {
                    ++failed;
                    ++g_failures;
                }
            }
        }
    }

    // D: three non-indexed draws with a blend state change (mask F -> 7)
    // between them, which is the D2D rhythm seen in the UMD trace.
    {
        begin();
        g.context->IASetVertexBuffers(0, 1, vb_static.GetAddressOf(), &stride, &offset);
        for (int i = 0; i < 3; ++i) {
            g.context->OMSetBlendState(i % 2 ? bs_rgb.Get() : bs_all.Get(), nullptr,
                                       0xffffffff);
            set_color(colors[i][0], colors[i][1], colors[i][2], colors[i][3]);
            g.context->Draw(6, static_cast<UINT>(i * 6));
        }
        const SmallRead back = read_back();
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=three_draws_blend_change RESULT=FAIL reason=map_read_failed\n",
                path);
        } else {
            report_case("three_draws_blend_change", back, 3);
        }
    }

    auto check_ink = [&](const char* item, const SmallRead& back) {
        ++items;
        bool ok = back.ok;
        int got[3] = {0, 0, 0};
        for (int i = 0; i < 3 && ok; ++i) {
            const size_t o = static_cast<size_t>(kVbSize / 2) *
                                 static_cast<size_t>(back.pitch) +
                             static_cast<size_t>(xs[i]) * 4u;
            got[i] = back.bytes[o + 2];
            if (got[i] < 200) ok = false;
        }
        out("MODE=%s ITEM=%s RESULT=%s got_r=%d,%d,%d reason=%s\n", path, item,
            ok ? "PASS" : "FAIL", got[0], got[1], got[2],
            ok ? "ok" : "some_third_has_no_ink");
        if (!ok) { ++failed; ++g_failures; }
    };

    // F: the dynamic buffer is written only through Map(WRITE_NO_OVERWRITE),
    // never discarded. D2D writes its batch buffer exactly this way.
    {
        begin();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT mhr = g.context->Map(vb_dyn.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0,
                                     &mapped);
        if (FAILED(mhr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=nwo_only_write18 RESULT=FAIL reason=map_hr=0x%08lx\n",
                path, static_cast<unsigned long>(mhr));
        } else {
            memcpy(mapped.pData, kThirds6, sizeof(kThirds6));
            g.context->Unmap(vb_dyn.Get(), 0);
            g.context->IASetVertexBuffers(0, 1, vb_dyn.GetAddressOf(), &stride, &offset);
            set_color(1.0f, 1.0f, 1.0f, 1.0f);
            g.context->Draw(18, 0);
            check_ink("nwo_only_write18", read_back());
        }
    }

    // G: same write again, but the middle quad is moved right so a visible
    // update proves the second NO_OVERWRITE write reaches the GPU.
    {
        float moved[18] = {};
        memcpy(moved, kThirds6, sizeof(kThirds6));
        for (int v = 6; v < 12; ++v) moved[v * 2 + 0] += 0.30f;
        begin();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT mhr = g.context->Map(vb_dyn.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0,
                                     &mapped);
        if (FAILED(mhr)) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=nwo_rewrite_moved RESULT=FAIL reason=map_hr=0x%08lx\n",
                path, static_cast<unsigned long>(mhr));
        } else {
            memcpy(mapped.pData, moved, sizeof(moved));
            g.context->Unmap(vb_dyn.Get(), 0);
            g.context->IASetVertexBuffers(0, 1, vb_dyn.GetAddressOf(), &stride, &offset);
            set_color(1.0f, 1.0f, 1.0f, 1.0f);
            g.context->Draw(18, 0);
            const SmallRead back = read_back();
            ++items;
            const size_t o_old = static_cast<size_t>(kVbSize / 2) *
                                     static_cast<size_t>(back.pitch) +
                                 static_cast<size_t>(kVbSize / 2 - 8) * 4u;
            const bool ok = back.ok && back.bytes[o_old + 2] == 0;
            out("MODE=%s ITEM=nwo_rewrite_moved RESULT=%s old_pixel_r=%u reason=%s\n",
                path, ok ? "PASS" : "FAIL",
                back.ok ? static_cast<unsigned>(back.bytes[o_old + 2]) : 0u,
                ok ? "ok" : "old_position_still_inked");
            if (!ok) { ++failed; ++g_failures; }
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// ---------------------------------------------------------------------------
// aa-blend: the exact state combination D2D uses for an antialiased fill batch
// ---------------------------------------------------------------------------
// The UMD trace shows the failing batch as: blend enabled with
// SrcAlpha/InvSrcAlpha, RenderTargetWriteMask = 0x7 (alpha not written), a
// 12-byte vertex stride and one non-indexed Draw(12) for two rectangles.
// Earlier modes tested blending with mask ALL and masks with blending off, so
// this combination is tested here on its own.
int run_aa_blend(bool warp, bool debug_layer) {
    const char* path = "aa-blend";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "ab_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "ab_ps", kMaskColorPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC pos_elem{};
    pos_elem.SemanticName = "POSITION";
    pos_elem.SemanticIndex = 0;
    pos_elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    pos_elem.InputSlot = 0;
    pos_elem.AlignedByteOffset = 0;
    pos_elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&pos_elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ComPtr<ID3D11Buffer> vb, ib, cb;
    static const unsigned short kIdent12[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    // Only the first two thirds are drawn here: 12 vertices, no index buffer.
    if (!create_buffer(path, g.device.Get(), kThirds6, sizeof(kThirds6),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), kIdent12, sizeof(kIdent12),
                       D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_DEFAULT, ib) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(float) * 4,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8;
    const UINT offset = 0;
    ID3D11Buffer* cbs = cb.Get();
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    auto make_blend = [&](bool enable, UINT8 mask, ComPtr<ID3D11BlendState>& state) {
        D3D11_BLEND_DESC desc{};
        desc.RenderTarget[0].BlendEnable = enable ? TRUE : FALSE;
        desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        desc.RenderTarget[0].RenderTargetWriteMask = mask;
        const HRESULT hr_state = g.device->CreateBlendState(&desc, state.GetAddressOf());
        out("MODE=%s stage=create_blend_state enable=%d mask=0x%x hr=0x%08lx\n", path,
            enable ? 1 : 0, mask, static_cast<unsigned long>(hr_state));
        return SUCCEEDED(hr_state);
    };
    ComPtr<ID3D11BlendState> bs_off_f, bs_on_f, bs_on_7, bs_on_8;
    if (!make_blend(false, 0xf, bs_off_f) || !make_blend(true, 0xf, bs_on_f) ||
        !make_blend(true, 0x7, bs_on_7) || !make_blend(true, 0x8, bs_on_8)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    auto set_color = [&](float a) {
        const float c[4] = {0.0f, 0.0f, 0.0f, a};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        memcpy(mapped.pData, c, sizeof(c));
        g.context->Unmap(cb.Get(), 0);
        return true;
    };

    int items = 0;
    int failed = 0;
    const float white4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    auto judge = [&](const char* item, ID3D11BlendState* state, float alpha, bool indexed,
                     int draws) {
        ++items;
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->OMSetBlendState(state, nullptr, 0xffffffff);
        g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        set_color(alpha);
        if (indexed) {
            g.context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            if (draws == 1) {
                g.context->DrawIndexed(12, 0, 0);
            } else {
                g.context->DrawIndexed(6, 0, 0);
                g.context->DrawIndexed(6, 6, 0);
            }
        } else {
            g.context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
            if (draws == 1) {
                g.context->Draw(12, 0);
            } else {
                g.context->Draw(6, 0);
                g.context->Draw(6, 6);
            }
        }
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        // Left third and middle third: each must carry ink for its quad.
        auto dark_at = [&](int x) {
            const PixelStats s = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize,
                                         RECT{x - 8, kVbSize / 2 - 8, x + 8,
                                              kVbSize / 2 + 8});
            return s.dark;
        };
        const long long left = dark_at(kVbSize / 6);
        const long long mid = dark_at(kVbSize / 2);
        const bool ok = left > 100 && mid > 100;
        const char* reason = ok ? "ok" : (mid <= 100 ? "second_quad_lost" : "first_quad_lost");
        out("MODE=%s ITEM=%s RESULT=%s left_dark=%lld mid_dark=%lld alpha=%.2f indexed=%d"
            " draws=%d reason=%s\n", path, item, ok ? "PASS" : "FAIL", left, mid,
            static_cast<double>(alpha), indexed ? 1 : 0, draws, reason);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    judge("blend_off_mask_f_12verts", bs_off_f.Get(), 1.0f, false, 1);
    judge("blend_on_mask_f_12verts", bs_on_f.Get(), 1.0f, false, 1);
    judge("blend_on_mask_7_12verts", bs_on_7.Get(), 1.0f, false, 1);
    judge("blend_on_mask_7_half_alpha", bs_on_7.Get(), 0.5f, false, 1);
    judge("blend_on_mask_8_12verts", bs_on_8.Get(), 1.0f, false, 1);
    judge("blend_on_mask_7_two_draws", bs_on_7.Get(), 1.0f, false, 2);
    judge("blend_on_mask_7_indexed12", bs_on_7.Get(), 1.0f, true, 1);
    judge("blend_on_mask_f_indexed12", bs_on_f.Get(), 1.0f, true, 1);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// ---------------------------------------------------------------------------
// primid: does SV_PrimitiveID advance correctly inside one Draw(6N)?
// Two shapes: (a) colour comes from SV_PrimitiveID, (b) the quad's position is
// selected from a constant array by SV_PrimitiveID. A driver that collapses
// odd primitive ids onto 0 shows up either as wrong colours or as overlapping
// quads (ink only in the first third).
int run_primid(bool warp, bool debug_layer) {
    const char* path = "primid";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* vs_color_src =
        "struct VSIn { float2 pos : POSITION; };\n"
        "struct VSOut { float4 pos : SV_POSITION; };\n"
        "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f); return o; }\n";
    const char* ps_color_src =
        "float4 main(uint pid : SV_PrimitiveID) : SV_Target {\n"
        "    if (pid == 0) return float4(1.0f, 0.0f, 0.0f, 1.0f);\n"
        "    if (pid == 1) return float4(0.0f, 1.0f, 0.0f, 1.0f);\n"
        "    if (pid == 2) return float4(0.0f, 0.0f, 1.0f, 1.0f);\n"
        "    return float4(1.0f, 1.0f, 0.0f, 1.0f); }\n";

    const char* vs_rect_src =
        "cbuffer Slot : register(b0) { float4 rects[3]; };\n"
        "struct VSIn { float2 pos : POSITION; };\n"
        "struct VSOut { float4 pos : SV_POSITION; };\n"
        "VSOut main(VSIn i, uint pid : SV_PrimitiveID) {\n"
        "    float4 r = rects[min(pid, 2u)];\n"
        "    float2 corner = i.pos * 0.5f + 0.5f;\n"
        "    VSOut o; o.pos = float4(lerp(r.x, r.z, corner.x), lerp(r.y, r.w, corner.y), 0.0f, 1.0f);\n"
        "    return o; }\n";
    const char* ps_black_src =
        "float4 main() : SV_Target { return float4(0.0f, 0.0f, 0.0f, 1.0f); }\n";

    ComPtr<ID3DBlob> vs_c, ps_c, vs_r, ps_b;
    const char* used = nullptr;
    HRESULT hr = a8_compile(path, "pid_vs_color", vs_color_src, "vs_5_0", "vs_4_0",
                            vs_c.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "pid_ps_color", ps_color_src, "ps_5_0", "ps_4_0",
                        ps_c.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "pid_vs_rect", vs_rect_src, "vs_5_0", "vs_4_0",
                        vs_r.GetAddressOf(), &used);
    if (SUCCEEDED(hr))
        hr = a8_compile(path, "pid_ps_black", ps_black_src, "ps_5_0", "ps_4_0",
                        ps_b.GetAddressOf(), &used);
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11VertexShader> vsc, vsp;
    ComPtr<ID3D11PixelShader> psc, psp;
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(g.device->CreateVertexShader(vs_c->GetBufferPointer(), vs_c->GetBufferSize(),
                                            nullptr, vsc.GetAddressOf())) ||
        FAILED(g.device->CreatePixelShader(ps_c->GetBufferPointer(), ps_c->GetBufferSize(),
                                           nullptr, psc.GetAddressOf())) ||
        FAILED(g.device->CreateVertexShader(vs_r->GetBufferPointer(), vs_r->GetBufferSize(),
                                            nullptr, vsp.GetAddressOf())) ||
        FAILED(g.device->CreatePixelShader(ps_b->GetBufferPointer(), ps_b->GetBufferSize(),
                                           nullptr, psp.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed\n", path);
        return 2;
    }

    const D3D11_INPUT_ELEMENT_DESC elem = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
                                           D3D11_INPUT_PER_VERTEX_DATA, 0};
    ComPtr<ID3D11InputLayout> layout_c, layout_r;
    if (FAILED(g.device->CreateInputLayout(&elem, 1, vs_c->GetBufferPointer(),
                                           vs_c->GetBufferSize(), layout_c.GetAddressOf())) ||
        FAILED(g.device->CreateInputLayout(&elem, 1, vs_r->GetBufferPointer(),
                                           vs_r->GetBufferSize(), layout_r.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed\n", path);
        return 2;
    }

    const float rects[12] = {-1.0f, -1.0f, -1.0f / 3.0f, 1.0f,
                             -1.0f / 3.0f, -1.0f, 1.0f / 3.0f, 1.0f,
                             1.0f / 3.0f, -1.0f, 1.0f, 1.0f};
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(rects);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbdata{};
    cbdata.pSysMem = rects;
    if (FAILED(g.device->CreateBuffer(&cbd, &cbdata, cb.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=cb_create_failed\n", path);
        return 2;
    }

    // Unit quads in clip space: two triangles per quad, three quads per draw.
    float verts[18 * 2] = {};
    for (int q = 0; q < 3; ++q) {
        const float corners[12] = {-1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f,
                                   1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
        for (int v = 0; v < 6; ++v) {
            verts[(q * 6 + v) * 2 + 0] = corners[v * 2 + 0];
            verts[(q * 6 + v) * 2 + 1] = corners[v * 2 + 1];
        }
    }
    ComPtr<ID3D11Buffer> vb;
    if (!create_buffer(path, g.device.Get(), verts, 18 * 2 * 4, D3D11_BIND_VERTEX_BUFFER,
                       D3D11_USAGE_DEFAULT, vb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf()))) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed\n", path);
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vsc.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    const UINT stride = 8;
    const UINT offset = 0;
    const float white4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const int xs[3] = {kVbSize / 6, kVbSize / 2, kVbSize * 5 / 6};
    const int ys = kVbSize / 2;

    int items = 0;
    int failed = 0;
    const int want[3][3] = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}};
    auto sample = [&](const SmallRead& back, int third) {
        const size_t o = static_cast<size_t>(ys) * static_cast<size_t>(back.pitch) +
                         static_cast<size_t>(xs[third]) * 4u;
        float rgb[3];
        rgb[0] = static_cast<float>(back.bytes[o + 2]);
        rgb[1] = static_cast<float>(back.bytes[o + 1]);
        rgb[2] = static_cast<float>(back.bytes[o + 0]);
        return rgb;
    };

    // (a) colour by SV_PrimitiveID
    {
        ++items;
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->IASetInputLayout(layout_c.Get());
        g.context->VSSetShader(vsc.Get(), nullptr, 0);
        g.context->PSSetShader(psc.Get(), nullptr, 0);
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        g.context->Draw(18, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        bool ok = back.ok;
        int got[3][3] = {{-1, -1, -1}, {-1, -1, -1}, {-1, -1, -1}};
        for (int t = 0; t < 3 && ok; ++t) {
            const float* rgb = sample(back, t);
            for (int c = 0; c < 3; ++c) {
                got[t][c] = static_cast<int>(rgb[c]);
                if (std::abs(got[t][c] - want[t][c]) > 2) ok = false;
            }
        }
        out("MODE=%s ITEM=primid_color RESULT=%s got0=%d,%d,%d got1=%d,%d,%d got2=%d,%d,%d"
            " reason=%s\n", path, ok ? "PASS" : "FAIL", got[0][0], got[0][1], got[0][2],
            got[1][0], got[1][1], got[1][2], got[2][0], got[2][1], got[2][2],
            ok ? "ok" : "primitive_id_misreported");
        if (!ok) { ++failed; ++g_failures; }
    }

    // (b) quad position selected by SV_PrimitiveID
    {
        ++items;
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->IASetInputLayout(layout_r.Get());
        g.context->VSSetShader(vsp.Get(), nullptr, 0);
        g.context->PSSetShader(psp.Get(), nullptr, 0);
        g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
        g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        g.context->Draw(18, 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        bool ok = back.ok;
        int dark[3] = {-1, -1, -1};
        int rows[3] = {kVbSize / 2, kVbSize / 2, kVbSize / 2};
        for (int t = 0; t < 3 && ok; ++t) {
            int d = 0;
            for (int y = rows[t] - 8; y <= rows[t] + 8; ++y) {
                const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
                for (int x = xs[t] - 8; x <= xs[t] + 8; ++x) {
                    if (row[x * 4 + 0] < 128) ++d;
                }
            }
            dark[t] = d;
            if (d < 200) ok = false;
        }
        out("MODE=%s ITEM=primid_rect RESULT=%s dark0=%d dark1=%d dark2=%d reason=%s\n", path,
            ok ? "PASS" : "FAIL", dark[0], dark[1], dark[2],
            ok ? "ok" : "primitive_id_selects_wrong_rect");
        if (!ok) { ++failed; ++g_failures; }
    }

    // (c) rect selected by the per-vertex attribute, D2D's own pattern:
    //     degenerate positions + int2 tag carrying the rect index.
    {
        ++items;
        const char* vs_a_src =
            "cbuffer Slot : register(b0) { float4 rects[3]; };\n"
            "struct VSIn { float2 pos : POSITION; int2 sel : TEXCOORD0; };\n"
            "struct VSOut { float4 pos : SV_POSITION; };\n"
            "VSOut main(VSIn i) { float4 r = rects[i.sel.x];\n"
            "    float2 c = i.pos * 0.5f + 0.5f;\n"
            "    VSOut o; o.pos = float4(lerp(r.x, r.z, c.x), lerp(r.y, r.w, c.y), 0.0f, 1.0f);\n"
            "    return o; }\n";
        ComPtr<ID3DBlob> vs_a_blob;
        HRESULT hr = a8_compile(path, "pid_vs_attr", vs_a_src, "vs_5_0", "vs_4_0",
                                vs_a_blob.GetAddressOf(), &used);
        ComPtr<ID3D11VertexShader> vsa;
        ComPtr<ID3D11InputLayout> layout_a;
        bool ok = SUCCEEDED(hr);
        if (ok) {
            ok = SUCCEEDED(g.device->CreateVertexShader(
                vs_a_blob->GetBufferPointer(), vs_a_blob->GetBufferSize(), nullptr,
                vsa.GetAddressOf()));
        }
        D3D11_INPUT_ELEMENT_DESC ea[2] = {};
        ea[0].SemanticName = "POSITION";
        ea[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        ea[0].AlignedByteOffset = 0;
        ea[1].SemanticName = "TEXCOORD";
        ea[1].Format = DXGI_FORMAT_R16G16_SINT;
        ea[1].AlignedByteOffset = 8;
        if (ok) {
            ok = SUCCEEDED(g.device->CreateInputLayout(
                ea, 2, vs_a_blob->GetBufferPointer(), vs_a_blob->GetBufferSize(),
                layout_a.GetAddressOf()));
        }
        struct V12 {
            float x, y;
            short sel[2];
        };
        V12 dv[18] = {};
        for (int q = 0; q < 3; ++q) {
            const float corners[12] = {-1.0f, -1.0f, -1.0f, -1.0f, -1.0f, 1.0f,
                                       1.0f, -1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
            for (int v = 0; v < 6; ++v) {
                dv[q * 6 + v].x = corners[v * 2 + 0];
                dv[q * 6 + v].y = corners[v * 2 + 1];
                dv[q * 6 + v].sel[0] = static_cast<short>(q);
                dv[q * 6 + v].sel[1] = 0;
            }
        }
        ComPtr<ID3D11Buffer> vb2;
        if (ok) {
            ok = create_buffer(path, g.device.Get(), dv, sizeof(dv), D3D11_BIND_VERTEX_BUFFER,
                               D3D11_USAGE_DEFAULT, vb2);
        }
        if (!ok) {
            out("MODE=%s ITEM=attr_rect RESULT=FAIL reason=setup_failed\n", path);
            ++failed;
            ++g_failures;
        } else {
            const UINT stride12 = 12;
            g.context->ClearRenderTargetView(rtv.Get(), white4);
            g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            g.context->IASetInputLayout(layout_a.Get());
            g.context->VSSetShader(vsa.Get(), nullptr, 0);
            g.context->PSSetShader(psp.Get(), nullptr, 0);
            g.context->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
            g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g.context->IASetVertexBuffers(0, 1, vb2.GetAddressOf(), &stride12, &offset);
            g.context->Draw(18, 0);
            g.context->Flush();
            const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                              kVbSize, 4);
            bool ok2 = back.ok;
            int dark[3] = {-1, -1, -1};
            for (int t = 0; t < 3 && ok2; ++t) {
                int d = 0;
                for (int y = ys - 8; y <= ys + 8; ++y) {
                    const uint8_t* row = back.bytes.data() + static_cast<size_t>(y) * back.pitch;
                    for (int x = xs[t] - 8; x <= xs[t] + 8; ++x) {
                        if (row[x * 4 + 0] < 128) ++d;
                    }
                }
                dark[t] = d;
                if (d < 200) ok2 = false;
            }
            out("MODE=%s ITEM=attr_rect RESULT=%s dark0=%d dark1=%d dark2=%d reason=%s\n",
                path, ok2 ? "PASS" : "FAIL", dark[0], dark[1], dark[2],
                ok2 ? "ok" : "attribute_selects_wrong_rect");
            if (!ok2) { ++failed; ++g_failures; }
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// attr2: D2D's own vertex layout (stride 12, two per-vertex elements) with a
// pixel shader that colours by the second element, so a wrong fetch of that
// element shows up as a wrong colour instead of as missing ink.
int run_attr2(bool warp, bool debug_layer) {
    const char* path = "attr2";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    const char* vs_src =
        "struct VSIn { float2 pos : POSITION; int2 sel : TEXCOORD0; };\n"
        "struct VSOut { float4 pos : SV_POSITION; nointerpolation float2 sel : TAG; };\n"
        "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f);\n"
        "    o.sel = float2(i.sel); return o; }\n";
    const char* ps_src =
        "float4 main(float2 sel : TAG) : SV_Target {\n"
        "    return float4(sel.x * 0.25f, sel.y * 0.25f, 0.0f, 1.0f); }\n";

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "at2_vs", vs_src, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "at2_ps", ps_src, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    out("MODE=%s TRACE shaders vs=%s ps=%s\n", path, used_vs ? used_vs : "?",
        used_ps ? used_ps : "?");

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elems[2] = {};
    elems[0].SemanticName = "POSITION";
    elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
    elems[0].AlignedByteOffset = 0;
    elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    elems[1].SemanticName = "TEXCOORD";
    elems[1].SemanticIndex = 0;
    elems[1].Format = DXGI_FORMAT_R16G16_SINT;
    elems[1].AlignedByteOffset = 8;
    elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(elems, 2, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    // small_pipeline() installs its own input layout, so bind ours afterwards.
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    struct V12 {
        float x, y;
        short sel[2];
    };
    V12 verts[18] = {};
    for (int q = 0; q < 3; ++q) {
        const float x0 = -1.0f + static_cast<float>(q) * (2.0f / 3.0f);
        const float x1 = x0 + (2.0f / 3.0f);
        const float corners[12] = {x0, -1.0f, x0, 1.0f, x1, -1.0f,
                                   x1, -1.0f, x0, 1.0f, x1, 1.0f};
        for (int v = 0; v < 6; ++v) {
            verts[q * 6 + v].x = corners[v * 2 + 0];
            verts[q * 6 + v].y = corners[v * 2 + 1];
            verts[q * 6 + v].sel[0] = static_cast<short>(q);
            verts[q * 6 + v].sel[1] = 0;
        }
    }
    ComPtr<ID3D11Buffer> vb;
    if (!create_buffer(path, g.device.Get(), verts, sizeof(verts),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 12;
    const UINT offset = 0;
    const float white4[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    int items = 0;
    int failed = 0;
    const int xs3[3] = {kVbSize / 6, kVbSize / 2, kVbSize * 5 / 6};
    auto judge = [&](const char* item, int quads) {
        ++items;
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        g.context->Draw(static_cast<UINT>(quads * 6), 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        int got[3][3] = {{-1, -1, -1}, {-1, -1, -1}, {-1, -1, -1}};
        bool ok = back.ok;
        const int want[3][3] = {{0, 0, 0}, {64, 0, 0}, {128, 0, 0}};
        for (int i = 0; i < quads && i < 3 && back.ok; ++i) {
            const size_t o = static_cast<size_t>(kVbSize / 2) *
                                 static_cast<size_t>(back.pitch) +
                             static_cast<size_t>(xs3[i]) * 4u;
            got[i][0] = back.bytes[o + 2];
            got[i][1] = back.bytes[o + 1];
            got[i][2] = back.bytes[o + 0];
            for (int c = 0; c < 3; ++c) {
                if (std::abs(got[i][c] - want[i][c]) > 2) ok = false;
            }
        }
        out("MODE=%s ITEM=%s RESULT=%s quads=%d got0=%d,%d,%d got1=%d,%d,%d got2=%d,%d,%d"
            " reason=%s\n", path, item, ok ? "PASS" : "FAIL", quads, got[0][0], got[0][1],
            got[0][2], got[1][0], got[1][1], got[1][2], got[2][0], got[2][1], got[2][2],
            ok ? "ok" : "second_attribute_not_delivered");
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };
    // Same geometry, but the second element is R32_UINT instead of R16G16_SINT,
    // to separate "attribute not fetched at all" from "16-bit fetch broken".
    {
        const char* vs_u_src =
            "struct VSIn { float2 pos : POSITION; uint sel : TEXCOORD0; };\n"
            "struct VSOut { float4 pos : SV_POSITION; nointerpolation float sel : TAG; };\n"
            "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f);\n"
            "    o.sel = float(i.sel); return o; }\n";
        const char* ps_u_src =
            "float4 main(float sel : TAG) : SV_Target {\n"
            "    return float4(sel * 0.25f, 0.0f, 0.0f, 1.0f); }\n";
        ComPtr<ID3DBlob> vs_u_blob, ps_u_blob;
        const char* used_u = nullptr;
        HRESULT hr_u = a8_compile(path, "at2_vs_u32", vs_u_src, "vs_5_0", "vs_4_0",
                                  vs_u_blob.GetAddressOf(), &used_u);
        if (SUCCEEDED(hr_u)) {
            hr_u = a8_compile(path, "at2_ps_u32", ps_u_src, "ps_5_0", "ps_4_0",
                              ps_u_blob.GetAddressOf(), &used_u);
        }
        ComPtr<ID3D11VertexShader> vs_u;
        ComPtr<ID3D11PixelShader> ps_u;
        ComPtr<ID3D11InputLayout> layout_u;
        ComPtr<ID3D11Buffer> vb_u;
        bool ok_u = SUCCEEDED(hr_u);
        if (ok_u) {
            ok_u = SUCCEEDED(g.device->CreateVertexShader(
                vs_u_blob->GetBufferPointer(), vs_u_blob->GetBufferSize(), nullptr,
                vs_u.GetAddressOf()));
        }
        if (ok_u) {
            ok_u = SUCCEEDED(g.device->CreatePixelShader(
                ps_u_blob->GetBufferPointer(), ps_u_blob->GetBufferSize(), nullptr,
                ps_u.GetAddressOf()));
        }
        D3D11_INPUT_ELEMENT_DESC eu[2] = {};
        eu[0].SemanticName = "POSITION";
        eu[0].Format = DXGI_FORMAT_R32G32_FLOAT;
        eu[0].AlignedByteOffset = 0;
        eu[1].SemanticName = "TEXCOORD";
        eu[1].Format = DXGI_FORMAT_R32_UINT;
        eu[1].AlignedByteOffset = 8;
        if (ok_u) {
            ok_u = SUCCEEDED(g.device->CreateInputLayout(
                eu, 2, vs_u_blob->GetBufferPointer(), vs_u_blob->GetBufferSize(),
                layout_u.GetAddressOf()));
        }
        struct V12U {
            float x, y;
            unsigned tag;
        };
        V12U uv[18] = {};
        if (ok_u) {
            for (int q = 0; q < 3; ++q) {
                const float x0 = -1.0f + static_cast<float>(q) * (2.0f / 3.0f);
                const float x1 = x0 + (2.0f / 3.0f);
                const float corners[12] = {x0, -1.0f, x0, 1.0f, x1, -1.0f,
                                           x1, -1.0f, x0, 1.0f, x1, 1.0f};
                for (int v = 0; v < 6; ++v) {
                    uv[q * 6 + v].x = corners[v * 2 + 0];
                    uv[q * 6 + v].y = corners[v * 2 + 1];
                    uv[q * 6 + v].tag = static_cast<unsigned>(q);
                }
            }
            ok_u = create_buffer(path, g.device.Get(), uv, sizeof(uv),
                                 D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_u);
        }
        if (!ok_u) {
            out("MODE=%s ITEM=attr2_u32 RESULT=FAIL reason=setup_failed\n", path);
            ++items;
            ++failed;
            ++g_failures;
        } else {
            g.context->IASetInputLayout(layout_u.Get());
            g.context->VSSetShader(vs_u.Get(), nullptr, 0);
            g.context->PSSetShader(ps_u.Get(), nullptr, 0);
            for (int qi = 0; qi < 2; ++qi) {
                const int quads_u = qi == 0 ? 2 : 3;
                ++items;
                g.context->ClearRenderTargetView(rtv.Get(), white4);
                g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
                g.context->IASetVertexBuffers(0, 1, vb_u.GetAddressOf(), &stride, &offset);
                g.context->Draw(static_cast<UINT>(quads_u * 6), 0);
                g.context->Flush();
                const SmallRead back = small_read(path, g.context.Get(), tex.Get(),
                                                  staging.Get(), kVbSize, 4);
                bool okr = back.ok;
                int got_u[3] = {-1, -1, -1};
                for (int i = 0; i < quads_u && okr; ++i) {
                    const size_t o = static_cast<size_t>(kVbSize / 2) *
                                         static_cast<size_t>(back.pitch) +
                                     static_cast<size_t>(xs3[i]) * 4u;
                    got_u[i] = back.bytes[o + 2];
                    if (std::abs(got_u[i] - i * 64) > 3) okr = false;
                }
                out("MODE=%s ITEM=attr2_u32_draw%d RESULT=%s got0=%d got1=%d got2=%d"
                    " reason=%s\n", path, quads_u * 6, okr ? "PASS" : "FAIL", got_u[0],
                    got_u[1], got_u[2], okr ? "ok" : "u32_attribute_not_delivered");
                if (!okr) { ++failed; ++g_failures; }
            }
        }
    }

    // restore the R16G16_SINT pipeline after the u32 variant
    g.context->IASetInputLayout(layout.Get());
    g.context->VSSetShader(vs.Get(), nullptr, 0);
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    judge("attr2_draw12", 2);
    judge("attr2_draw18", 3);
    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// attr12: the exact vertex layout D2D binds for a fill batch
// ---------------------------------------------------------------------------
// The UMD trace of the failing batch reports stride 12 with two per-vertex
// elements: POSITION R32G32_FLOAT at offset 0 and a four-byte element at
// offset 8 whose DXGI format code is 38 (R16G16_SINT). Every earlier multi-quad
// case used stride 8 and a single element, so this layout is reproduced here:
// the second element selects the colour, which makes a wrong fetch of the
// second element visible as a wrong colour instead of as missing ink.
const char* kAttr12VsSource =
    "struct VSIn { float2 pos : POSITION; int2 sel : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 sel : TEXCOORD0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0f, 1.0f);\n"
    "    o.sel = float2(i.sel); return o; }\n"
    ;

// The second element travels to the pixel shader as a float so the case does
// not depend on integer varying interpolation rules.
const char* kAttr12PsSource =
    "float4 main(float2 sel : TEXCOORD0) : SV_Target {\n"
    "    return float4(sel.x * 0.25f, 0.0f, 0.0f, 1.0f);\n"
    "}\n"
    ;

int run_attr12(bool warp, bool debug_layer) {
    const char* path = "attr12";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "at12_vs", kAttr12VsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "at12_ps", kAttr12PsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    out("MODE=%s TRACE shaders vs=%s ps=%s\n", path, used_vs ? used_vs : "?",
        used_ps ? used_ps : "?");

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC elems[2] = {};
    elems[0].SemanticName = "POSITION";
    elems[0].Format = DXGI_FORMAT_R32G32_FLOAT;
    elems[0].AlignedByteOffset = 0;
    elems[0].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    elems[1].SemanticName = "TEXCOORD";
    elems[1].SemanticIndex = 0;
    elems[1].Format = DXGI_FORMAT_R16G16_SINT;
    elems[1].AlignedByteOffset = 8;
    elems[1].InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(elems, 2, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = 0x7;
    ComPtr<ID3D11BlendState> blend;
    hr = g.device->CreateBlendState(&bd, blend.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=blend_create_failed\n", path);
        return 2;
    }

    // 6 vertices per quad, 12 bytes per vertex: position (8) + int16x2 (4).
    struct Vertex {
        float x, y;
        short sel[2];
    };
    Vertex verts[18] = {};
    for (int q = 0; q < 3; ++q) {
        const float x0 = -1.0f + static_cast<float>(q) * 0.6667f;
        const float x1 = -1.0f + static_cast<float>(q + 1) * 0.6667f;
        const float pos6[12] = {x0, -1.0f, x0, 1.0f, x1, -1.0f,
                                x1, -1.0f, x0, 1.0f, x1, 1.0f};
        for (int v = 0; v < 6; ++v) {
            verts[q * 6 + v].x = pos6[v * 2 + 0];
            verts[q * 6 + v].y = pos6[v * 2 + 1];
            verts[q * 6 + v].sel[0] = static_cast<short>(q + 1);
            verts[q * 6 + v].sel[1] = 0;
        }
    }

    ComPtr<ID3D11Buffer> vb, vb_dyn;
    if (!create_buffer(path, g.device.Get(), verts, sizeof(verts),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(verts),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    const UINT stride = 12;
    const UINT offset = 0;

    int items = 0;
    int failed = 0;
    const float white4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    // sel 1/2/3 becomes R = 64/128/191 after the 0.25 scale in the shader.
    const int want_rgb[3][3] = {{64, 0, 0}, {128, 0, 0}, {191, 0, 0}};
    const int xs[3] = {kVbSize / 6, kVbSize / 2, kVbSize * 5 / 6};

    auto judge = [&](const char* item, int quads, bool use_blend, bool dynamic_upload) {
        ++items;
        ID3D11Buffer* buffer = vb.Get();
        if (dynamic_upload) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(g.context->Map(vb_dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                      &mapped))) {
                ++failed;
                ++g_failures;
                out("MODE=%s ITEM=%s RESULT=FAIL reason=map_write_failed\n", path, item);
                return;
            }
            memcpy(mapped.pData, verts, sizeof(verts));
            g.context->Unmap(vb_dyn.Get(), 0);
            buffer = vb_dyn.Get();
        }
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->OMSetBlendState(use_blend ? blend.Get() : nullptr, nullptr, 0xffffffff);
        g.context->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
        g.context->Draw(static_cast<UINT>(quads * 6), 0);
        g.context->Flush();
        const SmallRead back = small_read(path, g.context.Get(), tex.Get(), staging.Get(),
                                          kVbSize, 4);
        if (!back.ok) {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=%s RESULT=FAIL reason=map_read_failed\n", path, item);
            return;
        }
        bool ok = true;
        int got[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
        for (int i = 0; i < quads; ++i) {
            const size_t o = static_cast<size_t>(kVbSize / 2) *
                                 static_cast<size_t>(back.pitch) +
                             static_cast<size_t>(xs[i]) * 4u;
            got[i][0] = back.bytes[o + 2];
            got[i][1] = back.bytes[o + 1];
            got[i][2] = back.bytes[o + 0];
            if (std::abs(got[i][0] - want_rgb[i][0]) > 3)
                ok = false;
        }
        const char* reason = "ok";
        if (!ok) {
            if (quads > 1 && got[1][0] == 255 && got[1][1] == 255 && got[1][2] == 255)
                reason = "quad1_keeps_clear";
            else if (quads > 1 && got[1][0] <= 3)
                reason = "quad1_attr_read_as_zero";
            else
                reason = "quad_attr_value_wrong";
        }
        out("MODE=%s ITEM=%s RESULT=%s quads=%d got0=%d,%d,%d got1=%d,%d,%d got2=%d,%d,%d"
            " blend=%d dynamic=%d reason=%s\n", path, item, ok ? "PASS" : "FAIL", quads,
            got[0][0], got[0][1], got[0][2], got[1][0], got[1][1], got[1][2], got[2][0],
            got[2][1], got[2][2], use_blend ? 1 : 0, dynamic_upload ? 1 : 0, reason);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    judge("attr12_draw12_2quads", 2, false, false);
    judge("attr12_draw12_2quads_blend", 2, true, false);
    judge("attr12_draw18_3quads", 3, false, false);
    judge("attr12_draw18_3quads_blend", 3, true, false);
    judge("attr12_draw12_dynamic_blend", 2, true, true);
    judge("attr12_draw18_dynamic_blend", 3, true, true);

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

// ---------------------------------------------------------------------------
// vb-append: a batch vertex buffer filled by several Map calls
// ---------------------------------------------------------------------------
// D2D fills its batch buffer as primitives arrive and then issues a single
// Draw(6N), which means the buffer is written in pieces: the first piece with
// WRITE_DISCARD and the following ones with WRITE_NO_OVERWRITE at increasing
// offsets. Every multi-quad case so far uploaded the buffer in one go, so this
// append pattern is the last untested part of the D2D geometry path.
int run_vb_append(bool warp, bool debug_layer) {
    const char* path = "vb-append";
    Gpu g;
    if (!gpu_create(path, warp, debug_layer, g)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=gpu_create_failed\n", path);
        return 2;
    }
    gpu_adapter(path, g.device.Get());

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    const char* used_vs = nullptr;
    const char* used_ps = nullptr;
    HRESULT hr = a8_compile(path, "va_vs", kQuadVsSource, "vs_5_0", "vs_4_0",
                            vs_blob.GetAddressOf(), &used_vs);
    if (SUCCEEDED(hr)) {
        hr = a8_compile(path, "va_ps", kMaskColorPsSource, "ps_5_0", "ps_4_0",
                        ps_blob.GetAddressOf(), &used_ps);
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_compile_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    out("MODE=%s TRACE shaders vs=%s ps=%s\n", path, used_vs ? used_vs : "?",
        used_ps ? used_ps : "?");

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    hr = g.device->CreateVertexShader(vs_blob->GetBufferPointer(),
                                      vs_blob->GetBufferSize(), nullptr,
                                      vs.GetAddressOf());
    if (SUCCEEDED(hr)) {
        hr = g.device->CreatePixelShader(ps_blob->GetBufferPointer(),
                                         ps_blob->GetBufferSize(), nullptr,
                                         ps.GetAddressOf());
    }
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=shader_object_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    D3D11_INPUT_ELEMENT_DESC pos_elem{};
    pos_elem.SemanticName = "POSITION";
    pos_elem.SemanticIndex = 0;
    pos_elem.Format = DXGI_FORMAT_R32G32_FLOAT;
    pos_elem.InputSlot = 0;
    pos_elem.AlignedByteOffset = 0;
    pos_elem.InputSlotClass = D3D11_INPUT_PER_VERTEX_DATA;
    ComPtr<ID3D11InputLayout> layout;
    hr = g.device->CreateInputLayout(&pos_elem, 1, vs_blob->GetBufferPointer(),
                                     vs_blob->GetBufferSize(), layout.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=input_layout_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }

    ComPtr<ID3D11Texture2D> tex, staging;
    if (!small_texture(path, g.device.Get(), DXGI_FORMAT_B8G8R8A8_UNORM, kVbSize,
                       D3D11_BIND_RENDER_TARGET, tex, staging)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=target_create_failed\n", path);
        return 2;
    }
    ComPtr<ID3D11RenderTargetView> rtv;
    hr = g.device->CreateRenderTargetView(tex.Get(), nullptr, rtv.GetAddressOf());
    if (FAILED(hr)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=rtv_create_failed hr=0x%08lx\n", path,
            static_cast<unsigned long>(hr));
        return 2;
    }
    if (!small_pipeline(path, g, kVbSize, vs.Get())) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=state_create_failed\n", path);
        return 2;
    }
    g.context->IASetInputLayout(layout.Get());
    g.context->PSSetShader(ps.Get(), nullptr, 0);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const UINT stride = 8;
    const UINT offset = 0;
    const UINT quad_bytes = 6 * stride;

    ComPtr<ID3D11Buffer> vb_dyn, vb_default, cb;
    if (!create_buffer(path, g.device.Get(), nullptr, sizeof(kThirds6),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, vb_dyn) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(kThirds6),
                       D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, vb_default) ||
        !create_buffer(path, g.device.Get(), nullptr, sizeof(float) * 4,
                       D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, cb)) {
        ++g_failures;
        out("MODE=%s RESULT=FAIL reason=buffer_create_failed\n", path);
        return 2;
    }
    ID3D11Buffer* cbs = cb.Get();
    g.context->PSSetConstantBuffers(0, 1, &cbs);

    auto set_color = [&](const float* c) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return false;
        memcpy(mapped.pData, c, sizeof(float) * 4);
        g.context->Unmap(cb.Get(), 0);
        return true;
    };
    // Writes one quad into the dynamic buffer: first piece with WRITE_DISCARD,
    // every later piece with WRITE_NO_OVERWRITE at its own offset.
    auto append_quad = [&](int quad, bool first, D3D11_MAP mode) -> bool {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(g.context->Map(vb_dyn.Get(), 0, mode, 0, &mapped))) return false;
        BYTE* dst = static_cast<BYTE*>(mapped.pData) +
                    static_cast<size_t>(quad) * quad_bytes;
        memcpy(dst, kThirds6 + quad * 12, quad_bytes);
        g.context->Unmap(vb_dyn.Get(), 0);
        (void)first;
        return true;
    };
    auto update_quad = [&](int quad) -> bool {
        D3D11_BOX box{};
        box.left = static_cast<UINT>(quad * quad_bytes);
        box.right = box.left + quad_bytes;
        box.top = 0;
        box.bottom = 1;
        box.front = 0;
        box.back = 1;
        g.context->UpdateSubresource(vb_default.Get(), 0, &box, kThirds6 + quad * 12, 0, 0);
        return true;
    };

    int items = 0;
    int failed = 0;
    const float black4[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float white4[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const int xs[3] = {kVbSize / 6, kVbSize / 2, kVbSize * 5 / 6};

    auto judge = [&](const char* item, const SmallRead& back, int quads) {
        ++items;
        int dark[3] = {0, 0, 0};
        for (int i = 0; i < 3; ++i) {
            RECT r{kVbSize / 6 * i, kVbSize / 2 - 8, kVbSize / 6 * (i + 1),
                   kVbSize / 2 + 8};
            dark[i] = analyze(back.bytes.data(), back.pitch, kVbSize, kVbSize, r).dark;
        }
        bool ok = true;
        for (int i = 0; i < quads; ++i)
            if (dark[i] < 100) ok = false;
        const char* reason = "ok";
        if (!ok) {
            if (dark[1] < 100) reason = "quad1_lost";
            else if (dark[2] < 100) reason = "quad2_lost";
            else reason = "quad0_lost";
        }
        out("MODE=%s ITEM=%s RESULT=%s quads=%d dark0=%d dark1=%d dark2=%d reason=%s\n",
            path, item, ok ? "PASS" : "FAIL", quads, dark[0], dark[1], dark[2], reason);
        if (!ok) {
            ++failed;
            ++g_failures;
        }
    };

    auto begin = [&](ID3D11Buffer* vb) {
        g.context->ClearRenderTargetView(rtv.Get(), white4);
        g.context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        g.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
    };
    auto read_back = [&]() {
        g.context->Flush();
        return small_read(path, g.context.Get(), tex.Get(), staging.Get(), kVbSize, 4);
    };

    // A: two appends (DISCARD then NO_OVERWRITE) and one Draw(12).
    {
        begin(vb_dyn.Get());
        set_color(black4);
        append_quad(0, true, D3D11_MAP_WRITE_DISCARD);
        append_quad(1, false, D3D11_MAP_WRITE_NO_OVERWRITE);
        g.context->Draw(12, 0);
        const SmallRead back = read_back();
        if (back.ok) judge("append_nooverwrite_two_draw12", back, 2);
        else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=append_nooverwrite_two_draw12 RESULT=FAIL reason=map_read_failed\n",
                path);
        }
    }
    // B: three appends and one Draw(18).
    {
        begin(vb_dyn.Get());
        append_quad(0, true, D3D11_MAP_WRITE_DISCARD);
        append_quad(1, false, D3D11_MAP_WRITE_NO_OVERWRITE);
        append_quad(2, false, D3D11_MAP_WRITE_NO_OVERWRITE);
        g.context->Draw(18, 0);
        const SmallRead back = read_back();
        if (back.ok) judge("append_nooverwrite_three_draw18", back, 3);
        else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=append_nooverwrite_three_draw18 RESULT=FAIL reason=map_read_failed\n",
                path);
        }
    }
    // C: append, draw, append, draw — the non-batched shape.
    {
        begin(vb_dyn.Get());
        append_quad(0, true, D3D11_MAP_WRITE_DISCARD);
        g.context->Draw(6, 0);
        append_quad(1, false, D3D11_MAP_WRITE_NO_OVERWRITE);
        g.context->Draw(6, 6);
        const SmallRead back = read_back();
        if (back.ok) judge("append_nooverwrite_two_draws", back, 2);
        else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=append_nooverwrite_two_draws RESULT=FAIL reason=map_read_failed\n",
                path);
        }
    }
    // D: the same two pieces through UpdateSubresource on a DEFAULT buffer.
    {
        begin(vb_default.Get());
        update_quad(0);
        update_quad(1);
        g.context->Draw(12, 0);
        const SmallRead back = read_back();
        if (back.ok) judge("updatesubresource_two_draw12", back, 2);
        else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=updatesubresource_two_draw12 RESULT=FAIL reason=map_read_failed\n",
                path);
        }
    }
    // E: one DISCARD that writes both quads, as a control.
    {
        begin(vb_dyn.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(g.context->Map(vb_dyn.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
                                     &mapped))) {
            memcpy(mapped.pData, kThirds6, 12 * stride);
            g.context->Unmap(vb_dyn.Get(), 0);
        }
        g.context->Draw(12, 0);
        const SmallRead back = read_back();
        if (back.ok) judge("one_discard_two_draw12", back, 2);
        else {
            ++failed;
            ++g_failures;
            out("MODE=%s ITEM=one_discard_two_draw12 RESULT=FAIL reason=map_read_failed\n",
                path);
        }
    }

    out("MODE=%s SUMMARY items=%d failed=%d\n", path, items, failed);
    return failed ? 1 : 0;
}

int run_mode(const std::string& mode, bool warp, bool debug_layer) {
    if (mode == "a8-upload") return run_a8_upload(warp, debug_layer);
    if (mode == "rt-to-srv") return run_rt_to_srv(warp, debug_layer);
    if (mode == "d2d-aa-modes") return run_d2d_aa_modes(warp, debug_layer);
    if (mode == "text-paths") return run_text_paths(warp, debug_layer);
    if (mode == "clip-contract") return run_clip_contract(warp, debug_layer);
    if (mode == "mask-uint") return run_mask_uint(warp, debug_layer);
    if (mode == "dualsrc-blend") return run_dualsrc_blend(warp, debug_layer);
    if (mode == "coverage-probe") return run_coverage_probe(warp, debug_layer);
    if (mode == "interp-probe") return run_interp_probe(warp, debug_layer);
    if (mode == "coverage-mask") return run_coverage_mask(warp, debug_layer);
    if (mode == "caps-probe") return run_caps_probe(warp, debug_layer);
    if (mode == "channel-probe") return run_channel_probe(warp, debug_layer);
    if (mode == "forced-sample") return run_forced_sample(warp, debug_layer);
    if (mode == "msaa-aa") return run_msaa_aa(warp, debug_layer);
    if (mode == "geom-batch") return run_geom_batch(warp, debug_layer);
    if (mode == "dyn-append") return run_dyn_append(warp, debug_layer);
    if (mode == "aa-pipeline") return run_aa_pipeline(warp, debug_layer);
    if (mode == "state-per-draw") return run_state_per_draw(warp, debug_layer);
    if (mode == "rebind-per-draw") return run_rebind_per_draw(warp, debug_layer);
    if (mode == "texarray-mask") return run_texarray_mask(warp, debug_layer);
    if (mode == "discard-per-prim") return run_discard_per_prim(warp, debug_layer);
    if (mode == "deferred-per-prim") return run_deferred_per_prim(warp, debug_layer);
    if (mode == "cb-map-vs") return run_cb_map_vs(warp, debug_layer);
    if (mode == "atlas-hazard") return run_atlas_hazard(warp, debug_layer);
    if (mode == "color-trail") return run_color_trail(warp, debug_layer);
    if (mode == "blend-batch") return run_blend_batch(warp, debug_layer);
    if (mode == "cb-window-batch") return run_cb_window_batch(warp, debug_layer);
    if (mode == "cb-window-clean") return run_cb_window_clean(warp, debug_layer);
    if (mode == "stencil-batch") return run_stencil_batch(warp, debug_layer);
    if (mode == "dyn-rename") return run_dyn_rename(warp, debug_layer);
    if (mode == "vb-paths") return run_vb_paths(warp, debug_layer);
    if (mode == "mask-write-srv") return run_mask_write_srv(warp, debug_layer);
    if (mode == "uint-rt-matrix") return run_uint_rt_matrix(warp, debug_layer);
    if (mode == "uint-order") return run_uint_order(warp, debug_layer);
    if (mode == "uint-rt-extreme") return run_uint_rt_extreme(warp, debug_layer);
    if (mode == "typed-buffer-srv") return run_typed_buffer_srv(warp, debug_layer);
    if (mode == "upload-paths") return run_upload_paths(warp, debug_layer);
    if (mode == "mixed-fetch") return run_mixed_fetch(warp, debug_layer);
    if (mode == "int-attribs") return run_int_attribs(warp, debug_layer);
    if (mode == "srv-offset") return run_srv_offset(warp, debug_layer);
    if (mode == "cb-offset") return run_cb_offset(warp, debug_layer);
    if (mode == "rt-mask") return run_rt_mask(warp, debug_layer);
    if (mode == "quad-many") return run_quad_many(warp, debug_layer);
    if (mode == "aa-blend") return run_aa_blend(warp, debug_layer);
    if (mode == "primid") return run_primid(warp, debug_layer);
    if (mode == "attr2") return run_attr2(warp, debug_layer);
    if (mode == "attr12") return run_attr12(warp, debug_layer);
    if (mode == "vb-append") return run_vb_append(warp, debug_layer);
    if (mode == "d2d-batch") return run_d2d_batch(warp, debug_layer);
    if (mode == "first-text") return run_first_text(warp, debug_layer);
    if (mode == "atlas-in-batch") return run_atlas_in_batch(warp, debug_layer);
    if (mode == "first-instanced") return run_first_instanced(warp, debug_layer);
    if (mode == "inst-rect") return run_inst_rect(warp, debug_layer);
    if (mode == "d2d-primitives") return run_d2d_primitives(warp, debug_layer);
    if (mode == "dwrite-offscreen") return run_dwrite_offscreen(warp, debug_layer);
    if (mode == "bitmap-brush") return run_bitmap_brush(warp, debug_layer);
    if (mode == "a8-contract") return run_a8_contract(warp, debug_layer);
    if (mode == "drawline") return run_drawline(warp, debug_layer);
    out("MODE=%s RESULT=FAIL reason=unknown_mode\n", mode.c_str());
    return 2;
}

void usage() {
    out("usage: text_glyph_probe.exe [--driver hardware|warp] [--debug-layer]"
        " [--log PATH] [--self-test] [--mode NAME]...\n"
        "  no arguments      run d3d11_d2d (hardware) then gdi, print stats\n"
        "  --mode full       same as no arguments (default)\n"
        "  --mode d2d-primitives  geometry fill + 1px stroke + glyphs in one\n"
        "                    target and one readback, judged per item\n"
        "  --mode d2d-batch   how many primitives survive one BeginDraw/EndDraw\n"
        "                    pair: 2 fills, 3 fills, 2 batches, fill+text both ways\n"
        "  --mode dwrite-offscreen  glyphs under cleartype/grayscale/aliased,\n"
        "                    each on its own texture and readback\n"
        "  --mode bitmap-brush  1x1 known-colour bitmap brush + DrawBitmap,\n"
        "                    separates texture sampling from geometry\n"
        "  --mode a8-contract  A8_UNORM value contract: clear 0/255, PS 0.5 with and\n"
        "                    without blending, typed UAV store then SRV sample\n"
        "  --mode drawline   four long lines: 2px and 1px fully covered, 1px on a\n"
        "                    half-pixel row antialiased vs aliased, each on its own\n"
        "                    target; the half-pixel AA item is judged on non-white\n"
        "                    pixels, not on dark pixels\n"
        "  --mode a8-upload  UpdateSubresource {0,64,128,255} into 4x4 R8_UNORM and\n"
        "                    A8_UNORM, read the bytes back, then sample the same\n"
        "                    texture twice through the default SRV: PS replicates\n"
        "                    the channel into RGB, then PS forces XYZ to 0 and puts\n"
        "                    it in alpha (the (ZERO,ZERO,ZERO,R) shape; D3D11 SRVs\n"
        "                    carry no component mapping); unsupported format is SKIP\n"
        "  --mode rt-to-srv  one R8_UNORM as render target and SRV in one frame:\n"
        "                    PS 0.5 -> 128 in R8 -> sampled -> 128,128,128 in BGRA\n"
        "  --mode d2d-aa-modes  six D2D primitives, each on its own target: AA and\n"
        "                    aliased 1px stroke, AA triangle, AA ellipse, AA and\n"
        "                    aliased 1px half-pixel line\n"
        "  --mode text-paths  six glyph paths, each on its own target: solid and\n"
        "                    bitmap brush, aliased text, direct DrawGlyphRun, and a\n"
        "                    GRAYSCALE draw into ALPHA_MODE_IGNORE and PREMULTIPLIED\n"
        "  --mode clip-contract  clip(x-0.5) and discard with x=0.75/0.25 from a\n"
        "                    cbuffer, plus a ps_4_0 clip pair: the keep items must\n"
        "                    paint and the drop items must leave the target empty\n"
        "  --mode mask-uint  R32_UINT 256x256 mask: PS write and typed UAV store of\n"
        "                    0x00010001 read back exactly, then countbits/16 through\n"
        "                    a Texture2D<uint> Load and through eight uint SRVs\n"
        "                    selected from a cbuffer (expected about 32/255)\n"
        "  --mode dualsrc-blend  PS writes SV_Target0 opaque black and SV_Target1\n"
        "                    alpha 0.5; SRC1_ALPHA/INV_SRC1_ALPHA must give grey 128,\n"
        "                    SRC1_COLOR/INV_SRC1_COLOR white, SRC_ALPHA black\n"
        "  --mode forced-sample  D3D11 ForcedSampleCount 16 on a single sampled target;\n"
        "                    the PS writes countbits(SV_Coverage)/16, so a constant\n"
        "                    16/255 means the forced count never reached the rasterizer\n"
        "  --mode msaa-aa    2/4/8-sample targets resolved to one sample; a diagonal\n"
        "                    edge must show intermediates, or the resolve collapsed\n"
        "  --mode channel-probe  the same text layout with per-channel min, max and\n"
        "                    distinct counts, to see whether D2D put the coverage in\n"
        "                    alpha while RGB stayed flat\n"
        "  --mode caps-probe   every format and device capability D2D consults, so a\n"
        "                    capability that differs from the reference driver shows\n"
        "                    up before chasing the path it selects\n"
        "  --mode coverage-mask  D2D's own coverage formula end to end: an R32_UINT\n"
        "                    mask row with population counts 0..16, sampled with\n"
        "                    countbits(mask)/16 and clipped at 1/32; two output\n"
        "                    levels mean coverage is collapsed to on/off\n"
        "  --mode interp-probe  a real 0..1 gradient in a smooth varying, read back\n"
        "                    as a ramp; a constant result means interpolation, not\n"
        "                    blending or masking, flattens per-pixel coverage\n"
        "  --mode coverage-probe  the same premultiplied half-covered red blended\n"
        "                    with ONE/INV_SRC_ALPHA over a white and over a black\n"
        "                    clear; if both clears give the same pixels the blend\n"
        "                    never read the destination and no coverage can survive\n"
        "  --mode vb-paths   explicit vertex/index buffers, which no earlier mode\n"
        "                    used: static and dynamic vertex buffers, R16 and R32\n"
        "                    index buffers, two indexed ranges in one frame, and an\n"
        "                    instanced indexed draw; each case needs ink in the\n"
        "                    expected half of a 256x256 target\n"
        "  --mode mask-write-srv  R32_UINT mask PS write and Clear read back through\n"
        "                    an SRV countbits shader and through a direct map, on a\n"
        "                    texture with and without the UAV bind (RT|SRV vs\n"
        "                    RT|SRV|UAV); separates a lost PS write from a lost\n"
        "                    integer readback and from a dual-usage effect\n"
        "  --mode uint-order  R32_UINT: UAV store then PS draw, then PS draw then\n"
        "                    UAV store; the winning value separates a dropped draw\n"
        "                    from a clear that runs after the draw\n"
        "  --mode uint-rt-matrix  PS writes one known value into R32_UINT, R16_UINT,\n"
        "                    R8_UINT, RGBA32_UINT, R32_FLOAT and BGRA8 targets and\n"
        "                    the raw map bytes are compared, to separate an integer\n"
        "                    target failure from a rasterisation or format failure\n"
        "  --mode uint-rt-extreme  R32_UINT writes of 0x7FC00001 and 0xDEADBEEF and\n"
        "                    an RGBA32_UINT write of 0x80000001/0xFFFFFFFF/\n"
        "                    0x7FFFFFFF/0xDEADBEEF: none of those survive a float\n"
        "                    round trip, so a bit-exact readback proves the output\n"
        "                    really is integer; all zero confirms the write is\n"
        "                    dropped. An R32_FLOAT control writes the 0x7FC00001\n"
        "                    NaN bit pattern and reads the raw bytes back; WARP\n"
        "                    must be bit exact\n"
        "  --mode typed-buffer-srv  typed texel-buffer SRV fetch, the path the failing\n"
        "                    D2D shader uses: Buffer<uint>, StructuredBuffer<uint>,\n"
        "                    ByteAddressBuffer.Load and a Texture2D<uint>.Load\n"
        "                    control, all reading 0x00010001/0xDEADBEEF/\n"
        "                    0x7FC00001/0x12345678 plus 1..64 and storing asfloat\n"
        "                    into R32_FLOAT; a Buffer<float> control separates a\n"
        "                    uint problem from a buffer-view problem. Each case has\n"
        "                    its own buffer, SRV, draw and readback; the SRV desc\n"
        "                    and the staged initial-data check are printed, and\n"
        "                    WARP must be bit exact\n"
        "  --mode upload-paths  the upload half of the text path: four independent\n"
        "                    writes of a known 32x32 block into 64x64 resources,\n"
        "                    each followed by a fetch and an exact readback.\n"
        "                    texture_update_box clears a DEFAULT R8_UNORM target\n"
        "                    and UpdateSubresource a box at (4,4);\n"
        "                    texture_copy_box clears it and CopySubresourceRegion\n"
        "                    a 32x32 staging texture to (4,4); dynamic_buffer_map\n"
        "                    Map(WRITE_DISCARD)s 64 R32_UINT words and fetches them\n"
        "                    through a typed SRV into R32_FLOAT; dynamic_texture_map\n"
        "                    Map(WRITE_DISCARD)s the block into a DYNAMIC R8_UNORM\n"
        "                    texture and judges only the written block. Every item\n"
        "                    prints the stage/hr trail and expected/actual_min/\n"
        "                    actual_max/mismatches/all_zero; the texture cases also\n"
        "                    require the outside of the box to stay clear-zero\n"
        "  --mode mixed-fetch  one draw binds a Buffer<uint> at t0 and a\n"
        "                    Texture2D<float4> at t1, as the D2D text shader does\n"
        "                    (five buffer fetches, then a LUT fetch); buffer_only\n"
        "                    and texture_only are the controls, every case is\n"
        "                    judged by an exact centre-pixel readback\n"
        "  --mode int-attribs  integer vertex attributes forwarded as flat inputs,\n"
        "                    as the D2D text shader does: float4 control, uint4 in\n"
        "                    one slot, uint4 across two slots, uint4 per instance,\n"
        "                    and R16_UINT, each judged by the exact centre pixel\n"
        "  --mode srv-offset  resource views that do not start at element 0,\n"
        "                    the shape a glyph atlas and a run-data buffer use:\n"
        "                    a Buffer<uint> view at FirstElement 7 (Load(0) must\n"
        "                    be 1007, not 1000), a Texture2D<uint> view at\n"
        "                    MostDetailedMip 2 (must be 300, not 100), and a\n"
        "                    whole-resource control that fetches inside and\n"
        "                    outside an atlas sub-rect in one draw. Every value\n"
        "                    is compared bit exactly in an R32_UINT target\n"
        "  --mode cb-offset  a constant buffer bound as a window, as the glyph\n"
        "                    shader needs: VSSetConstantBuffers1 with\n"
        "                    FirstConstant 16 and NumConstants 16 (both must be\n"
        "                    multiples of 16, so 8/4 would be dropped by the\n"
        "                    runtime), plus a full-buffer geometry control and a\n"
        "                    full-buffer value control. cb0[0] must read slot 16,\n"
        "                    cb0[4] slot 20, and slot 20 (past the window) must\n"
        "                    read 0\n"
        "  --driver warp     control run through WARP; does not prove GPU support\n"
        "  --debug-layer     request D3D11 debug device (fails if SDK layer absent)\n"
        "  --log PATH        also append the same lines to PATH (truncating)\n"
        "  --self-test       CPU-only analyzer/pass-gate test; no device, no font\n"
        "exit 0 = all executed paths/items PASS; 2 = failure."
        " GUI/focus/screen untouched.\n"
        "mode items are judged by presence of the expected ink/colour, not by the\n"
        "full-mode text rule; a solid fill is expected to be all dark and one colour.\n");
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    bool warp = false;
    bool debug_layer = false;
    bool self_test = false;
    bool full = false;
    bool saw_mode = false;
    std::wstring log_path;
    std::vector<std::string> modes;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--self-test") {
            self_test = true;
        } else if (arg == L"--debug-layer") {
            debug_layer = true;
        } else if (arg == L"--mode" && i + 1 < argc) {
            const std::wstring value = argv[++i];
            saw_mode = true;
            if (value == L"full") {
                full = true;
            } else if (value == L"d2d-primitives") {
                modes.push_back("d2d-primitives");
            } else if (value == L"d2d-batch") {
                modes.push_back("d2d-batch");
            } else if (value == L"first-text") {
                modes.push_back("first-text");
            } else if (value == L"atlas-in-batch") {
                modes.push_back("atlas-in-batch");
            } else if (value == L"first-instanced") {
                modes.push_back("first-instanced");
            } else if (value == L"inst-rect") {
                modes.push_back("inst-rect");
            } else if (value == L"dwrite-offscreen") {
                modes.push_back("dwrite-offscreen");
            } else if (value == L"bitmap-brush") {
                modes.push_back("bitmap-brush");
            } else if (value == L"a8-contract") {
                modes.push_back("a8-contract");
            } else if (value == L"drawline") {
                modes.push_back("drawline");
            } else if (value == L"a8-upload") {
                modes.push_back("a8-upload");
            } else if (value == L"rt-to-srv") {
                modes.push_back("rt-to-srv");
            } else if (value == L"d2d-aa-modes") {
                modes.push_back("d2d-aa-modes");
            } else if (value == L"text-paths") {
                modes.push_back("text-paths");
            } else if (value == L"clip-contract") {
                modes.push_back("clip-contract");
            } else if (value == L"mask-uint") {
                modes.push_back("mask-uint");
            } else if (value == L"dualsrc-blend") {
                modes.push_back("dualsrc-blend");
            } else if (value == L"coverage-probe") {
                modes.push_back("coverage-probe");
            } else if (value == L"interp-probe") {
                modes.push_back("interp-probe");
            } else if (value == L"caps-probe") {
                modes.push_back("caps-probe");
            } else if (value == L"channel-probe") {
                modes.push_back("channel-probe");
            } else if (value == L"forced-sample") {
                modes.push_back("forced-sample");
            } else if (value == L"msaa-aa") {
                modes.push_back("msaa-aa");
            } else if (value == L"coverage-mask") {
                modes.push_back("coverage-mask");
            } else if (value == L"geom-batch") {
                modes.push_back("geom-batch");
            } else if (value == L"dyn-append") {
                modes.push_back("dyn-append");
            } else if (value == L"aa-pipeline") {
                modes.push_back("aa-pipeline");
            } else if (value == L"state-per-draw") {
                modes.push_back("state-per-draw");
            } else if (value == L"rebind-per-draw") {
                modes.push_back("rebind-per-draw");
            } else if (value == L"texarray-mask") {
                modes.push_back("texarray-mask");
            } else if (value == L"discard-per-prim") {
                modes.push_back("discard-per-prim");
            } else if (value == L"deferred-per-prim") {
                modes.push_back("deferred-per-prim");
            } else if (value == L"cb-map-vs") {
                modes.push_back("cb-map-vs");
            } else if (value == L"atlas-hazard") {
                modes.push_back("atlas-hazard");
            } else if (value == L"color-trail") {
                modes.push_back("color-trail");
            } else if (value == L"blend-batch") {
                modes.push_back("blend-batch");
            } else if (value == L"cb-window-batch") {
                modes.push_back("cb-window-batch");
            } else if (value == L"cb-window-clean") {
                modes.push_back("cb-window-clean");
            } else if (value == L"stencil-batch") {
                modes.push_back("stencil-batch");
            } else if (value == L"dyn-rename") {
                modes.push_back("dyn-rename");
            } else if (value == L"vb-paths") {
                modes.push_back("vb-paths");
            } else if (value == L"mask-write-srv") {
                modes.push_back("mask-write-srv");
            } else if (value == L"uint-rt-matrix") {
                modes.push_back("uint-rt-matrix");
            } else if (value == L"uint-order") {
                modes.push_back("uint-order");
            } else if (value == L"uint-rt-extreme") {
                modes.push_back("uint-rt-extreme");
            } else if (value == L"typed-buffer-srv") {
                modes.push_back("typed-buffer-srv");
            } else if (value == L"upload-paths") {
                modes.push_back("upload-paths");
            } else if (value == L"mixed-fetch") {
                modes.push_back("mixed-fetch");
            } else if (value == L"int-attribs") {
                modes.push_back("int-attribs");
            } else if (value == L"srv-offset") {
                modes.push_back("srv-offset");
            } else if (value == L"cb-offset") {
                modes.push_back("cb-offset");
            } else if (value == L"rt-mask") {
                modes.push_back("rt-mask");
            } else if (value == L"quad-many") {
                modes.push_back("quad-many");
            } else if (value == L"aa-blend") {
                modes.push_back("aa-blend");
            } else if (value == L"primid") {
                modes.push_back("primid");
            } else if (value == L"attr2") {
                modes.push_back("attr2");
            } else if (value == L"attr12") {
                modes.push_back("attr12");
            } else if (value == L"vb-append") {
                modes.push_back("vb-append");
            } else {
                out("invalid --mode=%s\n", utf8(value.c_str()).c_str());
                usage();
                return 2;
            }
        } else if (arg == L"--driver" && i + 1 < argc) {
            const std::wstring value = argv[++i];
            if (value == L"hardware") {
                warp = false;
            } else if (value == L"warp") {
                warp = true;
            } else {
                out("invalid --driver=%s\n", utf8(value.c_str()).c_str());
                usage();
                return 2;
            }
        } else if (arg == L"--log" && i + 1 < argc) {
            log_path = argv[++i];
        } else if (arg == L"--help" || arg == L"-h") {
            usage();
            return 0;
        } else {
            out("invalid argument=%s\n", utf8(arg.c_str()).c_str());
            usage();
            return 2;
        }
    }

    if (!log_path.empty()) {
        g_log = _wfopen(log_path.c_str(), L"wb");
        if (!g_log) {
            out("FAIL log_open path=\"%s\" win32=%lu\n", utf8(log_path.c_str()).c_str(),
                GetLastError());
            return 2;
        }
    }

    if (self_test) {
        const int rc = run_self_test();
        if (g_log) fclose(g_log);
        return rc;
    }

    print_environment();
    // No --mode at all keeps the v1 behaviour byte for byte: full paths only.
    if (!saw_mode) full = true;
    int failed = 0;
    if (full) {
        if (run_d3d11_d2d(warp, debug_layer) != 0) ++failed;
        if (run_gdi() != 0) ++failed;
        out("SUMMARY paths=2 passed=%d failed=%d driver=%s\n", 2 - failed, failed,
            warp ? "warp" : "hardware");
    }
    int mode_failed = 0;
    for (const std::string& mode : modes) {
        if (run_mode(mode, warp, debug_layer) != 0) ++mode_failed;
    }
    if (!modes.empty()) {
        out("SUMMARY_MODES modes=%zu passed=%zu failed=%d driver=%s\n", modes.size(),
            modes.size() - static_cast<size_t>(mode_failed), mode_failed,
            warp ? "warp" : "hardware");
    }
    if (g_log) fclose(g_log);
    return (failed + mode_failed) ? 2 : 0;
}
