// D3D11 test source. The remote sink checks the moving cyan bar against the purple background.
#include <windows.h>
#include <d3d11.h>
#include <d3d9.h>
#ifdef _MSC_VER
#pragma comment(lib, "d3d9.lib")
#endif
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>

using Microsoft::WRL::ComPtr;

static void check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        std::printf("%s failed: 0x%08lx\n", operation, (unsigned long)result);
        throw result;
    }
}

static std::string modeName(const DEVMODEW& m) {
    return std::to_string(m.dmPelsWidth) + "x" + std::to_string(m.dmPelsHeight) + "@" +
           std::to_string(m.dmDisplayFrequency) + "-" + std::to_string(m.dmBitsPerPel);
}

static DEVMODEW currentMode() {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode))
        throw E_FAIL;
    return mode;
}

static bool switchMode(DEVMODEW mode) {
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
    LONG result = ChangeDisplaySettingsW(&mode, CDS_FULLSCREEN);
    std::printf("ChangeDisplaySettings %s result=%ld\n", modeName(mode).c_str(), result);
    return result == DISP_CHANGE_SUCCESSFUL && modeName(currentMode()) == modeName(mode);
}

static int render(bool exclusive, const DEVMODEW& target) {
    const int width = target.dmPelsWidth, height = target.dmPelsHeight;
    HWND window = CreateWindowW(L"STATIC", L"Vesktop capture test", WS_POPUP | WS_VISIBLE,
                                0, 0, width, height, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    if (!window) {
        std::printf("CreateWindowW failed: Win32 %lu\n", GetLastError());
        return 2;
    }
    for (int attempt = 0; attempt < 30 && GetForegroundWindow() != window; ++attempt) {
        SetForegroundWindow(window);
        Sleep(50);
    }
    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    int status = 0;
    try {
        ComPtr<ID3D11Texture2D> buffer;
        ComPtr<IDirect3D9> api;
        ComPtr<IDirect3DDevice9> legacy;
        const bool changeResolution = modeName(currentMode()) != modeName(target);
        if (changeResolution) {
            api.Attach(Direct3DCreate9(D3D_SDK_VERSION));
            if (!api) check(E_FAIL, "Direct3DCreate9");
            D3DPRESENT_PARAMETERS params{};
            params.Windowed = FALSE;
            params.hDeviceWindow = window;
            params.SwapEffect = D3DSWAPEFFECT_DISCARD;
            params.BackBufferWidth = width;
            params.BackBufferHeight = height;
            params.BackBufferFormat = D3DFMT_X8R8G8B8;
            params.BackBufferCount = 1;
            params.FullScreen_RefreshRateInHz = D3DPRESENT_RATE_DEFAULT;
            params.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
            std::printf("D3D9 exclusive request %s\n", modeName(target).c_str());
            check(api->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                    D3DCREATE_SOFTWARE_VERTEXPROCESSING, &params, &legacy), "D3D9 CreateDevice");
        } else {
            DXGI_SWAP_CHAIN_DESC desc{};
            desc.BufferDesc.Width = width;
            desc.BufferDesc.Height = height;
            desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.BufferCount = 2;
            desc.OutputWindow = window;
            desc.Windowed = TRUE;
            desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            auto create = [&](D3D_DRIVER_TYPE driver) {
                return D3D11CreateDeviceAndSwapChain(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                                    &desc, &chain, &device, nullptr, &context);
            };
            if (FAILED(create(D3D_DRIVER_TYPE_HARDWARE))) {
                std::puts("Using WARP software rendering");
                check(create(D3D_DRIVER_TYPE_WARP), "WARP");
            }
            if (exclusive) {
                check(chain->SetFullscreenState(TRUE, nullptr), "SetFullscreenState");
                check(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
            }
            check(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)), "GetBuffer");
        }
        const auto start = GetTickCount64();
        std::vector<unsigned> pixels(width * height);
        bool ready = false;
        int previous = -1;
        MSG msg{};
        while (GetTickCount64() - start < 30000 && GetFileAttributesW(L"stop") == INVALID_FILE_ATTRIBUTES) {
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
            BOOL active = TRUE;
            if (chain) check(chain->GetFullscreenState(&active, nullptr), "GetFullscreenState");
            if (!!active != exclusive || GetForegroundWindow() != window || (GetAsyncKeyState(VK_ESCAPE) & 0x8000))
                check(E_ABORT, "Fullscreen state or focus lost");
            int phase = int((GetTickCount64() - start) / 250 % 4);
            if (phase != previous && (currentMode().dmPelsWidth != target.dmPelsWidth || currentMode().dmPelsHeight != target.dmPelsHeight))
                check(E_FAIL, "E_MODE_CHANGED");
            HRESULT result;
            if (legacy) {
                D3DRECT bar{width * phase / 4, 0, width * (phase + 1) / 4, height};
                check(legacy->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(88, 32, 136), 1, 0), "D3D9 Clear");
                check(legacy->Clear(1, &bar, D3DCLEAR_TARGET, D3DCOLOR_XRGB(20, 218, 230), 1, 0), "D3D9 bar");
                result = legacy->Present(nullptr, nullptr, nullptr, nullptr);
            } else {
                if (phase != previous) {
                    for (int x = 0; x < width; ++x)
                        pixels[x] = x * 4 / width == phase ? 0xffe6da14u : 0xff882058u;
                    for (int y = 1; y < height; ++y)
                        std::copy_n(pixels.data(), width, pixels.data() + y * width);
                }
                context->UpdateSubresource(buffer.Get(), 0, nullptr, pixels.data(), width * 4, 0);
                result = chain->Present(1, 0);
            }
            previous = phase;
            if (result != S_OK) {
                std::printf("Present: HRESULT 0x%08lx\n", (unsigned long)result);
                throw result;
            }
            if (!ready) {
                ready = true;
                std::printf("%s fullscreen=%d desktop=%s\n", legacy ? "D3D9" : "DXGI", active, modeName(currentMode()).c_str());
                std::fflush(stdout);
                auto file = std::fopen("ready", "w");
                if (!file) { std::perror("ready"); throw E_FAIL; }
                std::fprintf(file, "%llu", (unsigned long long)(ULONG_PTR)window);
                std::fclose(file);
            }
            Sleep(12);
        }
    } catch (HRESULT) {
        status = 2;
    }
    if (chain && exclusive) chain->SetFullscreenState(FALSE, nullptr);
    DestroyWindow(window);
    return status;
}

