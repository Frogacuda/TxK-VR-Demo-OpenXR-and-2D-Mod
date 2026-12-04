#include "game_feed.h"
#include "shared_texture.h"
#include "texture_capture.h"

#include <dxgi1_2.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>

using Microsoft::WRL::ComPtr;

namespace txk {
namespace {

using WinHandle = std::unique_ptr<void, decltype(&CloseHandle)>;

void check(HRESULT result, const char* operation) {
    if (result != S_OK) {
        std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(operation);
    }
}

D3D11_TEXTURE2D_DESC stereoDescription(RenderSize size) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 2 * size.width;
    desc.Height = size.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = sharedFormat;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    return desc;
}

}  // namespace

struct GameFeed::State {
    WinHandle process{nullptr, &CloseHandle};
    WinHandle job{nullptr, &CloseHandle};
    WinHandle request{nullptr, &CloseHandle};
    WinHandle completed{nullptr, &CloseHandle};
    WinHandle stop{nullptr, &CloseHandle};
    WinHandle presenting{nullptr, &CloseHandle};
    Exchange* exchange = nullptr;
    ComPtr<ID3D11Texture2D> offered;
    ComPtr<ID3D11Texture2D> shared;
    ComPtr<IDXGIKeyedMutex> mutex;
    ComPtr<ID3D11Texture2D> filtered;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    bool pending = false;
    bool reportedTransport = false;
    bool finished = false;
    RenderSize size;

    void recordExit() {
        if (finished) return;
        DWORD exitCode = 0;
        if (!GetExitCodeProcess(process.get(), &exitCode)) {
            throw std::runtime_error("Read TxK exit status");
        }
        std::fprintf(stderr, "TxK exited (0x%08lx)\n", exitCode);
        if (exitCode != 0) throw std::runtime_error("TxK game process stopped unexpectedly");
        pending = false;
        finished = true;
    }

    ~State() {
        if (process) {
            SetEvent(stop.get());
            if (WaitForSingleObject(process.get(), 1500) == WAIT_TIMEOUT) {
                TerminateProcess(process.get(), 1);
                WaitForSingleObject(process.get(), 1000);
            }
        }
        if (exchange) UnmapViewOfFile(exchange);
    }
};

GameFeed::GameFeed(ID3D11Device* device, const wchar_t* executable, const Fov (&fov)[2], RenderSize size,
                   const std::wstring& audioDevice, bool fixedClock, int gameplayHz)
    : state(std::make_unique<State>()) {
    auto& s = *state;
    if (!size.valid()) throw std::invalid_argument("Unsupported TxK eye dimensions or supersampling");
    s.size = size;
    const auto path = std::filesystem::absolute(executable);
    DWORD binaryType = 0;
    if (!GetBinaryTypeW(path.c_str(), &binaryType) || binaryType != SCS_32BIT_BINARY) {
        throw std::runtime_error("Expected the prepared 32-bit TxK executable");
    }
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC adapterInfo{};
    check(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Get TxK transport DXGI device");
    check(dxgi->GetAdapter(&adapter), "Get TxK transport adapter");
    check(adapter->GetDesc(&adapterInfo), "Read TxK transport adapter");
    std::fprintf(stderr, "TxK transport adapter LUID: %ld:%lu\n", adapterInfo.AdapterLuid.HighPart,
                 adapterInfo.AdapterLuid.LowPart);
    s.device = device;
    auto desc = stereoDescription(size);
    check(device->CreateTexture2D(&desc, nullptr, &s.filtered), "Allocate TxK receive texture");
    device->GetImmediateContext(&s.context);

    const unsigned bytes = mappingBytes(size);
    const WinHandle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0,
                                                bytes, nullptr), &CloseHandle);
    s.request.reset(CreateEventW(&security, FALSE, FALSE, nullptr));
    s.completed.reset(CreateEventW(&security, FALSE, FALSE, nullptr));
    s.stop.reset(CreateEventW(&security, TRUE, FALSE, nullptr));
    if (!mapping || !s.request || !s.completed || !s.stop) throw std::runtime_error("Create TxK frame exchange");
    s.exchange = static_cast<Exchange*>(MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, bytes));
    if (!s.exchange) throw std::runtime_error("Map TxK frame exchange");
    *s.exchange = {};
    s.exchange->fov[0] = fov[0];
    s.exchange->fov[1] = fov[1];
    std::vector<HANDLE> handles{mapping.get(), s.request.get(), s.completed.get(), s.stop.get()};
    constexpr RenderSize legacy;
    const bool customSize = size.width != legacy.width || size.height != legacy.height || size.scale != legacy.scale;
    std::wstring arguments = customSize ? L"--txk-live-v2" : L"--txk-live";
    for (auto handle : handles) {
        arguments += L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
    }
    if (customSize) {
        arguments += L" " + std::to_wstring(size.width) + L" " + std::to_wstring(size.height) +
                     L" " + std::to_wstring(size.scale);
    }
    if (!audioDevice.empty()) arguments += L" --txk-audio " + audioDevice;
    if (fixedClock) {
        s.presenting.reset(CreateEventW(&security, TRUE, TRUE, nullptr));
        if (!s.presenting) throw std::runtime_error("Create TxK presentation event");
        handles.push_back(s.presenting.get());
        arguments += L" --txk-fixed-clock " +
                     std::to_wstring(reinterpret_cast<std::uintptr_t>(s.presenting.get()));
    }

    WinHandle offeredHandle{nullptr, &CloseHandle};
    if (!GetEnvironmentVariableW(L"TXK_FORCE_CPU_TRANSFER", nullptr, 0)) {
        auto offer = desc;
        offer.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        HANDLE handle = nullptr;
        ComPtr<IDXGIResource1> resource;
        HRESULT result = device->CreateTexture2D(&offer, nullptr, &s.offered);
        if (SUCCEEDED(result)) result = s.offered.As(&resource);
        if (SUCCEEDED(result)) {
            result = resource->CreateSharedHandle(&security, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                   nullptr, &handle);
        }
        if (SUCCEEDED(result) && handle) {
            offeredHandle.reset(handle);
            handles.push_back(handle);
            arguments += L" --txk-gpu-texture " + std::to_wstring(reinterpret_cast<std::uintptr_t>(handle));
        } else {
            s.offered.Reset();
            std::fprintf(stderr, "TxK launcher GPU texture unavailable (0x%08lx).\n",
                         static_cast<unsigned long>(result));
        }
    }

    arguments += L" --txk-gameplay-hz " + std::to_wstring(gameplayHz);
    s.job.reset(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lifetime{};
    lifetime.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!s.job || !SetInformationJobObject(s.job.get(), JobObjectExtendedLimitInformation,
                                           &lifetime, sizeof(lifetime))) {
        throw std::runtime_error("Set TxK process lifetime");
    }
    s.process.reset(launchTextureProcess(path, arguments, handles, true, s.job.get()));
}

