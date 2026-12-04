#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <string>
#include <vector>

#include "shared_texture.h"
#include "stereo_panel.h"
#include "game_feed.h"
#include "game_projection.h"

using Microsoft::WRL::ComPtr;

namespace {

void checkXr(XrResult result, const char* operation) {
    if (XR_FAILED(result)) {
        std::fprintf(stderr, "%s failed (%d)\n", operation, result);
        throw std::runtime_error(operation);
    }
}

void checkHr(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        std::fprintf(stderr, "%s failed (0x%08lx)\n", operation,
                     static_cast<unsigned long>(result));
        throw std::runtime_error(operation);
    }
}

int parseRenderScale(const wchar_t* scale) {
    if (std::wcscmp(scale, L"1") == 0) return 1;
    if (std::wcscmp(scale, L"2") == 0) return 2;
    throw std::invalid_argument("Render scale must be 1 or 2");
}

txk::RenderSize parseRenderSize(const wchar_t* size, const wchar_t* scale) {
    txk::RenderSize requested{0, 0, scale ? parseRenderScale(scale) : 1};
    wchar_t trailing;
    if (std::swscanf(size, L"%dx%d%lc", &requested.width, &requested.height, &trailing) != 2 ||
        !requested.valid()) {
        throw std::invalid_argument("Expected a supported WIDTHxHEIGHT per-eye size");
    }
    return requested;
}

struct Probe {
    XrInstance instance = XR_NULL_HANDLE;
    XrSession session = XR_NULL_HANDLE;
    ComPtr<ID3D11Device> device;

    ~Probe() {
        if (session != XR_NULL_HANDLE) xrDestroySession(session);
        if (instance != XR_NULL_HANDLE) xrDestroyInstance(instance);
    }

