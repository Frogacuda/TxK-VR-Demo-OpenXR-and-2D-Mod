#include <windows.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <DirectXMath.h>
#include <Xinput.h>
#include <objbase.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>

#include "game_protocol.h"
#include "texture_capture.h"
#ifdef TXK_STAGE_AUDIT
#include "stage_audit.h"
#endif

using Microsoft::WRL::ComPtr;

namespace {

constexpr int baseEyeSize = txk::RenderSize{}.width;
using txk::Fov;
using txk::Pose;

Pose uprightOrigin(const Pose& head, const Pose& previousOrigin) {
    using namespace DirectX;
    Pose origin = head;
    const auto orientation = XMVectorSet(head.quaternion[0], head.quaternion[1],
                                         head.quaternion[2], head.quaternion[3]);
    const auto forward = XMVector3Rotate(XMVectorSet(0, 0, -1, 0), orientation);
    const float x = XMVectorGetX(forward);
    const float z = XMVectorGetZ(forward);
    // At vertical gaze the horizontal heading is undefined. Keep the last
    // heading (initially OpenXR LOCAL forward) while still resetting position.
    if (x * x + z * z < 1e-4f) {
        std::memcpy(origin.quaternion, previousOrigin.quaternion, sizeof(origin.quaternion));
    } else {
        const float halfYaw = 0.5f * std::atan2(-x, -z);
        origin.quaternion[0] = 0;
        origin.quaternion[1] = std::sin(halfYaw);
        origin.quaternion[2] = 0;
        origin.quaternion[3] = std::cos(halfYaw);
    }
    return origin;
}

Pose relativePose(const Pose& pose, const Pose& origin) {
    using namespace DirectX;
    const auto rotation = XMVectorSet(pose.quaternion[0], pose.quaternion[1],
                                      pose.quaternion[2], pose.quaternion[3]);
    const auto inverse = XMQuaternionInverse(XMVectorSet(origin.quaternion[0], origin.quaternion[1],
                                                         origin.quaternion[2], origin.quaternion[3]));
    const auto offset = XMVectorSet(pose.position[0] - origin.position[0],
                                    pose.position[1] - origin.position[1],
                                    pose.position[2] - origin.position[2], 0.0f);
    const auto localRotation = XMQuaternionMultiply(rotation, inverse);
    const auto localPosition = XMVector3Rotate(offset, inverse);
    return {{XMVectorGetX(localRotation), XMVectorGetY(localRotation),
             XMVectorGetZ(localRotation), XMVectorGetW(localRotation)},
            {XMVectorGetX(localPosition), XMVectorGetY(localPosition), XMVectorGetZ(localPosition)}};
}

struct BackgroundStep {
    float ticks;
    bool sampleTrail;
};
struct BackgroundClock {
    using Clock = std::chrono::steady_clock;
    Clock::time_point lastFrame{};
    double untilTrailSample = 1;
    std::array<BackgroundStep, 4> steps{};
    unsigned count = 0;
    bool active = false;
    bool updating = false;
    bool sampleTrail = true;
    float stepTicks = 1;
    std::uint32_t emitterSeed = 1;
    std::array<std::uint32_t, 2> vectorSeed{2, 3};

    void beginPass(bool enabled) {
        active = enabled;
        count = 0;
        if (!enabled) {
            lastFrame = {};
            untilTrailSample = 1;
        }
    }

