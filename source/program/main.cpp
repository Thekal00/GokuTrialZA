#include "lib.hpp"
#include <cstdint>

namespace nn::hid {
    struct NpadId {
        static constexpr uint32_t No1 = 0x0;
        static constexpr uint32_t Handheld = 0x20;
    };

    struct NpadBaseState {
        int64_t mSamplingNumber;
        uint64_t mButtons;
        int32_t mAnalogStickLX;
        int32_t mAnalogStickLY;
        int32_t mAnalogStickRX;
        int32_t mAnalogStickRY;
        uint32_t mAttributes;
        uint32_t _pad;
    };

    using NpadFullKeyState = NpadBaseState;
    using NpadHandheldState = NpadBaseState;

    void GetNpadState(NpadFullKeyState* outState, const uint32_t& npadId);
}

namespace {
    // Verified v2.0.2 (BID=BCE5D5393B5AA3A8) main module offsets
    constexpr uintptr_t OFFSET_PLAYER_MOVE_TICK = 0x00081BD0;
    constexpr uintptr_t OFFSET_MOVE_SPEED       = 0x0119E200;
    constexpr uintptr_t OFFSET_WALL_CLIP        = 0x000840D0;
    constexpr uintptr_t OFFSET_PLAYER_BASE_PTR  = 0x047D27A0;

    // Original vs Patched ARM64 machine instructions from v2.0.2 cheat DB
    constexpr uint32_t ORIG_MOVE_SPEED = 0x1E2E1000;
    constexpr uint32_t FAST_MOVE_SPEED = 0x1E241000; // 8x Speed

    constexpr uint32_t ORIG_WALL_CLIP  = 0xBD414002;
    constexpr uint32_t PASS_WALL_CLIP  = 0x1E3E1002; // Walk through Walls

    bool g_FlightEnabled = false;
    bool g_PrevR3Pressed = false;
    bool g_BoostActive   = false;

    void PatchMainInstruction(uintptr_t offset, uint32_t instruction) {
        exl::patch::CodePatcher p(offset);
        p.Write(instruction);
    }

    uint64_t ReadButtons() {
        nn::hid::NpadFullKeyState fullState{};
        nn::hid::GetNpadState(&fullState, nn::hid::NpadId::No1);
        if (fullState.mAttributes & 0x1) { // IsConnected
            return fullState.mButtons;
        }
        nn::hid::NpadHandheldState handState{};
        nn::hid::GetNpadState(&handState, nn::hid::NpadId::Handheld);
        return handState.mButtons;
    }

    void UpdateFlightState() {
        const uint64_t buttons = ReadButtons();

        // Standard Switch NpadButton bitmasks
        constexpr uint64_t BTN_B      = (1ULL << 1);
        constexpr uint64_t BTN_STICKR = (1ULL << 5); // R3
        constexpr uint64_t BTN_L      = (1ULL << 6);
        constexpr uint64_t BTN_ZL     = (1ULL << 8);

        const bool r3Down = (buttons & BTN_STICKR) != 0;
        if (r3Down && !g_PrevR3Pressed) {
            g_FlightEnabled = !g_FlightEnabled;
            if (!g_FlightEnabled && g_BoostActive) {
                PatchMainInstruction(OFFSET_MOVE_SPEED, ORIG_MOVE_SPEED);
                PatchMainInstruction(OFFSET_WALL_CLIP, ORIG_WALL_CLIP);
                g_BoostActive = false;
            }
        }
        g_PrevR3Pressed = r3Down;

        if (!g_FlightEnabled) {
            return;
        }

        // Toggle 8x speed + wall clip only while holding L
        const bool lDown = (buttons & BTN_L) != 0;
        if (lDown && !g_BoostActive) {
            PatchMainInstruction(OFFSET_MOVE_SPEED, FAST_MOVE_SPEED);
            PatchMainInstruction(OFFSET_WALL_CLIP, PASS_WALL_CLIP);
            g_BoostActive = true;
        } else if (!lDown && g_BoostActive) {
            PatchMainInstruction(OFFSET_MOVE_SPEED, ORIG_MOVE_SPEED);
            PatchMainInstruction(OFFSET_WALL_CLIP, ORIG_WALL_CLIP);
            g_BoostActive = false;
        }

        // Resolve player physics struct: [[[[main + 0x047D27A0] + 0x248] + 0x0] + 0x3B0]
        const uintptr_t mainBase = exl::util::GetMainModuleInfo().m_Total.m_Start;
        uintptr_t ptr = *reinterpret_cast<uintptr_t*>(mainBase + OFFSET_PLAYER_BASE_PTR);
        if (!ptr) return;
        ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x248);
        if (!ptr) return;
        ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x0);
        if (!ptr) return;
        ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x3B0);
        if (!ptr) return;

        // Reset airborne/fall state timer (+0x94) to defeat the 3-second void-out respawn
        *reinterpret_cast<uint32_t*>(ptr + 0x94) = 0;

        // Control vertical velocity (+0xC4): B = ascend, ZL = descend, release = hover
        float* yVelocity = reinterpret_cast<float*>(ptr + 0xC4);
        if (buttons & BTN_B) {
            *yVelocity = 10.0f;
        } else if (buttons & BTN_ZL) {
            *yVelocity = -10.0f;
        } else {
            *yVelocity = 0.0f;
        }
    }

    HOOK_DEFINE_INLINE(PlayerMoveTickHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            UpdateFlightState();
        }
    };
}

extern "C" void exl_main(void* x0, void* x1) {
    exl::hook::Initialize();
    PlayerMoveTickHook::InstallAtOffset(OFFSET_PLAYER_MOVE_TICK);
}

extern "C" NORETURN void exl_exception_handler(exl::xtd::ExceptionDump* dump) {
    EXL_ABORT(0x420);
}
