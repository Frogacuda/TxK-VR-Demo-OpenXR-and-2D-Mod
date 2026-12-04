#pragma once

#include <d3d11.h>
#include <openxr/openxr.h>

int presentStereoPanel(XrInstance instance, XrSession session, ID3D11Device* device,
                       ID3D11Texture2D* source, unsigned seconds);
