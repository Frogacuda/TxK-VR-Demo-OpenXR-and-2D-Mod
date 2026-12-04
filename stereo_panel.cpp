#include "shared_texture.h"

#include <dxgi.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr_platform.h>

#include "stereo_panel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

namespace {

using Clock = std::chrono::steady_clock;

void check(XrResult result, const char* operation) {
    if (XR_FAILED(result)) {
        std::fprintf(stderr, "%s failed (%d)\n", operation, result);
        throw std::runtime_error(operation);
    }
}

XrPosef panelInFrontOf(XrPosef head) {
    const auto& q = head.orientation;
    constexpr float distance = 1.4f;
    head.position.x -= distance * 2.0f * (q.x * q.z + q.w * q.y);
    head.position.y -= distance * 2.0f * (q.y * q.z - q.w * q.x);
    head.position.z -= distance * (1.0f - 2.0f * (q.x * q.x + q.y * q.y));
    return head;
}

struct StereoPanel {
    XrInstance instance;
    XrSession session;
    XrSpace local = XR_NULL_HANDLE;
    XrSpace view = XR_NULL_HANDLE;
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::array<XrCompositionLayerQuad, 2> eyes{};
    bool running = false;
    bool finished = false;
    unsigned frames = 0;
    unsigned trackedFrames = 0;
    XrVector3f initialPosition{};
    float maxTranslation = 0;

    ~StereoPanel() {
        if (swapchain != XR_NULL_HANDLE) xrDestroySwapchain(swapchain);
        if (view != XR_NULL_HANDLE) xrDestroySpace(view);
        if (local != XR_NULL_HANDLE) xrDestroySpace(local);
    }

    void createImage(ID3D11Device* device, ID3D11Texture2D* source) {
        XrReferenceSpaceCreateInfo spaceInfo{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        spaceInfo.poseInReferenceSpace.orientation.w = 1;
        check(xrCreateReferenceSpace(session, &spaceInfo, &local), "Create local reference space");
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        check(xrCreateReferenceSpace(session, &spaceInfo, &view), "Create view reference space");

        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = sharedFormat;
        info.sampleCount = 1;
        info.width = 2 * eyeWidth;
        info.height = eyeHeight;
        info.faceCount = 1;
        info.arraySize = 1;
        info.mipCount = 1;
        check(xrCreateSwapchain(session, &info, &swapchain), "Create stereo swapchain");

        uint32_t count = 0;
        check(xrEnumerateSwapchainImages(swapchain, 0, &count, nullptr), "Count stereo swapchain images");
        std::vector<XrSwapchainImageD3D11KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        check(xrEnumerateSwapchainImages(swapchain, count, &count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())), "Enumerate stereo swapchain images");

        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(&context);
        ComPtr<IDXGIKeyedMutex> mutex;
        if (FAILED(source->QueryInterface(IID_PPV_ARGS(&mutex)))) {
            throw std::runtime_error("Get keyed mutex for stereo submission");
        }
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        check(xrAcquireSwapchainImage(swapchain, &acquire, &index), "Acquire stereo swapchain image");
        XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wait.timeout = 2 * static_cast<XrDuration>(1000000000);
        const XrResult waited = xrWaitSwapchainImage(swapchain, &wait);
        check(waited, "Wait for stereo swapchain image");
        if (waited == XR_TIMEOUT_EXPIRED) throw std::runtime_error("Timed out waiting for stereo swapchain image");

        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        if (mutex->AcquireSync(0, textureTimeoutMs) != S_OK) {
            xrReleaseSwapchainImage(swapchain, &release);
            throw std::runtime_error("Acquire shared source for stereo submission");
        }
        context->CopySubresourceRegion(images[index].texture, 0, 0, 0, 0, source, 0, nullptr);
        const auto unlocked = mutex->ReleaseSync(0);
        check(xrReleaseSwapchainImage(swapchain, &release), "Release stereo swapchain image");
        if (unlocked != S_OK) throw std::runtime_error("Release shared source after stereo submission");
    }

