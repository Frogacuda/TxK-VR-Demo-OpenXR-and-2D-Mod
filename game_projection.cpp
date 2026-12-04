#include <windows.h>
#include <d3d11.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr_platform.h>

#include "game_feed.h"
#include "game_projection.h"
#include "shared_texture.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;
using Microsoft::WRL::ComPtr;

std::wstring queryTxkAudioDevice(XrInstance instance, bool headsetAudio) {
    if (headsetAudio) {
        PFN_xrVoidFunction function = nullptr;
        const auto lookup = xrGetInstanceProcAddr(instance, "xrGetAudioOutputDeviceGuidOculus", &function);
        if (XR_SUCCEEDED(lookup) && function) {
            wchar_t endpoint[XR_MAX_AUDIO_DEVICE_STR_SIZE_OCULUS]{};
            const auto query = reinterpret_cast<PFN_xrGetAudioOutputDeviceGuidOculus>(function);
            const auto result = query(instance, endpoint);
            endpoint[XR_MAX_AUDIO_DEVICE_STR_SIZE_OCULUS - 1] = 0;
            if (XR_SUCCEEDED(result)) {
                // Windows render endpoint IDs end in the GUID that FMOD enumerates.
                const wchar_t* guid = std::wcsrchr(endpoint, L'{');
                if (guid && std::wcslen(guid) == 38 && guid[37] == L'}') {
                    std::fprintf(stderr, "OpenXR audio output endpoint: %ls\n", guid);
                    return guid;
                }
            }
            std::fprintf(stderr, "OpenXR headset audio endpoint unavailable (%d).\n", result);
        }
    }
    std::fprintf(stderr, "TxK audio will use the Windows default output.\n");
    return {};
}

namespace {

using Clock = std::chrono::steady_clock;
using Views = std::array<XrView, 2>;

struct EyeSwapchain {
    XrSwapchain handle = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D11KHR> images;
};

void check(XrResult result, const char* operation) {
    if (XR_FAILED(result)) {
        std::fprintf(stderr, "%s failed (%d)\n", operation, result);
        throw std::runtime_error(operation);
    }
}

txk::Pose legacyPose(const XrPosef& p) {
    return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w},
            {p.position.x, p.position.y, p.position.z}};
}

txk::Fov legacyFov(const XrFovf& fov) {
    return {std::tan(fov.angleUp), -std::tan(fov.angleDown),
            -std::tan(fov.angleLeft), std::tan(fov.angleRight)};
}

struct Projection {
    XrInstance instance;
    XrSession session;
    txk::RenderSize size;
    bool headsetAudio;
    int gameplayHz;
    XrSpace local = XR_NULL_HANDLE;
    XrSpace view = XR_NULL_HANDLE;
    std::array<EyeSwapchain, 2> swapchains;
    ComPtr<ID3D11DeviceContext> context;
    std::unique_ptr<txk::GameFeed> game;
    Views requested{};
    Views displayed{};
    std::array<XrCompositionLayerProjectionView, 2> layers{};
    DXGI_FORMAT swapchainFormat = DXGI_FORMAT_UNKNOWN;
    bool captureKeyDown = false;
    bool outstanding = false;
    bool discardOutstanding = false;
    bool hasImage = false;
    bool presenting = false;
    bool running = false;
    bool finished = false;
    unsigned received = 0;
    unsigned submitted = 0;
    unsigned freshSubmissions = 0;
    XrDuration reportedPeriod = 0;
    Clock::time_point deliveryStart{};
    unsigned intervalSubmissions = 0;
    unsigned intervalFresh = 0;

    void reportDelivery(bool showing, bool fresh) {
        if (!showing) {
            deliveryStart = {};
            intervalSubmissions = intervalFresh = 0;
            return;
        }
        const auto now = Clock::now();
        if (deliveryStart == Clock::time_point{}) {
            deliveryStart = now;
            return;
        }
        ++intervalSubmissions;
        if (fresh) ++intervalFresh;
        const auto elapsed = std::chrono::duration<double>(now - deliveryStart).count();
        if (elapsed < 5) return;
        std::fprintf(stderr, "TxK delivery: %.1f fresh FPS / %.1f submitted FPS (%u/%u frames).\n",
                     intervalFresh / elapsed, intervalSubmissions / elapsed, intervalFresh, intervalSubmissions);
        deliveryStart = now;
        intervalSubmissions = intervalFresh = 0;
    }

