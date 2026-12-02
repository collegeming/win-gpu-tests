// Offscreen D3D11 counterpart to test_vk_msaa_rendering.cpp.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <type_traits>

using Microsoft::WRL::ComPtr;

static constexpr UINT size = 64;
static constexpr DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
static constexpr char shaders[] = R"(
float4 vs_main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2u, id & 2u);
    return float4(p.x - 1.0, 1.0 - p.y, 0.0, 1.0);
}
float4 ps_main() : SV_Target {
    return float4(0.0, 1.0, 0.0, 1.0);
}
)";

struct Case {
    const char *name;
    UINT samples;
    bool draw;
};

static constexpr Case cases[] = {
    {"1x_draw",  1, true},
    {"4x_clear", 4, false},
    {"4x_draw",  4, true},
};

template <typename Fn>
static auto step(const char *item, const char *api, Fn call) {
    std::printf("  case=%s stage=%s begin\n", item, api);
    std::fflush(stdout);
    if constexpr (std::is_void_v<decltype(call())>) {
        call();
        std::printf("  case=%s stage=%s returned\n", item, api);
    } else {
        const HRESULT hr = call();
        std::printf("  case=%s stage=%s hr=0x%08lx\n", item, api, static_cast<unsigned long>(hr));
        return hr;
    }
}

static bool compile_shader(const char *entry, const char *profile, ID3DBlob **code) {
    ComPtr<ID3DBlob> error;
    const HRESULT hr = step(entry, "D3DCompile", [&] {
        return D3DCompile(shaders, sizeof(shaders) - 1, nullptr, nullptr, nullptr,
                          entry, profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, code, error.GetAddressOf());
    });
    if (FAILED(hr) && error.Get()) {
        std::printf("%s\n", static_cast<const char *>(error->GetBufferPointer()));
    }
    return SUCCEEDED(hr);
}

static bool check_pixels(const Case &test, const D3D11_MAPPED_SUBRESOURCE &map) {
    if (!map.pData || map.RowPitch < size * 4) {
        std::printf("  case=%s reason=invalid_mapping row_pitch=%u\n", test.name, map.RowPitch);
        return false;
    }
    const auto pixel = [&](UINT x, UINT y) {
        return static_cast<const unsigned char *>(map.pData) + static_cast<std::size_t>(y) * map.RowPitch + x * 4;
    };
    constexpr unsigned char magenta[] = {255, 0, 255, 255};
    constexpr unsigned char green[] = {0, 255, 0, 255};
    unsigned green_checked = 0, green_bad = 0, magenta_checked = 0, magenta_bad = 0;
    for (UINT y = 0; y < size; ++y) {
        for (UINT x = 0; x < size; ++x) {
            // Both probes judge the solid regions outside the diagonal coverage band.
            if (test.draw && x + y >= size - 2 && x + y <= size + 1) continue;
            if (test.draw && x + y < size - 2) {
                ++green_checked;
                green_bad += std::memcmp(pixel(x, y), green, sizeof(green)) != 0;
            } else {
                ++magenta_checked;
                magenta_bad += std::memcmp(pixel(x, y), magenta, sizeof(magenta)) != 0;
            }
        }
    }
    const auto *inside = pixel(size / 4, size / 4);
    const auto *outside = pixel(size * 3 / 4, size * 3 / 4);
    std::printf("  case=%s inside_bgra=%d,%d,%d,%d outside_bgra=%d,%d,%d,%d"
                " green_checked=%u green_bad=%u magenta_checked=%u magenta_bad=%u\n",
                test.name, inside[0], inside[1], inside[2], inside[3],
                outside[0], outside[1], outside[2], outside[3],
                green_checked, green_bad, magenta_checked, magenta_bad);
    return green_bad == 0 && magenta_bad == 0;
}