    int run(const wchar_t* textureProducer, unsigned presentSeconds, bool liveGame,
            bool viewSizesOnly, txk::RenderSize size, bool automaticSize, int gameplayHz) {
        uint32_t count = 0;
        checkXr(xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
                "Enumerate runtime extensions");
        std::vector<XrExtensionProperties> extensions(count, {XR_TYPE_EXTENSION_PROPERTIES});
        checkXr(xrEnumerateInstanceExtensionProperties(nullptr, count, &count, extensions.data()),
                "Read runtime extensions");
        const char* graphics = XR_KHR_D3D11_ENABLE_EXTENSION_NAME;
        if (std::none_of(extensions.begin(), extensions.end(), [graphics](const auto& extension) {
                return std::strcmp(extension.extensionName, graphics) == 0;
            })) {
            throw std::runtime_error("Runtime lacks XR_KHR_D3D11_enable");
        }
        const bool headsetAudio = (liveGame || viewSizesOnly) &&
            std::any_of(extensions.begin(), extensions.end(), [](const auto& extension) {
                return std::strcmp(extension.extensionName, XR_OCULUS_AUDIO_DEVICE_GUID_EXTENSION_NAME) == 0;
            });
        const char* enabled[]{graphics, XR_OCULUS_AUDIO_DEVICE_GUID_EXTENSION_NAME};

        XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strcpy(create.applicationInfo.applicationName, "TxK OpenXR compatibility probe");
        create.applicationInfo.applicationVersion = 1;
        create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create.enabledExtensionCount = headsetAudio ? 2 : 1;
        create.enabledExtensionNames = enabled;
        checkXr(xrCreateInstance(&create, &instance), "Create OpenXR instance");

        XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
        checkXr(xrGetInstanceProperties(instance, &properties), "Read runtime name");
        std::printf("%zu-bit runtime: %s (%u.%u.%u)\n", sizeof(void*) * 8, properties.runtimeName,
                    XR_VERSION_MAJOR(properties.runtimeVersion),
                    XR_VERSION_MINOR(properties.runtimeVersion),
                    XR_VERSION_PATCH(properties.runtimeVersion));
        std::fflush(stdout);

        XrSystemGetInfo systemInfo{XR_TYPE_SYSTEM_GET_INFO};
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        XrSystemId system = XR_NULL_SYSTEM_ID;
        std::fprintf(stderr, "Querying headset system...\n");
        const XrResult systemResult = xrGetSystem(instance, &systemInfo, &system);
        if (systemResult == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
            std::fprintf(stderr, "Runtime and D3D11 extension verified. No headset system available.\n");
            return 2;
        }
        checkXr(systemResult, "Find headset system");
        if (liveGame || viewSizesOnly) {
            constexpr auto stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            std::array<XrViewConfigurationView, 2> views{{{XR_TYPE_VIEW_CONFIGURATION_VIEW},
                                                          {XR_TYPE_VIEW_CONFIGURATION_VIEW}}};
            checkXr(xrEnumerateViewConfigurationViews(instance, system, stereo,
                    static_cast<uint32_t>(views.size()), &count, views.data()),
                    "Read OpenXR stereo eye sizes");
            if (count != views.size()) throw std::runtime_error("Expected two OpenXR stereo views");
            XrSystemProperties limits{XR_TYPE_SYSTEM_PROPERTIES};
            checkXr(xrGetSystemProperties(instance, system, &limits), "Read OpenXR swapchain size limits");
            for (size_t eye = 0; eye < views.size(); ++eye) {
                const auto& v = views[eye];
                std::printf("Eye %zu: recommended %u x %u; max %u x %u\n", eye,
                            v.recommendedImageRectWidth, v.recommendedImageRectHeight,
                            v.maxImageRectWidth, v.maxImageRectHeight);
            }
            const auto& graphicsLimits = limits.graphicsProperties;
            std::printf("Maximum OpenXR swapchain: %u x %u\n", graphicsLimits.maxSwapchainImageWidth,
                        graphicsLimits.maxSwapchainImageHeight);
            const auto maxWidth = std::min({views[0].maxImageRectWidth, views[1].maxImageRectWidth,
                                            graphicsLimits.maxSwapchainImageWidth});
            const auto maxHeight = std::min({views[0].maxImageRectHeight, views[1].maxImageRectHeight,
                                             graphicsLimits.maxSwapchainImageHeight});
            if (automaticSize || viewSizesOnly) {
                const auto width = std::max(views[0].recommendedImageRectWidth, views[1].recommendedImageRectWidth);
                const auto height = std::max(views[0].recommendedImageRectHeight, views[1].recommendedImageRectHeight);
                size = txk::recommendedRenderSize(width, height, maxWidth, maxHeight, size.scale);
            }
            if (!size.valid() || static_cast<uint32_t>(size.width) > maxWidth ||
                static_cast<uint32_t>(size.height) > maxHeight) {
                throw std::runtime_error("TxK eye size exceeds the shared OpenXR or game render limits");
            }
            std::printf("TxK eye size (%s): %d x %d, %dx rendering.\n",
                        automaticSize || viewSizesOnly ? "OpenXR recommendation" : "override",
                        size.width, size.height, size.scale);
            std::fflush(stdout);
            if (viewSizesOnly) {
                queryTxkAudioDevice(instance, headsetAudio);
                return 0;
            }
        }
        std::fprintf(stderr, "Headset system found. Querying D3D11 requirements...\n");

        PFN_xrVoidFunction function = nullptr;
        checkXr(xrGetInstanceProcAddr(instance, "xrGetD3D11GraphicsRequirementsKHR", &function),
                "Resolve D3D11 graphics requirements");
        const auto getRequirements = reinterpret_cast<PFN_xrGetD3D11GraphicsRequirementsKHR>(function);
        XrGraphicsRequirementsD3D11KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        checkXr(getRequirements(instance, system, &requirements), "Read headset graphics requirements");

        std::fprintf(stderr, "Creating D3D11 device on headset adapter...\n");
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        checkHr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create DXGI factory");
        checkHr(factory->EnumAdapterByLuid(requirements.adapterLuid, IID_PPV_ARGS(&adapter)),
                "Find headset graphics adapter");
        checkHr(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                  D3D11_CREATE_DEVICE_BGRA_SUPPORT, &requirements.minFeatureLevel, 1,
                                  D3D11_SDK_VERSION, &device, nullptr, nullptr),
                "Create D3D11 device on headset adapter");

        XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        binding.device = device.Get();
        XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
        sessionInfo.next = &binding;
        sessionInfo.systemId = system;
        std::fprintf(stderr, "Creating D3D11 headset session...\n");
        checkXr(xrCreateSession(instance, &sessionInfo, &session), "Create D3D11 headset session");

