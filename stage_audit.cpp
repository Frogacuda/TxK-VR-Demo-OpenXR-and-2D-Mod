#include "stage_audit.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>

namespace {

constexpr uintptr_t gameStateRva = 0x19381c;
constexpr uintptr_t quitFlagRva = 0x193829;
constexpr uintptr_t startStageRva = 0x31390;
constexpr uintptr_t advanceStageRva = 0x31640;
constexpr uintptr_t spawnPowerupsRva = 0x327f0;
constexpr uintptr_t allocateActorRva = 0xb422a;
constexpr uintptr_t initializeActorRva = 0x261b0;
constexpr uintptr_t scoreVtableRva = 0x10cc34;
constexpr uintptr_t initializeScoreRva = 0x6e660;
constexpr uintptr_t emitParticlesRva = 0x4d0e0;
constexpr std::size_t selectedStage = 0x789c;
constexpr std::size_t currentStage = 0x6f70;
constexpr std::size_t stageScript = 0x78d0;
constexpr std::size_t waveLength = 0x6f88;
constexpr std::size_t beginBonus = 0x6f84;
constexpr std::size_t waveCleared = 0x7194;
constexpr std::size_t playerObject = 0x680;
constexpr std::size_t powerupList = 0x668;
constexpr std::size_t powerupCountdown = 0x71e4;
constexpr std::size_t effectList = 0x688;
constexpr std::size_t particleSystem = 0x6acc;
constexpr std::size_t demoEnded = 0x2c;
constexpr std::size_t transitionFlags = 0x64;
constexpr std::size_t endingMode = 0x18;
constexpr std::size_t endingPage = 0x28;
constexpr unsigned bonusFlightFrame = 430;
constexpr unsigned bonusRingFrame = 650;
constexpr unsigned transitionRingFrame = 540;
constexpr unsigned webFrame = 510;
constexpr unsigned captureAfterAdvance = 330;

template<class T>
T& field(std::byte* game, std::size_t offset) {
    return *reinterpret_cast<T*>(game + offset);
}

void recordStage(const char* phase, uintptr_t base, std::byte* game) {
    if (auto* log = std::fopen("stage-audit.log", phase[0] == 'S' ? "w" : "a")) {
        const auto script = field<uintptr_t>(game, stageScript);
        std::fprintf(log, "%s: stage %d, script RVA 0x%08lx, wave length %d, demo-end flag %u\n",
                     phase, field<int>(game, currentStage) + 1, static_cast<unsigned long>(script - base),
                     field<int>(game, waveLength), field<unsigned char>(game, demoEnded));
        std::fclose(log);
    }
}

bool auditTransitionRings() {
    static const bool enabled = GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_RINGS", nullptr, 0) != 0;
    return enabled;
}

bool surveyTransition() {
    static const bool enabled = GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_SURVEY", nullptr, 0) != 0;
    return enabled;
}

bool auditTransitionGate() {
    static const bool enabled = GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_GATE", nullptr, 0) != 0;
    return enabled;
}

bool auditWeb() {
    static const bool enabled = GetEnvironmentVariableW(L"TXK_AUDIT_WEB", nullptr, 0) != 0;
    return enabled;
}

int transitionStartStage() {
    wchar_t value[8]{};
    const auto length = GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_STAGE", value, 8);
    int stage = 1;
    wchar_t trailing = 0;
    if (length && length < 8 && std::swscanf(value, L"%d%lc", &stage, &trailing) == 1 &&
        stage >= 1 && stage <= 17) return stage - 1;
    return 0;
}

void spawnScoreAudit(uintptr_t base, std::byte* game, std::byte* player) {
    const auto allocate = reinterpret_cast<std::byte* (__cdecl*)(std::size_t)>(base + allocateActorRva);
    auto* actor = allocate(0x1a0);
    if (!actor) return;
    const auto initializeActor = base + initializeActorRva;
    const auto initializeScore = base + initializeScoreRva;
    const uintptr_t vtable = base + scoreVtableRva;
    wchar_t depthSetting[16]{};
    double depth = 2.0;
    const DWORD length = GetEnvironmentVariableW(L"TXK_AUDIT_SCORE_DEPTH", depthSetting, 16);
    if (length && length < 16) {
        wchar_t trailing;
        double requested = 0;
        if (std::swscanf(depthSetting, L"%lf%lc", &requested, &trailing) == 1 &&
            requested >= 0.5 && requested <= 50) depth = requested;
    }
    const double position[] = {field<double>(player, 0x68), field<double>(player, 0x70),
                               field<double>(player, 0x78) + depth};
    const double* coordinates = position;
    __asm {
        mov eax, actor
        call initializeActor
        mov edi, eax
        mov edx, vtable
        mov [edi], edx
        mov edx, coordinates
        push dword ptr [edx + 20]
        push dword ptr [edx + 16]
        push dword ptr [edx + 12]
        push dword ptr [edx + 8]
        push dword ptr [edx + 4]
        push dword ptr [edx]
        mov eax, 500
        call initializeScore
    }

    auto*& head = field<std::byte*>(game, effectList);
    field<std::byte*>(actor, 8) = nullptr;
    field<std::byte*>(actor, 12) = head;
    if (head) field<std::byte*>(head, 8) = actor;
    head = actor;
    // This is the fragment effect spawned alongside score objects by the enemy death path.
    const auto emit = reinterpret_cast<void (__fastcall*)(int, unsigned, std::byte*, double, double, double, float)>(
        base + emitParticlesRva);
    emit(3, 0, game + particleSystem, position[0], position[1], position[2], 0.0f);
    recordStage("Score and fragments spawned", base, game);
    if (auto* log = std::fopen("stage-audit.log", "a")) {
        std::fprintf(log, "Score position %.4f %.4f %.4f, glyph sizes %d %d %d\n",
                     position[0], position[1], position[2], field<int>(game, 0x4598 + 0x1354 + 12 * 4),
                     field<int>(game, 0x4598 + 0x1354 + 13 * 4), field<int>(game, 0x4598 + 0x1354 + 14 * 4));
        std::fclose(log);
    }
}

}  // namespace

