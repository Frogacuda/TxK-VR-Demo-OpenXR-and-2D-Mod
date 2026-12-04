#pragma once

#include "game_protocol.h"

#include <d3d11.h>
#include <memory>
#include <string>

namespace txk {

class GameFeed {
public:
    GameFeed(ID3D11Device* device, const wchar_t* executable, const Fov (&fov)[2], RenderSize size,
             const std::wstring& audioDevice = {}, bool fixedClock = false,
             int gameplayHz = defaultGameplayHz);
    ~GameFeed();

    void request(const Pose (&eyes)[2], const Pose& head, const Fov* fov = nullptr);
    void setPresenting(bool presenting);
    bool receive(DWORD waitMs);
    bool finished() const;
    ID3D11Texture2D* resolved() const;
    bool saveResolvedFrame(const wchar_t* path, DXGI_FORMAT format) const;

private:
    struct State;
    std::unique_ptr<State> state;
};

int verifyGameFeed(const wchar_t* executable, RenderSize size);

}  // namespace txk