    ~Projection() {
        for (const auto& eye : swapchains) {
            if (eye.handle) xrDestroySwapchain(eye.handle);
        }
        if (view) xrDestroySpace(view);
        if (local) xrDestroySpace(local);
    }

    void initialize(ID3D11Device* device, DXGI_FORMAT format) {
        swapchainFormat = format;
        device->GetImmediateContext(&context);
        XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space.poseInReferenceSpace.orientation.w = 1;
        space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        check(xrCreateReferenceSpace(session, &space, &local), "Create TxK local space");
        space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        check(xrCreateReferenceSpace(session, &space, &view), "Create TxK head space");

        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = format;
        info.sampleCount = 1;
        info.width = size.width;
        info.height = size.height;
        info.faceCount = info.arraySize = info.mipCount = 1;
        for (auto& eye : swapchains) {
            check(xrCreateSwapchain(session, &info, &eye.handle), "Create TxK eye swapchain");
            uint32_t count = 0;
            check(xrEnumerateSwapchainImages(eye.handle, 0, &count, nullptr), "Count TxK swapchain images");
            eye.images.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            check(xrEnumerateSwapchainImages(eye.handle, count, &count,
                    reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data())), "Get TxK swapchain images");
        }
    }

    void setPresenting(bool enabled) {
        if (presenting == enabled) return;
        presenting = enabled;
        if (game) game->setPresenting(enabled);
        if (!enabled) {
            // Keep the producer and any in-flight request alive. Its reply
            // still needs to release the shared texture before a new request.
            discardOutstanding = outstanding;
            hasImage = false;
            reportedPeriod = 0;
            reportDelivery(false, false);
        }
    }

    void poll() {
        for (;;) {
            XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
            const auto result = xrPollEvent(instance, &event);
            if (result == XR_EVENT_UNAVAILABLE) return;
            check(result, "Poll TxK OpenXR events");
            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                setPresenting(false);
                finished = true;
                return;
            }
            if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
            const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (change.session != session) continue;
            std::fprintf(stderr, "TxK OpenXR session state %d\n", change.state);
            if (change.state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                check(xrBeginSession(session, &begin), "Begin TxK OpenXR session");
                running = true;
            } else if (change.state == XR_SESSION_STATE_STOPPING) {
                setPresenting(false);
                check(xrEndSession(session), "End TxK OpenXR session");
                running = false;
            } else if (change.state == XR_SESSION_STATE_SYNCHRONIZED || change.state == XR_SESSION_STATE_IDLE) {
                setPresenting(false);
            } else if (change.state == XR_SESSION_STATE_LOSS_PENDING || change.state == XR_SESSION_STATE_EXITING) {
                setPresenting(false);
                finished = true;
                return;
            }
        }
    }

    void receive(DWORD timeout) {
        if (!outstanding || !game->receive(timeout)) return;
        outstanding = false;
        if (discardOutstanding) {
            discardOutstanding = false;
            return;
        }
        displayed = requested;
        ++received;
    }

    void request(XrTime time, ID3D11Device* device, const wchar_t* executable) {
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        info.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        info.space = local;
        info.displayTime = time;
        XrViewState state{XR_TYPE_VIEW_STATE};
        Views poses{{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}}};
        uint32_t count = 0;
        check(xrLocateViews(session, &info, &state, static_cast<uint32_t>(poses.size()), &count, poses.data()),
              "Locate TxK eye poses");
        constexpr auto valid = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        if (count != poses.size() || (state.viewStateFlags & valid) != valid) return;

        XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
        check(xrLocateSpace(view, local, time, &head), "Locate TxK head pose");
        constexpr auto headValid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if ((head.locationFlags & headValid) != headValid) return;
        const txk::Fov fov[2]{legacyFov(poses[0].fov), legacyFov(poses[1].fov)};
        if (!game) {
            const auto& left = poses[0].pose.position;
            const auto& right = poses[1].pose.position;
            std::fprintf(stderr, "Eye separation %.2f mm.\n",
                         std::hypot(right.x - left.x, right.y - left.y, right.z - left.z) * 1000.0);
            for (unsigned eye = 0; eye < poses.size(); ++eye) {
                std::fprintf(stderr, "Eye %u FOV tangents up/down/left/right: %.4f %.4f %.4f %.4f\n",
                             eye, fov[eye].up, fov[eye].down, fov[eye].left, fov[eye].right);
            }
            game = std::make_unique<txk::GameFeed>(device, executable, fov, size,
                                                   queryTxkAudioDevice(instance, headsetAudio), true, gameplayHz);
            std::fprintf(stderr, "Started TxK at %d x %d per eye (%dx rendering).\n",
                         size.width, size.height, size.scale);
        }
        const txk::Pose eyes[2]{legacyPose(poses[0].pose), legacyPose(poses[1].pose)};
        requested = poses;
        game->request(eyes, legacyPose(head.pose), fov);
        outstanding = true;
    }

    void copyEye(unsigned eyeIndex) {
        const auto& eye = swapchains[eyeIndex];
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        check(xrAcquireSwapchainImage(eye.handle, &acquire, &index), "Acquire TxK swapchain image");
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = 100000000;
        const auto waited = xrWaitSwapchainImage(eye.handle, &wait);
        check(waited, "Wait for TxK swapchain image");
        if (waited == XR_TIMEOUT_EXPIRED) throw std::runtime_error("Timed out waiting for TxK swapchain image");
        const auto width = static_cast<UINT>(size.width);
        const D3D11_BOX region{eyeIndex * width, 0, 0, (eyeIndex + 1) * width,
                               static_cast<UINT>(size.height), 1};
        context->CopySubresourceRegion(eye.images.at(index).texture, 0, 0, 0, 0,
                                       game->resolved(), 0, &region);
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        check(xrReleaseSwapchainImage(eye.handle, &release), "Release TxK swapchain image");
    }

    void captureFrame(const wchar_t* executable) {
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t name[80]{};
        std::swprintf(name, 80, L"TxK-headset-%04u%02u%02u-%02u%02u%02u-%03u-%u.dds",
                      unsigned(now.wYear), unsigned(now.wMonth), unsigned(now.wDay),
                      unsigned(now.wHour), unsigned(now.wMinute), unsigned(now.wSecond),
                      unsigned(now.wMilliseconds), received);
        const auto path = std::filesystem::absolute(executable).parent_path() / name;
        if (!game->saveResolvedFrame(path.c_str(), swapchainFormat)) {
            std::fprintf(stderr, "Failed to save TxK capture %ls\n", name);
            return;
        }
        std::printf("Saved headset frame %u (%d x %d per eye, %dx, DXGI format %u).\n",
                    received, size.width, size.height, size.scale, unsigned(swapchainFormat));
        for (unsigned eye = 0; eye < displayed.size(); ++eye) {
            const auto& pose = displayed[eye].pose;
            std::printf("Captured eye %u orientation %.6f %.6f %.6f %.6f position %.6f %.6f %.6f\n",
                        eye, pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w,
                        pose.position.x, pose.position.y, pose.position.z);
        }
    }

    void frame(bool showing, ID3D11Device* device, const wchar_t* executable) {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        check(xrWaitFrame(session, &wait, &state), "Wait for TxK OpenXR frame");
        if (showing && state.shouldRender && state.predictedDisplayPeriod > 0 &&
            (reportedPeriod == 0 || std::abs(state.predictedDisplayPeriod - reportedPeriod) > 250'000)) {
            reportedPeriod = state.predictedDisplayPeriod;
            std::fprintf(stderr, "OpenXR application cadence: %.2f Hz. TxK gameplay clock: %d Hz.\n",
                         1e9 / reportedPeriod, gameplayHz);
        }
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        check(xrBeginFrame(session, &begin), "Begin TxK OpenXR frame");
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        const auto* base = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        bool fresh = false;
        try {
            setPresenting(showing && state.shouldRender);
            if (presenting) {
                const unsigned previous = received;
                receive(0);
                if (!outstanding) request(state.predictedDisplayTime, device, executable);
                // Give the producer a brief chance to finish without spending
                // a large part of a faster headset's frame on the wait.
                constexpr XrDuration nanosecondsPerMillisecond = 1'000'000;
                const auto waitMs = state.predictedDisplayPeriod > 0
                    ? state.predictedDisplayPeriod / (4 * nanosecondsPerMillisecond) : 0;
                receive(static_cast<DWORD>(waitMs < 4 ? waitMs : 4));
                if (received != previous) {
                    // A completed image releases the transport immediately. Queue the
                    // next view while XR submission still has this image to display.
                    if (!outstanding && state.predictedDisplayPeriod > 0) {
                        request(state.predictedDisplayTime + state.predictedDisplayPeriod, device, executable);
                    }
                    for (unsigned eye = 0; eye < swapchains.size(); ++eye) copyEye(eye);
                    hasImage = true;
                    fresh = true;
                }
                if (hasImage) {
                    for (int eye = 0; eye < 2; ++eye) {
                        auto& layer = layers[eye];
                        layer.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                        layer.pose = displayed[eye].pose;
                        layer.fov = displayed[eye].fov;
                        layer.subImage.swapchain = swapchains[eye].handle;
                        layer.subImage.imageRect = {{0, 0}, {size.width, size.height}};
                    }
                    projection.space = local;
                    projection.viewCount = static_cast<uint32_t>(layers.size());
                    projection.views = layers.data();
                    end.layerCount = 1;
                    end.layers = &base;
                }
            }
        } catch (...) {
            xrEndFrame(session, &end);
            throw;
        }
        check(xrEndFrame(session, &end), "Submit TxK projection frame");
        if (end.layerCount && submitted++ == 0) std::fprintf(stderr, "First live TxK projection accepted.\n");
        if (end.layerCount && fresh) ++freshSubmissions;
        reportDelivery(end.layerCount != 0, fresh);
        const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (end.layerCount && down && !captureKeyDown) captureFrame(executable);
        captureKeyDown = down;
    }
};

}  // namespace

