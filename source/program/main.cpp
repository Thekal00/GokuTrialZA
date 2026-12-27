#include "lib.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace nn::hid {
    struct NpadFullKeyState {
        int64_t mSamplingNumber;
        uint64_t mButtons;
        int32_t mAnalogStickLX;
        int32_t mAnalogStickLY;
        int32_t mAnalogStickRX;
        int32_t mAnalogStickRY;
        uint32_t mAttributes;
        uint32_t _pad;
    };

    struct NpadHandheldState {
        int64_t mSamplingNumber;
        uint64_t mButtons;
        int32_t mAnalogStickLX;
        int32_t mAnalogStickLY;
        int32_t mAnalogStickRX;
        int32_t mAnalogStickRY;
        uint32_t mAttributes;
        uint32_t _pad;
    };

    struct NpadJoyDualState {
        int64_t mSamplingNumber;
        uint64_t mButtons;
        int32_t mAnalogStickLX;
        int32_t mAnalogStickLY;
        int32_t mAnalogStickRX;
        int32_t mAnalogStickRY;
        uint32_t mAttributes;
        uint32_t _pad;
    };

    void GetNpadState(NpadFullKeyState* outState, const uint32_t& npadId);
    void GetNpadState(NpadHandheldState* outState, const uint32_t& npadId);
    void GetNpadState(NpadJoyDualState* outState, const uint32_t& npadId);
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
    constexpr uintptr_t OFFSET_PLAYER_BASE_PTR = 0x047D27A0;

    alignas(0x1000) uint8_t g_ThreadStack[0x4000];
    nn::os::ThreadType g_FlightThread;

    bool g_FlightEnabled = false;
    bool g_PrevR3Pressed = false;
    bool g_LoggedChain   = false;

    void LogToZALog(const char* msg) {
        svcOutputDebugString(msg, std::strlen(msg));
    }

    inline bool IsValidGuestPtr(uintptr_t addr) {
        return (addr >= 0x7000000000ULL) && (addr < 0x7800000000ULL) && ((addr & 0x7ULL) == 0);
    }

    uintptr_t ResolveMainBase() {
        const uintptr_t exlMain = exl::util::GetModuleInfo(exl::util::ModuleIndex::Main).m_Total.m_Start;
        if (exlMain != 0) return exlMain;
        return 0x7000000000ULL;
    }

    uint64_t PollAllControllers() {
        uint64_t buttons = 0;
        const uint32_t ids[] = { 0x0, 0x1, 0x2, 0x3, 0x20 };

        for (uint32_t id : ids) {
            nn::hid::NpadFullKeyState full{};
            nn::hid::GetNpadState(&full, id);
            buttons |= full.mButtons;

            nn::hid::NpadHandheldState hand{};
            nn::hid::GetNpadState(&hand, id);
            buttons |= hand.mButtons;

            nn::hid::NpadJoyDualState dual{};
            nn::hid::GetNpadState(&dual, id);
            buttons |= dual.mButtons;
        }
        return buttons;
    }

    void FlightLoopThread(void*) {
        constexpr uint64_t BTN_B      = (1ULL << 1); // F on your keyboard
        constexpr uint64_t BTN_STICKR = (1ULL << 5); // V on your keyboard (R3)
        constexpr uint64_t BTN_L      = (1ULL << 6); // L button
        constexpr uint64_t BTN_ZL     = (1ULL << 8); // ` on your keyboard

        const uintptr_t mainBase = ResolveMainBase();
        char buf[200];
        std::snprintf(buf, sizeof(buf), "[GokuFlight] Ready! mainBase=0x%llx", static_cast<unsigned long long>(mainBase));
        LogToZALog(buf);

        while (true) {
            nn::os::SleepThread(4'000'000); // 4ms (~250 Hz)

            const uint64_t buttons = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                g_FlightEnabled = !g_FlightEnabled;
                g_LoggedChain = false;
                std::snprintf(buf, sizeof(buf), "[GokuFlight] R3 toggled! enabled=%d buttons=0x%llx",
                              g_FlightEnabled ? 1 : 0, static_cast<unsigned long long>(buttons));
                LogToZALog(buf);
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled || !IsValidGuestPtr(mainBase)) {
                continue;
            }

            // Safely walk [[[[main + 0x047D27A0] + 0x248] + 0x0] + 0x3B0] with strict range guards
            uintptr_t p1 = *reinterpret_cast<uintptr_t*>(mainBase + OFFSET_PLAYER_BASE_PTR);
            uintptr_t p2 = IsValidGuestPtr(p1) ? *reinterpret_cast<uintptr_t*>(p1 + 0x248) : 0;
            uintptr_t p3 = IsValidGuestPtr(p2) ? *reinterpret_cast<uintptr_t*>(p2 + 0x0)   : 0;
            uintptr_t p4 = IsValidGuestPtr(p3) ? *reinterpret_cast<uintptr_t*>(p3 + 0x3B0) : 0;

            if (!g_LoggedChain) {
                g_LoggedChain = true;
                std::snprintf(buf, sizeof(buf), "[GokuFlight] Chain: p1=0x%llx p2=0x%llx p3=0x%llx p4=0x%llx",
                              static_cast<unsigned long long>(p1),
                              static_cast<unsigned long long>(p2),
                              static_cast<unsigned long long>(p3),
                              static_cast<unsigned long long>(p4));
                LogToZALog(buf);
            }

            if (!IsValidGuestPtr(p4)) {
                continue;
            }

            // Reset airborne/fall state timer (+0x94) to defeat the 3-second void-out respawn
            *reinterpret_cast<uint32_t*>(p4 + 0x94) = 0;

            // Vertical velocity (+0xC4): F (B) = ascend, ` (ZL) = descend, release = hover
            const float speedMult = (buttons & BTN_L) ? 2.5f : 1.0f;
            float* yVelocity = reinterpret_cast<float*>(p4 + 0xC4);
            if (buttons & BTN_B) {
                *yVelocity = 15.0f * speedMult;
            } else if (buttons & BTN_ZL) {
                *yVelocity = -15.0f * speedMult;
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
