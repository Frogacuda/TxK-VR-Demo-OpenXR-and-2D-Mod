#include "shared_texture.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;

namespace {

void require(HRESULT result, const char* operation) {
    if (result != S_OK) {
        std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(operation);
    }
}

void paintSharedTexture(HANDLE sharedHandle, LUID adapterId) {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    require(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create producer DXGI factory");
    require(factory->EnumAdapterByLuid(adapterId, IID_PPV_ARGS(&adapter)), "Find producer DXGI adapter");
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    require(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                              D3D11_SDK_VERSION, &device, nullptr, &context), "Create x86 D3D11 device");

    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11DeviceContext1> context1;
    require(device.As(&device1), "Get producer D3D11.1 device");
    require(context.As(&context1), "Get producer D3D11.1 device context");
    ComPtr<ID3D11Texture2D> texture;
    require(device1->OpenSharedResource1(sharedHandle, IID_PPV_ARGS(&texture)),
            "Open x64-owned stereo texture from x86");
    ComPtr<IDXGIKeyedMutex> mutex;
    ComPtr<ID3D11RenderTargetView> view;
    require(texture.As(&mutex), "Get producer keyed mutex");
    require(device->CreateRenderTargetView(texture.Get(), nullptr, &view), "Create producer render target view");

    constexpr float eyeColors[][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}};
    constexpr float cornerColors[][4] = {{0, 0, 1, 1}, {1, 1, 1, 1}};
    require(mutex->AcquireSync(0, textureTimeoutMs), "Acquire producer keyed mutex");
    for (int i = 0; i < 2; ++i) {
        context1->ClearView(view.Get(), eyeColors[i], &eyeRectangles[i], 1);
        context1->ClearView(view.Get(), cornerColors[i], &cornerRectangles[i], 1);
    }
    require(mutex->ReleaseSync(1), "Release producer keyed mutex");
    std::printf("32-bit producer rendered both eyes on adapter %ld:%lu.\n",
                adapterId.HighPart, adapterId.LowPart);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    static_assert(sizeof(void*) == 4, "The producer must match TxK's x86 architecture.");
    if (argc != 4) {
        std::fprintf(stderr, "Usage: txk_texture_producer inherited-handle adapter-luid-high adapter-luid-low\n");
        return 1;
    }
    try {
        LUID adapter{};
        adapter.HighPart = std::stol(argv[2]);
        adapter.LowPart = std::stoul(argv[3]);
        const auto value = std::stoul(argv[1]);
        const std::unique_ptr<void, decltype(&CloseHandle)> handle(
            reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(value)), &CloseHandle);
        paintSharedTexture(handle.get(), adapter);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Texture producer stopped: %s\n", error.what());
        return 1;
    }
}