GameFeed::~GameFeed() = default;

void GameFeed::setPresenting(bool presenting) {
    if (state->presenting) {
        if (presenting) SetEvent(state->presenting.get());
        else ResetEvent(state->presenting.get());
    }
}

void GameFeed::request(const Pose (&eyes)[2], const Pose& head, const Fov* fov) {
    auto& s = *state;
    if (s.pending) throw std::logic_error("A TxK frame is already outstanding");
    s.exchange->eyes[0] = eyes[0];
    s.exchange->eyes[1] = eyes[1];
    s.exchange->head = head;
    if (fov) {
        s.exchange->fov[0] = fov[0];
        s.exchange->fov[1] = fov[1];
    }
    if (!SetEvent(s.request.get())) throw std::runtime_error("Request TxK frame");
    s.pending = true;
}

bool GameFeed::receive(DWORD waitMs) {
    auto& s = *state;
    if (!s.pending) return false;
    const HANDLE events[]{s.completed.get(), s.process.get()};
    const DWORD result = WaitForMultipleObjects(2, events, FALSE, waitMs);
    if (result == WAIT_TIMEOUT) return false;
    if (result == WAIT_OBJECT_0 + 1) {
        s.recordExit();
        return false;
    }
    if (result != WAIT_OBJECT_0) throw std::runtime_error("Wait for TxK frame");
    s.pending = false;
    check(s.exchange->result, "TxK shared texture submission");
    if (!s.reportedTransport) {
        const auto token = s.exchange->textureHandle;
        const char* transport = token == hostTextureToken ? "launcher-owned GPU texture"
                              : token ? "legacy shared GPU texture" : "CPU pixel transfer";
        std::fprintf(stderr, "TxK frame transport: %s.\n", transport);
        s.reportedTransport = true;
    }
    if (!s.exchange->textureHandle) {
        s.context->UpdateSubresource(s.filtered.Get(), 0, nullptr, s.exchange + 1, s.size.rowBytes(), 0);
        return true;
    }
    if (!s.shared) {
        if (s.exchange->textureHandle == hostTextureToken) {
            if (!s.offered) throw std::runtime_error("TxK reported a missing launcher texture");
            s.shared = s.offered;
        } else {
            // A legacy DXGI resource token is usable across processes and isn't a kernel handle.
            const auto token = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(s.exchange->textureHandle));
            check(s.device->OpenSharedResource(token, IID_PPV_ARGS(&s.shared)), "Open TxK's shared stereo texture");
        }
        check(s.shared.As(&s.mutex), "Get game texture mutex");
    }
    check(s.mutex->AcquireSync(1, textureTimeoutMs), "Acquire TxK frame texture");
    s.context->CopySubresourceRegion(s.filtered.Get(), 0, 0, 0, 0, s.shared.Get(), 0, nullptr);
    check(s.mutex->ReleaseSync(0), "Release TxK frame texture");
    return true;
}

