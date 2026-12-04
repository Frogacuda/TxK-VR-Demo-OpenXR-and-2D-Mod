#pragma once

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>
#include <filesystem>
#include <string>
#include <vector>

constexpr UINT eyeWidth = 1024;
constexpr UINT eyeHeight = 1024;
constexpr LONG cornerSize = 64;
constexpr DWORD textureTimeoutMs = 10000;
constexpr DXGI_FORMAT sharedFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

constexpr D3D11_RECT eyeRectangles[] = {
    {0, 0, eyeWidth, eyeHeight},
    {eyeWidth, 0, 2 * eyeWidth, eyeHeight},
};
constexpr D3D11_RECT cornerRectangles[] = {
    {0, 0, cornerSize, cornerSize},
    {2 * eyeWidth - cornerSize, eyeHeight - cornerSize, 2 * eyeWidth, eyeHeight},
};

Microsoft::WRL::ComPtr<ID3D11Texture2D> verifySharedTexture(
    ID3D11Device* device, LUID adapter, const wchar_t* producerPath);

HANDLE launchTextureProcess(const std::filesystem::path& executable, const std::wstring& arguments,
                            const std::vector<HANDLE>& inheritedHandles, bool hideWindow, HANDLE job = nullptr);