    void beginFrame(Clock::time_point now, int gameplayHz) {
        double elapsed = std::chrono::duration<double>(now - lastFrame).count() * gameplayHz;
        if (lastFrame == Clock::time_point{} || elapsed > 3) {
            // A stalled renderer resumes at normal speed instead of
            // replaying the time during which it could not draw.
            elapsed = 1;
            untilTrailSample = 1;
        }
        lastFrame = now;
        while (elapsed > 1e-6 && count < steps.size()) {
            const bool sample = elapsed >= untilTrailSample;
            const double slice = sample ? untilTrailSample : elapsed;
            steps[count++] = {static_cast<float>(slice), sample};
            elapsed -= slice;
            untilTrailSample = sample ? 1 : untilTrailSample - slice;
        }
    }
};

int gameCommandLineRate() {
    constexpr auto flag = L" --txk-gameplay-hz ";
    const auto* argument = std::wcsstr(GetCommandLineW(), flag);
    if (!argument) return txk::defaultGameplayHz;
    const std::wstring_view value(argument + std::wcslen(flag));
    const int rate = txk::parseGameplayHz(value.substr(0, value.find_first_of(L" \t")));
    return rate ? rate : txk::defaultGameplayHz;
}

struct LiveGame {
    using Clock = std::chrono::steady_clock;
    using MixerControl = int (WINAPI*)(void*);
    const int gameplayHz = gameCommandLineRate();
    const std::chrono::nanoseconds tickPeriod = std::chrono::nanoseconds(1'000'000'000) / gameplayHz;

    txk::RenderSize size;
    txk::Exchange* exchange = nullptr;
    HANDLE request = nullptr;
    HANDLE completed = nullptr;
    HANDLE stop = nullptr;
    HANDLE offeredTexture = nullptr;
    HANDLE presenting = nullptr;
    HANDLE tickTimer = nullptr;
    void* audioSystem = nullptr;
    MixerControl suspendMixer = nullptr;
    MixerControl resumeMixer = nullptr;
    Clock::time_point nextTick{};
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Texture2D> filter;
    ComPtr<ID3D11Texture2D> readback;
    ComPtr<ID3D11ShaderResourceView> filterView;
    ComPtr<IDXGIKeyedMutex> mutex;
    ComPtr<ID3D11DeviceContext> context;
    bool requested = false;
    bool independentPasses = false;
    bool renderOnly = false;
    bool reservedRequest = false;
    Clock::time_point passStart{};
    Clock::duration lastRenderCost{};
    Clock::duration desktopFramePeriod{};
    Clock::time_point nextDesktopFrame{};
    Clock::time_point nextDesktopRefreshCheck{};
    bool desktopPassScheduled = false;
    bool submitDesktopFrame = true;
    BackgroundClock background;
    std::byte* retainedPlayerDraw = nullptr;
    bool independentGameplayDraw = false;
    std::uint32_t* redrawRandomState = nullptr;
    std::uint32_t simulationRandomState = 0;
    std::uint32_t drawRandomSeed = 0;
    std::uint32_t lastGeometrySlot = 0;
    bool recenterPending = false;
    bool recentered = false;
    Pose origin{{0, 0, 0, 1}, {0, 0, 0}};
    Pose head{{0, 0, 0, 1}, {0, 0, 0}};
    Pose eyes[2]{{{0, 0, 0, 1}, {-0.032f, 0, 0}}, {{0, 0, 0, 1}, {0.032f, 0, 0}}};

    static HRESULT report(HRESULT result, const char* operation) {
        if (auto* log = std::fopen("txk-live.log", "a")) {
            std::fprintf(log, "%s: 0x%08lx\n", operation, static_cast<unsigned long>(result));
            std::fclose(log);
        }
        return result;
    }

    void createTickTimer() {
        if (tickTimer) return;
        tickTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!tickTimer) tickTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    void setup() {
        constexpr auto versioned = L" --txk-live-v2 ";
        constexpr auto legacy = L" --txk-live ";
        const auto* flag = std::wcsstr(GetCommandLineW(), versioned);
        const bool hasSize = flag != nullptr;
        if (!flag) flag = std::wcsstr(GetCommandLineW(), legacy);
        if (!flag) return;
        unsigned long arguments[4]{};
        const auto skip = std::wcslen(hasSize ? versioned : legacy);
        const int fields = std::swscanf(flag + skip, L"%lu %lu %lu %lu %d %d %d",
                                       &arguments[0], &arguments[1], &arguments[2], &arguments[3],
                                       &size.width, &size.height, &size.scale);
        if (fields != (hasSize ? 7 : 4) || !size.valid()) return;
        const auto handle = [](unsigned long value) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)); };
        exchange = static_cast<txk::Exchange*>(MapViewOfFile(handle(arguments[0]), FILE_MAP_WRITE, 0, 0,
                                                            txk::mappingBytes(size)));
        CloseHandle(handle(arguments[0]));
        request = handle(arguments[1]);
        completed = handle(arguments[2]);
        stop = handle(arguments[3]);
        constexpr auto gpuFlag = L" --txk-gpu-texture ";
        const auto* gpu = std::wcsstr(GetCommandLineW(), gpuFlag);
        unsigned long gpuHandle = 0;
        if (gpu && std::swscanf(gpu + std::wcslen(gpuFlag), L"%lu", &gpuHandle) == 1) {
            offeredTexture = handle(gpuHandle);
        }
        constexpr auto clockFlag = L" --txk-fixed-clock ";
        const auto* clock = std::wcsstr(GetCommandLineW(), clockFlag);
        unsigned long presentationHandle = 0;
        if (clock && std::swscanf(clock + std::wcslen(clockFlag), L"%lu", &presentationHandle) == 1) {
            presenting = handle(presentationHandle);
            createTickTimer();
        }
    }

    void begin() {
        const HANDLE events[]{stop, request};
        const DWORD status = reservedRequest ? WAIT_OBJECT_0 + 1 :
            WaitForMultipleObjects(2, events, FALSE, presenting ? 0 : 100);
        reservedRequest = false;
        if (status == WAIT_OBJECT_0) PostQuitMessage(0);
        requested = status == WAIT_OBJECT_0 + 1;
        if (!requested) return;
        eyes[0] = exchange->eyes[0];
        eyes[1] = exchange->eyes[1];
        head = exchange->head;
        if (recenterPending) {
            origin = uprightOrigin(head, origin);
            recenterPending = false;
            recentered = true;
            if (auto* log = std::fopen("txk-live.log", "a")) {
                std::fputs("Recentered TxK view.\n", log);
                std::fclose(log);
            }
        }
        if (recentered) {
            // Rebase the game cameras together. The OpenXR host still submits
            // the original tracking-space eye poses for headset reprojection.
            eyes[0] = relativePose(eyes[0], origin);
            eyes[1] = relativePose(eyes[1], origin);
            head = relativePose(head, origin);
        }
    }

    void waitForPresentation() {
        const HANDLE events[]{stop, presenting};
        auto status = WaitForMultipleObjects(2, events, FALSE, 0);
        if (status == WAIT_TIMEOUT) {
            nextTick = {};
            const bool mixerSuspended = audioSystem && suspendMixer && resumeMixer &&
                                        suspendMixer(audioSystem) == 0;
            status = WaitForMultipleObjects(2, events, FALSE, INFINITE);
            // A stopped game also needs an active mixer for normal shutdown.
            if (mixerSuspended) resumeMixer(audioSystem);
        }
        if (status == WAIT_OBJECT_0) PostQuitMessage(0);
    }

    void scheduleNextTick(Clock::time_point now) {
        // Keep ordinary timer jitter from shifting the next deadline. Discard old
        // deadlines after a stall so resuming cannot trigger a burst of game ticks.
        if (nextTick == Clock::time_point{} || now >= nextTick + tickPeriod) nextTick = now;
        nextTick += tickPeriod;
    }

    bool startPass(bool mayRedraw) {
        if (!presenting) return true;
        waitForPresentation();
        independentPasses = true;
        renderOnly = false;
        auto now = Clock::now();
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(nextTick - now);
        if (remaining.count() > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -(remaining.count() + 99) / 100;
            if (tickTimer && SetWaitableTimer(tickTimer, &due, 0, nullptr, nullptr, FALSE)) {
                const HANDLE events[]{stop, tickTimer, request};
                auto status = WaitForMultipleObjects(mayRedraw ? 3 : 2, events, FALSE, INFINITE);
                if (status == WAIT_OBJECT_0 + 2) {
                    reservedRequest = true;
                    now = Clock::now();
                    if (nextTick - now > lastRenderCost) {
                        passStart = now;
                        renderOnly = true;
                        return false;
                    }
                    status = WaitForMultipleObjects(2, events, FALSE, INFINITE);
                }
                if (status == WAIT_OBJECT_0) PostQuitMessage(0);
            } else {
                const auto millis = (remaining.count() + 999'999) / 1'000'000;
                if (WaitForSingleObject(stop, static_cast<DWORD>(millis)) == WAIT_OBJECT_0) {
                    PostQuitMessage(0);
                }
            }
        }
        now = Clock::now();
        scheduleNextTick(now);
        passStart = now;
        return true;
    }

    void finishPass(bool uploaded) {
        if (independentPasses) {
            if (uploaded) lastRenderCost = Clock::now() - passStart;
            return;
        }
        finishTick();
    }

    void waitForDesktopDeadline(Clock::time_point deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) return;
        createTickTimer();
        LARGE_INTEGER due{};
        due.QuadPart = -(remaining.count() + 99) / 100;
        if (tickTimer && SetWaitableTimer(tickTimer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(tickTimer, INFINITE);
        } else {
            Sleep(static_cast<DWORD>((remaining.count() + 999'999) / 1'000'000));
        }
    }

    void updateDesktopRefresh(const DEVMODEW& mode) {
        DWORD hz = (mode.dmFields & DM_DISPLAYFREQUENCY) ? mode.dmDisplayFrequency : 0;
#ifdef TXK_STAGE_AUDIT
        wchar_t value[8]{};
        const auto length = GetEnvironmentVariableW(L"TXK_AUDIT_DESKTOP_HZ", value, 8);
        unsigned rate = 0;
        wchar_t trailing{};
        if (length > 0 && length < 8 && std::swscanf(value, L"%u%lc", &rate, &trailing) == 1 && rate > 1) {
            hz = rate;
        }
#endif
        const auto period = hz > 1 ? std::chrono::nanoseconds(1'000'000'000) / hz : std::chrono::nanoseconds{};
        if (period != desktopFramePeriod) {
            desktopFramePeriod = period;
            nextDesktopFrame = {};
        }
        nextDesktopRefreshCheck = Clock::now() + std::chrono::seconds(1);
    }

    bool startDesktopPass(bool mayRedraw) {
        desktopPassScheduled = true;
        renderOnly = false;
        submitDesktopFrame = true;
        if (Clock::now() >= nextDesktopRefreshCheck) {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode);
            updateDesktopRefresh(mode);
        }
        if (desktopFramePeriod == Clock::duration::zero()) {
            waitForDesktopDeadline(nextTick);
            passStart = Clock::now();
            scheduleNextTick(passStart);
            return true;
        }

        if (nextDesktopFrame == Clock::time_point{}) nextDesktopFrame = Clock::now();
        const auto deadline = mayRedraw && nextDesktopFrame < nextTick ? nextDesktopFrame : nextTick;
        waitForDesktopDeadline(deadline);
        auto now = Clock::now();
        // Combine a display frame and gameplay tick if a separate draw would
        // run into the next simulation deadline.
        if (now < nextTick && (!mayRedraw || nextTick - now <= lastRenderCost)) {
            waitForDesktopDeadline(nextTick);
            now = Clock::now();
        }
        const bool simulationDue = now >= nextTick;
        submitDesktopFrame = now >= nextDesktopFrame || now + lastRenderCost >= nextDesktopFrame;
        if (submitDesktopFrame) {
            if (now >= nextDesktopFrame + desktopFramePeriod) nextDesktopFrame = now;
            nextDesktopFrame += desktopFramePeriod;
        }
        if (simulationDue) scheduleNextTick(now);
        passStart = now;
        renderOnly = !simulationDue;
        return simulationDue;
    }

    void finishDesktopTick() {
        if (desktopPassScheduled) {
            lastRenderCost = Clock::now() - passStart;
            return;
        }
        scheduleNextTick(Clock::now());
        waitForDesktopDeadline(nextTick);
    }

    void restoreSimulationRandomState() {
        if (!redrawRandomState) return;
        *redrawRandomState = simulationRandomState;
        redrawRandomState = nullptr;
    }

    void finishTick() {
        if (!presenting) return;
        const auto now = Clock::now();
        scheduleNextTick(now);
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(nextTick - now);
        if (remaining.count() > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -(remaining.count() + 99) / 100;
            if (tickTimer && SetWaitableTimer(tickTimer, &due, 0, nullptr, nullptr, FALSE)) {
                const HANDLE events[]{stop, tickTimer};
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0) {
                    PostQuitMessage(0);
                    return;
                }
            } else {
                const auto millis = (remaining.count() + 999'999) / 1'000'000;
                if (WaitForSingleObject(stop, static_cast<DWORD>(millis)) == WAIT_OBJECT_0) {
                    PostQuitMessage(0);
                    return;
                }
            }
        }
        waitForPresentation();
    }

    HRESULT publish(ID3D11Texture2D* source) {
        if (!source) return E_POINTER;
        if (!context) {
            ComPtr<ID3D11Device> device;
            source->GetDevice(&device);
            D3D11_TEXTURE2D_DESC sourceDesc{};
            source->GetDesc(&sourceDesc);
            if (auto* log = std::fopen("txk-live.log", "w")) {
                std::fprintf(log, "TxK source %ux%u, format %u, samples %u, feature level %#x, device flags %#x.\n",
                             sourceDesc.Width, sourceDesc.Height, sourceDesc.Format, sourceDesc.SampleDesc.Count,
                             device->GetFeatureLevel(), device->GetCreationFlags());
                if (presenting) std::fprintf(log, "TxK fixed gameplay clock: %d Hz.\n", gameplayHz);
                ComPtr<IDXGIDevice> dxgi;
                ComPtr<IDXGIAdapter> adapter;
                DXGI_ADAPTER_DESC adapterInfo{};
                if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
                    SUCCEEDED(adapter->GetDesc(&adapterInfo))) {
                    std::fprintf(log, "TxK producer adapter %ld:%lu (%ls).\n", adapterInfo.AdapterLuid.HighPart,
                                 adapterInfo.AdapterLuid.LowPart, adapterInfo.Description);
                }
                std::fclose(log);
            }
            if (sourceDesc.Width != 2u * size.width * size.scale ||
                sourceDesc.Height != 1u * size.height * size.scale || sourceDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
                sourceDesc.SampleDesc.Count != 1) return E_INVALIDARG;
            D3D11_TEXTURE2D_DESC sharedDesc{};
            sharedDesc.Width = size.width * 2;
            sharedDesc.Height = size.height;
            sharedDesc.MipLevels = 1;
            sharedDesc.ArraySize = 1;
            sharedDesc.Format = sourceDesc.Format;
            sharedDesc.SampleDesc.Count = 1;
            sharedDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            HRESULT result = S_OK;
            if (offeredTexture) {
                ComPtr<ID3D11Device1> device1;
                result = device.As(&device1);
                if (SUCCEEDED(result)) {
                    result = device1->OpenSharedResource1(offeredTexture, IID_PPV_ARGS(&texture));
                }
                CloseHandle(offeredTexture);
                offeredTexture = nullptr;
                if (SUCCEEDED(result)) result = texture.As(&mutex);
                if (SUCCEEDED(result)) {
                    exchange->textureHandle = txk::hostTextureToken;
                } else {
                    texture.Reset();
                }
            }
            if (!exchange->textureHandle) {
                if (FAILED(result)) report(result, "Open shared GPU texture, using CPU transfer");
                auto stagingDesc = sharedDesc;
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.BindFlags = stagingDesc.MiscFlags = 0;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                result = device->CreateTexture2D(&stagingDesc, nullptr, &readback);
                if (FAILED(result)) return report(result, "Allocate CPU transfer buffer");
            }
            if (size.scale == 2) {
                auto filterDesc = sharedDesc;
                filterDesc.Width = sourceDesc.Width;
                filterDesc.Height = sourceDesc.Height;
                filterDesc.MipLevels = 2;
                filterDesc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
                result = device->CreateTexture2D(&filterDesc, nullptr, &filter);
                if (FAILED(result)) return report(result, "Allocate supersampling resolve texture");
                result = device->CreateShaderResourceView(filter.Get(), nullptr, &filterView);
                if (FAILED(result)) return report(result, "Create supersampling resolve view");
            }
            device->GetImmediateContext(&context);
        }
        auto* resolved = source;
        UINT subresource = 0;
        if (filter) {
            // The first mip averages 2×2 render pixels within each eye.
            context->CopySubresourceRegion(filter.Get(), 0, 0, 0, 0, source, 0, nullptr);
            context->GenerateMips(filterView.Get());
            resolved = filter.Get();
            subresource = 1;
        }
        if (readback) {
            context->CopySubresourceRegion(readback.Get(), 0, 0, 0, 0, resolved, subresource, nullptr);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT result = context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped);
            if (FAILED(result)) return report(result, "Read resolved TxK image");
            auto* target = reinterpret_cast<std::byte*>(exchange + 1);
            const unsigned rowBytes = size.rowBytes();
            for (int y = 0; y < size.height; ++y) {
                const auto* row = static_cast<const std::byte*>(mapped.pData) + y * mapped.RowPitch;
                std::memcpy(target + y * rowBytes, row, rowBytes);
            }
            context->Unmap(readback.Get(), 0);
            return S_OK;
        }
        const HRESULT acquired = mutex->AcquireSync(0, 1000);
        if (acquired != S_OK) return report(acquired, "Acquire texture mutex");
        context->CopySubresourceRegion(texture.Get(), 0, 0, 0, 0, resolved, subresource, nullptr);
        return mutex->ReleaseSync(1);
    }
};

LiveGame live;

struct Size { int width, height; };

int supersampleScale() {
    if (live.exchange) return live.size.scale;
    static const int scale = [] {
        wchar_t value[2]{};
        const auto length = GetEnvironmentVariableW(L"TXK_CAPTURE_SSAA", value, 2);
        return length == 1 && value[0] == L'2' ? 2 : 1;
    }();
    return scale;
}

Size captureEyeSize() {
    if (live.exchange) return {live.size.width * live.size.scale, live.size.height * live.size.scale};
    static const Size size = [] {
        wchar_t value[24]{};
        const DWORD length = GetEnvironmentVariableW(L"TXK_CAPTURE_EYE_SIZE", value, 24);
        Size requested{};
        wchar_t trailing = 0;
        if (length > 0 && length < 24 &&
            std::swscanf(value, L"%dx%d%lc", &requested.width, &requested.height, &trailing) == 2 &&
            requested.width >= 512 && requested.width <= 4096 &&
            requested.height >= 512 && requested.height <= 4096) {
            return requested;
        }
        const int side = baseEyeSize * supersampleScale();
        return Size{side, side};
    }();
    return size;
}

struct Viewport { int x, y, width, height; };

struct EyeDescription {
    int eye;
    Fov fov;
    Viewport viewport;
    float pixelsPerTangent[2];
    float offset[3];
};

EyeDescription* liveEyeDescriptions = nullptr;

void setEyeFov(EyeDescription& eye, const Fov& fov) {
    eye.fov = fov;
    eye.pixelsPerTangent[0] = eye.viewport.width / (fov.left + fov.right);
    eye.pixelsPerTangent[1] = eye.viewport.height / (fov.up + fov.down);
}

// These layouts match the fields used by this executable's Oculus 0.4.4 calls.
struct HmdDescription {
    std::byte unused[0x4c];
    Fov defaultFov[2];
    Fov maxFov[2];
    int eyeOrder[2];
    Size resolution;
    int windowPosition[2];
};

struct EyeTexture {
    int api;
    Size size;
    Viewport viewport;
    int padding;
    ID3D11Texture2D* texture;
    ID3D11ShaderResourceView* view;
    std::byte reserved[24];
};

static_assert(sizeof(Pose) == 28 && sizeof(EyeDescription) == 56);
static_assert(offsetof(HmdDescription, eyeOrder) == 0x8c && offsetof(HmdDescription, resolution) == 0x94);
static_assert(sizeof(EyeTexture) == 64 && offsetof(EyeTexture, texture) == 32);

#ifdef TXK_STAGE_AUDIT
unsigned auditFrames = 0;

void logScoreShaderInputs(ID3D11DeviceContext* context, std::FILE* log) {
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    ComPtr<ID3D11Buffer> constants;
    context->GSGetConstantBuffers(0, 1, &constants);
    if (constants) {
        D3D11_BUFFER_DESC desc{};
        constants->GetDesc(&desc);
        if (desc.ByteWidth >= 160) {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Buffer> readback;
            if (SUCCEEDED(device->CreateBuffer(&desc, nullptr, &readback))) {
                context->CopyResource(readback.Get(), constants.Get());
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                    const auto* params = static_cast<const float*>(mapped.pData) + 36;
                    std::fprintf(log, "Score geometry shader Params %.8f %.8f %.8f %.8f\n",
                                 params[0], params[1], params[2], params[3]);
                    context->Unmap(readback.Get(), 0);
                }
            }
        }
    }
    ComPtr<ID3D11Buffer> vertex;
    UINT stride = 0, offset = 0;
    context->IAGetVertexBuffers(0, 1, &vertex, &stride, &offset);
    if (!vertex || stride == 0) return;
    D3D11_BUFFER_DESC desc{};
    vertex->GetDesc(&desc);
    const UINT bytes = stride * 52;
    if (offset > desc.ByteWidth || bytes > desc.ByteWidth - offset) return;
    desc.ByteWidth = bytes;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> readback;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &readback))) return;
    const D3D11_BOX region{offset, 0, 0, offset + bytes, 1, 1};
    context->CopySubresourceRegion(readback.Get(), 0, 0, 0, 0, vertex.Get(), 0, &region);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    auto* data = static_cast<const unsigned char*>(mapped.pData);
    std::uint64_t fingerprint = 14695981039346656037ull;
    for (UINT i = 0; i < bytes; ++i) fingerprint = (fingerprint ^ data[i]) * 1099511628211ull;
    if (stride == 24) {
        std::uint64_t positionAndColor = 14695981039346656037ull;
        double widthSum[2]{};
        for (UINT i = 0; i < 52; ++i) {
            const auto* item = data + i * stride;
            for (unsigned byte = 0; byte < 16; ++byte) {
                positionAndColor = (positionAndColor ^ item[byte]) * 1099511628211ull;
            }
            float widths[2];
            std::memcpy(widths, item + 16, sizeof(widths));
            widthSum[0] += widths[0];
            widthSum[1] += widths[1];
        }
        std::fprintf(log, "Score position/color FNV-1a %016llx; mean TEXCOORD widths %.8f %.8f\n",
                     static_cast<unsigned long long>(positionAndColor), widthSum[0] / 52.0, widthSum[1] / 52.0);
    }
    context->Unmap(readback.Get(), 0);
    std::fprintf(log, "Score first 52 vertices, stride %u offset %u, FNV-1a %016llx\n",
                 stride, offset, static_cast<unsigned long long>(fingerprint));
}