ID3D11Texture2D* GameFeed::resolved() const { return state->filtered.Get(); }
bool GameFeed::finished() const {
    if (!state->finished && WaitForSingleObject(state->process.get(), 0) == WAIT_OBJECT_0) {
        state->recordExit();
    }
    return state->finished;
}

bool GameFeed::saveResolvedFrame(const wchar_t* path, DXGI_FORMAT format) const {
    const auto& s = *state;
    const std::wstring temporary = std::wstring(path) + L".tmp";
    auto desc = stereoDescription(s.size);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(s.device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    s.context->CopyResource(staging.Get(), s.filtered.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(s.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const bool written = writeTextureDds(temporary.c_str(), desc.Width, desc.Height, format, mapped);
    s.context->Unmap(staging.Get(), 0);
    if (written && MoveFileExW(temporary.c_str(), path, MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(temporary.c_str());
    return false;
}

int verifyGameFeed(const wchar_t* executable, RenderSize size) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                           D3D11_SDK_VERSION, &device, nullptr, &context), "Create local game-feed test device");
    constexpr Fov fovs[2]{{0.9f, 0.9f, 0.9f, 0.9f}, {0.9f, 0.9f, 0.9f, 0.9f}};
    GameFeed game(device.Get(), executable, fovs, size);
    auto desc = stereoDescription(size);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (GetEnvironmentVariableW(L"TXK_OPENXR_SRGB", nullptr, 0) != 0) {
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    }
    ComPtr<ID3D11Texture2D> readback;
    check(device->CreateTexture2D(&desc, nullptr, &readback), "Allocate game verification readback");
    const bool powerupAudit = GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_POWERUP", nullptr, 0) != 0;
    const bool scoreAudit = GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_SCORE", nullptr, 0) != 0;
    const int frameCount = scoreAudit ? 295 : (powerupAudit ? 260 : 100);
    std::chrono::steady_clock::time_point start{};
    for (int frame = 0; frame < frameCount; ++frame) {
        const float x = frame < frameCount / 2 ? 0 : 0.1f;
        const Pose head{{0, 0, 0, 1}, {x, 0, 0}};
        const Pose eyes[2]{{{0, 0, 0, 1}, {x - 0.032f, 0, 0}}, {{0, 0, 0, 1}, {x + 0.032f, 0, 0}}};
        game.request(eyes, head);
        if (!game.receive(frame == 0 ? 12000 : 2000)) throw std::runtime_error("Timed out receiving TxK frame");
        if (frame == 0) start = std::chrono::steady_clock::now();
    }
    context->CopyResource(readback.Get(), game.resolved());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read resolved TxK frame");
    // Include completion, not just submission of the last queued GPU frame.
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::array<unsigned, 2> visible{};
    unsigned different = 0;
    for (UINT y = 0; y < desc.Height; ++y) {
        const auto* row = reinterpret_cast<const std::uint32_t*>(
            static_cast<const char*>(mapped.pData) + y * mapped.RowPitch);
        for (int x = 0; x < size.width; ++x) {
            const auto left = row[x] & 0xffffff;
            const auto right = row[x + size.width] & 0xffffff;
            visible[0] += left != 0;
            visible[1] += right != 0;
            different += left != right;
        }
    }
    context->Unmap(readback.Get(), 0);
    if (!visible[0] || !visible[1] || !different) throw std::runtime_error("Resolved TxK image lacks distinct eye content");
    wchar_t capturePath[1024]{};
    const DWORD captureLength = GetEnvironmentVariableW(L"TXK_VERIFY_CAPTURE", capturePath, 1024);
    if (captureLength && (captureLength >= 1024 || !game.saveResolvedFrame(capturePath, desc.Format))) {
        throw std::runtime_error("Could not write TxK verification capture");
    }
    std::printf("Received %d consecutive TxK frames after startup in %.2f s (%.1f frames/s) "
                "at %d x %d per eye (%dx rendering). "
                "Nonblack pixels: %u left, %u right. Distinct eye pixels: %u.\n",
                frameCount - 1, elapsed, (frameCount - 1) / elapsed,
                size.width, size.height, size.scale, visible[0], visible[1], different);
    return 0;
}

}  // namespace txk