        checkXr(xrEnumerateSwapchainFormats(session, 0, &count, nullptr), "Enumerate swapchain formats");
        std::vector<int64_t> formats(count);
        checkXr(xrEnumerateSwapchainFormats(session, count, &count, formats.data()), "Read swapchain formats");
        std::printf("D3D11 session created. DXGI swapchain formats:");
        for (const auto format : formats) std::printf(" %lld", static_cast<long long>(format));
        std::printf("\n");
        std::fflush(stdout);
        if (liveGame) {
            const bool srgb = GetEnvironmentVariableW(L"TXK_OPENXR_SRGB", nullptr, 0) != 0;
            const auto format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : sharedFormat;
            if (std::find(formats.begin(), formats.end(), format) == formats.end()) {
                throw std::runtime_error("The runtime does not support the selected TxK projection color format");
            }
            return presentTxk(instance, session, device.Get(), textureProducer, presentSeconds, size, format,
                              headsetAudio, gameplayHz);
        }
        if (textureProducer) {
            const auto texture = verifySharedTexture(device.Get(), requirements.adapterLuid, textureProducer);
            if (presentSeconds) {
                if (std::find(formats.begin(), formats.end(), sharedFormat) == formats.end()) {
                    throw std::runtime_error("The runtime does not support the shared texture format");
                }
                return presentStereoPanel(instance, session, device.Get(), texture.Get(), presentSeconds);
            }
        }
        return 0;
    }
};

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const bool liveGame = argc >= 2 && std::wcscmp(argv[1], L"--game") == 0;
    const bool verifyGame = argc >= 2 && std::wcscmp(argv[1], L"--verify-game") == 0;
    const bool viewSizes = argc >= 2 && std::wcscmp(argv[1], L"--view-sizes") == 0;
    int gameplayHz = txk::defaultGameplayHz;
    if (liveGame && argc >= 6 && std::wcscmp(argv[argc - 2], L"--gameplay-hz") == 0) {
        gameplayHz = txk::parseGameplayHz(argv[argc - 1]);
        if (!gameplayHz) {
            std::fprintf(stderr, "--gameplay-hz accepts 60 or 75.\n");
            return 1;
        }
        argc -= 2;
    }
    if ((argc > 1 && sizeof(void*) != 8) || (liveGame && (argc < 4 || argc > 6)) ||
        (verifyGame && (argc < 3 || argc > 5)) || (viewSizes && argc != 2) ||
        (!liveGame && !verifyGame && !viewSizes && argc > 3)) {
        std::fprintf(stderr, "Usage: txk_openxr_probe [producer [seconds]] | --view-sizes | "
                     "--game executable seconds (0 for untimed) [auto|WIDTHxHEIGHT [1|2]] [--gameplay-hz 60|75] | "
                     "--verify-game executable [WIDTHxHEIGHT [1|2]]\n");
        return 1;
    }
    try {
        txk::RenderSize size;
        const int sizeArg = liveGame ? 4 : 3;
        const bool automaticSize = liveGame && (argc == sizeArg || std::wcscmp(argv[sizeArg], L"auto") == 0);
        if (automaticSize && argc > sizeArg + 1) {
            size.scale = parseRenderScale(argv[sizeArg + 1]);
        } else if (!automaticSize && (liveGame || verifyGame) && argc > sizeArg) {
            size = parseRenderSize(argv[sizeArg], argc > sizeArg + 1 ? argv[sizeArg + 1] : nullptr);
        }
        if (verifyGame) return txk::verifyGameFeed(argv[2], size);
        unsigned presentSeconds = 0;
        if (argc >= 3) {
            const auto* duration = argv[liveGame ? 3 : 2];
            std::size_t length = 0;
            presentSeconds = std::stoul(duration, &length);
            if (duration[length] || (!liveGame && presentSeconds < 1) || presentSeconds > 90) {
                throw std::runtime_error(liveGame ? "Game duration must be 0 to 90 seconds"
                                                  : "Presentation duration must be 1 to 90 seconds");
            }
        }
        const wchar_t* executable = liveGame ? argv[2] : (argc >= 2 && !viewSizes ? argv[1] : nullptr);
        return Probe{}.run(executable, presentSeconds, liveGame, viewSizes, size, automaticSize, gameplayHz);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Probe stopped: %s\n", error.what());
        return 1;
    }
}
