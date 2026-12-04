#pragma once

#include <d3d11.h>
#include <openxr/openxr.h>
#include <string>
#include "game_protocol.h"

std::wstring queryTxkAudioDevice(XrInstance instance, bool headsetAudio);

int presentTxk(XrInstance instance, XrSession session, ID3D11Device* device,
               const wchar_t* executable, unsigned seconds, txk::RenderSize size, DXGI_FORMAT format,
               bool headsetAudio, int gameplayHz);