int main(int argc, char** argv) try {
    SetProcessDPIAware();
    if (argc != 2) return 2;
    const std::string command = argv[1];
    const auto original = currentMode();
    const bool restore = command.find("restore-") == 0;
    if (restore && command.substr(8) == modeName(original)) return 0;
    if (command == "borderless" || command == "exclusive") return render(command == "exclusive", original);

    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    std::vector<DEVMODEW> alternatives;
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &mode); ++i) {
        if (restore && command.substr(8) == modeName(mode)) return switchMode(mode) ? 0 : 3;
        if (mode.dmBitsPerPel != original.dmBitsPerPel || mode.dmDisplayOrientation != original.dmDisplayOrientation ||
            (mode.dmDisplayFlags & DM_INTERLACED) || mode.dmPelsWidth < 800 || mode.dmPelsHeight < 600 ||
            mode.dmPelsWidth > original.dmPelsWidth || mode.dmPelsHeight > original.dmPelsHeight ||
            (mode.dmPelsWidth == original.dmPelsWidth && mode.dmPelsHeight == original.dmPelsHeight)) continue;
        if (ChangeDisplaySettingsW(&mode, CDS_TEST) == DISP_CHANGE_SUCCESSFUL) alternatives.push_back(mode);
    }
    if (command == "list") {
        std::puts(modeName(original).c_str());
        std::sort(alternatives.begin(), alternatives.end(), [&](const auto& a, const auto& b) {
            auto areaA = a.dmPelsWidth * a.dmPelsHeight, areaB = b.dmPelsWidth * b.dmPelsHeight;
            if (areaA != areaB) return areaA > areaB;
            return std::abs(int(a.dmDisplayFrequency) - int(original.dmDisplayFrequency)) <
                   std::abs(int(b.dmDisplayFrequency) - int(original.dmDisplayFrequency));
        });
        DWORD lastWidth = 0;
        int count = 0;
        for (const auto& candidate : alternatives) {
            if (candidate.dmPelsWidth == lastWidth) continue;
            std::puts(modeName(candidate).c_str());
            lastWidth = candidate.dmPelsWidth;
            if (++count == 2) break;
        }
        return 0;
    }
    for (const auto& candidate : alternatives) {
        if (command == modeName(candidate)) return render(true, candidate);
    }
    // A basic display driver may expose only the desktop mode. Ask Direct3D directly as well.
    if (command == "try-1024x768" || command == "try-800x600") {
        auto requested = original;
        requested.dmPelsWidth = command == "try-1024x768" ? 1024 : 800;
        requested.dmPelsHeight = command == "try-1024x768" ? 768 : 600;
        if (modeName(requested) == modeName(original)) return 3;
        return render(true, requested);
    }
    std::puts("E_MODE_UNAVAILABLE");
    return 3;
} catch (...) {
    std::puts("E_DISPLAY_QUERY");
    return 5;
}
