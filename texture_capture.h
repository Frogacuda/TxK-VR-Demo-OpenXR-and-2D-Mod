#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <d3d11.h>

inline bool writeTextureDds(const wchar_t* path, UINT width, UINT height, DXGI_FORMAT format,
                            const D3D11_MAPPED_SUBRESOURCE& mapped) {
    auto* file = _wfopen(path, L"wb");
    if (!file) return false;
    // DDS with a DX10 header preserves the channel order and color format.
    std::array<std::uint32_t, 37> header{};
    header[0] = 0x20534444;
    header[1] = 124;
    header[2] = 0x100f;
    header[3] = height;
    header[4] = width;
    header[5] = width * 4;
    header[19] = 32;
    header[20] = 4;
    header[21] = 0x30315844;
    header[27] = 0x1000;
    header[32] = format;
    header[33] = 3;
    header[35] = 1;
    bool written = std::fwrite(header.data(), sizeof(header), 1, file) == 1;
    for (UINT y = 0; written && y < height; ++y) {
        const auto* row = static_cast<const std::byte*>(mapped.pData) + y * mapped.RowPitch;
        written = std::fwrite(row, width * 4, 1, file) == 1;
    }
    return std::fclose(file) == 0 && written;
}