int presentTxk(XrInstance instance, XrSession session, ID3D11Device* device,
               const wchar_t* executable, unsigned seconds, txk::RenderSize size, DXGI_FORMAT format,
               bool headsetAudio, int gameplayHz) {
    Projection projection{instance, session, size, headsetAudio, gameplayHz};
    projection.initialize(device, format);
    std::fprintf(stderr, "TxK projection input color: %s.\n",
                 format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? "sRGB" : "linear");
    std::fprintf(stderr, "Press F8 to save the submitted stereo frame beside TxK.\n");
    auto deadline = Clock::now() + 25s;
    bool started = false;
    bool exiting = false;
    if (seconds) std::fprintf(stderr, "TxK timed play session: %u seconds.\n", seconds);
    else std::fprintf(stderr, "TxK untimed play session.\n");
    while (!projection.finished) {
        projection.poll();
        if (projection.finished) break;
        const auto now = Clock::now();
        // Untimed launches can wait for the headset to be worn at startup.
        if (!started && !seconds && !exiting && !projection.presenting) deadline = now + 25s;
        if ((!started || seconds || exiting) && now >= deadline) {
            if (!projection.running || exiting) break;
            std::fprintf(stderr, "%s\n", started ? "TxK play timer expired." : "Timed out waiting for the first TxK frame.");
            check(xrRequestExitSession(session), "Request TxK session exit");
            exiting = true;
            deadline = Clock::now() + 5s;
        }
        if (!exiting && projection.game && projection.game->finished()) {
            if (!projection.running) break;
            check(xrRequestExitSession(session), "End OpenXR session after TxK quit");
            exiting = true;
            deadline = Clock::now() + 5s;
        }
        if (!projection.running) {
            std::this_thread::sleep_for(10ms);
            continue;
        }
        projection.frame(!exiting, device, executable);
        if (!started && !exiting && projection.submitted) {
            started = true;
            if (seconds) deadline = Clock::now() + std::chrono::seconds(seconds);
        }
    }
    std::printf("TxK frames received: %u. Projection frames accepted: %u (%u fresh).\n",
                projection.received, projection.submitted, projection.freshSubmissions);
    return projection.submitted ? 0 : 3;
}
