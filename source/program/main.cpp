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

    struct PadInput {
        uint64_t buttons;
        float stickLX;
        float stickLY;
    };

    void LogToZALog(const char* msg) {
        svcOutputDebugString(msg, std::strlen(msg));
    }

    inline bool IsValidHeapPtr(uintptr_t addr) {
        return (addr >= 0x7100000000ULL) && (addr < 0x7800000000ULL) && ((addr & 0x7ULL) == 0);
    }

    void DumpTimerCandidates(uintptr_t p3) {
        char buf[256];
        // Scan p3 (+0x00 .. +0x200) for any active float timer between 0.05s and 3.50s
        for (uintptr_t off = 0x0; off <= 0x200; off += 0x4) {
            float val = *reinterpret_cast<float*>(p3 + off);
            if (val > 0.05f && val < 3.50f) {
                std::snprintf(buf, sizeof(buf), "[GokuFlight] p3+0x%llx = %.3f",
                              static_cast<unsigned long long>(off), static_cast<double>(val));
                LogToZALog(buf);
            }
        }
        uintptr_t statePtr = *reinterpret_cast<uintptr_t*>(p3 + 0x94);
        if (IsValidHeapPtr(statePtr)) {
            for (uintptr_t off = 0x0; off <= 0x100; off += 0x4) {
                float val = *reinterpret_cast<float*>(statePtr + off);
                if (val > 0.05f && val < 3.50f) {
                    std::snprintf(buf, sizeof(buf), "[GokuFlight] statePtr+0x%llx = %.3f",
                                  static_cast<unsigned long long>(off), static_cast<double>(val));
                    LogToZALog(buf);
                }
            }
        }
    }

    uintptr_t ResolvePlayerPhysicsStruct(uintptr_t mainBase) {
        const uintptr_t startOff = (g_CachedGlobalOffset != 0) ? g_CachedGlobalOffset : 0x04500000ULL;
        const uintptr_t endOff   = (g_CachedGlobalOffset != 0) ? g_CachedGlobalOffset : 0x06170000ULL;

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
            if (!(vel >= -100.0f && vel <= 100.0f)) continue;

            g_CachedGlobalOffset = off;
            return p3;
        }

        g_CachedGlobalOffset = 0;
        return 0;
    }

    PadInput PollAllControllers() {
        PadInput out{ 0, 0.0f, 0.0f };
        const uint32_t ids[] = { 0x0, 0x1, 0x2, 0x3, 0x20 };

        auto merge = [&](const auto& st) {
            out.buttons |= st.mButtons;
            float lx = static_cast<float>(st.mAnalogStickLX) / 32767.0f;
            float ly = static_cast<float>(st.mAnalogStickLY) / 32767.0f;
            if (lx * lx + ly * ly > out.stickLX * out.stickLX + out.stickLY * out.stickLY) {
                out.stickLX = lx;
                out.stickLY = ly;
            }
        };

        for (uint32_t id : ids) {
            nn::hid::NpadFullKeyState full{};
            nn::hid::GetNpadState(&full, id);
            merge(full);

            nn::hid::NpadHandheldState hand{};
            nn::hid::GetNpadState(&hand, id);
            merge(hand);

            nn::hid::NpadJoyDualState dual{};
            nn::hid::GetNpadState(&dual, id);
            merge(dual);
        }
        return out;
    }

    void FlightLoopThread(void*) {
        constexpr uint64_t BTN_B      = (1ULL << 1); // F on your keyboard
        constexpr uint64_t BTN_STICKR = (1ULL << 5); // V on your keyboard (R3)
        constexpr uint64_t BTN_L      = (1ULL << 6); // L button
        constexpr uint64_t BTN_ZL     = (1ULL << 8); // ` on your keyboard

        const uintptr_t mainBase = 0x7000000000ULL;
        LogToZALog("[GokuFlight] 3D Flight + Timer Scan ready");

        while (true) {
            svcSleepThread(1'000'000); // 1ms (~1000 Hz)

            const PadInput pad = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (pad.buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                // If pressing V while already midair, dump active float timers before toggling off
                if (g_FlightEnabled) {
                    uintptr_t p3 = ResolvePlayerPhysicsStruct(mainBase);
                    if (IsValidHeapPtr(p3)) {
                        DumpTimerCandidates(p3);
                    }
                }
                g_FlightEnabled = !g_FlightEnabled;
                if (g_FlightEnabled) g_CachedGlobalOffset = 0;
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled) {
                continue;
            }

            uintptr_t p3 = ResolvePlayerPhysicsStruct(mainBase);
            if (!IsValidHeapPtr(p3)) {
                continue;
            }

            // Preserve Roto-Glide bitmask properly when airborne (airState == 2 -> 0x40000000)
            uintptr_t statePtr = *reinterpret_cast<uintptr_t*>(p3 + 0x94);
            if (IsValidHeapPtr(statePtr)) {
                uint32_t* airState = reinterpret_cast<uint32_t*>(statePtr);
                if (*airState == 2) {
                    *airState = 0x40000000;
                }
            }

            const float speedMult = (pad.buttons & BTN_L) ? 2.5f : 1.0f;

            // Lateral X (+0xC0) & Z (+0xC8) velocity from WASD / Left Stick so you can steer midair
            if (pad.stickLX * pad.stickLX + pad.stickLY * pad.stickLY > 0.02f) {
                *reinterpret_cast<float*>(p3 + 0xC0) = pad.stickLX * 18.0f * speedMult;
                *reinterpret_cast<float*>(p3 + 0xC8) = -pad.stickLY * 18.0f * speedMult;
            }

            // Vertical Y (+0xC4) velocity: F = ascend, ` = descend, release = hover
            float* yVelocity = reinterpret_cast<float*>(p3 + 0xC4);
            if (pad.buttons & BTN_B) {
                *yVelocity = 25.0f * speedMult;
            } else if (pad.buttons & BTN_ZL) {
                *yVelocity = -25.0f * speedMult;
            } else {
                *yVelocity = 0.55f;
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