void logScoreTexture(ID3D11DeviceContext* context, std::FILE* log) {
    ComPtr<ID3D11ShaderResourceView> halo;
    context->PSGetShaderResources(0, 1, &halo);
    if (!halo) return;
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11Texture2D> sampled;
    halo->GetResource(&resource);
    if (FAILED(resource.As(&sampled))) return;
    D3D11_TEXTURE2D_DESC desc{};
    sampled->GetDesc(&desc);
    std::fprintf(log, "Score texture %u x %u, %u mip levels, DXGI format %u\n",
                 desc.Width, desc.Height, desc.MipLevels, desc.Format);
    if (desc.Width != 64 || desc.Height != 64 || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) return;

    std::array<unsigned char, 64 * 64 * 4> bitmap{};
    bool haveBitmap = false;
    if (auto* file = std::fopen("Assets/TheDot64.dds", "rb")) {
        std::array<std::uint32_t, 32> header{};
        haveBitmap = std::fread(header.data(), sizeof(header), 1, file) == 1 &&
                     header[0] == 0x20534444 && header[3] == 64 && header[4] == 64 &&
                     header[22] == 32 && header[23] == 0x00ff0000 && header[24] == 0x0000ff00 &&
                     header[25] == 0x000000ff && header[26] == 0xff000000 &&
                     std::fread(bitmap.data(), bitmap.size(), 1, file) == 1;
        std::fclose(file);
    }

    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    desc.MipLevels = desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> readback;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &readback))) return;
    context->CopySubresourceRegion(readback.Get(), 0, 0, 0, 0, sampled.Get(), 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    unsigned alphaSum = 0, nonzero = 0, halfPeak = 0, differing = 0;
    for (unsigned y = 0; y < 64; ++y) {
        const auto* row = static_cast<const unsigned char*>(mapped.pData) + y * mapped.RowPitch;
        for (unsigned x = 0; x < 64; ++x) {
            const auto* gpu = row + 4 * x;
            const auto* file = bitmap.data() + 4 * (64 * y + x);
            differing += gpu[0] != file[2] || gpu[1] != file[1] || gpu[2] != file[0] || gpu[3] != file[3];
            alphaSum += gpu[3];
            nonzero += gpu[3] != 0;
            halfPeak += gpu[3] >= 128;
        }
    }
    context->Unmap(readback.Get(), 0);
    std::fprintf(log, "Score texture alpha sum %u, nonzero %u, half-peak %u\n", alphaSum, nonzero, halfPeak);
    if (haveBitmap) std::fprintf(log, "Score texture vs Assets/TheDot64.dds: %u differing RGBA texels\n", differing);
}

