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
}

namespace {
    alignas(0x1000) uint8_t g_ThreadStack[0x4000];
    nn::os::ThreadType g_FlightThread;

    bool g_FlightEnabled = false;
    bool g_PrevR3Pressed = false;
    uintptr_t g_CachedGlobalOffset = 0;

    void LogToZALog(const char* msg) {
        svcOutputDebugString(msg, std::strlen(msg));
    }

    // Strict heap filter: excludes main/mod/sdk static code/rodata (< 0x7100000000)
    inline bool IsValidHeapPtr(uintptr_t addr) {
        return (addr >= 0x7100000000ULL) && (addr < 0x7800000000ULL) && ((addr & 0x7ULL) == 0);
    }

    uintptr_t ResolvePlayerPhysicsStruct(uintptr_t mainBase, bool logMatches) {
        // Scan .bss (0x04500000 .. 0x06170000) for live heap pointers (>= 0x7100000000)
        const uintptr_t startOff = (g_CachedGlobalOffset != 0) ? g_CachedGlobalOffset : 0x04500000ULL;
        const uintptr_t endOff   = (g_CachedGlobalOffset != 0) ? g_CachedGlobalOffset : 0x06170000ULL;
        uintptr_t bestP3 = 0;

        for (uintptr_t off = startOff; off <= endOff; off += 0x8) {
            uintptr_t p0 = *reinterpret_cast<uintptr_t*>(mainBase + off);
            if (!IsValidHeapPtr(p0)) continue;

            uintptr_t p1 = *reinterpret_cast<uintptr_t*>(p0 + 0x248);
            if (!IsValidHeapPtr(p1)) continue;

            uintptr_t p2 = *reinterpret_cast<uintptr_t*>(p1 + 0x0);
            if (!IsValidHeapPtr(p2)) continue;

            uintptr_t p3 = *reinterpret_cast<uintptr_t*>(p2 + 0x3B0);
            if (!IsValidHeapPtr(p3)) continue;

            float vel = *reinterpret_cast<float*>(p3 + 0xC4);
            if (!(vel >= -50.0f && vel <= 50.0f)) continue;

            uintptr_t statePtr = *reinterpret_cast<uintptr_t*>(p3 + 0x94);
            if (logMatches) {
                char cbuf[180];
                std::snprintf(cbuf, sizeof(cbuf), "[GokuFlight] HeapMatch off=0x%llx p3=0x%llx statePtr=0x%llx vel=%.2f",
                              static_cast<unsigned long long>(off),
                              static_cast<unsigned long long>(p3),
                              static_cast<unsigned long long>(statePtr),
                              static_cast<double>(vel));
                LogToZALog(cbuf);
            }

            if (bestP3 == 0) {
                g_CachedGlobalOffset = off;
                bestP3 = p3;
            }
        }

        if (bestP3 == 0) {
            g_CachedGlobalOffset = 0;
        }
        return bestP3;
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

        const uintptr_t mainBase = 0x7000000000ULL;
        char buf[220];
        LogToZALog("[GokuFlight] Heap-only BSS scan ready");

        while (true) {
            svcSleepThread(4'000'000); // 4ms (~250 Hz)

            const uint64_t buttons = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                g_FlightEnabled = !g_FlightEnabled;
                if (g_FlightEnabled) g_CachedGlobalOffset = 0; // Fresh scan on toggle ON
                uintptr_t p3 = ResolvePlayerPhysicsStruct(mainBase, true);
                std::snprintf(buf, sizeof(buf), "[GokuFlight] R3=%d foundOffset=0x%llx p3=0x%llx",
                              g_FlightEnabled ? 1 : 0,
                              static_cast<unsigned long long>(g_CachedGlobalOffset),
                              static_cast<unsigned long long>(p3));
                LogToZALog(buf);
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled) {
                continue;
            }

            uintptr_t p3 = ResolvePlayerPhysicsStruct(mainBase, false);
            if (!IsValidHeapPtr(p3)) {
                continue;
            }

            // Defeat 3-second airborne void-out timer via [p3 + 0x94]
            uintptr_t statePtr = *reinterpret_cast<uintptr_t*>(p3 + 0x94);
            if (IsValidHeapPtr(statePtr)) {
                uint32_t* airState = reinterpret_cast<uint32_t*>(statePtr);
                if (*airState == 2) {
                    *airState = 0x40000000;
                }
            }

            // Vertical velocity (+0xC4): F (B) = ascend, ` (ZL) = descend, release = hover
            const float speedMult = (buttons & BTN_L) ? 2.5f : 1.0f;
            float* yVelocity = reinterpret_cast<float*>(p3 + 0xC4);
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
