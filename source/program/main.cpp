#include "lib.hpp"
#include <cstdint>

namespace nn::hid {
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

    using NpadFullKeyState  = NpadBaseState;
    using NpadHandheldState = NpadBaseState;
    using NpadJoyDualState  = NpadBaseState;

    int GetNpadStates(NpadFullKeyState* outStates, int count, const uint32_t& npadId);
    int GetNpadStates(NpadHandheldState* outStates, int count, const uint32_t& npadId);
    int GetNpadStates(NpadJoyDualState* outStates, int count, const uint32_t& npadId);
}

namespace nn::os {
    struct ThreadType {
        alignas(8) uint8_t _storage[0x1C0];
    };

    using ThreadFunction = void (*)(void*);

    Result CreateThread(ThreadType* thread, ThreadFunction function, void* argument, void* stack, size_t stackSize, int priority);
    void StartThread(ThreadType* thread);
    void SleepThread(int64_t nanoSeconds);
}

namespace {
    // Verified v2.0.2 (BID=BCE5D5393B5AA3A8) player base pointer
    constexpr uintptr_t OFFSET_PLAYER_BASE_PTR = 0x047D27A0;

    alignas(0x1000) uint8_t g_ThreadStack[0x4000];
    nn::os::ThreadType g_FlightThread;

    bool g_FlightEnabled = false;
    bool g_PrevR3Pressed = false;

    uint64_t PollAllControllers() {
        uint64_t buttons = 0;
        const uint32_t ids[] = { 0x0, 0x1, 0x2, 0x3, 0x20 };
        nn::hid::NpadBaseState states[4]{};

        for (uint32_t id : ids) {
            if (nn::hid::GetNpadStates(reinterpret_cast<nn::hid::NpadFullKeyState*>(states), 1, id) > 0) {
                buttons |= states[0].mButtons;
            }
            if (nn::hid::GetNpadStates(reinterpret_cast<nn::hid::NpadHandheldState*>(states), 1, id) > 0) {
                buttons |= states[0].mButtons;
            }
            if (nn::hid::GetNpadStates(reinterpret_cast<nn::hid::NpadJoyDualState*>(states), 1, id) > 0) {
                buttons |= states[0].mButtons;
            }
        }
        return buttons;
    }

    void FlightLoopThread(void*) {
        constexpr uint64_t BTN_B      = (1ULL << 1); // F on your keyboard
        constexpr uint64_t BTN_STICKR = (1ULL << 5); // V on your keyboard (R3)
        constexpr uint64_t BTN_L      = (1ULL << 6); // L button
        constexpr uint64_t BTN_ZL     = (1ULL << 8); // ` on your keyboard

        while (true) {
            nn::os::SleepThread(16'000'000); // ~60 Hz tick

            const uint64_t buttons = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                g_FlightEnabled = !g_FlightEnabled;
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled) {
                continue;
            }

            // Resolve player physics struct: [[[[main + 0x047D27A0] + 0x248] + 0x0] + 0x3B0]
            const uintptr_t mainBase = exl::util::GetMainModuleInfo().m_Total.m_Start;
            if (!mainBase) continue;

            uintptr_t ptr = *reinterpret_cast<uintptr_t*>(mainBase + OFFSET_PLAYER_BASE_PTR);
            if (!ptr) continue;
            ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x248);
            if (!ptr) continue;
            ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x0);
            if (!ptr) continue;
            ptr = *reinterpret_cast<uintptr_t*>(ptr + 0x3B0);
            if (!ptr) continue;

            // Reset airborne/fall state timer (+0x94) to defeat the 3-second void-out respawn
            *reinterpret_cast<uint32_t*>(ptr + 0x94) = 0;

            // Vertical velocity (+0xC4): F (B) = ascend, ` (ZL) = descend, release = hover
            const float speedMult = (buttons & BTN_L) ? 2.5f : 1.0f;
            float* yVelocity = reinterpret_cast<float*>(ptr + 0xC4);
            if (buttons & BTN_B) {
                *yVelocity = 12.0f * speedMult;
            } else if (buttons & BTN_ZL) {
                *yVelocity = -12.0f * speedMult;
            } else {
                *yVelocity = 0.0f;
            }
        }
    }
}

extern "C" void exl_main(void* x0, void* x1) {
    exl::hook::Initialize();
    if (R_SUCCEEDED(nn::os::CreateThread(&g_FlightThread, FlightLoopThread, nullptr, g_ThreadStack, sizeof(g_ThreadStack), 16))) {
        nn::os::StartThread(&g_FlightThread);
    }
}

extern "C" NORETURN void exl_exception_handler(void* info) {
    EXL_ABORT("Exception");
}