struct ScoreCapture {
    ID3D11DeviceContext* context = nullptr;
    const std::byte* renderer = nullptr;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> view;
    ComPtr<ID3D11RenderTargetView> originalView;
    ComPtr<ID3D11DepthStencilView> originalDepth;
    bool captured = false;

    void begin() {
        if (auditFrames != 255) return;
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        renderer = *reinterpret_cast<std::byte**>(base + 0x193824);
        if (!renderer) return;
        auto* current = *reinterpret_cast<ID3D11DeviceContext* const*>(renderer + 0x7c);
        if (!current) return;
        current->OMGetRenderTargets(1, &originalView, &originalDepth);
        if (!originalView) return;
        if (!view) {
            ComPtr<ID3D11Resource> resource;
            ComPtr<ID3D11Texture2D> source;
            originalView->GetResource(&resource);
            if (FAILED(resource.As(&source))) return;
            D3D11_TEXTURE2D_DESC desc{};
            source->GetDesc(&desc);
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            desc.MiscFlags = 0;
            ComPtr<ID3D11Device> device;
            current->GetDevice(&device);
            D3D11_RENDER_TARGET_VIEW_DESC format{};
            originalView->GetDesc(&format);
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) ||
                FAILED(device->CreateRenderTargetView(texture.Get(), &format, &view))) return;
            constexpr float black[4]{};
            current->ClearRenderTargetView(view.Get(), black);
        }
        context = current;
        auto* isolated = view.Get();
        current->OMSetRenderTargets(1, &isolated, nullptr);
        if (auto* log = std::fopen("score-pass.log", "a")) {
            const auto* width = reinterpret_cast<const float*>(renderer + 0x221c);
            std::fprintf(log, "Score stroke controls %.6f %.6f\n", width[0], width[1]);
            std::fclose(log);
        }
    }

    void end() {
        if (!context) return;
        ComPtr<ID3D11RenderTargetView> current;
        context->OMGetRenderTargets(1, &current, nullptr);
        if (auto* log = std::fopen("score-pass.log", "a")) {
            const auto* center = reinterpret_cast<const float*>(renderer + 0x428);
            const auto* projection = reinterpret_cast<const float*>(renderer + 0x438);
            float clip[4]{};
            for (int row = 0; row < 4; ++row) {
                for (int column = 0; column < 4; ++column) {
                    clip[row] += projection[column * 4 + row] * center[column];
                }
            }
            std::fprintf(log, "Clip center %.5f %.5f %.5f %.5f; render target retained %d\n",
                         clip[0], clip[1], clip[2], clip[3], current.Get() == view.Get());
            const auto* tint = reinterpret_cast<const float*>(renderer + 0x21b8);
            // The original draw sets this state and clears it before returning.
            auto* blend = *reinterpret_cast<ID3D11BlendState* const*>(renderer + 0xa8);
            D3D11_BLEND_DESC blendDesc{};
            if (blend) blend->GetDesc(&blendDesc);
            const auto& color = blendDesc.RenderTarget[0];
            std::fprintf(log, "Score tint %.4f %.4f %.4f %.4f; score blend enabled %d, src %u, dst %u, op %u\n",
                         tint[0], tint[1], tint[2], tint[3], color.BlendEnable,
                         static_cast<unsigned>(color.SrcBlend), static_cast<unsigned>(color.DestBlend),
                         static_cast<unsigned>(color.BlendOp));
            D3D11_RENDER_TARGET_VIEW_DESC targetFormat{};
            originalView->GetDesc(&targetFormat);
            std::fprintf(log, "Score blend alpha src %u, dst %u, op %u; alpha-to-coverage %d; write mask %#x; target format %u\n",
                         static_cast<unsigned>(color.SrcBlendAlpha), static_cast<unsigned>(color.DestBlendAlpha),
                         static_cast<unsigned>(color.BlendOpAlpha), blendDesc.AlphaToCoverageEnable,
                         static_cast<unsigned>(color.RenderTargetWriteMask), static_cast<unsigned>(targetFormat.Format));
            logScoreTexture(context, log);
            logScoreShaderInputs(context, log);
            std::fclose(log);
        }
        auto* original = originalView.Get();
        context->OMSetRenderTargets(1, &original, originalDepth.Get());
        originalView.Reset();
        originalDepth.Reset();
        context = nullptr;
        captured = true;
    }
};