void auditPresentedTick(bool renderOnly) {
    static auto* log = GetEnvironmentVariableW(L"TXK_AUDIT_DRAW_TICKS", nullptr, 0)
        ? std::fopen("draw-ticks.log", "w") : nullptr;
    if (!log) return;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* game = field<std::byte*>(reinterpret_cast<std::byte*>(base), gameStateRva);
    if (game) {
        std::fprintf(log, "%u %u %u\n", field<unsigned>(game, 0x6f44),
                     static_cast<unsigned>(renderOnly), field<unsigned>(game, transitionFlags));
    } else {
        std::fputs("0 0 0\n", log);
    }
    std::fflush(log);
}

unsigned transitionGateFrame() {
    static const unsigned frame = [] {
        wchar_t value[12]{};
        const auto length = GetEnvironmentVariableW(L"TXK_AUDIT_TRANSITION_GATE_FRAME", value, 12);
        unsigned parsed = 0;
        wchar_t trailing = 0;
        if (length && length < 12 && std::swscanf(value, L"%u%lc", &parsed, &trailing) == 1 &&
            parsed >= 181 && parsed <= 1440) return parsed;
        return 720u;
    }();
    return frame;
}

const wchar_t* auditStageFrame(unsigned frame) {
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* game = *reinterpret_cast<std::byte**>(base + gameStateRva);
    if (!game) return nullptr;
    static const bool auditEnding = GetEnvironmentVariableW(L"TXK_AUDIT_LEVEL100", nullptr, 0) != 0;
    static const bool auditBonus = !auditEnding && GetEnvironmentVariableW(L"TXK_AUDIT_BONUS", nullptr, 0) != 0;
    static const bool auditPowerup = !auditEnding && !auditBonus &&
        (GetEnvironmentVariableW(L"TXK_AUDIT_POWERUP", nullptr, 0) != 0 ||
         GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_POWERUP", nullptr, 0) != 0);
    static const bool auditScore = !auditEnding && !auditBonus && !auditPowerup &&
        (GetEnvironmentVariableW(L"TXK_AUDIT_SCORE", nullptr, 0) != 0 ||
         GetEnvironmentVariableW(L"TXK_AUDIT_LIVE_SCORE", nullptr, 0) != 0);
    if (frame == 90) {
        // Supply the level selector's result, then use the game's own stage initializer.
        const bool startFirstStage = auditBonus || auditPowerup || auditScore || auditWeb();
        field<int>(game, selectedStage) = auditEnding ? 99 :
            auditTransitionRings() ? transitionStartStage() : (startFirstStage ? 0 : 17);
        const auto start = base + startStageRva;
        __asm {
            mov eax, game
            call start
        }
        // This is normally cleared by the caller after the stage initializer returns.
        field<std::uint32_t>(game, transitionFlags) = 0;
        recordStage("Start", base, game);
    } else if (auditScore) {
        if (frame == 245) {
            auto* player = field<std::byte*>(game, playerObject);
            if (player && GetEnvironmentVariableW(L"TXK_AUDIT_SCORE_CONTROL", nullptr, 0) == 0) {
                spawnScoreAudit(base, game, player);
            }
        } else if (frame == 256) {
            return L"score-shatter.dds";
        } else if (frame == 285) {
            return L"score-float.dds";
        }
    } else if (auditPowerup) {
        if (frame == 145) {
            auto* player = field<std::byte*>(game, playerObject);
            if (player && !field<std::byte*>(game, powerupList)) {
                field<int>(game, powerupCountdown) = 1;
                const auto spawn = reinterpret_cast<void (__stdcall*)(std::byte*, double, double, double)>(
                    base + spawnPowerupsRva);
                spawn(game, field<double>(player, 0x68), field<double>(player, 0x70),
                      field<double>(player, 0x78) - 2.0);
                if (auto* log = std::fopen("stage-audit.log", "a")) {
                    std::fprintf(log, "Power-up spawn: %s\n",
                                 field<std::byte*>(game, powerupList) ? "created" : "unavailable");
                    std::fclose(log);
                }
            }
        } else if (frame == 180) {
            return L"powerup-approach.dds";
        } else if (frame == 215) {
            return L"powerup-near.dds";
        } else if (frame == 250) {
            return L"powerup-pickup.dds";
        }
        return nullptr;
    } else if (auditWeb()) {
        return frame == webFrame ? L"web-vectors.dds" : nullptr;
    } else if (auditTransitionRings()) {
        if (frame == 180) {
            // The stage script sets these two bytes when the last enemy is gone.
            // Let the stock player update run the normal web-clear sequence.
            field<std::uint16_t>(game, waveCleared) = 0x0101;
            recordStage("Wave cleared", base, game);
        } else if (auditTransitionGate()) {
            if (frame == transitionGateFrame()) return L"transition-gate.dds";
        } else if (surveyTransition()) {
            if (frame >= 540 && frame % 60 == 0) {
                if (auto* log = std::fopen("stage-audit.log", "a")) {
                    const auto* player = field<std::byte*>(game, playerObject);
                    int mode = -1;
                    if (player) mode = *reinterpret_cast<const int*>(player + 0xfc);
                    std::fprintf(log, "Frame %u stage %d player mode %d\n", frame,
                                 field<int>(game, currentStage) + 1, mode);
                    std::fclose(log);
                }
                static wchar_t filename[48]{};
                std::swprintf(filename, 48, L"transition-survey-%u.dds", frame);
                return filename;
            }
        } else if (frame == 300) {
            return L"transition-300.dds";
        } else if (frame == 420) {
            return L"transition-420.dds";
        } else if (frame == transitionRingFrame) {
            return L"transition-540.dds";
        }
        return nullptr;
    } else if (frame == 135) {
        if (auditBonus) return nullptr;
        return auditEnding ? L"stage-100.dds" : L"stage-18.dds";
    } else if (frame == 180) {
        if (auditBonus) {
            // The normal game update consumes this flag and creates its bonus-round object.
            field<unsigned char>(game, beginBonus) = 1;
            return nullptr;
        }
        // Simulate a clear at the progression boundary without changing the stage script.
        const auto advance = reinterpret_cast<void (__cdecl*)(std::byte*)>(base + advanceStageRva);
        advance(game);
        recordStage("Advance", base, game);
    } else if (auditEnding && frame == 225) {
        recordStage("Ending", base, game);
        return L"ending-demo-route.dds";
    } else if (auditEnding && frame == 240) {
        // Select the existing Classic completion page to verify its renderer independently.
        field<int>(game, endingPage) = 1;
        field<int>(game, endingMode) = 0;
    } else if (auditBonus && frame == 225) {
        return L"bonus-entry.dds";
    } else if (auditBonus && frame == bonusFlightFrame) {
        return L"bonus-flight.dds";
    } else if (auditBonus && frame == bonusRingFrame) {
        return L"bonus-rings.dds";
    } else if (frame == captureAfterAdvance) {
        if (auditBonus) return nullptr;
        const int stage = field<int>(game, currentStage) + 1;
        recordStage("Capture", base, game);
        if (auditEnding) return L"ending-classic-page.dds";
        return stage == 19 ? L"stage-19.dds" : nullptr;
    }
    return nullptr;
}

void finishStageAudit(unsigned frame) {
    static const bool auditBonus = GetEnvironmentVariableW(L"TXK_AUDIT_LEVEL100", nullptr, 0) == 0 &&
                                   GetEnvironmentVariableW(L"TXK_AUDIT_BONUS", nullptr, 0) != 0;
    auto lastFrame = captureAfterAdvance;
    if (auditBonus) lastFrame = bonusRingFrame;
    else if (auditWeb()) lastFrame = webFrame;
    else if (auditTransitionRings()) {
        if (auditTransitionGate()) lastFrame = transitionGateFrame();
        else lastFrame = surveyTransition() ? 1440 : transitionRingFrame;
    }
    if (frame != lastFrame) return;
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    *reinterpret_cast<unsigned char*>(base + quitFlagRva) = 1;
}