static bool run_case(const Case &test, ID3D11Device *dev, ID3D11DeviceContext *ctx,
                     ID3D11VertexShader *vs, ID3D11PixelShader *ps) {
    const char *item = test.name;
    const bool msaa = test.samples > 1;
    UINT support = 0;
    if (FAILED(step(item, "CheckFormatSupport", [&] { return dev->CheckFormatSupport(format, &support); }))) {
        return false;
    }
    UINT required = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET;
    if (msaa) required |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
    if ((support & required) != required) {
        std::printf("  case=%s reason=format_unsupported support=0x%x required=0x%x\n", item, support, required);
        return false;
    }
    if (msaa) {
        UINT levels = 0;
        if (FAILED(step(item, "CheckMultisampleQualityLevels", [&] {
                return dev->CheckMultisampleQualityLevels(format, test.samples, &levels);
            }))) return false;
        if (levels == 0) {
            std::printf("  case=%s reason=sample_count_unsupported samples=%u quality_levels=0\n", item, test.samples);
            return false;
        }
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = size;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc = {test.samples, 0};
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> color, resolved, staging;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(step(item, "CreateTexture2D(color)", [&] {
            return dev->CreateTexture2D(&desc, nullptr, color.GetAddressOf());
        }))) return false;
    if (FAILED(step(item, "CreateRenderTargetView", [&] {
            return dev->CreateRenderTargetView(color.Get(), nullptr, rtv.GetAddressOf());
        }))) return false;

    desc.SampleDesc.Count = 1;
    desc.BindFlags = 0;
    if (msaa && FAILED(step(item, "CreateTexture2D(resolve)", [&] {
            return dev->CreateTexture2D(&desc, nullptr, resolved.GetAddressOf());
        }))) return false;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(step(item, "CreateTexture2D(staging)", [&] {
            return dev->CreateTexture2D(&desc, nullptr, staging.GetAddressOf());
        }))) return false;

    ComPtr<ID3D11RasterizerState> raster;
    if (test.draw) {
        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        rd.MultisampleEnable = msaa ? TRUE : FALSE;
        if (FAILED(step(item, "CreateRasterizerState", [&] {
                return dev->CreateRasterizerState(&rd, raster.GetAddressOf());
            }))) return false;
    }

    constexpr float magenta[] = {1.0f, 0.0f, 1.0f, 1.0f};
    step(item, "OMSetRenderTargets", [&] { ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr); });
    step(item, "ClearRenderTargetView", [&] { ctx->ClearRenderTargetView(rtv.Get(), magenta); });
    if (test.draw) {
        step(item, "BindPipeline", [&] {
            const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(size), static_cast<float>(size), 0.0f, 1.0f};
            ctx->RSSetViewports(1, &vp);
            ctx->RSSetState(raster.Get());
            ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs, nullptr, 0);
            ctx->PSSetShader(ps, nullptr, 0);
        });
        step(item, "Draw", [&] { ctx->Draw(3, 0); });
    }
    step(item, "OMSetRenderTargets(unbind)", [&] { ctx->OMSetRenderTargets(0, nullptr, nullptr); });
    if (msaa) {
        step(item, "ResolveSubresource", [&] {
            ctx->ResolveSubresource(resolved.Get(), 0, color.Get(), 0, format);
        });
    }
    step(item, "CopyResource", [&] { ctx->CopyResource(staging.Get(), msaa ? resolved.Get() : color.Get()); });
    step(item, "Flush", [&] { ctx->Flush(); });

    D3D11_MAPPED_SUBRESOURCE map{};
    const ULONGLONG start = GetTickCount64();
    HRESULT hr;
    do {
        hr = step(item, "Map(READ,DO_NOT_WAIT)", [&] {
            return ctx->Map(staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
        });
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING) break;
        Sleep(50);
    } while (GetTickCount64() - start < 5000);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) std::printf("  case=%s reason=readback_timeout\n", item);
    if (FAILED(hr)) return false;

    const bool ok = check_pixels(test, map);
    step(item, "Unmap", [&] { ctx->Unmap(staging.Get(), 0); });
    return ok;
}

static int summary(int passed, int failed) {
    constexpr int count = static_cast<int>(sizeof(cases) / sizeof(cases[0]));
    const bool ok = passed == count;
    std::printf("MODE=d3d11-msaa-rendering SUMMARY passed=%d failed=%d not_run=%d RESULT=%s\n",
                passed, failed, count - passed - failed, ok ? "PASS" : "FAIL");
    return ok ? 0 : 2;
}

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char *driver = "hardware";
    if (argc == 3 && std::strcmp(argv[1], "--driver") == 0 &&
        (std::strcmp(argv[2], "warp") == 0 || std::strcmp(argv[2], "hardware") == 0)) {
        driver = argv[2];
    } else if (argc != 1) {
        std::fputs("Usage: d3d11_msaa_rendering_arm64.exe [--driver hardware|warp]\n", stderr);
        return 2;
    }
    const auto type = std::strcmp(driver, "warp") == 0 ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
    std::printf("MODE=d3d11-msaa-rendering driver=%s\n", driver);
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL level{};
    if (FAILED(step("setup", "D3D11CreateDevice", [&] {
            return D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, dev.GetAddressOf(), &level, ctx.GetAddressOf());
        }))) return summary(0, 0);
    std::printf("  feature_level=0x%x\n", static_cast<unsigned>(level));

    ComPtr<ID3DBlob> vs_code, ps_code;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!compile_shader("vs_main", "vs_4_0", vs_code.GetAddressOf()) ||
        !compile_shader("ps_main", "ps_4_0", ps_code.GetAddressOf()) ||
        FAILED(step("setup", "CreateVertexShader", [&] {
            return dev->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, vs.GetAddressOf());
        })) || FAILED(step("setup", "CreatePixelShader", [&] {
            return dev->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, ps.GetAddressOf());
        }))) {
        step("setup", "GetDeviceRemovedReason", [&] { return dev->GetDeviceRemovedReason(); });
        return summary(0, 0);
    }

    int passed = 0;
    for (const auto &test : cases) {
        const bool pixels_ok = run_case(test, dev.Get(), ctx.Get(), vs.Get(), ps.Get());
        const HRESULT removed = step(test.name, "GetDeviceRemovedReason", [&] { return dev->GetDeviceRemovedReason(); });
        const bool ok = pixels_ok && removed == S_OK;
        std::printf("MODE=d3d11-msaa-rendering case=%s samples=%u draw=%d RESULT=%s\n",
                    test.name, test.samples, test.draw, ok ? "PASS" : "FAIL");
        if (!ok) return summary(passed, 1);
        ++passed;
    }
    return summary(passed, 0);
}