ScoreCapture scoreCapture;
#endif

void captureTexture(const EyeTexture* eyes, const wchar_t* auditFile = nullptr) {
    const bool supersampled = supersampleScale() == 2;
    const auto* logPath = supersampled ? "txk-capture-2x.log" : "txk-capture.log";
    const auto* tempPath = supersampled ? L"txk-eyes-2x.tmp" : L"txk-eyes.tmp";
    const auto* outputPath = supersampled ? L"txk-eyes-2x.dds" : L"txk-eyes.dds";
    if (auditFile) {
        tempPath = L"stage-audit.tmp";
        outputPath = auditFile;
    }
    ID3D11Texture2D* texture = eyes[0].texture;
    if (!texture || texture != eyes[1].texture || !eyes[0].view) return;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    eyes[0].view->GetDesc(&view);
    if (view.Format != DXGI_FORMAT_R8G8B8A8_UNORM && view.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
        && view.Format != DXGI_FORMAT_B8G8R8A8_UNORM && view.Format != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        if (auto* log = std::fopen(logPath, "w")) {
            std::fprintf(log, "Unsupported eye texture format %u (resource format %u, %u samples)\n",
                         view.Format, desc.Format, desc.SampleDesc.Count);
            std::fclose(log);
        }
        return;
    }
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.SampleDesc = {1, 0};
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.MiscFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) return;

    if (desc.SampleDesc.Count > 1) {
        D3D11_TEXTURE2D_DESC resolvedDesc = stagingDesc;
        resolvedDesc.Usage = D3D11_USAGE_DEFAULT;
        resolvedDesc.CPUAccessFlags = 0;
        resolvedDesc.Format = view.Format;
        ComPtr<ID3D11Texture2D> resolved;
        if (FAILED(device->CreateTexture2D(&resolvedDesc, nullptr, &resolved))) return;
        context->ResolveSubresource(resolved.Get(), 0, texture, 0, view.Format);
        context->CopyResource(staging.Get(), resolved.Get());
    } else {
        context->CopyResource(staging.Get(), texture);
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return;
    if (writeTextureDds(tempPath, desc.Width, desc.Height, view.Format, mapped)) {
        MoveFileExW(tempPath, outputPath, MOVEFILE_REPLACE_EXISTING);
    }
    context->Unmap(staging.Get(), 0);
    if (auto* log = std::fopen(logPath, "w")) {
        std::fprintf(log, "Texture %ux%u, format %u (view %u), samples %u\n", desc.Width, desc.Height,
                     desc.Format, view.Format, desc.SampleDesc.Count);
        for (int i = 0; i < 2; ++i) {
            const auto& p = eyes[i].viewport;
            std::fprintf(log, "Eye %d: %d,%d %dx%d\n", i, p.x, p.y, p.width, p.height);
        }
        std::fclose(log);
    }
}

#ifdef TXK_STAGE_AUDIT
void saveScorePass(const EyeTexture* eyes) {
    if (!scoreCapture.captured) return;
    if (scoreCapture.texture) {
        EyeTexture isolated[2]{eyes[0], eyes[1]};
        for (auto& eye : isolated) eye.texture = scoreCapture.texture.Get();
        captureTexture(isolated, L"score-pass.dds");
    }
    scoreCapture.texture.Reset();
    scoreCapture.view.Reset();
    scoreCapture.captured = false;
}
#endif

}  // namespace

#define BRIDGE_EXPORT extern "C" __declspec(dllexport)

