#pragma once

#include <cstdint>
#include <string_view>

namespace txk {

constexpr unsigned pixelBytes = 4;
constexpr int maxTextureSide = 8192;
constexpr int defaultGameplayHz = 60;
constexpr int alternateGameplayHz = 75;

constexpr int parseGameplayHz(std::wstring_view value) {
    if (value == L"60") return defaultGameplayHz;
    if (value == L"75") return alternateGameplayHz;
    return 0;
}
// The game opened the inherited GPU texture rather than exporting a legacy token.
constexpr std::uint32_t hostTextureToken = 0xffffffffu;

struct RenderSize {
    int width = 1024;
    int height = 1024;
    int scale = 2;

    constexpr bool valid() const {
        return (scale == 1 || scale == 2) && width >= 512 && height >= 512 &&
               width <= maxTextureSide / 2 / scale && height <= maxTextureSide / scale;
    }
    constexpr unsigned rowBytes() const { return 2 * width * pixelBytes; }
};

constexpr RenderSize recommendedRenderSize(int width, int height, int maxWidth, int maxHeight,
                                           int preferredScale = 2) {
    // The legacy game packs both eyes into one render target.
    if (maxWidth > maxTextureSide / 2) maxWidth = maxTextureSide / 2;
    if (maxHeight > maxTextureSide) maxHeight = maxTextureSide;
    if (width <= 0 || height <= 0 || maxWidth <= 0 || maxHeight <= 0) return {0, 0, 1};

    // Fit the shared eye buffer within both view limits, preserving the aspect
    // ratio when a runtime recommends a larger image than the bridge can allocate.
    if (width > maxWidth && std::int64_t(width) * maxHeight > std::int64_t(height) * maxWidth) {
        height = static_cast<int>(std::int64_t(height) * maxWidth / width);
        width = maxWidth;
    } else if (height > maxHeight) {
        width = static_cast<int>(std::int64_t(width) * maxHeight / height);
        height = maxHeight;
    }
    RenderSize size{width, height, preferredScale};
    if (!size.valid() && preferredScale == 2) size.scale = 1;
    return size;
}

struct Fov { float up, down, left, right; };
struct Pose { float quaternion[4]; float position[3]; };

// The host writes poses before signaling the request event. The game writes
// result before signaling completion. Only one request may be outstanding.
struct Exchange {
    Fov fov[2];
    Pose eyes[2];
    Pose head;
    std::int32_t result;
    std::uint32_t textureHandle;
};

static_assert(sizeof(Exchange) == 124);

// Space for pixels is reserved as a fallback when a legacy device cannot export a texture.
constexpr unsigned mappingBytes(RenderSize size) {
    return sizeof(Exchange) + size.rowBytes() * size.height;
}

}  // namespace txk