    void pollEvents() {
        for (;;) {
            XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
            const auto result = xrPollEvent(instance, &event);
            if (result == XR_EVENT_UNAVAILABLE) return;
            check(result, "Poll OpenXR events");
            if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                finished = true;
                return;
            }
            if (event.type != XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) continue;
            const auto& change = reinterpret_cast<const XrEventDataSessionStateChanged&>(event);
            if (change.session != session) continue;
            std::fprintf(stderr, "OpenXR session state %d\n", change.state);
            switch (change.state) {
            case XR_SESSION_STATE_READY: {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                check(xrBeginSession(session, &begin), "Begin stereo session");
                running = true;
                break;
            }
            case XR_SESSION_STATE_STOPPING:
                check(xrEndSession(session), "End stereo session");
                running = false;
                finished = true;
                break;
            case XR_SESSION_STATE_LOSS_PENDING:
            case XR_SESSION_STATE_EXITING:
                running = false;
                finished = true;
                break;
            default:
                break;
            }
        }
    }

    bool locatePanel(XrTime time) {
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        check(xrLocateSpace(view, local, time, &location), "Locate headset for stereo panel");
        constexpr XrSpaceLocationFlags valid = XR_SPACE_LOCATION_POSITION_VALID_BIT
                                             | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if ((location.locationFlags & valid) != valid) return false;
        if (location.locationFlags & XR_SPACE_LOCATION_POSITION_TRACKED_BIT) {
            const auto& position = location.pose.position;
            if (trackedFrames++ == 0) initialPosition = position;
            const auto x = position.x - initialPosition.x;
            const auto y = position.y - initialPosition.y;
            const auto z = position.z - initialPosition.z;
            maxTranslation = std::max(maxTranslation, std::sqrt(x*x + y*y + z*z));
        }
        if (frames == 0) {
            const XrPosef pose = panelInFrontOf(location.pose);
            for (int eye = 0; eye < 2; ++eye) {
                auto& layer = eyes[eye];
                layer.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
                layer.space = local;
                layer.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
                layer.subImage.swapchain = swapchain;
                layer.subImage.imageRect.offset.x = eye * eyeWidth;
                layer.subImage.imageRect.extent = {eyeWidth, eyeHeight};
                layer.pose = pose;
                layer.size = {0.34f, 0.34f};
            }
        }
        return true;
    }

    void frame(bool showing) {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState state{XR_TYPE_FRAME_STATE};
        check(xrWaitFrame(session, &wait, &state), "Wait for stereo frame");
        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
        check(xrBeginFrame(session, &begin), "Begin stereo frame");
        const XrCompositionLayerBaseHeader* layers[] = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&eyes[0]),
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&eyes[1]),
        };
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = state.predictedDisplayTime;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        if (showing && state.shouldRender && locatePanel(end.displayTime)) {
            end.layerCount = 2;
            end.layers = layers;
        }
        check(xrEndFrame(session, &end), "Submit stereo panel frame");
        if (end.layerCount && frames++ == 0) {
            std::fprintf(stderr, "First stereo panel frame accepted.\n");
        }
    }
};

}  // namespace

int presentStereoPanel(XrInstance instance, XrSession session, ID3D11Device* device,
                       ID3D11Texture2D* source, unsigned seconds) {
    StereoPanel panel{instance, session};
    panel.createImage(device, source);
    auto deadline = Clock::now() + 15s;
    bool exitRequested = false;
    bool showingStarted = false;
    while (!panel.finished) {
        panel.pollEvents();
        if (panel.finished) break;
        if (Clock::now() >= deadline) {
            if (!panel.running || exitRequested) break;
            check(xrRequestExitSession(session), "Request stereo session exit");
            exitRequested = true;
            deadline = Clock::now() + 5s;
        }
        if (panel.running) {
            panel.frame(!exitRequested);
            if (!exitRequested && !showingStarted && panel.frames) {
                showingStarted = true;
                deadline = Clock::now() + std::chrono::seconds(seconds);
            }
        } else {
            std::this_thread::sleep_for(10ms);
        }
    }
    std::printf("Stereo frames accepted: %u. Position tracked on %u frames. Max translation: %.1f cm.\n",
                panel.frames, panel.trackedFrames, panel.maxTranslation * 100.0f);
    return panel.frames ? 0 : 3;
}