BRIDGE_EXPORT HRESULT WINAPI TxkCreateGraphicsFactory(REFIID iid, void** output) {
    // The original enumerates adapters through DXGI 1.0. Devices created from
    // those adapters cannot open the keyed textures used by our frame exchange.
    ComPtr<IDXGIFactory1> factory;
    const auto result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    return SUCCEEDED(result) ? factory->QueryInterface(iid, output) : result;
}

BRIDGE_EXPORT BOOL WINAPI TxkDesktopRect(HWND desktop, RECT* bounds) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode)) {
        *bounds = {0, 0, static_cast<LONG>(mode.dmPelsWidth), static_cast<LONG>(mode.dmPelsHeight)};
        live.updateDesktopRefresh(mode);
        return TRUE;
    }
    return GetWindowRect(desktop, bounds);
}

BRIDGE_EXPORT HRESULT WINAPI TxkDesktopPresent(IDXGISwapChain* swapChain) {
    live.restoreSimulationRandomState();
    // Simulation passes still prepare native draw state even when only the
    // display clock decides whether to submit the finished mono image.
    const auto result = live.submitDesktopFrame ? swapChain->Present(0, 0) : S_FALSE;
#ifdef TXK_STAGE_AUDIT
    if (result == S_OK) auditPresentedTick(live.renderOnly);
#endif
    live.finishDesktopTick();
    return result;
}

BRIDGE_EXPORT int WINAPI TxkInitAudio(void* system, int channels, unsigned flags, void* driverData) {
    const auto fmod = GetModuleHandleW(L"fmod.dll");
    const auto init = reinterpret_cast<int (WINAPI*)(void*, int, unsigned, void*)>(
        GetProcAddress(fmod, "FMOD_System_Init"));
    if (!init) return -1;
    const auto getCount = reinterpret_cast<int (WINAPI*)(void*, int*)>(
        GetProcAddress(fmod, "FMOD_System_GetNumDrivers"));
    // This FMOD version has both narrow and wide name buffers in GetDriverInfo.
    const auto getInfo = reinterpret_cast<int (WINAPI*)(void*, int, char*, wchar_t*, int, GUID*, int*, int*, int*)>(
        GetProcAddress(fmod, "FMOD_System_GetDriverInfo"));
    const auto setDriver = reinterpret_cast<int (WINAPI*)(void*, int)>(
        GetProcAddress(fmod, "FMOD_System_SetDriver"));
    const auto getDriver = reinterpret_cast<int (WINAPI*)(void*, int*)>(
        GetProcAddress(fmod, "FMOD_System_GetDriver"));
    const std::unique_ptr<std::FILE, decltype(&std::fclose)> log(std::fopen("txk-audio.log", "w"), &std::fclose);

    constexpr auto audioFlag = L" --txk-audio ";
    const auto* argument = std::wcsstr(GetCommandLineW(), audioFlag);
    int selected = -1;
    if (argument && getCount && getInfo && setDriver) {
        wchar_t text[39]{};
        GUID wanted{};
        int count = 0;
        if (std::swscanf(argument + std::wcslen(audioFlag), L"%38ls", text) == 1 &&
            SUCCEEDED(CLSIDFromString(text, &wanted)) && getCount(system, &count) == 0) {
            for (int i = 0; i < count; ++i) {
                GUID actual{};
                if (getInfo(system, i, nullptr, nullptr, 0, &actual, nullptr, nullptr, nullptr) == 0 &&
                    IsEqualGUID(wanted, actual) && setDriver(system, i) == 0) {
                    selected = i;
                    break;
                }
            }
        }
    }
    if (log && argument && selected < 0) {
        std::fputs("Requested headset output could not be selected. Using the Windows default.\n", log.get());
    }

    int result = init(system, channels, flags, driverData);
    if (result != 0 && selected >= 0 && setDriver(system, 0) == 0) {
        if (log) std::fprintf(log.get(), "Headset audio initialization failed (%d). Retrying the default.\n", result);
        selected = -1;
        result = init(system, channels, flags, driverData);
    }
    if (result == 0) {
        live.audioSystem = system;
        live.suspendMixer = reinterpret_cast<LiveGame::MixerControl>(GetProcAddress(fmod, "FMOD_System_MixerSuspend"));
        live.resumeMixer = reinterpret_cast<LiveGame::MixerControl>(GetProcAddress(fmod, "FMOD_System_MixerResume"));
    }

    if (log) {
        int active = -1;
        wchar_t name[256]{};
        if (result == 0 && getDriver && getInfo && getDriver(system, &active) == 0 &&
            getInfo(system, active, nullptr, name, 256, nullptr, nullptr, nullptr, nullptr) == 0) {
            std::fprintf(log.get(), "FMOD output (%s): %ls [driver %d]\n",
                         selected >= 0 && selected == active ? "OpenXR headset" : "Windows default", name, active);
        } else {
            std::fprintf(log.get(), "FMOD initialization result: %d\n", result);
        }
    }
    return result;
}

BRIDGE_EXPORT void __cdecl TxkFilterController(XINPUT_STATE* state) {
    static WORD previousButtons = 0;
    const WORD buttons = state->Gamepad.wButtons;
    const auto pressed = buttons & ~previousButtons;
    previousButtons = buttons;

    if (live.exchange) {
        if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) live.recenterPending = true;
        state->Gamepad.wButtons &= ~XINPUT_GAMEPAD_LEFT_SHOULDER;
    }

    if (pressed & XINPUT_GAMEPAD_Y) {
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto* game = *reinterpret_cast<const std::byte* const*>(base + 0x19381c);
        // The title renderer runs in screen mode 0x20. Bits 0 and 1
        // are separate pause and transition flags.
        if (game && (*reinterpret_cast<const unsigned*>(game + 0x64) & 0xfc) == 0x20) {
            *reinterpret_cast<unsigned char*>(base + 0x193829) = 1;
        }
    }
}

#ifdef TXK_STAGE_AUDIT
BRIDGE_EXPORT void __cdecl TxkScoreDrawBegin() { scoreCapture.begin(); }
BRIDGE_EXPORT void __cdecl TxkScoreDrawEnd() { scoreCapture.end(); }
#endif

BRIDGE_EXPORT const HmdDescription* __cdecl TxkCreateHmd(int) {
    static constexpr Fov fov{0.9f, 0.9f, 0.9f, 0.9f};
    static HmdDescription hmd{
        {}, {fov, fov}, {fov, fov}, {0, 1}, {2 * baseEyeSize, baseEyeSize}, {0, 0},
    };
    live.setup();
    if (live.exchange) {
        for (int i = 0; i < 2; ++i) {
            hmd.defaultFov[i] = live.exchange->fov[i];
            hmd.maxFov[i] = live.exchange->fov[i];
        }
    }
#ifdef TXK_STAGE_AUDIT
    else {
        wchar_t values[128]{};
        const DWORD length = GetEnvironmentVariableW(L"TXK_AUDIT_FOV", values, 128);
        Fov eyes[2]{};
        wchar_t trailing;
        if (length && length < 128 &&
            std::swscanf(values, L"%f %f %f %f %f %f %f %f %lc",
                &eyes[0].up, &eyes[0].down, &eyes[0].left, &eyes[0].right,
                &eyes[1].up, &eyes[1].down, &eyes[1].left, &eyes[1].right, &trailing) == 8) {
            bool valid = true;
            for (const Fov& eye : eyes) {
                for (float tangent : {eye.up, eye.down, eye.left, eye.right}) {
                    valid &= tangent > 0.0f && tangent < 4.0f;
                }
            }
            if (valid) {
                std::memcpy(hmd.defaultFov, eyes, sizeof(eyes));
                std::memcpy(hmd.maxFov, eyes, sizeof(eyes));
            }
        }
    }
#endif
    return &hmd;
}

