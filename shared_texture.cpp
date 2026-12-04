#include "shared_texture.h"

#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void require(HRESULT result, const char* operation) {
    if (result != S_OK) {
        std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(operation);
    }
}

bool contains(const D3D11_RECT& rect, UINT x, UINT y) {
    return static_cast<LONG>(x) >= rect.left && static_cast<LONG>(x) < rect.right
        && static_cast<LONG>(y) >= rect.top && static_cast<LONG>(y) < rect.bottom;
}

}  // namespace

HANDLE launchTextureProcess(const std::filesystem::path& executable, const std::wstring& arguments,
                            const std::vector<HANDLE>& inheritedHandles, bool hideWindow, HANDLE job) {
    const DWORD attributeCount = job ? 2 : 1;
    SIZE_T attributesSize = 0;
    InitializeProcThreadAttributeList(nullptr, attributeCount, 0, &attributesSize);
    if (!attributesSize) throw std::runtime_error("Query producer handle list size");
    std::vector<std::byte> attributesStorage(attributesSize);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributesStorage.data());
    if (!InitializeProcThreadAttributeList(attributes, attributeCount, 0, &attributesSize)) {
        throw std::runtime_error("Initialize producer handle list");
    }
    const auto deleteAttributes = [](void* list) {
        DeleteProcThreadAttributeList(static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list));
    };
    const std::unique_ptr<void, decltype(deleteAttributes)> attributeList(attributes, deleteAttributes);
    auto handles = inheritedHandles;
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                   sizeof(HANDLE) * handles.size(), nullptr, nullptr)) {
        throw std::runtime_error("Set producer handle list");
    }
    if (job && !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job,
                                          sizeof(job), nullptr, nullptr)) {
        throw std::runtime_error("Set TxK producer job");
    }

    auto command = L"\"" + executable.native() + L"\" " + arguments;
    const auto directory = executable.parent_path();
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    if (hideWindow) {
        startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
        startup.StartupInfo.wShowWindow = SW_HIDE;
    }
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                        EXTENDED_STARTUPINFO_PRESENT, nullptr, directory.c_str(), &startup.StartupInfo, &child)) {
        std::fprintf(stderr, "CreateProcessW failed (%lu)\n", GetLastError());
        throw std::runtime_error("Start x86 texture producer");
    }
    CloseHandle(child.hThread);
    return child.hProcess;
}

ComPtr<ID3D11Texture2D> verifySharedTexture(ID3D11Device* device, LUID adapter, const wchar_t* producerPath) {
    const auto producer = std::filesystem::absolute(producerPath);
    DWORD binaryType = 0;
    if (!GetBinaryTypeW(producer.c_str(), &binaryType) || binaryType != SCS_32BIT_BINARY) {
        throw std::runtime_error("Texture producer must be a Windows x86 executable");
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 2 * eyeWidth;
    desc.Height = eyeHeight;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = sharedFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> texture;
    require(device->CreateTexture2D(&desc, nullptr, &texture), "Create shared stereo texture");

    ComPtr<IDXGIResource1> resource;
    ComPtr<IDXGIKeyedMutex> mutex;
    require(texture.As(&resource), "Get DXGI shared resource");
    require(texture.As(&mutex), "Get consumer keyed mutex");

    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE sharedHandle = nullptr;
    require(resource->CreateSharedHandle(&security, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                         nullptr, &sharedHandle), "Create shareable stereo texture handle");
    const std::unique_ptr<void, decltype(&CloseHandle)> handle(sharedHandle, &CloseHandle);

    const auto arguments = std::to_wstring(reinterpret_cast<std::uintptr_t>(sharedHandle)) + L" "
        + std::to_wstring(adapter.HighPart) + L" " + std::to_wstring(adapter.LowPart);
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        launchTextureProcess(producer, arguments, {sharedHandle}, false), &CloseHandle);

    if (WaitForSingleObject(process.get(), 2 * textureTimeoutMs) != WAIT_OBJECT_0) {
        TerminateProcess(process.get(), 1);
        throw std::runtime_error("Timed out waiting for x86 texture producer");
    }
    DWORD exitCode = 1;
    if (!GetExitCodeProcess(process.get(), &exitCode) || exitCode != 0) {
        throw std::runtime_error("x86 texture producer failed");
    }

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    require(device->CreateTexture2D(&desc, nullptr, &staging), "Create texture readback buffer");
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    require(mutex->AcquireSync(1, textureTimeoutMs), "Acquire consumer keyed mutex");
    context->CopyResource(staging.Get(), texture.Get());
    require(mutex->ReleaseSync(0), "Release consumer keyed mutex");

    D3D11_MAPPED_SUBRESOURCE mapped{};
    require(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read back pixels");
    unsigned mismatches = 0;
    for (UINT y = 0; y < desc.Height; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(
            static_cast<const unsigned char*>(mapped.pData) + y * mapped.RowPitch);
        for (UINT x = 0; x < desc.Width; ++x) {
            std::uint32_t expected = x < eyeWidth ? 0xff0000ff : 0xff00ff00;
            if (contains(cornerRectangles[0], x, y)) expected = 0xffff0000;
            if (contains(cornerRectangles[1], x, y)) expected = 0xffffffff;
            if (row[x] != expected) ++mismatches;
        }
    }
    context->Unmap(staging.Get(), 0);
    if (mismatches) {
        throw std::runtime_error("Shared stereo texture pixel mismatches: " + std::to_string(mismatches));
    }
    std::printf("Verified %u x %u shared RGBA stereo texture: %u pixels, zero mismatches (x86 -> x64).\n",
                desc.Width, desc.Height, desc.Width * desc.Height);
    return texture;
}