BRIDGE_EXPORT std::uint64_t __cdecl TxkEyeSize(const void*, int, Fov, float) {
    const Size size = captureEyeSize();
    return static_cast<std::uint64_t>(size.height) << 32 | size.width;
}

BRIDGE_EXPORT int __cdecl TxkConfigure(const void*, const void*, unsigned, const Fov* fovs,
                                       EyeDescription* output) {
    const Size size = captureEyeSize();
    for (int i = 0; i < 2; ++i) {
        output[i] = {i, {}, {i * size.width, 0, size.width, size.height},
                     {}, {i == 0 ? 0.032f : -0.032f, 0, 0}};
        setEyeFov(output[i], fovs[i]);
    }
    if (live.exchange) liveEyeDescriptions = output;
    return 1;
}

BRIDGE_EXPORT void __cdecl TxkEyePoses(const void*, unsigned, const float* offsets, Pose* output, void*) {
    if (live.exchange) {
        std::memcpy(output, live.eyes, sizeof(live.eyes));
        return;
    }
    for (int i = 0; i < 2; ++i) {
        output[i] = {{0, 0, 0, 1}, {-offsets[i*3], -offsets[i*3 + 1], -offsets[i*3 + 2]}};
    }
#ifdef TXK_STAGE_AUDIT
    // Change only the cameras for the frame captured by the transition fixture.
    // Keeping the eye centers fixed makes the roll reversible in the readback.
    static const unsigned rollFrame =
        GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_GATE", nullptr, 0) ? transitionGateFrame() : 420;
    if (auditFrames + 1 == rollFrame) {
        wchar_t value[16]{};
        const auto length = GetEnvironmentVariableW(L"TXK_AUDIT_RING_ROLL", value, 16);
        float degrees = 0;
        wchar_t trailing = 0;
        if (length && length < 16 && std::swscanf(value, L"%f%lc", &degrees, &trailing) == 1 &&
            std::abs(degrees) <= 45) {
            constexpr float halfRadiansPerDegree = 0.00872664626f;
            const float angle = degrees * halfRadiansPerDegree;
            for (int i = 0; i < 2; ++i) {
                output[i].quaternion[2] = std::sin(angle);
                output[i].quaternion[3] = std::cos(angle);
            }
        }
    }
#endif
}

BRIDGE_EXPORT void* __cdecl TxkTrackingState(void* output, const void*, double) {
    std::memset(output, 0, 0xd8);
    const Pose neutral{{0, 0, 0, 1}, {0, 0, 0}};
    const unsigned tracked = 3;
    const auto& pose = live.exchange ? live.head : neutral;
    std::memcpy(output, &pose, sizeof(pose));
    std::memcpy(static_cast<std::byte*>(output) + 0xbc, &tracked, sizeof(tracked));
    return output;
}

// These entry points are used only by the opt-in executable's main-loop and draw guards.
static bool startGamePass(std::byte* game, bool tryGameplay, bool desktop = false, bool adaptiveBackground = false) {
    if (!game) return true;
    std::uint32_t mode{};
    std::memcpy(&mode, game + 0x64, sizeof(mode));
    const bool title = (mode & 0xff) == 0x22;
    const bool gameplay = tryGameplay && (mode & 0xff) == 0 &&
        !*reinterpret_cast<std::byte* const*>(game + 0x70c8);
    const bool simulation = desktop ? live.startDesktopPass(title || gameplay) : live.startPass(title || gameplay);
    live.background.beginPass(adaptiveBackground && (desktop || live.presenting) && (title || gameplay));
    if (!simulation) {
        // The right eye consumes the title draw request. Renew it for extra draws.
        if (title) game[0x7890] = std::byte{1};
        return false;
    }
    if (auto* player = live.retainedPlayerDraw) {
        auto*& head = *reinterpret_cast<std::byte**>(player + 0x408);
        // The prior eyes have finished with this list. Release it with the game's own
        // allocator before the simulation can destroy or replace the player.
        using Free = void (__cdecl *)(void*);
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto release = reinterpret_cast<Free>(base + 0xb41d0);
        while (auto* node = head) {
            head = *reinterpret_cast<std::byte**>(node + 0x54);
            release(node);
        }
        player[0x40c] = std::byte{0};
        live.retainedPlayerDraw = nullptr;
    }
    live.independentGameplayDraw = (desktop || live.presenting) && gameplay;
    return true;
}

BRIDGE_EXPORT int __cdecl TxkStartPass(std::byte* game) {
    return startGamePass(game, false);
}

BRIDGE_EXPORT int __cdecl TxkStartGameplayPass(std::byte* game) {
    return startGamePass(game, true);
}

BRIDGE_EXPORT int __cdecl TxkStartDesktopPass(std::byte* game) {
    return startGamePass(game, false, true);
}

BRIDGE_EXPORT int __cdecl TxkStartDesktopGameplayPass(std::byte* game) {
    return startGamePass(game, true, true);
}

BRIDGE_EXPORT int __cdecl TxkStartAdaptiveGameplayPass(std::byte* game) {
    return startGamePass(game, true, false, true);
}

BRIDGE_EXPORT int __cdecl TxkStartAdaptiveDesktopGameplayPass(std::byte* game) {
    return startGamePass(game, true, true, true);
}

BRIDGE_EXPORT int __cdecl TxkRetainPlayerDraw(std::byte* player) {
    if (!live.independentGameplayDraw) return 0;
    live.retainedPlayerDraw = player;
    return 1;
}

BRIDGE_EXPORT int __cdecl TxkEndParticleLists() {
    return !live.independentGameplayDraw;
}

BRIDGE_EXPORT int __cdecl TxkUseStockBackgroundUpdate() {
    return !live.background.active;
}

BRIDGE_EXPORT int __cdecl TxkBackgroundReferenceSample() {
    return !live.background.updating || live.background.sampleTrail;
}

BRIDGE_EXPORT const double* __cdecl TxkBackgroundTrail(const std::byte* particle, unsigned index) {
    using Position = std::array<double, 3>;
    const auto sample = [particle](unsigned slot) {
        return reinterpret_cast<const double*>(particle + 0x150 + (slot & 255) * sizeof(Position));
    };
    const double* older = sample(index);
    if (!live.background.active || !live.background.count) return older;
    const auto length = *reinterpret_cast<const unsigned*>(particle + 0x1d5c);
    const auto available = *reinterpret_cast<const unsigned*>(particle + 0x1d54);
    if (length >= available) return older;

    if (length == 0) return reinterpret_cast<const double*>(particle + 0x20);
    const double fraction = 1 - live.background.untilTrailSample;
    if (fraction <= 0) return older;
    const auto* newer = sample(index + 1);
    // The native draw consumes this XYZ immediately. Leave particle state and
    // its ring untouched so the second eye and the next update see the same data.
    static Position position;
    for (unsigned i = 0; i < position.size(); ++i) {
        position[i] = older[i] + fraction * (newer[i] - older[i]);
    }
    return position.data();
}

BRIDGE_EXPORT void __cdecl TxkBackgroundOscillators(std::byte* particle) {
    // These eight phase increments are expressed in legacy ticks. Depth,
    // opacity and rotation already take the emitter's elapsed-time scalar.
    auto* rates = reinterpret_cast<float*>(particle + 0x1d80);
    std::array<float, 8> saved{};
    const bool adapt = live.background.updating && live.background.stepTicks != 1;
    if (adapt) {
        std::memcpy(saved.data(), rates, sizeof(saved));
        for (unsigned i = 0; i < saved.size(); ++i) rates[i] = saved[i] * live.background.stepTicks;
    }
    static const auto update = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) + 0x51840;
    __asm {
        mov eax, particle
        call update
    }
    if (adapt) std::memcpy(rates, saved.data(), sizeof(saved));
}

static std::uint32_t& gameRandomSeed() {
    // The original Visual C++ runtime keeps rand()'s seed in thread-local data.
    using GetThreadData = std::byte* (__cdecl *)();
    static const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto threadData = reinterpret_cast<GetThreadData>(base + 0xbdf22);
    return *reinterpret_cast<std::uint32_t*>(threadData() + 0x14);
}

static void updateBackgroundVectorLayer(std::byte* layer) {
    static const auto update = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)) + 0x38890;
    __asm {
        push esi
        mov esi, layer
        call update
        pop esi
    }
}

// These two presentation-only effects consume the same slices. The native
// trail ring advances on gameplay tick boundaries even when motion uses a partial
// step. Both eyes draw the same state through the game's untouched geometry path.
static void stepBackground(bool vectors, std::byte* object, std::uint32_t& randomState) {
    if (!live.background.count) return;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    auto* effects = *reinterpret_cast<std::byte**>(base + 0x1937dc);
    if (!effects || (effects[0x64] & std::byte{1}) != std::byte{}) return;
    auto& timeScale = *reinterpret_cast<float*>(effects + 0x98);
    const float legacyScale = timeScale;
    using UpdateList = void (__stdcall *)(std::byte*);
    const auto updateList = reinterpret_cast<UpdateList>(base + 0x31d20);
    auto& seed = gameRandomSeed();
    const auto savedSeed = seed;
    seed = randomState;
    live.background.updating = true;
    for (unsigned i = 0; i < live.background.count; ++i) {
        const auto step = live.background.steps[i];
        live.background.sampleTrail = step.sampleTrail;
        live.background.stepTicks = step.ticks;
        timeScale = legacyScale * step.ticks;
        if (vectors) {
            updateBackgroundVectorLayer(object);
        } else {
            struct EmitterRate { std::byte* emitter; double angularRate; };
            std::array<EmitterRate, 4> rates{};
            unsigned used = 0;
            for (auto* emitter = *reinterpret_cast<std::byte**>(object); emitter && used < rates.size();
                 emitter = *reinterpret_cast<std::byte**>(emitter + 0xc)) {
                // The native list advances its particles before recalculating
                // this scalar for spawning. Prime it with this slice's time.
                *reinterpret_cast<float*>(emitter + 0x424) =
                    *reinterpret_cast<const float*>(emitter + 0x40c) * timeScale;
                auto& angularRate = *reinterpret_cast<double*>(emitter + 0xa8);
                rates[used++] = {emitter, angularRate};
                angularRate *= step.ticks;
            }
            updateList(object);
            for (auto* emitter = *reinterpret_cast<std::byte**>(object); emitter;
                 emitter = *reinterpret_cast<std::byte**>(emitter + 0xc)) {
                for (unsigned j = 0; j < used; ++j) {
                    if (rates[j].emitter == emitter) {
                        *reinterpret_cast<double*>(emitter + 0xa8) = rates[j].angularRate;
                        break;
                    }
                }
            }
        }
    }
    live.background.updating = false;
    timeScale = legacyScale;
    randomState = seed;
    seed = savedSeed;
}

static void advanceBackgroundForFrame(bool presenting) {
    if (!live.background.active || !presenting) return;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    auto* game = *reinterpret_cast<std::byte**>(base + 0x19381c);
    if (!game || (game[0x64] & std::byte{0x81}) != std::byte{}) return;
    live.background.beginFrame(LiveGame::Clock::now(), live.gameplayHz);
    stepBackground(false, game + 0x7888, live.background.emitterSeed);
}

BRIDGE_EXPORT void __cdecl TxkBackgroundVectors(std::byte* vectorLayer) {
    if (live.background.active) {
        const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto* game = *reinterpret_cast<std::byte* const*>(base + 0x19381c);
        stepBackground(true, vectorLayer, live.background.vectorSeed[vectorLayer == game + 0x420]);
    } else if (!live.renderOnly) {
        updateBackgroundVectorLayer(vectorLayer);
    }
}

static void prepareGameplayDraw() {
    if (!live.independentGameplayDraw) return;
    // Extra draws can use random effects without consuming simulation randomness.
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    auto& seed = gameRandomSeed();
    auto* renderer = *reinterpret_cast<std::byte**>(base + 0x193824);
    auto& geometrySlot = *reinterpret_cast<std::uint32_t*>(renderer + 0x20f0);
    if (live.renderOnly) {
        live.simulationRandomState = seed;
        seed = live.drawRandomSeed;
        live.redrawRandomState = &seed;
        // The legacy loop advances this ring after Submit. Use the same
        // geometry slot until the next simulation tick generates new data.
        geometrySlot = live.lastGeometrySlot;
    } else {
        live.drawRandomSeed = seed;
        live.lastGeometrySlot = geometrySlot;
    }
}

BRIDGE_EXPORT void __cdecl TxkPrepareDesktopDraw() {
    prepareGameplayDraw();
    advanceBackgroundForFrame(live.submitDesktopFrame);
}

BRIDGE_EXPORT int __cdecl TxkIsSimulation() {
    return !live.renderOnly;
}

BRIDGE_EXPORT void* __cdecl TxkBeginFrame(void* output, const void*, unsigned) {
    if (live.exchange) {
        prepareGameplayDraw();
        live.begin();
        advanceBackgroundForFrame(live.requested);
        if (live.requested && liveEyeDescriptions) {
            for (int eye = 0; eye < 2; ++eye) {
                setEyeFov(liveEyeDescriptions[eye], live.exchange->fov[eye]);
            }
        }
    }
    std::memset(output, 0, 0x38);
    return output;
}

BRIDGE_EXPORT void __cdecl TxkSubmit(const void*, const Pose*, const EyeTexture* eyes) {
    if (live.exchange) {
        live.restoreSimulationRandomState();
        const bool uploaded = live.requested;
        if (uploaded) {
            live.exchange->result = live.publish(eyes[0].texture);
            live.requested = false;
#ifdef TXK_STAGE_AUDIT
            auditPresentedTick(live.renderOnly);
#endif
            SetEvent(live.completed);
        }
#ifdef TXK_STAGE_AUDIT
        static const bool livePowerup = GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_POWERUP", nullptr, 0) != 0;
        static const bool liveScore = GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_SCORE", nullptr, 0) != 0;
        if (!live.renderOnly && (livePowerup || liveScore) && auditFrames < 285) {
            const auto* capture = auditStageFrame(++auditFrames);
            if (capture && liveScore && !livePowerup) captureTexture(eyes, capture);
            else if (capture && auditFrames == 215) captureTexture(eyes, L"headset-powerup-near.dds");
        }
#endif
        live.finishPass(uploaded);
        return;
    }
#ifdef TXK_STAGE_AUDIT
    saveScorePass(eyes);
    if (const auto* auditFile = auditStageFrame(++auditFrames)) captureTexture(eyes, auditFile);
    finishStageAudit(auditFrames);
#else
    static unsigned frames = 0;
    if (++frames == 90) captureTexture(eyes);
#endif
    Sleep(11);
}
